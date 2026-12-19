// sync.h: thin wrappers, see there.
#include "os/sync.h"
#include "os/os.h"
#include "os/internal.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

namespace sb {

namespace {
struct ThreadStart {
    ThreadFn fn;
    void* arg;
};
}   // namespace

#ifdef _WIN32

static_assert(sizeof(SRWLOCK) == sizeof(void*) && sizeof(CONDITION_VARIABLE) == sizeof(void*), "stored in a void*");

void rw_lock(RwLock* l) { AcquireSRWLockExclusive((SRWLOCK*)&l->srw); }
void rw_unlock(RwLock* l) { ReleaseSRWLockExclusive((SRWLOCK*)&l->srw); }
void rw_lock_shared(RwLock* l) { AcquireSRWLockShared((SRWLOCK*)&l->srw); }
void rw_unlock_shared(RwLock* l) { ReleaseSRWLockShared((SRWLOCK*)&l->srw); }
void mutex_lock(Mutex* m) { AcquireSRWLockExclusive((SRWLOCK*)&m->srw); }
void mutex_unlock(Mutex* m) { ReleaseSRWLockExclusive((SRWLOCK*)&m->srw); }

void cond_wait(CondVar* c, Mutex* m, u32 timeout_ms) {
    SleepConditionVariableSRW((CONDITION_VARIABLE*)&c->cv, (SRWLOCK*)&m->srw, timeout_ms, 0);
}
void cond_wake_one(CondVar* c) { WakeConditionVariable((CONDITION_VARIABLE*)&c->cv); }
void cond_wake_all(CondVar* c) { WakeAllConditionVariable((CONDITION_VARIABLE*)&c->cv); }

static DWORD WINAPI thread_main(void* p) {
    const ThreadStart s = *(ThreadStart*)p;
    free(p);
    s.fn(s.arg);
    return 0;
}

void* thread_start(ThreadFn fn, void* arg, u32 stack) {
    ThreadStart* s = (ThreadStart*)malloc(sizeof(ThreadStart));
    if (!s) return nullptr;
    *s = {fn, arg};
    HANDLE h = CreateThread(nullptr, stack, thread_main, s, stack ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0, nullptr);
    if (!h) free(s);
    return h;
}

void thread_join(void* t) {
    if (!t) return;
    WaitForSingleObject((HANDLE)t, INFINITE);
    CloseHandle((HANDLE)t);
}

void sleep_ms(u32 ms) { Sleep(ms); }

void* named_lock(const char* name, u32 timeout_ms) {
    wchar_t wn[128], full[160];
    if (!wide_from_utf8(wn, ARRAY_COUNT(wn), name)) return nullptr;
    swprintf(full, ARRAY_COUNT(full), L"Local\\%s", wn);
    void* sd = nullptr;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, FALSE };
    if (os_owner_sd(&sd)) sa.lpSecurityDescriptor = sd;
    HANDLE h = CreateMutexW(sd ? &sa : nullptr, FALSE, full);
    os_free_sd(sd);
    if (!h) return nullptr;
    const DWORD w = WaitForSingleObject(h, timeout_ms);
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
        CloseHandle(h);
        return nullptr;
    }
    return h;
}

void named_unlock(void* h) {
    if (!h) return;
    ReleaseMutex((HANDLE)h);
    CloseHandle((HANDLE)h);
}

#else

// Zero bytes are the static initializers of all three in glibc, musl and bionic.
void rw_lock(RwLock* l) { pthread_rwlock_wrlock(&l->l); }
void rw_unlock(RwLock* l) { pthread_rwlock_unlock(&l->l); }
void rw_lock_shared(RwLock* l) { pthread_rwlock_rdlock(&l->l); }
void rw_unlock_shared(RwLock* l) { pthread_rwlock_unlock(&l->l); }
void mutex_lock(Mutex* m) { pthread_mutex_lock(&m->m); }
void mutex_unlock(Mutex* m) { pthread_mutex_unlock(&m->m); }

void cond_wait(CondVar* c, Mutex* m, u32 timeout_ms) {
    if (timeout_ms == 0xFFFFFFFFu) {
        pthread_cond_wait(&c->cv, &m->m);
        return;
    }
    // Wall clock: a zero-initialized condition variable has no other. Callers wait in short steps and look again, so a
    // clock change costs at most one late or early wake-up.
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    const u64 ns = (u64)t.tv_nsec + (u64)(timeout_ms % 1000) * 1000000;
    t.tv_sec += (time_t)(timeout_ms / 1000) + (time_t)(ns / 1000000000);
    t.tv_nsec = (long)(ns % 1000000000);
    pthread_cond_timedwait(&c->cv, &m->m, &t);
}
void cond_wake_one(CondVar* c) { pthread_cond_signal(&c->cv); }
void cond_wake_all(CondVar* c) { pthread_cond_broadcast(&c->cv); }

static void* thread_main(void* p) {
    const ThreadStart s = *(ThreadStart*)p;
    free(p);
    s.fn(s.arg);
    return nullptr;
}

void* thread_start(ThreadFn fn, void* arg, u32 stack) {
    ThreadStart* s = (ThreadStart*)malloc(sizeof(ThreadStart));
    pthread_t* t = (pthread_t*)malloc(sizeof(pthread_t));
    pthread_attr_t attr;
    if (!s || !t || pthread_attr_init(&attr) != 0) {
        free(s);
        free(t);
        return nullptr;
    }
    *s = {fn, arg};
    if (stack) pthread_attr_setstacksize(&attr, stack);     // too small for the system: its default is used
    const int rc = pthread_create(t, &attr, thread_main, s);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(s);
        free(t);
        return nullptr;
    }
    return t;
}

void thread_join(void* t) {
    if (!t) return;
    pthread_join(*(pthread_t*)t, nullptr);
    free(t);
}

void sleep_ms(u32 ms) {
    timespec t = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000 };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}

// A folder only we can write to: real (not a symlink), ours, closed to everybody else.
static bool private_dir(const char* p) {
    if (mkdir(p, 0700) != 0 && errno != EEXIST) return false;
    struct stat st;
    return lstat(p, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 077) == 0;
}

// $XDG_RUNTIME_DIR/simpbuild, else /tmp/simpbuild-<uid>.
static bool runtime_dir(char* out, u32 cap) {
    char base[PATH_CAP];
    if (env_get("XDG_RUNTIME_DIR", base, sizeof(base)) && base[0] == '/') {
        const int n = snprintf(out, cap, "%s/simpbuild", base);
        if (n > 0 && (u32)n < cap && private_dir(out)) return true;
    }
    const int n = snprintf(out, cap, "/tmp/simpbuild-%u", (unsigned)geteuid());
    return n > 0 && (u32)n < cap && private_dir(out);
}

int os_lock_file_open(const char* name) {
    char dir[PATH_CAP], path[PATH_CAP + 128];
    if (!runtime_dir(dir, sizeof(dir))) return -1;
    const int n = snprintf(path, sizeof(path), "%s/%s.lock", dir, name);
    if (n < 0 || (u32)n >= sizeof(path)) return -1;
    return open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
}

// Handles are fd + 1, so that null means none.
void* named_lock(const char* name, u32 timeout_ms) {
    const int fd = os_lock_file_open(name);
    if (fd < 0) return nullptr;
    const u64 t0 = now_ms();
    for (u32 wait = 1;; wait = wait < 16 ? wait * 2 : 16) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) return (void*)(intptr_t)(fd + 1);
        if (errno != EWOULDBLOCK && errno != EINTR) break;
        if (timeout_ms != 0xFFFFFFFFu && now_ms() - t0 >= timeout_ms) break;
        sleep_ms(wait);
    }
    close(fd);
    return nullptr;
}

void named_unlock(void* h) {
    if (h) close((int)(intptr_t)h - 1);     // closing the only descriptor of the open file releases the lock
}

#endif

}   // namespace sb
