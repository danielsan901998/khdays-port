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

#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <wchar.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>  /* atoll (_atoi64 above) */
#include <string.h>  /* strcasecmp, strncasecmp (_stricmp/_strnicmp above), strdup, strtok_r */
#include <time.h>
#include <unistd.h>

/* --- types and constants -------------------------------------------------- */

typedef void *HANDLE;
typedef size_t SIZE_T; /* memory.c's window size and the stacks' rounding */
typedef void *PVOID;
typedef uint64_t ULONG64;
typedef int64_t LONG64; /* signed counterpart (daycard.c, sound_bridge.c) */
typedef unsigned char BOOLEAN; /* session_log.c's TryAcquireSRWLockExclusive result */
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
#ifndef ERROR_COMMITMENT_LIMIT
#define ERROR_COMMITMENT_LIMIT 14 /* as Windows reports it when commit is exhausted; shown, not raised */
#endif
#define WAIT_TIMEOUT 258L
#define WAIT_FAILED 0xFFFFFFFFL
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

#ifndef ERROR_INSUFFICIENT_BUFFER
#define ERROR_INSUFFICIENT_BUFFER 122 /* as Windows reports it; shown, not raised */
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
/* session_log.c's khdays_log_close: takes the lock only if it is free, as Windows' does. */
static inline BOOLEAN TryAcquireSRWLockExclusive(SRWLOCK *lock)
{
    return pthread_mutex_trylock(&lock->m) == 0 ? TRUE : FALSE;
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

/* textures.c starts its table's lock at run time, as Windows code does. */
static inline void InitializeSRWLock(SRWLOCK *lock)
{
    *lock = (SRWLOCK){PTHREAD_MUTEX_INITIALIZER};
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

/* The 32-bit wrap of GetTickCount64 (save_test seeds srand with it): as Win32's, from boot. */
static inline DWORD GetTickCount(void)
{
    return (DWORD)GetTickCount64();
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

/* WinMM's timer resolution (clock.c asks for 1 ms): Windows sharpens the system timer for the game;
 * off Windows nanosleep is already as fine-grained as it gets. */
#define TIMERR_NOERROR 0
static inline int timeBeginPeriod(unsigned period)
{
    (void)period;
    return TIMERR_NOERROR;
}
static inline int timeEndPeriod(unsigned period)
{
    (void)period;
    return TIMERR_NOERROR;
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

/* As Windows spells them: the object, a pointer to it (what callbacks take as their first argument,
 * clock.c's create_wake_event among them), and the callback's type under its own name. */
typedef struct khdays_init_once {
    pthread_mutex_t m;
    int done;
} INIT_ONCE, *PINIT_ONCE;

typedef BOOL (*khdays_init_once_fn)(PINIT_ONCE once, void *parameter, void **context);

#define INIT_ONCE_STATIC_INIT       \
    {                               \
        PTHREAD_MUTEX_INITIALIZER, 0 \
    }

/* Runs the callback once per object, as InitOnceExecuteOnce does (the port's uses create one event
 * each; no re-entrancy to guard beyond the flag). */
static inline BOOL InitOnceExecuteOnce(INIT_ONCE *once, khdays_init_once_fn init_fn,
                                       void *parameter, void **context)
{
    pthread_mutex_lock(&once->m);
    if (once->done) {
        pthread_mutex_unlock(&once->m);
        return TRUE;
    }
    once->done = 1;
    pthread_mutex_unlock(&once->m);
    return init_fn(once, parameter, context) ? TRUE : FALSE;
}

/* --- the rest of what the shared code touches ----------------------------- */

/* MSVC's secure-CRT names as portable C gives them (the build defines _CRT_SECURE_NO_WARNINGS so
 * Windows keeps its own spellings; these are for everywhere else). sscanf_s and strtok_s take the
 * same arguments as their plain counterparts here -- the sizes MSVC adds never appear in the port's
 * calls, and extra arguments a variadic function ignores do no harm. */
#define sscanf_s sscanf
#define _strdup strdup
#define strtok_s strtok_r
/* MSVC's case-insensitive compares and 64-bit parse as POSIX/glibc gives them. */
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _atoi64(v) atoll(v)

/* fopen_s: sets *file and returns 0 on success, an error code otherwise (display.c checks != 0). */
static inline int fopen_s(FILE **file, const char *filename, const char *mode)
{
    *file = fopen(filename, mode);
    return *file == NULL ? (errno != 0 ? errno : EINVAL) : 0;
}

/* _putenv_s: setenv(3) with overwrite, returning what MSVC's does (0 or an error code). */
#define _putenv_s(name, value) ((setenv((name), (value), 1) == 0) ? 0 : errno)

/* MSVC's one-argument mkdir as POSIX gives it. */
#define _mkdir(path) mkdir((path), 0777)

/* strncpy_s as display.c uses it: with _TRUNCATE, copy at most destsz - 1 characters and NUL-terminate.
 * (MSVC's finite-count form fails when src is shorter than count; the port never calls that.) */
#define _TRUNCATE ((size_t)-1)

static inline int strncpy_s(char *dest, size_t destsz, const char *src, size_t count)
{
    if (dest == NULL || src == NULL || destsz == 0) {
        return EINVAL;
    }
    size_t n = 0;
    while (n < count && n + 1 < destsz && src[n] != '\0') {
        dest[n] = src[n];
        ++n;
    }
    dest[n] = '\0';
    return 0;
}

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

/* Creates a directory that is not there yet (session_log.c's saves/logs): success, or FALSE with
 * GetLastError as errno does on Windows. An existing directory is success, as CreateDirectoryA's is
 * when it was made by another caller in between. */
static inline BOOL CreateDirectoryA(const char *path, void *security_attributes)
{
    (void)security_attributes;
    if (mkdir(path, 0777) == 0 || errno == EEXIST) {
        SetLastError(0);
        return TRUE;
    }
    SetLastError((DWORD)errno);
    return FALSE;
}

/* Whether a file is there, and whether it is a folder (movie_hd.c's mod checks, walk_test): only the
 * directory bit and "not there" are ever looked at here. */
#define INVALID_FILE_ATTRIBUTES ((DWORD)-1)
#define FILE_ATTRIBUTE_READONLY 0x00000001u
#define FILE_ATTRIBUTE_HIDDEN   0x00000002u
#define FILE_ATTRIBUTE_SYSTEM   0x00000004u
#define FILE_ATTRIBUTE_DIRECTORY 0x00000010u
#define FILE_ATTRIBUTE_ARCHIVE  0x00000020u
#define FILE_ATTRIBUTE_NORMAL   0x00000080u
static inline DWORD GetFileAttributesA(const char *path)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        SetLastError((DWORD)errno);
        return INVALID_FILE_ATTRIBUTES;
    }
    SetLastError(0);
    return S_ISDIR(info.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}

/* Toggles a file's read-only flag (saveslots_test blocks one commit that way, then restores it):
 * the mode bits carry the same idea; NORMAL gives the owner its write bit back. */
static inline BOOL SetFileAttributesA(const char *path, DWORD attrs)
{
    struct stat info;
    if (stat(path, &info) != 0) {
        SetLastError((DWORD)errno);
        return FALSE;
    }
    mode_t mode = info.st_mode & 07777u;
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
        mode &= ~(mode_t)(S_IWUSR | S_IWGRP | S_IWOTH);
    } else {
        mode |= S_IWUSR;
    }
    if (chmod(path, mode) != 0) {
        SetLastError((DWORD)errno);
        return FALSE;
    }
    SetLastError(0);
    return TRUE;
}

/* Removes a directory that is empty, as RemoveDirectoryA's is: rmdir with errno in GetLastError. */
static inline BOOL RemoveDirectoryA(const char *path)
{
    if (rmdir(path) == 0) {
        SetLastError(0);
        return TRUE;
    }
    SetLastError((DWORD)errno);
    return FALSE;
}

/* This process's id (saveslots_test names its scratch folder with it): getpid, as a DWORD. */
static inline DWORD GetCurrentProcessId(void)
{
    return (DWORD)getpid();
}

/* MSVC's most-significant-set-bit scan (textures.c's block_of): the builtin is x86's bsr itself.
 * FALSE when there is no set bit, as the intrinsic reports; *index keeps its value then. */
static inline BOOL _BitScanReverse(unsigned long *index, unsigned long mask)
{
    if (mask == 0) {
        return FALSE;
    }
    *index = (unsigned long)(63 - __builtin_clzl(mask)); /* unsigned long is 64 bits here */
    SetLastError(0);
    return TRUE;
}

/* The current directory (movie_hd_test swaps into a scratch folder): the length Win32 reports, or 0. */
static inline DWORD GetCurrentDirectoryA(DWORD buffer_length, char *buffer)
{
    if (getcwd(buffer, buffer_length) == NULL) {
        SetLastError((DWORD)errno);
        return 0;
    }
    SetLastError(0);
    return (DWORD)strlen(buffer);
}

static inline BOOL SetCurrentDirectoryA(const char *path)
{
    if (chdir(path) == 0) {
        SetLastError(0);
        return TRUE;
    }
    SetLastError((DWORD)errno);
    return FALSE;
}

/* The temporary directory with its separator always there, as Win32's trailing backslash is
 * (save_test's scratch folder, server_test's log): TMPDIR when set, /tmp otherwise. */
static inline DWORD GetTempPathA(DWORD buffer_length, char *buffer)
{
    const char *dir = getenv("TMPDIR");
    size_t length;
    if (dir == NULL || dir[0] == '\0') {
        dir = "/tmp";
    }
    length = strlen(dir);
    while (length > 1 && dir[length - 1] == '/') {
        --length;
    }
    if (length + 2 > buffer_length) {
        SetLastError((DWORD)ERROR_INSUFFICIENT_BUFFER);
        return 0; /* no room for the directory and its separator: callers give themselves room */
    }
    memcpy(buffer, dir, length);
    buffer[length] = '/';
    buffer[length + 1] = '\0';
    SetLastError(0);
    return (DWORD)(length + 1);
}

/* Removes a file that may or may not be there (server_test's log, save_test's scratch): success as
 * long as nothing of it is left, FALSE only when the removal itself fails. */
static inline BOOL DeleteFileA(const char *path)
{
    if (unlink(path) == 0 || errno == ENOENT) {
        SetLastError(0);
        return TRUE;
    }
    SetLastError((DWORD)errno);
    return FALSE;
}

/* Sets an environment variable for this process and its children (the tests' knobs): setenv(3)
 * with overwrite, as Win32's does. */
static inline BOOL SetEnvironmentVariableA(const char *name, const char *value)
{
    if (setenv(name, value, 1) == 0) {
        SetLastError(0);
        return TRUE;
    }
    SetLastError((DWORD)errno);
    return FALSE;
}

/* --- the process and its dialogs ------------------------------------------- */

#define MB_OK 0x00000000u
#define MB_ICONERROR 0x00000010u
#define MB_SETFOREGROUND 0x00010000u
#define MB_TOPMOST 0x00040000u

/* Stops the process, flushing what stdio holds (session_log.c's comment on ExitProcess: the stops'
 * messages go out with it). */
static inline void ExitProcess(unsigned exit_code)
{
    fflush(stdout);
    fflush(stderr);
    exit((int)exit_code);
}

/* GlobalMemoryStatusEx's shape as far as the session log uses it: total and free physical memory.
 * Linux reads sysinfo(2); elsewhere the log simply leaves its line out. */
#if defined(__linux__)
#include <sys/sysinfo.h>

typedef struct {
    DWORD dwLength;
    DWORD dwMemoryLoad;
    ULONG64 ullTotalPhys;
    ULONG64 ullAvailPhys;
} MEMORYSTATUSEX;

static inline BOOL GlobalMemoryStatusEx(MEMORYSTATUSEX *status)
{
    struct sysinfo info;
    if (status == NULL || sysinfo(&info) != 0) {
        return FALSE;
    }
    status->dwLength = sizeof(MEMORYSTATUSEX);
    status->ullTotalPhys = (ULONG64)info.totalram * (ULONG64)info.mem_unit;
    status->ullAvailPhys = (ULONG64)info.freeram * (ULONG64)info.mem_unit;
    status->dwMemoryLoad =
        info.totalram != 0
            ? (DWORD)(100u * ((unsigned long)(info.totalram - info.freeram)) / (unsigned long)info.totalram)
            : 0u;
    return TRUE;
}
#endif

/* The port has no dialog box off Windows: the message goes to stderr, where a terminal shows it and
 * a session's log keeps it. */
static inline int MessageBoxW(void *hwnd, const wchar_t *text, const wchar_t *caption, unsigned type)
{
    (void)hwnd;
    (void)type;
    fwprintf(stderr, L"%ls: %ls\n", caption != NULL ? caption : L"", text != NULL ? text : L"");
    return 0; /* IDOK */
}

/* UTF-8 in, code points out. Linux's wchar_t is UCS-4 (not Windows' UTF-16), so the conversion stores
 * each character as one wchar_t -- both ends of every use in the port are this header's own.
 * cb_multi_byte < 0 reads to the string's end; lp_unicode_string NULL asks how many characters it
 * would take. */
#define CP_UTF8 65001u
#define MB_ERR_INVALID_CHARS 0x00000008u

static int khdays_utf8_to_wide(const char *src, int cb_multi_byte, wchar_t *dst, int n_code_page)
{
    const unsigned char *s = (const unsigned char *)src;
    const unsigned char *const end = cb_multi_byte >= 0 ? s + cb_multi_byte : NULL;
    int count = 0;
    while (*s != 0 && (end == NULL || s < end)) {
        unsigned long cp;
        int extra;
        const unsigned char b = *s++;
        if (b < 0x80) {
            cp = b;
            extra = 0;
        } else if ((b & 0xe0) == 0xc0) {
            cp = b & 0x1fu;
            extra = 1;
        } else if ((b & 0xf0) == 0xe0) {
            cp = b & 0x0fu;
            extra = 2;
        } else if ((b & 0xf8) == 0xf0) {
            cp = b & 0x07u;
            extra = 3;
        } else {
            return 0; /* not UTF-8 */
        }
        for (int i = 0; i < extra; ++i) {
            const unsigned char next = *s;
            if ((next & 0xc0) != 0x80 || (end != NULL && s + 1 > end)) {
                return 0;
            }
            cp = (cp << 6) | (next & 0x3fu);
            ++s;
        }
        if (dst == NULL || count < n_code_page) {
            if (dst != NULL) {
                dst[count] = (wchar_t)cp;
            }
            ++count;
        } else {
            break; /* the room ran out */
        }
    }
    return count;
}

static inline int MultiByteToWideChar(unsigned code_page, unsigned flags, const char *lp_multi_byte_string,
                                      int cb_multi_byte, wchar_t *lp_unicode_string, int n_code_page)
{
    (void)flags; /* MB_ERR_INVALID_CHARS: the decode above rejects what it cannot read anyway */
    if (code_page != CP_UTF8 && code_page != 0) {
        return 0;
    }
    return khdays_utf8_to_wide(lp_multi_byte_string, cb_multi_byte, lp_unicode_string, n_code_page);
}

#endif /* _WIN32 */

/* Where the port's record tables live (compat/khdays_references.h and the three files that put the
 * sentinels in them): MSVC's allocate-to-section, or GCC/Clang's attribute section. Kept here too
 * so host files get it from their windows header; khdays_references.h defines it identically for
 * the rewritten translation units, which never see this one. */
#ifndef KHDAYS_ALLOCATE
#if defined(_WIN32)
#define KHDAYS_ALLOCATE(sect) __declspec(allocate(sect))
#else
/* Not "section" as the parameter: the attribute's own name would be substituted too.
 * aligned(8): without it GCC gives attribute sections a larger alignment (16 here), padding
 * records apart; the iterators walk them one sizeof after another. */
#define KHDAYS_ALLOCATE(sect) __attribute__((used, section(sect), aligned(8)))
#endif
#endif

#endif /* KHDAYS_WIN32_H */