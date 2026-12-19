// Machine-wide job slots (DESIGN.md §6): N named mutexes (Windows) or locked files (Linux), a compile holds one.
#include "os/os.h"
#include "os/internal.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace sb {

static constexpr u32 MAX_SLOTS = 64;    // MAXIMUM_WAIT_OBJECTS: WaitForMultipleObjects takes no more

static u32 cpu_count() {
#ifdef _WIN32
    return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
#else
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (u32)n : 1;
#endif
}

u32 slots_count() {
    char v[32];
    if (env_get("SIMPBUILD_JOBS", v, sizeof(v)) && v[0]) {
        char* end = nullptr;
        const unsigned long n = strtoul(v, &end, 10);
        if (end && !*end && n >= 1 && n <= MAX_SLOTS) return (u32)n;
    }
    u32 n = cpu_count();
    n = n > 2 ? n - 2 : 1;
    return n > MAX_SLOTS ? MAX_SLOTS : n;
}

static bool valid_slot_name(const char* s) {
    if (!s || !s[0]) return false;
    u32 n = 0;
    for (; s[n]; n++) {
        if (n >= 64) return false;
        const char c = s[n];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return n >= 1 && n <= 64;
}

static void slot_prefix(char* out, u32 cap) {
    if (!env_get("SIMPBUILD_SLOT_NAME", out, cap) || !valid_slot_name(out)) str_copy(out, cap, "simpbuild-slot");
}

#ifdef _WIN32

static_assert(MAX_SLOTS == MAXIMUM_WAIT_OBJECTS, "");

bool slot_acquire(Slot* s, u32 timeout_ms) {
    s->h = nullptr;
    const u32 n = slots_count();
    char prefix[128];
    slot_prefix(prefix, sizeof(prefix));
    wchar_t wp[128];
    if (!wide_from_utf8(wp, 128, prefix)) return false;
    void* sd = nullptr;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, FALSE };
    if (os_owner_sd(&sd)) sa.lpSecurityDescriptor = sd;
    HANDLE hs[MAXIMUM_WAIT_OBJECTS];
    u32 made = 0;
    for (; made < n; made++) {
        wchar_t name[200];
        swprintf(name, 200, L"Local\\%s-%u", wp, made);
        hs[made] = CreateMutexW(sd ? &sa : nullptr, FALSE, name);
        if (!hs[made]) break;
    }
    os_free_sd(sd);
    i32 got = -1;
    if (made == n) {
        const DWORD w = WaitForMultipleObjects(n, hs, FALSE, timeout_ms);
        if (w < WAIT_OBJECT_0 + n) got = (i32)(w - WAIT_OBJECT_0);
        else if (w >= WAIT_ABANDONED_0 && w < WAIT_ABANDONED_0 + n) got = (i32)(w - WAIT_ABANDONED_0);
    }
    for (u32 i = 0; i < made; i++)
        if ((i32)i != got) CloseHandle(hs[i]);
    if (got < 0) return false;
    s->h = hs[got];
    return true;
}

void slot_release(Slot* s) {
    if (!s->h) return;
    ReleaseMutex((HANDLE)s->h);
    CloseHandle((HANDLE)s->h);
    s->h = nullptr;
}

#else

// There is no waiting for "any of N files": try them all, sleep a little, try again. Slot::h is the descriptor + 1; the
// system drops the lock with the process.
bool slot_acquire(Slot* s, u32 timeout_ms) {
    s->h = nullptr;
    const u32 n = slots_count();
    char prefix[128], name[160];
    slot_prefix(prefix, sizeof(prefix));
    int fds[MAX_SLOTS];
    u32 opened = 0;
    i32 got = -1;
    bool bad = false;
    const u64 t0 = now_ms();
    for (u32 wait = 1; got < 0 && !bad; wait = wait < 8 ? wait * 2 : 8) {
        for (u32 i = 0; i < n && got < 0 && !bad; i++) {
            if (i == opened) {          // opened once each, and only as many as it takes
                snprintf(name, sizeof(name), "%s-%u", prefix, i);
                fds[i] = os_lock_file_open(name);
                if (fds[i] < 0) {
                    bad = true;
                    break;
                }
                opened++;
            }
            if (flock(fds[i], LOCK_EX | LOCK_NB) == 0) got = (i32)i;
            else if (errno != EWOULDBLOCK && errno != EINTR) bad = true;
        }
        if (got >= 0 || bad) break;
        u32 ms = wait;
        if (timeout_ms != 0xFFFFFFFFu) {
            const u64 gone = now_ms() - t0;
            if (gone >= timeout_ms) break;
            if (ms > timeout_ms - gone) ms = (u32)(timeout_ms - gone);
        }
        sleep_ms(ms);
    }
    for (u32 i = 0; i < opened; i++)
        if ((i32)i != got) close(fds[i]);
    if (got < 0) return false;
    s->h = (void*)(intptr_t)(fds[got] + 1);
    return true;
}

void slot_release(Slot* s) {
    if (!s->h) return;
    close((int)(intptr_t)s->h - 1);
    s->h = nullptr;
}

#endif

}   // namespace sb
