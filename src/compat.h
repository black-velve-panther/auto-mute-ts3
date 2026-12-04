/*
 * Kleine Plattform-Schicht, damit die Plugins unter Windows und Linux
 * aus demselben Quellcode gebaut werden koennen.
 * Muss VOR allen anderen #includes eingebunden werden.
 */
#ifndef AUTOMUTE_COMPAT_H
#define AUTOMUTE_COMPAT_H

#ifdef _WIN32
/* ----------------------------- Windows ----------------------------- */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define EXPORT   __declspec(dllexport)
#define PATH_SEP "\\"

typedef HANDLE thread_t;
#define THREAD_FUNC(name) static DWORD WINAPI name(LPVOID arg)
#define THREAD_RETURN return 0

static thread_t threadStart(LPTHREAD_START_ROUTINE fn)
{
    return CreateThread(NULL, 0, fn, NULL, 0, NULL);
}
static void threadJoin(thread_t t)
{
    if (t) { WaitForSingleObject(t, 2000); CloseHandle(t); }
}
static int  atomicGet(volatile LONG* v) { return (int)InterlockedCompareExchange(v, 0, 0); }
static void atomicSet(volatile LONG* v, int x) { InterlockedExchange(v, x); }
static LONG atomicInc(volatile LONG* v) { return InterlockedIncrement(v); }

#else
/* ------------------------------ Linux ------------------------------ */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define EXPORT   __attribute__((visibility("default")))
#define PATH_SEP "/"
#define MAX_PATH 4096

typedef unsigned int DWORD;
typedef long LONG;

/* Rekursiver Mutex mit denselben Namen wie unter Windows */
typedef pthread_mutex_t CRITICAL_SECTION;

static void InitializeCriticalSection(CRITICAL_SECTION* m)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}
static void EnterCriticalSection(CRITICAL_SECTION* m) { pthread_mutex_lock(m); }
static void LeaveCriticalSection(CRITICAL_SECTION* m) { pthread_mutex_unlock(m); }
static void DeleteCriticalSection(CRITICAL_SECTION* m) { pthread_mutex_destroy(m); }

static DWORD GetTickCount(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (DWORD)((unsigned long long)ts.tv_sec * 1000ULL + (unsigned long long)ts.tv_nsec / 1000000ULL);
}
static void Sleep(DWORD ms) { usleep((useconds_t)ms * 1000); }

typedef pthread_t* thread_t;
#define THREAD_FUNC(name) static void* name(void* arg)
#define THREAD_RETURN return NULL

static pthread_t threadStorage;
static thread_t threadStart(void* (*fn)(void*))
{
    if (pthread_create(&threadStorage, NULL, fn, NULL) != 0) return NULL;
    return &threadStorage;
}
static void threadJoin(thread_t t)
{
    if (t) pthread_join(*t, NULL);
}
static int  atomicGet(volatile LONG* v) { return (int)__atomic_load_n(v, __ATOMIC_SEQ_CST); }
static void atomicSet(volatile LONG* v, int x) { __atomic_store_n(v, (LONG)x, __ATOMIC_SEQ_CST); }
static LONG atomicInc(volatile LONG* v) { return __atomic_add_fetch(v, 1, __ATOMIC_SEQ_CST); }

#endif

#endif /* AUTOMUTE_COMPAT_H */
