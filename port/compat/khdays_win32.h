/* The port's Win32 surface on other platforms (the Linux migration, PLAN.md): what the shared
 * runtime code asks of <windows.h>, implemented here with pthreads and clock_gettime. On Windows
 * this is just <windows.h>; elsewhere every type, constant and function below mirrors its Win32
 * counterpart closely enough that the calling code does not change -- except where noted:
 *
 *  - SRWLOCK's shared mode serialises (it takes the same mutex exclusive mode takes). Every use in
 *    the port is lock-read-unlock with no nesting or upgrade, so behaviour is unchanged; only
 *    parallel readers lose their parallelism. It also makes SleepConditionVariableSRW expressible,
 *    which a pthread_rwlock would not be.
 *  - QueryPerformanceCounter reports CLOCK_MONOTONIC nanoseconds (frequency 1e9). Every caller in
 *    the port scales by the frequency it reads back or takes differences, so the base is free.
 *  - CreateEventW/A: only the auto-reset form the port uses is fully implemented; manual reset is
 *    supported too, but no named events (the names are ignored).
 *  - GetLastError/SetLastError exist so code that checks them keeps compiling; the shim's own
 *    functions set them where Win32 would.
 *
 * Include this instead of <windows.h> in files compiled for both platforms. */
#ifndef KHDAYS_WIN32_H
#define KHDAYS_WIN32_H

#if defined(_WIN32)

#include <windows.h>

#else /* Linux and friends: the subset above, described there. */

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* --- types and constants -------------------------------------------------- */

typedef void *HANDLE;
typedef int BOOL;
typedef unsigned char BYTE;
typedef uint16_t WORD;
typedef int32_t LONG;
typedef uint32_t DWORD;
typedef uint32_t ULONG;
typedef int INT;
typedef unsigned int UINT;
typedef uintptr_t UINT_PTR;
typedef intptr_t INT_PTR;
typedef void *LPVOID;
typedef const char *LPCSTR;
typedef char *LPSTR;
typedef float FLOAT;
typedef double DOUBLE;
typedef int64_t LONGLONG;
typedef uint64_t ULONGLONG;

#define WINAPI
#define CALLBACK

#ifndef FALSE
#define FALSE 0
#endif
#ifndef TRUE
#define TRUE 1
#endif
#define INFINITE 0xFFFFFFFFu
#define WAIT_OBJECT_0 0L
#define WAIT_TIMEOUT 258L
#define WAIT_FAILED 0xFFFFFFFFL
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

/* Win32's LARGE_INTEGER: the whole 64 bits, or its two halves. */
typedef union large_integer {
    int64_t QuadPart;
    struct {
        uint32_t LowPart;
        int32_t HighPart;
    };
} LARGE_INTEGER;

/* The port's locks: one mutex behind both modes (see the header comment). */
typedef struct khdays_srwlock {
    pthread_mutex_t m;
} SRWLOCK;
#define SRWLOCK_INIT                                                                                                    \
    {                                                                                                                  \
        PTHREAD_MUTEX_INITIALIZER                                                                                    \
    }

static inline void AcquireSRWLockExclusive(SRWLOCK *lock)
{
    pthread_mutex_lock(&lock->m);
}
static inline void ReleaseSRWLockExclusive(SRWLOCK *lock)
{
    pthread_mutex_unlock(&lock->m);
}
/* Serialised, not parallel -- safe for every use in the port (see above). */
static inline void AcquireSRWLockShared(SRWLOCK *lock)
{
    pthread_mutex_lock(&lock->m);
}
static inline void ReleaseSRWLockShared(SRWLOCK *lock)
{
    pthread_mutex_unlock(&lock->m);
}

/* Condition variables, always paired with one of the locks above. */
typedef pthread_cond_t CONDITION_VARIABLE;
#define CONDITION_VARIABLE_INIT PTHREAD_COND_INITIALIZER

static inline void SleepConditionVariableSRW(CONDITION_VARIABLE *cond, SRWLOCK *lock, DWORD ms, DWORD flags)
{
    (void)flags;
    if (ms == INFINITE) {
        pthread_cond_wait(cond, &lock->m);
        return;
    }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += (time_t)(ms / 1000u);
    deadline.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_nsec -= 1000000000L;
        deadline.tv_sec += 1;
    }
    pthread_cond_timedwait(cond, &lock->m, &deadline);
}

static inline void WakeConditionVariable(CONDITION_VARIABLE *cond)
{
    pthread_cond_broadcast(cond);
}
static inline void WakeAllConditionVariable(CONDITION_VARIABLE *cond)
{
    pthread_cond_broadcast(cond);
}
static inline BOOL SleepConditionVariableCS(CONDITION_VARIABLE *cond, SRWLOCK *lock, DWORD ms)
{
    (void)ms; /* the port does not use the timed form's result */
    pthread_cond_wait(cond, &lock->m);
    return TRUE;
}

/* --- interlocked primitives (C11/GCC atomics behind Win32's names) -------- */

static inline LONG InterlockedExchange(volatile LONG *dest, LONG value)
{
    return __atomic_exchange_n(dest, value, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedCompareExchange(volatile LONG *dest, LONG exchange, LONG comparand)
{
    return __sync_val_compare_and_swap(dest, comparand, exchange);
}
static inline LONG InterlockedOr(volatile LONG *dest, LONG value)
{
    return __atomic_fetch_or(dest, value, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedAnd(volatile LONG *dest, LONG value)
{
    return __atomic_fetch_and(dest, value, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedXor(volatile LONG *dest, LONG value)
{
    return __atomic_fetch_xor(dest, value, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedIncrement(volatile LONG *dest)
{
    return __atomic_add_fetch(dest, 1, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedDecrement(volatile LONG *dest)
{
    return __atomic_sub_fetch(dest, 1, __ATOMIC_SEQ_CST);
}
static inline LONG InterlockedExchangeAdd(volatile LONG *dest, LONG value)
{
    return __atomic_fetch_add(dest, value, __ATOMIC_SEQ_CST);
}

static inline int64_t InterlockedExchange64(volatile int64_t *dest, int64_t value)
{
    return __atomic_exchange_n(dest, value, __ATOMIC_SEQ_CST);
}
static inline int64_t InterlockedCompareExchange64(volatile int64_t *dest, int64_t exchange, int64_t comparand)
{
    return __sync_val_compare_and_swap(dest, comparand, exchange);
}
static inline int64_t InterlockedOr64(volatile int64_t *dest, int64_t value)
{
    return __atomic_fetch_or(dest, value, __ATOMIC_SEQ_CST);
}
static inline int64_t InterlockedIncrement64(volatile int64_t *dest)
{
    return __atomic_add_fetch(dest, 1, __ATOMIC_SEQ_CST);
}
static inline int64_t InterlockedDecrement64(volatile int64_t *dest)
{
    return __atomic_sub_fetch(dest, 1, __ATOMIC_SEQ_CST);
}

/* --- timing --------------------------------------------------------------- */

static inline BOOL QueryPerformanceCounter(LARGE_INTEGER *lp_performance_count)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    lp_performance_count->QuadPart = (int64_t)now.tv_sec * 1000000000ll + now.tv_nsec;
    return TRUE;
}

static inline BOOL QueryPerformanceFrequency(LARGE_INTEGER *lp_frequency)
{
    lp_frequency->QuadPart = 1000000000; /* nanoseconds: differences scale by it, as everywhere here */
    return TRUE;
}

static inline ULONGLONG GetTickCount64(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (ULONGLONG)now.tv_sec * 1000ull + (ULONGLONG)now.tv_nsec / 1000000ull;
}

static inline void Sleep(DWORD dwMilliseconds)
{
    struct timespec request;
    request.tv_sec = (time_t)(dwMilliseconds / 1000u);
    request.tv_nsec = (long)(dwMilliseconds % 1000u) * 1000000L;
    while (nanosleep(&request, &request) == -1) {
        /* EINTR: sleep the rest */
    }
}

static inline void YieldProcessor(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    sched_yield();
#endif
}

/* --- events and threads (one handle kind each, waited on alike) ----------- */

enum khdays_handle_kind { KHDAYS_HANDLE_EVENT = 0, KHDAYS_HANDLE_THREAD = 1 };

typedef struct khdays_sync_object {
    int kind;
    union {
        struct {
            pthread_mutex_t m;
            pthread_cond_t c;
            int signaled;
            int manual;
        } event;
        struct {
            pthread_mutex_t m;
            pthread_cond_t done;
            int finished;
            DWORD result;
            pthread_t thread;
        } thread;
    } u;
} *khdays_sync_object_p;

static khdays_sync_object_p khdays_sync_new(int kind)
{
    khdays_sync_object_p object = (khdays_sync_object_p)calloc(1, sizeof(*object));
    if (object == NULL) {
        return NULL;
    }
    object->kind = kind;
    pthread_mutex_init(&object->u.event.m, NULL); /* both arms start at offset 0 */
    pthread_cond_init(&object->u.event.c, NULL);
    if (kind == KHDAYS_HANDLE_THREAD) {
        object->u.thread.finished = 0;
    } else {
        object->u.event.signaled = 0;
        object->u.event.manual = 0;
    }
    return object;
}

static inline HANDLE CreateEventW(void *lp_event_attributes, BOOL b_manual_reset, BOOL b_initial_state,
                                  LPCSTR lp_name)
{
    (void)lp_event_attributes;
    (void)lp_name;
    khdays_sync_object_p object = khdays_sync_new(KHDAYS_HANDLE_EVENT);
    if (object == NULL) {
        return NULL;
    }
    object->u.event.manual = b_manual_reset ? 1 : 0;
    object->u.event.signaled = b_initial_state ? 1 : 0;
    return (HANDLE)object;
}

#define CreateEventA CreateEventW

static inline BOOL SetEvent(HANDLE h_event)
{
    khdays_sync_object_p object = (khdays_sync_object_p)h_event;
    pthread_mutex_lock(&object->u.event.m);
    object->u.event.signaled = 1;
    pthread_cond_broadcast(&object->u.event.c);
    pthread_mutex_unlock(&object->u.event.m);
    return TRUE;
}

static inline BOOL ResetEvent(HANDLE h_event)
{
    khdays_sync_object_p object = (khdays_sync_object_p)h_event;
    pthread_mutex_lock(&object->u.event.m);
    object->u.event.signaled = 0;
    pthread_mutex_unlock(&object->u.event.m);
    return TRUE;
}

static inline BOOL PulseEvent(HANDLE h_event)
{
    if (!SetEvent(h_event)) {
        return FALSE;
    }
    khdays_sync_object_p object = (khdays_sync_object_p)h_event;
    pthread_mutex_lock(&object->u.event.m);
    if (!object->u.event.manual) {
        object->u.event.signaled = 0;
    }
    pthread_mutex_unlock(&object->u.event.m);
    return TRUE;
}

/* Waits on an event or a thread handle, as Win32's does: events reset themselves when auto-reset
 * (the port only creates those) and a thread handle is signalled when its thread has ended. */
static inline DWORD khdays_wait_thread(khdays_sync_object_p);

static inline DWORD WaitForSingleObject(HANDLE h_handle, DWORD dwMilliseconds)
{
    khdays_sync_object_p object = (khdays_sync_object_p)h_handle;
    if (object == NULL) {
        return WAIT_FAILED;
    }
    if (object->kind == KHDAYS_HANDLE_THREAD) {
        return khdays_wait_thread(object);
    }
    int timed_out = 1;
    struct timespec deadline;
    const int infinite = dwMilliseconds == INFINITE;
    if (!infinite) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += (time_t)(dwMilliseconds / 1000u);
        deadline.tv_nsec += (long)(dwMilliseconds % 1000u) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_nsec -= 1000000000L;
            deadline.tv_sec += 1;
        }
    }
    pthread_mutex_lock(&object->u.event.m);
    for (;;) {
        if (object->u.event.signaled) {
            timed_out = 0;
            if (!object->u.event.manual) {
                object->u.event.signaled = 0; /* auto-reset: the wait consumed it */
            }
            break;
        }
        if (infinite) {
            pthread_cond_wait(&object->u.event.c, &object->u.event.m);
        } else if (pthread_cond_timedwait(&object->u.event.c, &object->u.event.m, &deadline) == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&object->u.event.m);
    return timed_out ? WAIT_TIMEOUT : WAIT_OBJECT_0;
}

/* Thread handles: waited on through WaitForSingleObject above -- it waits for the thread to end
 * (its result is ignored here, as by every caller in the port); CloseHandle releases what
 * CreateThread made. */
static inline DWORD khdays_wait_thread(khdays_sync_object_p object)
{
    pthread_mutex_lock(&object->u.thread.m);
    while (!object->u.thread.finished) {
        pthread_cond_wait(&object->u.thread.done, &object->u.thread.m);
    }
    pthread_mutex_unlock(&object->u.thread.m);
    return WAIT_OBJECT_0;
}

typedef DWORD(*LPTHREAD_START_ROUTINE)(LPVOID);

typedef struct khdays_thread_box {
    khdays_sync_object_p object;
    LPTHREAD_START_ROUTINE start;
    LPVOID argument;
} *khdays_thread_box_p;

static void *khdays_thread_trampoline(void *parameter)
{
    khdays_thread_box_p box = (khdays_thread_box_p)parameter;
    DWORD result = box->start(box->argument);
    khdays_sync_object_p object = box->object;
    free(box);
    pthread_mutex_lock(&object->u.thread.m);
    object->u.thread.result = result;
    object->u.thread.finished = 1;
    pthread_cond_broadcast(&object->u.thread.done);
    pthread_mutex_unlock(&object->u.thread.m);
    return NULL;
}

static inline HANDLE CreateThread(void *lp_thread_attributes, size_t dw_stack_size, LPTHREAD_START_ROUTINE lp_start_address,
                                  LPVOID lp_parameter, DWORD dw_creation_flags, DWORD *lp_thread_id)
{
    (void)lp_thread_attributes;
    (void)dw_stack_size; /* pthreads sizes its own stacks */
    (void)dw_creation_flags;
    khdays_sync_object_p object = khdays_sync_new(KHDAYS_HANDLE_THREAD);
    if (object == NULL) {
        return NULL;
    }
    khdays_thread_box_p box = (khdays_thread_box_p)malloc(sizeof(*box));
    if (box == NULL) {
        free(object);
        return NULL;
    }
    box->object = object;
    box->start = lp_start_address;
    box->argument = lp_parameter;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    int failed = pthread_create(&object->u.thread.thread, &attributes, khdays_thread_trampoline, box);
    pthread_attr_destroy(&attributes);
    if (failed != 0) {
        free(box);
        free(object);
        return NULL;
    }
    if (lp_thread_id != NULL) {
        *lp_thread_id = (DWORD)((uintptr_t)object->u.thread.thread & 0xFFFFFFFFu);
    }
    return (HANDLE)object;
}

static inline BOOL CloseHandle(HANDLE h_handle)
{
    khdays_sync_object_p object = (khdays_sync_object_p)h_handle;
    if (object == NULL) {
        return FALSE;
    }
    if (object->kind == KHDAYS_HANDLE_THREAD && !object->u.thread.finished) {
        /* Win32 would refuse to close a running thread's handle through WaitForSingleObject first;
         * detach so the resources go with it rather than leaking. */
        pthread_detach(object->u.thread.thread);
    }
    free(object);
    return TRUE;
}

/* --- once-initialisation -------------------------------------------------- */

typedef BOOL (*PINIT_ONCE)(void *, void *, void **);

typedef struct khdays_init_once {
    pthread_mutex_t m;
    int done;
    PINIT_ONCE function;
    void *parameter;
    void **context;
} INIT_ONCE, *PINIT_ONCE_OBJECT;

#define INIT_ONCE_STATIC_INIT                                                                                          \
    {                                                                                                                \
        PTHREAD_MUTEX_INITIALIZER, 0, NULL, NULL, NULL                                                               \
    }

/* Runs the callback once per object, as InitOnceExecuteOnce does (the port's uses create one event
 * each; no re-entrancy to guard beyond the flag). */
static inline BOOL InitOnceExecuteOnce(INIT_ONCE *once, PINIT_ONCE init_fn, void *parameter, void **context)
{
    pthread_mutex_lock(&once->m);
    if (once->done) {
        pthread_mutex_unlock(&once->m);
        return TRUE;
    }
    once->function = init_fn;
    once->parameter = parameter;
    once->context = context;
    once->done = 1;
    pthread_mutex_unlock(&once->m);
    return init_fn(once, parameter, context) ? TRUE : FALSE;
}

/* --- the rest of what the shared code touches ----------------------------- */

static inline DWORD GetEnvironmentVariableA(LPCSTR lp_name, LPSTR lp_buffer, DWORD n_size)
{
    const char *value = getenv(lp_name);
    if (value == NULL) {
        return 0;
    }
    size_t length = strlen(value);
    if (lp_buffer == NULL || n_size == 0) {
        return (DWORD)(length + 1); /* the room the string needs, its end included */
    }
    if ((size_t)n_size <= length) {
        return (DWORD)(length + 1);
    }
    memcpy(lp_buffer, value, length + 1);
    return (DWORD)length;
}

typedef struct khdays_system_time {
    uint16_t wYear;
    uint16_t wMonth;
    uint16_t wDayOfWeek;
    uint16_t wDay;
    uint16_t wHour;
    uint16_t wMinute;
    uint16_t wSecond;
    uint16_t wMilliseconds;
} SYSTEMTIME, *LPSYSTEMTIME;

static inline void GetLocalTime(SYSTEMTIME *lp_system_time)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct tm broken;
    localtime_r(&now.tv_sec, &broken);
    lp_system_time->wYear = (uint16_t)(broken.tm_year + 1900);
    lp_system_time->wMonth = (uint16_t)(broken.tm_mon + 1);
    lp_system_time->wDayOfWeek = (uint16_t)broken.tm_wday;
    lp_system_time->wDay = (uint16_t)broken.tm_mday;
    lp_system_time->wHour = (uint16_t)broken.tm_hour;
    lp_system_time->wMinute = (uint16_t)broken.tm_min;
    lp_system_time->wSecond = (uint16_t)broken.tm_sec;
    lp_system_time->wMilliseconds = (uint16_t)(now.tv_nsec / 1000000);
}

static inline DWORD GetCurrentThreadId(void)
{
    return (DWORD)((uintptr_t)pthread_self() & 0xFFFFFFFFu);
}

/* Thread-local last-error, so code that checks it keeps compiling; the shim's functions set it
 * where Win32 would. */
static __thread DWORD khdays_last_error = 0; /* GCC/Clang spelling in C and C++ alike */

static inline DWORD GetLastError(void)
{
    return khdays_last_error;
}
static inline void SetLastError(DWORD dw_err_code)
{
    khdays_last_error = dw_err_code;
}

#endif /* _WIN32 */

/* Where the port's record tables live (compat/khdays_references.h and the three files that put the
 * sentinels in them): MSVC's allocate-to-section, or GCC/Clang's attribute section. Kept here too
 * so host files get it from their windows header; khdays_references.h defines it identically for
 * the rewritten translation units, which never see this one. */
#ifndef KHDAYS_ALLOCATE
#if defined(_WIN32)
#define KHDAYS_ALLOCATE(section) __declspec(allocate(section))
#else
#define KHDAYS_ALLOCATE(section) __attribute__((used, section(section)))
#endif
#endif

#endif /* KHDAYS_WIN32_H */