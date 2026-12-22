/* The DS's ARM9 address space in the game's memory window (window.h): each region at the window's start
 * plus its DS address, rounded out to 64 KB; the rest inaccessible, the null range among it. The map:
 * docs/PLATFORM.md, "Memory". */
#define _GNU_SOURCE /* memfd_create: the sections' anonymous files (section_new below) */
#include "enemy_overlays.h"
#include "game_heap.h"
#include "io.h"
#include "runtime.h"
#include "session_log.h"
#include "window.h"
#include "../../host/app/context.h"
#include "../../host/screens/ui_text.h"
#include "../../sound/snd7_native.h"
#include "khdays_data_area.h" /* the window's areas above the DS's ranges (build/port/gen-x64) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "khdays_win32.h"

#if defined(_WIN32)
/* The window is one placeholder (Windows 10 1803 and later) whose regions are replaced by their
 * memory; nothing else can be placed in it. */
typedef PVOID(WINAPI *VirtualAlloc2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                        MEM_EXTENDED_PARAMETER *, ULONG);
static VirtualAlloc2Fn virtual_alloc2;
static MapViewOfFile3Fn map_view_of_file3;

/* A section of the window's memory (CreateFileMappingA), as the port's handle type. */
typedef HANDLE KhdaysSection;
#define khdays_section_bad(section) ((section) == NULL)
#else /* Linux and friends: mprotect commits, memfd-backed maps replace nothing */

#include <errno.h>
#include <fcntl.h>    /* memfd_create */
#include <sys/mman.h> /* mmap, mprotect: the window and its commits */
#include <unistd.h>   /* sysconf: the heaps' granule is a page here */
#include "faults.h"   /* the fault chain: the heaps commit through it (no VEHs here) */

typedef int KhdaysSection;
#define khdays_section_bad(section) ((section) < 0)
#endif

#define MAIN_RAM_SIZE 0x400000u
#define DTCM_BASE 0x027e0000u
#define GRANULE 0x10000u
#define ARM7_WRAM_BASE 0x037f8000u
#define ARM7_WRAM_END 0x03810000u

/* The stacks area: 256 MB, each stack after an inaccessible granule. */
#define STACKS_BASE 0x0c000000u
#define STACKS_SIZE 0x10000000u
#define WINDOW_SIZE ((SIZE_T)KHDAYS_HEAPS_END)

_Static_assert(STACKS_BASE + STACKS_SIZE <= KHDAYS_HEAPS_BASE, "the stacks area runs into the game's heaps");

/* The host address of a DS address (window.h's W). */
static unsigned char *at(unsigned address)
{
    return khdays_window + address;
}

static int fail(const char *what, unsigned address)
{
#if defined(_WIN32)
    fprintf(stderr, "memory map: %s at 0x%08x (host %p) failed (error %lu)\n", what, address, (void *)at(address),
            GetLastError());
#else
    fprintf(stderr, "memory map: %s at 0x%08x (host %p) failed (%s)\n", what, address, (const void *)at(address),
            strerror(errno));
#endif
    return 0;
}

#if defined(_WIN32)
/* [address, address + size) split off the window's placeholder, to be
 * replaced. */
static int carve(const char *what, unsigned address, unsigned size)
{
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(at(address), &info, sizeof(info)) != 0 && info.AllocationBase == at(address) &&
        info.RegionSize == size) {
        return 1; /* a placeholder of its own already (what was split off around it) */
    }
    /* with MEM_PRESERVE_PLACEHOLDER the size is the part split off, never 0 (the SDK's annotation does
     * not know it) */
#pragma warning(suppress : 28160 6333)
    if (!VirtualFree(at(address), size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
        return fail(what, address);
    }
    return 1;
}

static int plain(const char *what, unsigned address, unsigned size)
{
    const unsigned base = address & ~(GRANULE - 1);
    const unsigned end = (address + size + GRANULE - 1) & ~(GRANULE - 1);
    if (!carve(what, base, end - base)) {
        return 0;
    }
    if (virtual_alloc2(GetCurrentProcess(), at(base), end - base, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                       PAGE_READWRITE, NULL, 0) != at(base)) {
        return fail(what, base);
    }
    return 1;
}

static int view(HANDLE section, const char *what, unsigned address, unsigned offset, unsigned size)
{
    if (!carve(what, address, size)) {
        return 0;
    }
    if (map_view_of_file3(section, GetCurrentProcess(), at(address), offset, size, MEM_REPLACE_PLACEHOLDER,
                          PAGE_READWRITE, NULL, 0) != at(address)) {
        return fail(what, address);
    }
    return 1;
}

/* Reserves every free granule in [start, end), inaccessible: the DS's own addresses outside the
 * window, so that an access there stops the game. */
static void keep_free(unsigned start, unsigned end)
{
    for (unsigned a = start; a < end; a += GRANULE) {
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery((const void *)(size_t)a, &info, sizeof(info)) != 0 && info.State == MEM_FREE) {
            VirtualAlloc((void *)(size_t)a, GRANULE, MEM_RESERVE, PAGE_NOACCESS);
        }
    }
}

#else /* Linux and friends */

/* The window is one reservation of the address space, PROT_NONE everywhere: regions get their memory
 * with mprotect as they are asked for (plain), file-backed ones are mapped over it (view). There are no
 * placeholders to replace or reserve out of, so carve and keep_free have nothing to do here. */
static int plain(const char *what, unsigned address, unsigned size)
{
    if (mprotect(at(address), size, PROT_READ | PROT_WRITE) != 0) {
        return fail(what, address);
    }
    return 1;
}

/* A section's bytes at the window: mapped over its place in the reservation with MAP_FIXED. */
static int view(int fd, const char *what, unsigned address, unsigned offset, unsigned size)
{
    void *const p = mmap(at(address), size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, fd, (off_t)offset);
    if (p == MAP_FAILED || p != at(address)) {
        return fail(what, address);
    }
    return 1;
}

#endif /* _WIN32 */

/* A section of the window's memory, filled with zeros by the system: one memfd on Linux, a pagefile
 * mapping on Windows. The name is only ever seen in a core dump or /proc. */
#if defined(_WIN32)
static KhdaysSection section_new(const char *name, size_t size)
{
    /* silent: the callers report with fail(), which knows where and why */
    return CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)size, name);
}
#else
static KhdaysSection section_new(const char *name, size_t size)
{
    /* silent: the callers report with fail(), which knows where and why */
    const int fd = memfd_create(name, MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)size) != 0) {
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    return fd;
}
#endif

/* The registers' own memory (io_regs.c, IO16/IO32, the C's plain registers), in the window at
 * KHDAYS_IO_VIEW. Their DS addresses stay inaccessible (io_guard.c). */
u8 *khdays_io_host;
u8 *khdays_io2_host;

/* The GBA slot, empty: it reads FFFFh, as on the DSi (GBATEK). ROM and SRAM get one read-only granule
 * each. */
#if defined(_WIN32)
static int empty_gba_slot(void)
{
    HANDLE section = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, GRANULE, NULL);
    u8 *fill;
    DWORD old;
    if (section == NULL || (fill = (u8 *)MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, GRANULE)) == NULL) {
        return fail("GBA slot section", 0x08000000);
    }
    memset(fill, 0xff, GRANULE);
    UnmapViewOfFile(fill);
    if (!view(section, "GBA slot ROM", 0x08000000, 0, GRANULE) ||
        !view(section, "GBA slot SRAM", 0x0a000000, 0, GRANULE)) {
        return 0;
    }
    VirtualProtect(at(0x08000000), GRANULE, PAGE_READONLY, &old);
    VirtualProtect(at(0x0a000000), GRANULE, PAGE_READONLY, &old);
    return 1;
}
#else
static int empty_gba_slot(void)
{
    const KhdaysSection section = section_new("gba-slot", GRANULE);
    u8 *fill;
    if (khdays_section_bad(section)) {
        return fail("GBA slot section", 0x08000000);
    }
    /* filled where it is mapped: a scratch mapping over the same section, outside the window */
    fill = mmap(NULL, GRANULE, PROT_READ | PROT_WRITE, MAP_SHARED, (int)section, 0);
    if (fill == MAP_FAILED) {
        close((int)section);
        return fail("GBA slot fill", 0x08000000);
    }
    memset(fill, 0xff, GRANULE);
    munmap(fill, GRANULE);
    if (!view((int)section, "GBA slot ROM", 0x08000000, 0, GRANULE) ||
        !view((int)section, "GBA slot SRAM", 0x0a000000, 0, GRANULE)) {
        close((int)section);
        return 0;
    }
    mprotect(at(0x08000000), GRANULE, PROT_READ); /* the ROM reads as written: never */
    mprotect(at(0x0a000000), GRANULE, PROT_READ);
    close((int)section); /* the mappings keep it alive */
    return 1;
}
#endif

/* The contexts' stacks (host/app/context.h), from the stacks area; a stack given back is used again
 * for one of its size. */
static unsigned stacks_next = STACKS_BASE;
static struct {
    unsigned address;
    size_t size;
} *returned;
static size_t returned_count, returned_room;

static void *window_stack(size_t size)
{
    const unsigned rounded = (unsigned)((size + GRANULE - 1) & ~(size_t)(GRANULE - 1));
    unsigned address;
    for (size_t i = 0; i < returned_count; ++i) {
        if (returned[i].size == rounded) {
            address = returned[i].address;
            returned[i] = returned[--returned_count];
            return at(address);
        }
    }
    if ((size_t)stacks_next + GRANULE + rounded > (size_t)STACKS_BASE + STACKS_SIZE) {
        fprintf(stderr, "memory map: the window's stacks area (0x%x bytes from 0x%08x) is full\n", STACKS_SIZE,
                STACKS_BASE);
        return NULL;
    }
    address = stacks_next + GRANULE; /* the granule under it stays inaccessible */
    if (!plain("a context's stack", address, rounded)) {
        return NULL;
    }
    stacks_next = address + rounded;
    return at(address);
}

static void window_stack_release(void *stack, size_t size)
{
    if (returned_count == returned_room) {
        const size_t room = returned_room ? returned_room * 2 : 16;
        void *grown = realloc(returned, room * sizeof(*returned));
        if (grown == NULL) {
            return; /* kept, never used again */
        }
        returned = grown;
        returned_room = room;
    }
    returned[returned_count].address = (unsigned)((unsigned char *)stack - khdays_window);
    returned[returned_count].size = (size + GRANULE - 1) & ~(size_t)(GRANULE - 1);
    ++returned_count;
}

/* The game's heaps: reserved without memory; the first access to a granule commits it, so the PC
 * gives the game only what it touches. Committed memory stays committed. */
static SRWLOCK heaps_lock = SRWLOCK_INIT;
static volatile LONG64 heaps_committed;
static DWORD heaps_granule;
static volatile LONG *heaps_touched; /* a bit per granule: committed */

unsigned long long khdays_heaps_committed(void)
{
    return (unsigned long long)heaps_committed;
}

int khdays_heaps_touched(KhdaysRef reference, unsigned *rest)
{
    const unsigned offset = reference - KHDAYS_HEAPS_BASE, granule = offset / heaps_granule;
    *rest = heaps_granule - offset % heaps_granule;
    return (heaps_touched[granule / 32] >> (granule % 32) & 1) != 0;
}

static DWORD WINAPI refused_box(LPVOID text)
{
    MessageBoxW(NULL, (const wchar_t *)text, L"Kingdom Hearts 358/2 Days (native)",
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
    return 0;
}

/* The PC refused more memory: logged and told to the player, then the game stops (exit code 13). */
static void heaps_refused(unsigned address, DWORD error)
{
    fprintf(stderr,
            "memory: the PC refused %lu bytes at 0x%08x (%llu bytes of the game's heaps committed so far, "
            "error %lu)\n",
            (unsigned long)heaps_granule, address, khdays_heaps_committed(), (unsigned long)error);
    khdays_log("memory: the PC refused %lu bytes at 0x%08x (%llu bytes of the game's heaps committed so far, "
               "error %lu)",
               (unsigned long)heaps_granule, address, khdays_heaps_committed(), (unsigned long)error);
    khdays_log_close();
    fflush(stderr);
    /* told plainly, not as a crash: Windows' own box (SDL may hold a lock inside an exception handler),
     * from a thread of its own on an ordinary stack */
    if (getenv("KHDAYS_HEADLESS") == NULL) {
        static wchar_t text[512];
        if (MultiByteToWideChar(CP_UTF8, 0, khdays_text(TXT_OUT_OF_MEMORY), -1, text, 512) > 0) {
            HANDLE box = CreateThread(NULL, 0, refused_box, text, 0, NULL);
            if (box != NULL) {
                WaitForSingleObject(box, INFINITE);
            }
        }
    }
    ExitProcess(13);
}

#if defined(_WIN32)
static LONG CALLBACK heaps_commit(EXCEPTION_POINTERS *info)
{
    const EXCEPTION_RECORD *record = info->ExceptionRecord;
    const unsigned char *host;
    unsigned address, granule;
    MEMORY_BASIC_INFORMATION state;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2 ||
        record->ExceptionInformation[0] == 8 || khdays_window == NULL) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    host = (const unsigned char *)record->ExceptionInformation[1];
    if (host < at(KHDAYS_HEAPS_BASE) || host >= at(KHDAYS_HEAPS_END)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    address = (unsigned)(host - khdays_window);
    granule = address & ~(heaps_granule - 1);
    AcquireSRWLockExclusive(&heaps_lock);
    /* another thread may have committed it in between */
    if (VirtualQuery(at(granule), &state, sizeof(state)) == 0 || state.State != MEM_COMMIT) {
        /* KHDAYS_TEST_HEAPS_LIMIT (testing only): the PC refusing past that many bytes */
        static long long limit = -2;
        if (limit == -2) {
            const char *v = getenv("KHDAYS_TEST_HEAPS_LIMIT");
            limit = v != NULL && v[0] != '\0' ? _atoi64(v) : -1;
        }
        if (limit >= 0 && heaps_committed + heaps_granule > limit) {
            ReleaseSRWLockExclusive(&heaps_lock);
            heaps_refused(address, ERROR_COMMITMENT_LIMIT);
        }
        if (VirtualAlloc(at(granule), heaps_granule, MEM_COMMIT, PAGE_READWRITE) != at(granule)) {
            const DWORD error = GetLastError();
            ReleaseSRWLockExclusive(&heaps_lock);
            heaps_refused(address, error);
        }
        heaps_committed += heaps_granule;
        {
            const unsigned n = (granule - KHDAYS_HEAPS_BASE) / heaps_granule;
            InterlockedOr(&heaps_touched[n / 32], (LONG)(1u << n % 32));
        }
    }
    ReleaseSRWLockExclusive(&heaps_lock);
    return EXCEPTION_CONTINUE_EXECUTION;
}
#else /* Linux and friends: the fault chain (faults.h) stands in for the VEH */
/* A granule of the heaps' region first touched gets its memory with mprotect, and returns taken --
 * the access goes again onto committed memory. Outside the region: not ours (0), the next handler.
 * The touched bits say what is committed already; another thread may have got here in between. */
static int heaps_commit(const KhdaysFault *fault)
{
    const unsigned char *const host = (const unsigned char *)fault->address;
    unsigned address, n;
    if (khdays_window == NULL || host < at(KHDAYS_HEAPS_BASE) || host >= at(KHDAYS_HEAPS_END)) {
        return 0;
    }
    address = (unsigned)(host - khdays_window);
    AcquireSRWLockExclusive(&heaps_lock);
    n = (address - KHDAYS_HEAPS_BASE) / heaps_granule;
    if ((heaps_touched[n / 32] >> (n % 32)) & 1) {
        ReleaseSRWLockExclusive(&heaps_lock); /* committed already */
        return 1;
    }
    /* KHDAYS_TEST_HEAPS_LIMIT (testing only): the PC refusing past that many bytes */
    static long long limit = -2;
    if (limit == -2) {
        const char *v = getenv("KHDAYS_TEST_HEAPS_LIMIT");
        limit = v != NULL && v[0] != '\0' ? strtoll(v, NULL, 10) : -1;
    }
    if (limit >= 0 && heaps_committed + heaps_granule > limit) {
        ReleaseSRWLockExclusive(&heaps_lock);
        heaps_refused(address, ERROR_COMMITMENT_LIMIT);
    }
    if (mprotect(at(KHDAYS_HEAPS_BASE + n * heaps_granule), heaps_granule, PROT_READ | PROT_WRITE) != 0) {
        const int error = errno;
        ReleaseSRWLockExclusive(&heaps_lock);
        heaps_refused(address, (DWORD)error);
    }
    heaps_committed += heaps_granule;
    InterlockedOr(&heaps_touched[n / 32], (LONG)(1u << n % 32));
    ReleaseSRWLockExclusive(&heaps_lock);
    return 1; /* the access goes again, now onto committed memory */
}
#endif

static size_t heaps_touched_words(void)
{
    return ((KHDAYS_HEAPS_END - KHDAYS_HEAPS_BASE) / heaps_granule + 31) / 32;
}

void khdays_heaps_reset(void)
{
    AcquireSRWLockExclusive(&heaps_lock);
#if defined(_WIN32)
#pragma warning(suppress : 6250) /* decommitted on purpose: the range stays reserved */
    VirtualFree(at(KHDAYS_HEAPS_BASE), KHDAYS_HEAPS_END - KHDAYS_HEAPS_BASE, MEM_DECOMMIT);
#else
    /* every granule back to inaccessible, as it was reserved: one call over the whole region */
    mprotect(at(KHDAYS_HEAPS_BASE), KHDAYS_HEAPS_END - KHDAYS_HEAPS_BASE, PROT_NONE);
#endif
    heaps_committed = 0;
    memset((void *)heaps_touched, 0, heaps_touched_words() * sizeof(*heaps_touched));
    ReleaseSRWLockExclusive(&heaps_lock);
}

#if defined(_WIN32)
static int reserve_heaps(void)
{
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    heaps_granule = system.dwAllocationGranularity;
    heaps_touched = calloc(heaps_touched_words(), sizeof(*heaps_touched));
    if (heaps_touched == NULL || !carve("the game's heaps", KHDAYS_HEAPS_BASE, KHDAYS_HEAPS_END - KHDAYS_HEAPS_BASE)) {
        return 0;
    }
    if (virtual_alloc2(GetCurrentProcess(), at(KHDAYS_HEAPS_BASE), KHDAYS_HEAPS_END - KHDAYS_HEAPS_BASE,
                       MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != at(KHDAYS_HEAPS_BASE)) {
        return fail("the game's heaps", KHDAYS_HEAPS_BASE);
    }
    /* first: ahead of the handlers that stop the game on an access fault */
    AddVectoredExceptionHandler(1, heaps_commit);
    return 1;
}

/* The window: the DS's own addresses held first, then the window reserved as one placeholder. */
static int reserve_window(void)
{
    HMODULE kernelbase = GetModuleHandleA("kernelbase.dll");
    virtual_alloc2 = kernelbase ? (VirtualAlloc2Fn)(void *)GetProcAddress(kernelbase, "VirtualAlloc2") : NULL;
    map_view_of_file3 = kernelbase ? (MapViewOfFile3Fn)(void *)GetProcAddress(kernelbase, "MapViewOfFile3") : NULL;
    if (virtual_alloc2 == NULL || map_view_of_file3 == NULL) {
        fprintf(stderr, "memory map: this Windows cannot hold the game's memory as one range "
                        "(VirtualAlloc2 and MapViewOfFile3: Windows 10 1803 and later)\n");
        return 0;
    }
    keep_free(0x01ff0000, 0x0b010000);
    khdays_window = (unsigned char *)virtual_alloc2(NULL, NULL, WINDOW_SIZE, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                                    PAGE_NOACCESS, NULL, 0);
    if (khdays_window == NULL) {
        fprintf(stderr, "memory map: no room for the game's memory (0x%llx bytes, error %lu)\n",
                (unsigned long long)WINDOW_SIZE, GetLastError());
        return 0;
    }
    khdays_snd7_native_set_ds_base((uintptr_t)khdays_window);
    khdays_context_stack_source(window_stack, window_stack_release);
    return 1;
}
#else /* Linux and friends */
static int reserve_heaps(void)
{
    const long page = sysconf(_SC_PAGESIZE);
    heaps_granule = (DWORD)(page > 0 && (page & (page - 1)) == 0 ? page : 4096);
    heaps_touched = calloc(heaps_touched_words(), sizeof(*heaps_touched));
    if (heaps_touched == NULL) {
        return 0;
    }
    /* first: ahead of the handlers that stop the game on an access fault */
    khdays_fault_add(heaps_commit);
    return 1;
}

/* The window: one reservation of the address space (PROT_NONE), where Windows holds one placeholder.
 * MAP_NORESERVE keeps it out of commit accounting -- 2 GB of promise costs nothing until a region asks
 * for memory. The DS's own addresses outside it need no holding: the reservation is inaccessible
 * everywhere, so an access there faults like any other. */
static int reserve_window(void)
{
    khdays_window = mmap(NULL, WINDOW_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (khdays_window == MAP_FAILED) {
        fprintf(stderr, "memory map: no room for the game's memory (0x%llx bytes, %s)\n",
                (unsigned long long)WINDOW_SIZE, strerror(errno));
        khdays_window = NULL;
        return 0;
    }
    khdays_snd7_native_set_ds_base((uintptr_t)khdays_window);
    khdays_context_stack_source(window_stack, window_stack_release);
    return 1;
}
#endif

int khdays_memory_map(void)
{
    KhdaysSection ram;
    if (!reserve_window()) {
        return 0;
    }
    ram = section_new("main-ram", MAIN_RAM_SIZE);
    if (khdays_section_bad(ram)) {
        return fail("main RAM section", 0x02000000);
    }
    /* Main RAM and its mirrors; the second leaves the DTCM's granule out. The two upper mirrors hold the
     * headers' heaps instead, unless the heaps are made as on the DS. */
    if (!view(ram, "main RAM", 0x02000000, 0, MAIN_RAM_SIZE) ||
        !view(ram, "main RAM mirror", 0x02400000, 0, DTCM_BASE - 0x02400000) ||
        !view(ram, "main RAM mirror (shared area)", DTCM_BASE + GRANULE, DTCM_BASE + GRANULE - 0x02400000,
              0x02800000 - (DTCM_BASE + GRANULE))) {
        return 0;
    }
    if (khdays_game_heap_ds_memory()) {
        if (!view(ram, "main RAM mirror", 0x02800000, 0, MAIN_RAM_SIZE) ||
            !view(ram, "main RAM mirror", 0x02c00000, 0, MAIN_RAM_SIZE)) {
            return 0;
        }
    } else if (!plain("the headers' heaps", KHDAYS_HEADERS_BASE, 0x03000000u - KHDAYS_HEADERS_BASE)) {
        return 0;
    }
    /* The I/O registers' and the IPC/card ports' DS ranges stay inaccessible: the port reaches them. */
    if (!(plain("ITCM", 0x01ff8000, 0x8000) && plain("DTCM", DTCM_BASE, 0x4000) &&
          plain("shared WRAM", 0x03000000, 0x8000) &&
          plain("ARM7 WRAM", ARM7_WRAM_BASE, ARM7_WRAM_END - ARM7_WRAM_BASE) && plain("palettes", 0x05000000, 0x800) &&
          plain("VRAM", 0x06000000, 0x008a4000) && plain("OAM", 0x07000000, 0x800) && empty_gba_slot())) {
        return 0;
    }
    /* The rewritten game's areas above the DS's ranges (port/tools/references/build.py): the register
     * model's memory and the data area. */
#if defined(_MSC_VER)
#pragma warning(suppress : 6326) /* the data area's bounds are the build's numbers: it may be empty */
#endif
    if (!(plain("the register model's memory", KHDAYS_IO_VIEW, KHDAYS_IO_SIZE + KHDAYS_IO2_SIZE) &&
          (KHDAYS_DATA_AREA_END == KHDAYS_DATA_AREA ||
           plain("the data area", KHDAYS_DATA_AREA, KHDAYS_DATA_AREA_END - KHDAYS_DATA_AREA)))) {
        return 0;
    }
    /* the enemies' overlays, each at its own place, and ov107's slot tables for every class (enemy_overlays.h) */
    if (!plain("the enemies' overlays", KHDAYS_ENEMY_OVERLAYS,
               (KHDAYS_ENEMY_OVERLAY_LAST - KHDAYS_ENEMY_OVERLAY_FIRST + 1) * KHDAYS_ENEMY_OVERLAY_SPAN) ||
        !plain("the enemies' slots", KHDAYS_ENEMY_HANDLERS, KHDAYS_ENEMY_SLOTS_END - KHDAYS_ENEMY_HANDLERS)) {
        return 0;
    }
    if (!reserve_heaps()) {
        return 0;
    }
    khdays_io_host = at(KHDAYS_IO_VIEW);
    khdays_io2_host = at(KHDAYS_IO2_VIEW);
    return 1;
}
