/* Original host-thread adapter. Only the opt-in scheduler includes this file.
 * No guest state or scheduling policy belongs here. */
#ifndef PSPRECOMP_HOST_THREAD_H
#define PSPRECOMP_HOST_THREAD_H

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>

static void host_thread_error(void) {
    fputs("psprecomp: host synchronization failed\n", stderr);
    abort();
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#include <malloc.h>
#include <mmsystem.h>

#define HOST_TLS __declspec(thread)
typedef HANDLE host_thread;
typedef SRWLOCK host_mutex;
typedef CONDITION_VARIABLE host_cond;
#define HOST_MUTEX_INIT SRWLOCK_INIT
#define HOST_COND_INIT CONDITION_VARIABLE_INIT
static void host_mutex_init(host_mutex *m) { InitializeSRWLock(m); }
static void host_mutex_destroy(host_mutex *m) { (void)m; }
static void host_cond_init(host_cond *c) { InitializeConditionVariable(c); }
static void host_cond_destroy(host_cond *c) { (void)c; }
static void host_mutex_lock(host_mutex *m) { AcquireSRWLockExclusive(m); }
static void host_mutex_unlock(host_mutex *m) { ReleaseSRWLockExclusive(m); }
static void host_cond_signal(host_cond *c) { WakeConditionVariable(c); }
static void host_cond_broadcast(host_cond *c) { WakeAllConditionVariable(c); }
static void host_cond_wait(host_cond *c, host_mutex *m) {
    if (!SleepConditionVariableSRW(c, m, INFINITE, 0)) host_thread_error();
}
/* Windows condition waits have millisecond granularity. Round UP so a short
 * park never becomes a nonblocking poll; this is not a real-time guarantee.
 *
 * Both the wait and the clock used to follow the system timer, which ticks
 * every 15.6 ms by default: a 1 ms park cost 15.6 ms of host time, and WTF's
 * audio thread, which parks once per 5.8 ms buffer, ran 17 times slower than
 * real time. host_timer_init() asks for 1 ms resolution, and deadlines use the
 * performance counter rather than GetTickCount64. */
static void host_timer_init(void) { timeBeginPeriod(1); }
static uint64_t host_deadline_us(void) {
    static LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return (uint64_t)(now.QuadPart / freq.QuadPart) * 1000000ull +
           (uint64_t)(now.QuadPart % freq.QuadPart) * 1000000ull / (uint64_t)freq.QuadPart;
}
static int host_cond_until(host_cond *c, host_mutex *m, uint64_t deadline) {
    uint64_t now = host_deadline_us();
    if (now >= deadline) return 1;
    uint64_t ms = (deadline - now + 999ull) / 1000ull;
    DWORD delay = ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
    if (SleepConditionVariableSRW(c, m, delay, 0)) return 0;
    if (GetLastError() == ERROR_TIMEOUT) return 1;
    host_thread_error();
    return 1;
}
static uint64_t host_epoch_us(void) {
    FILETIME ft;
    ULARGE_INTEGER value;
    GetSystemTimeAsFileTime(&ft);
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    /* FILETIME is 100 ns since 1601; expose Unix-epoch microseconds. */
    return value.QuadPart / 10ull - 11644473600000000ull;
}
typedef struct { void *(*entry)(void *); void *arg; } host_start;
static unsigned long g_ex_code = 0;
static unsigned long long g_ex_rip_rva = 0;
static uint32_t g_ex_pc = 0, g_ex_ra = 0, g_ex_sp = 0, g_ex_last_fn = 0;
static uint32_t g_ex_frames[32];
static int g_ex_nframes = 0;
static int seh_filter(EXCEPTION_POINTERS *ep) {
    g_ex_code = (unsigned long)ep->ExceptionRecord->ExceptionCode;
    g_ex_rip_rva = (unsigned long long)((uintptr_t)ep->ContextRecord->Rip - (uintptr_t)GetModuleHandleA(NULL));
    g_ex_pc = psp_cpu.pc;
    g_ex_ra = psp_cpu.r[PSP_REG_RA];
    g_ex_sp = psp_cpu.r[PSP_REG_SP];
    g_ex_last_fn = psp_trace_last();
    g_ex_nframes = 0;
    const psp_frame *gf = psp_cpu.frame;
    while (g_ex_nframes < 32 && (uintptr_t)gf > 0x10000u) {
        g_ex_frames[g_ex_nframes++] = gf->ret;
        gf = gf->prev;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
static unsigned __stdcall host_thread_entry(void *arg) {
    host_start start = *(host_start *)arg;
    free(arg);
    __try {
        start.entry(start.arg);
    } __except (seh_filter(GetExceptionInformation())) {
        if (g_ex_code == EXCEPTION_STACK_OVERFLOW) _resetstkoflw();
        fprintf(stderr,
                "\n[FATAL] Unhandled host exception 0x%08lX in guest thread %lu! "
                "rip_rva=+0x%llX last_fn=0x%08X pc=0x%08X ra=0x%08X sp=0x%08X\n",
                g_ex_code, (unsigned long)GetCurrentThreadId(), g_ex_rip_rva,
                g_ex_last_fn, g_ex_pc, g_ex_ra, g_ex_sp);
        fprintf(stderr, "  guest frame stack (newest first):");
        for (int gi = 0; gi < g_ex_nframes; gi++)
            fprintf(stderr, " 0x%08X", g_ex_frames[gi]);
        fprintf(stderr, "\n");
        fflush(stderr);
        ExitProcess(1);
    }
    return 0;
}
static int host_thread_create(host_thread *thread, size_t stack,
                              void *(*entry)(void *), void *arg) {
    host_start *start = (host_start *)malloc(sizeof *start);
    if (!start) return -1;
    start->entry = entry;
    start->arg = arg;
    if (stack < 16 * 1024 * 1024) stack = 16 * 1024 * 1024;
    uintptr_t handle = _beginthreadex(NULL, (unsigned)stack, host_thread_entry,
                                     start, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!handle) { free(start); return -1; }
    *thread = (HANDLE)handle;
    return 0;
}
static void host_thread_join(host_thread thread) {
    if (WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) host_thread_error();
    if (!CloseHandle(thread)) host_thread_error();
}
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#define HOST_TLS _Thread_local
typedef pthread_t host_thread;
typedef pthread_mutex_t host_mutex;
typedef pthread_cond_t host_cond;
#define HOST_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define HOST_COND_INIT PTHREAD_COND_INITIALIZER
static void host_mutex_init(host_mutex *m) { if (pthread_mutex_init(m, NULL)) host_thread_error(); }
static void host_mutex_destroy(host_mutex *m) { if (pthread_mutex_destroy(m)) host_thread_error(); }
static void host_cond_init(host_cond *c) { if (pthread_cond_init(c, NULL)) host_thread_error(); }
static void host_cond_destroy(host_cond *c) { if (pthread_cond_destroy(c)) host_thread_error(); }
static void host_mutex_lock(host_mutex *m) { if (pthread_mutex_lock(m)) host_thread_error(); }
static void host_mutex_unlock(host_mutex *m) { if (pthread_mutex_unlock(m)) host_thread_error(); }
static void host_cond_signal(host_cond *c) { if (pthread_cond_signal(c)) host_thread_error(); }
static void host_cond_broadcast(host_cond *c) { if (pthread_cond_broadcast(c)) host_thread_error(); }
static void host_cond_wait(host_cond *c, host_mutex *m) { if (pthread_cond_wait(c, m)) host_thread_error(); }
static void host_timer_init(void) { }   /* POSIX sleeps are already fine-grained */
static uint64_t host_deadline_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts)) host_thread_error();
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
static uint64_t host_epoch_us(void) { return host_deadline_us(); }
static int host_cond_until(host_cond *c, host_mutex *m, uint64_t deadline) {
    struct timespec ts;
    ts.tv_sec = (time_t)(deadline / 1000000ull);
    ts.tv_nsec = (long)((deadline % 1000000ull) * 1000ull);
    int rc = pthread_cond_timedwait(c, m, &ts);
    if (rc && rc != ETIMEDOUT) host_thread_error();
    return rc == ETIMEDOUT;
}
static int host_thread_create(host_thread *thread, size_t stack,
                              void *(*entry)(void *), void *arg) {
    pthread_attr_t attr;
    int rc = pthread_attr_init(&attr);
    if (rc) return rc;
    rc = pthread_attr_setstacksize(&attr, stack);
    if (!rc) rc = pthread_create(thread, &attr, entry, arg);
    if (pthread_attr_destroy(&attr)) host_thread_error();
    return rc;
}
static void host_thread_join(host_thread thread) { if (pthread_join(thread, NULL)) host_thread_error(); }
#endif
#endif
