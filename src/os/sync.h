#pragma once
// Locks, condition variables, threads and machine-wide named locks, for every area: SRWLOCK / CONDITION_VARIABLE /
// CreateThread / named mutexes on Windows, pthreads and flock elsewhere. Zero-initialized = unlocked, no setup or
// teardown (so a calloc'ed or `= {}` struct can hold them).
#include "zc/types.h"
#ifndef _WIN32
#include <pthread.h>
#endif

namespace sb {

struct RwLock {
#ifdef _WIN32
    void* srw;                  // SRWLOCK
#else
    pthread_rwlock_t l;
#endif
#ifdef __APPLE__
    u32 ready;     // see sync.cpp
#endif
};
void rw_lock(RwLock* l);
void rw_unlock(RwLock* l);
void rw_lock_shared(RwLock* l);
void rw_unlock_shared(RwLock* l);

struct Mutex {
#ifdef _WIN32
    void* srw;
#else
    pthread_mutex_t m;
#endif
#ifdef __APPLE__
    u32 ready;
#endif
};
void mutex_lock(Mutex* m);
void mutex_unlock(Mutex* m);

struct CondVar {
#ifdef _WIN32
    void* cv;                   // CONDITION_VARIABLE
#else
    pthread_cond_t cv;
#endif
#ifdef __APPLE__
    u32 ready;
#endif
};
// Waits with m held; may wake early (check the condition again). timeout_ms = 0xFFFFFFFF waits forever.
void cond_wait(CondVar* c, Mutex* m, u32 timeout_ms = 0xFFFFFFFFu);
void cond_wake_one(CondVar* c);
void cond_wake_all(CondVar* c);

typedef void (*ThreadFn)(void* arg);
// Null when it couldn't start. stack = address space reserved for its stack (bytes; 0 = the system's default).
void* thread_start(ThreadFn fn, void* arg, u32 stack);
void thread_join(void* t);      // waits for the end and frees it
void sleep_ms(u32 ms);

// A lock shared by every process of this user, by name ([A-Za-z0-9._-], at most 100 bytes); released by the system when
// its holder dies. Windows: a named mutex in "Local\", owned by the calling thread (recursive). Elsewhere: flock on
// <runtime dir>/<name>.lock. Null on timeout or a system error.
void* named_lock(const char* name, u32 timeout_ms);
void named_unlock(void* h);     // on the thread that locked it; null is fine

}   // namespace sb
