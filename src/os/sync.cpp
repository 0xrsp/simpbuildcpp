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
#include <sched.h>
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

#ifdef __APPLE__
// macOS refuses zero bytes: each of the three is set up by whoever uses it first (0 = zero bytes, 1 = being set up,
// 2 = ready). They hold no memory of their own, so nothing has to take them down.
template <typename T, typename Obj>
static T* ready(T* t, u32* state, Obj* obj, int (*init)(Obj*)) {
    if (__atomic_load_n(state, __ATOMIC_ACQUIRE) == 2) return t;
    u32 zero = 0;
    if (__atomic_compare_exchange_n(state, &zero, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (init(obj) != 0) abort();            // only without memory, which these don't ask for
        __atomic_store_n(state, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 2) sched_yield();
    }
    return t;
}
static RwLock* ready(RwLock* l) {
    return ready(l, &l->ready, &l->l, +[](pthread_rwlock_t* o) { return pthread_rwlock_init(o, nullptr); });
}
static Mutex* ready(Mutex* m) {
    return ready(m, &m->ready, &m->m, +[](pthread_mutex_t* o) { return pthread_mutex_init(o, nullptr); });
}
static CondVar* ready(CondVar* c) {
    return ready(c, &c->ready, &c->cv, +[](pthread_cond_t* o) { return pthread_cond_init(o, nullptr); });
}
#else
// Zero bytes are the static initializers of all three in glibc, musl and bionic.
template <typename T>
static T* ready(T* t) { return t; }
#endif

void rw_lock(RwLock* l) { pthread_rwlock_wrlock(&ready(l)->l); }
void rw_unlock(RwLock* l) { pthread_rwlock_unlock(&l->l); }
void rw_lock_shared(RwLock* l) { pthread_rwlock_rdlock(&ready(l)->l); }
void rw_unlock_shared(RwLock* l) { pthread_rwlock_unlock(&l->l); }
void mutex_lock(Mutex* m) { pthread_mutex_lock(&ready(m)->m); }
void mutex_unlock(Mutex* m) { pthread_mutex_unlock(&m->m); }

void cond_wait(CondVar* c, Mutex* m, u32 timeout_ms) {
    ready(c);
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
void cond_wake_one(CondVar* c) { pthread_cond_signal(&ready(c)->cv); }
void cond_wake_all(CondVar* c) { pthread_cond_broadcast(&ready(c)->cv); }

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
