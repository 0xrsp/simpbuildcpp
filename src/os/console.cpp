// What we write to and what interrupts us: raw stdout / stderr, the console behind stdout, Ctrl-C, the clocks.
#include "os/os.h"
#include "os/internal.h"
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#endif

namespace sb {

static void (*g_on_interrupt)();

#ifdef _WIN32

static void handle_write(DWORD which, const void* p, u32 n) {
    HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    const u8* b = (const u8*)p;
    while (n) {
        DWORD w = 0;
        if (!WriteFile(h, b, n, &w, nullptr) || w == 0) return;
        b += w;
        n -= w;
    }
}

void out_write(const void* p, u32 n) { handle_write(STD_OUTPUT_HANDLE, p, n); }
void err_write(const void* p, u32 n) { handle_write(STD_ERROR_HANDLE, p, n); }

u64 now_ms() { return GetTickCount64(); }

u64 now_filetime() {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return (u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}

bool console_init(Console* c) {
    *c = {};
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (!h || h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return false;
    c->on = true;
    c->mode = mode;
    c->vt = (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) ||
            SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    CONSOLE_SCREEN_BUFFER_INFO bi;
    c->width = 80;
    if (GetConsoleScreenBufferInfo(h, &bi) && bi.srWindow.Right > bi.srWindow.Left)
        c->width = (u32)(bi.srWindow.Right - bi.srWindow.Left + 1);
    return true;
}

void console_done(Console* c) {
    if (c->on && c->vt && !(c->mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING))
        SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), c->mode);
    c->on = false;
}

static BOOL WINAPI on_ctrl(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_on_interrupt();
        return TRUE;    // children share the console and get it too; we wait for them
    }
    return FALSE;
}

void interrupt_catch(void (*fn)()) {
    if (fn) {
        g_on_interrupt = fn;
        SetConsoleCtrlHandler(on_ctrl, TRUE);
    } else {
        SetConsoleCtrlHandler(on_ctrl, FALSE);
    }
}

void format_local_time(u64 unix_ms, char* out, u32 cap) {
    const u64 ft = unix_ms * 10000ull + 116444736000000000ull;
    FILETIME f = {(DWORD)ft, (DWORD)(ft >> 32)};
    SYSTEMTIME utc, local;
    if (!FileTimeToSystemTime(&f, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) {
        snprintf(out, cap, "?");
        return;
    }
    snprintf(out, cap, "%04u-%02u-%02u %02u:%02u", local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute);
}

#else

static void fd_write(int fd, const void* p, u32 n) {
    const u8* b = (const u8*)p;
    while (n) {
        const ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno == EAGAIN) {         // a non-blocking pipe / terminal somebody handed us
            pollfd f = {fd, POLLOUT, 0};
            poll(&f, 1, -1);
            continue;
        }
        if (w <= 0) return;
        b += w;
        n -= (u32)w;
    }
}

void out_write(const void* p, u32 n) { fd_write(STDOUT_FILENO, p, n); }
void err_write(const void* p, u32 n) { fd_write(STDERR_FILENO, p, n); }

u64 now_ms() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000;
}

u64 now_filetime() {
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return os_filetime(t);
}

bool console_init(Console* c) {
    *c = {};
    if (!isatty(STDOUT_FILENO)) return false;
    c->on = true;
    char term[64];
    c->vt = env_get("TERM", term, sizeof(term)) && term[0] && strcmp(term, "dumb") != 0;
    winsize ws = {};
    c->width = ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 1 ? ws.ws_col : 80;
    return true;
}

void console_done(Console* c) { c->on = false; }

static void on_sigint(int) { g_on_interrupt(); }

// The terminal sends SIGINT to the whole foreground group, children included; we wait for them. A second one is the
// default again: it ends us.
void interrupt_catch(void (*fn)()) {
    static struct sigaction s_old;
    if (fn) {
        g_on_interrupt = fn;
        struct sigaction sa = {};
        sa.sa_handler = on_sigint;
        sa.sa_flags = SA_RESTART | (int)SA_RESETHAND;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, &s_old);
    } else {
        sigaction(SIGINT, &s_old, nullptr);
    }
}

void format_local_time(u64 unix_ms, char* out, u32 cap) {
    const time_t t = (time_t)(unix_ms / 1000);
    struct tm local;
    if (!localtime_r(&t, &local) || !strftime(out, cap, "%Y-%m-%d %H:%M", &local)) snprintf(out, cap, "?");
}

#endif

}   // namespace sb
