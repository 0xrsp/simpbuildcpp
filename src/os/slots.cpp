// Machine-wide job slots (DESIGN.md §6): N named mutexes, a compile holds one.
#include "os/os.h"
#include "os/internal.h"
#include "zc/str.h"
#include <windows.h>
#include <stdio.h>

namespace sb {

u32 slots_count() {
    char v[32];
    if (env_get("SIMPBUILD_JOBS", v, sizeof(v)) && v[0]) {
        char* end = nullptr;
        const unsigned long n = strtoul(v, &end, 10);
        if (end && !*end && n >= 1 && n <= MAXIMUM_WAIT_OBJECTS) return (u32)n;
    }
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    n = n > 2 ? n - 2 : 1;
    return n > MAXIMUM_WAIT_OBJECTS ? (u32)MAXIMUM_WAIT_OBJECTS : (u32)n;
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

bool slot_acquire(Slot* s, u32 timeout_ms) {
    s->h = nullptr;
    const u32 n = slots_count();
    char prefix[128];
    if (!env_get("SIMPBUILD_SLOT_NAME", prefix, sizeof(prefix)) || !valid_slot_name(prefix))
        strcpy(prefix, "simpbuild-slot");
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

}   // namespace sb
