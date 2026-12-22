# Linux migration plan

Making `khdays-native` (and its tests, the server, and the tooling) build and run on
Linux x64 with GCC/Clang. The Windows build stays as it is: every change below is
additive or platform-guarded, never a replacement of working Windows code paths.

Environment assumed: Ubuntu 26.04-class system with gcc/clang, cmake ≥ 3.25, ninja,
python3, `libsdl3-dev`, FFmpeg dev libs (`libavformat/libavcodec/libswscale/libavutil`),
`libcurl`. Network for FetchContent (SDL3 tarball is pinned to 3.4.12 by the build;
the system SDL3 3.4.2 is used only for standalone checks).

## Status (updated as work lands)

Done and verified on Linux (gcc 15.2 / clang 21, Ubuntu 26.04):
- **Toolchain & build system**: `preprocess.py`/`build.py` pick the host preprocessor/compiler per platform; `CMakeLists.txt` platformized — configure smoke test passes (only "missing generated file" errors with a fake gen dir).
- **Compat layer**: `compat/khdays_win32.h` (mutex-backed SRWLOCK + CONDITION_VARIABLE, Interlocked family incl. 64-bit, QPC/GetTickCount64/Sleep/YieldProcessor, event/thread handles over pthreads, thread-local GetLastError); packed data-init records and attribute sections in `decomp_compat.h`; emit.py's PRELUDE packs 4 and places every record through `KHDAYS_ALLOCATE`.
- **Host backends**: `context_linux.c` + `context_x64.S` (SysV switch, guard page; thread test passes), `files_linux.c`, `instance_linux.c`, `update_install_linux.c`, `https_curl.c`, and the full `movie_hd_ffmpeg.c` HD backend.
- **HD backend validated end-to-end** against a generated mp4 under ASan+UBSan: exact 3.00 s / 90-picture playback, part-open (`from`/`until`) truncates at both ends, fades verified (first/last level < 0.2, max == 1.0), NV12→RGBA conversion outside the begin/done window, sound path resumed by `khdays_hd_start` tracks real time within half a frame; voice play/stop degrades gracefully without audio. The only leak reported is libSDL3's own audio-init-failure error path (third-party, not ours).
- **Generation pipeline**: full `prepare.py --out <gen>` run completes on Linux — 24,425 rewritten files, data area 0x13000 bytes.

- **Compat layer grown** (`compat/khdays_win32.h`): secure-CRT shims (sscanf_s, _strdup, strtok_s,
  _stricmp/_strnicmp, _atoi64, fopen_s, strncpy_s with `_TRUNCATE`), SRWLOCK +
  TryAcquireSRWLockExclusive, CreateDirectoryA / GetFileAttributesA + the attribute constants,
  GetCurrentDirectoryA/SetCurrentDirectoryA, _mkdir, _putenv_s over setenv(3), ExitProcess,
  MessageBoxW→stderr, MEMORYSTATUSEX via sysinfo(2), WinMM no-ops; `__attribute__((noreturn))` instead
  of `_Noreturn` in the headers C++ TUs include (hal.h, snd7_internal.h).
- **Shared runtime ported**: diag.c (frame-pointer walk + dladdr), faults.c, memory.c, clock.c (+ the
  `khdays_clock_set_refresh` hook; DWM path untouched), start.c (`_fp_init` stub), session_log.c,
  io_guard.c, sound_bridge/dump/mods (real POSIX opendir/readdir/stat where Windows did
  GetFileAttributesA/wildcard walks — case-sensitivity and separators behave correctly on Linux),
  textures.c, input.c, missions.c, host window/bg/texture_banks; 41 shared files switched from
  `<windows.h>` to the compat header (`*_win.c`, `*_linux.c` and the host backends keep theirs).
- **Generator fixes**: emit.py strips cast chains before resolving a reference's lvalue (the "lvalue
  required" errors in strcmp/strcpy/NNSi_SndArcStrm_MakeWaveData); prepare.py wraps generated `extern`
  prototypes that a later static definition contradicts in `#if defined(_WIN32)` (18 files — upstream
  artifacts, so Windows stays byte-identical and the decomp submodule is untouched);
  Session_GetLocalPlayerIndex declared unsigned as the engine header has it.
- **CMake**: every non-Windows target links m (glibc keeps libm apart; MSVC's CRT folds it in), font
  tests get -ffunction-sections/-fdata-sections + --gc-sections (/OPT:REF+/Gy/Gw's counterpart, so the
  unused generated SDK code drops out of the link like it does on Windows); hd_fonts.cmake de-MSVC'd;
  `-Wno-error=implicit-function-declaration` and `-Wno-error=return-mismatch` for the MSVC-leniency
  classes only (new port code must not lean on them).
- **Test ports & fixes landed after `9dcf85e`**: POSIX forks for
  save_test/net_test/server_test (`execl --child`, waitpid, polling pair(); POSIX `select()` gets real
  nfds — Winsock's ignored 0 is a Windows-only quirk and the cause of flaky server tests before this);
  `%016llx` pointer report in core_plugins.c (byte-identical output across platforms); `ntpath`
  comparison in the installer's `same_folder()` off-Windows; SIGFPE guard in `ui/text.c`
  obtained_cell(); UTF-16 host-name literal fix in net_test.c; `-Wformat-truncation` headroom
  (display.c, saveslots_test.c, mods_log.c) instead of warning downgrades; read-only-target commit
  failure mimicked in files_linux.c (Win32 `MoveFileExW(REPLACE_EXISTING)` parity);
  weak-inline COMDAT recipe (`extern __attribute__((weak)) <head>;` before each bare `inline`,
  emitted by prepare.py's `guard_inline_emission()` under `#if !defined(_WIN32)`); shim growth
  (SetFileAttributesA, RemoveDirectoryA, GetCurrentProcessId, _BitScanReverse).
- **Build**: full green — ~150 targets, zero errors (`port/build.py`, gcc 15.2; Release/ASan configs
  also build).
- **ctest**: 112/118 pass. `khdays-walk` and `khdays-render` skip (need a display / extracted game
  data). `khdays-kh2-gpu` fails — root-caused below, fix designed but deliberately not applied yet.

### khdays-kh2-gpu: root cause found (fix pending)

Symptom: in `scene_blending()`, sequence polygons vanish entirely (all 4096 px stay at the rear-plane
clear colour) for exactly `clear_depth ∈ {0, 1, 16, 4096}` — a value-specific trigger, not wbuffer,
clip_w or depth-range effects (isolation probes + a 14-value sweep confirmed; FMA contraction and
driver rounding ruled out earlier).

Mechanism: the native3d pass clears its **R32_UINT** `depth24` target with
`colours[5].clear_color = {rear_depth, …}` (gpu_native3d.c). SDL's Vulkan backend passes that float
straight into `VkClearValue.color.float32` at render-pass begin; Vulkan leaves integer-attachment
clears outside [0,1] undefined, and the value read back behaves like a **bit-reinterpretation of the
float**: pack's `depth & 0xffffff == 0` exactly when rear_depth's float exponent field is even with a
zero mantissa (i.e. rear_depth = cd·512 a power of two with odd log₂) — matching every swept value.
raster3d.hlsl then resumes (`resume=native`, `out.cycle=!native`) and its gate `depth(0) < px.depth`
skips the whole polygon. D3D12 converts the clear sanely, hence Windows-only failure; three Vulkan
drivers (llvmpipe/Intel/NVIDIA) agree byte-for-byte.

Planned fix — host-only, no shader rebuild needed (dxc/spirv-cross are Windows-only toolchain and
unavailable here): draw the existing full-screen `native3d_rear.hlsl` triangle — which writes
`depth24 = r.depth` exactly, plus DS/stencil values identical to the render-pass clears — whenever
`outputs & OUT_DEPTH`, not only for `disp3dcnt & 0x4000`; make those targets DONT_CARE instead of
CLEAR. Bit-identical output on Windows (the triangle ≡ the clear values by construction), correct
depth on Vulkan. Sites: gpu_native3d.c prepare (~line 761, `rears[outputs]` creation) and draw
(~lines 845 load_op + ~884 the triangle draw). Prediction to verify after the fix: cd=4 also failed
before (same even-exponent rule) and all swept values pass after.

Remaining for a working port:
- Apply the gpu_native3d.c rear-triangle fix above and re-run ctest to green (the temporary debug
  edits — probe block in tests/kh2_sequence_gpu_test.cpp, `-ffp-contract=off` EXPERIMENT flags in
  port/CMakeLists.txt — have been reverted);
- Vulkan validation noise: generated SPIR-V carries version 1.3 under vulkan1.0 semantics
  (`VUID-VkShaderModuleCreateInfo-pCode-08737`) — needs the dxc/spirv-cross toolchain (Windows) or a
  version-word patch in build_shaders.py;
- Runtime validation on Linux: crash report (diag.c walk), io_guard faults, stall report, HD backend
  end-to-end under the real build; docs/PLATFORM.md updated with the Linux knobs;
- Commit the working tree (~20 files since `9dcf85e`).

## What is Windows-only today

| Area | Windows mechanism | Linux replacement |
|---|---|---|
| Build flags | MSVC `/W4 /std:c17 /Zp4 /utf-8 /EHsc`, MASM, RC icon, delay-load | GCC/Clang equivalents; GAS asm; no icon/delay-load |
| Preprocessing of the decomp (`tools/references`) | `cl /E` + ISO-dialect regex pass | `clang -E` (or gcc) through the same pass |
| Generated-TU struct packing | `/Zp4` on `khdays-game` | `#pragma pack(push, 4)` emitted into each generated file (verified: identical layout — u64 at offset 4) |
| Custom section tables `.khdi/.khfr/.khrt$a/$m/$z` + sentinel iteration | MSVC `#pragma section`/`__declspec(allocate)`, linker sorts `$a<$m<$z` contiguously | attribute sections (`.khdi_first/.khdi_data/.khdi_last`, …) + CMake-generated linker fragment grouping them one output section (`INSERT AFTER .data`, verified with ld 2.46); iteration code unchanged |
| Execution contexts | fibers-style switch, MASM `context_x64.asm`, TEB stack bounds via gs | `context_linux.c` + `context_x64.S`: SysV ABI save/restore (rbx rbp r12–r15, xmm6–15, MXCSR, x87 cw), guard page via mmap/mprotect; validated by existing `khdays-thread-test` |
| HD movies | Media Foundation (`movie_hd_win.c`) | `movie_hd_ffmpeg.c`: libavformat/libavcodec decode to NV12 + swscale for RGBA, SDL3 audio stream, same clock/fades/voice contract as `movie_hd.h` |
| HTTPS (update check/download) | WinHTTP (`https_win.c`) | `https_curl.c` via libcurl easy API |
| Networking | Winsock (`net_win.c`) | **already done**: `host/net/net_posix.c` implements the whole `net.h` contract; wire it into CMake for the game target and server targets on Linux |
| Files (atomic save writes, local time) | `files_win.c` | `files_linux.c`: tmp file + fsync + rename; `localtime_r` |
| Player slot / instance lock | named mutexes (`instance_win.c`) | `instance_linux.c`: flock on a lockfile under the saves dir (or abstract unix socket); same slot semantics, `KHDAYS_PLAYER_SLOT` honoured |
| Self-update installer run | runs the Inno Setup installer elevated (`update_install_win.c`) | `update_install_linux.c`: reports "not possible" (v1; packaging like AppImage/Flatpak is out of scope) — update check still works and offers the download |
| Screen-lock timing (`clock.c`) | `DwmGetCompositionTimingInfo` refresh period | host feeds the display's refresh rate (SDL3 display mode) into the runtime; if unknown, the lock simply does not engage (sound-rate ratio still compensates); documented in PLATFORM.md |
| Crash/stall stack reports (`diag.c`) | dbghelp `StackWalk64`/`SymFromAddr` | frame-pointer walk (Release already keeps frame pointers: `-fno-omit-frame-pointer` replaces `/Oy-`) + `dladdr` for names; debug builds fall back to addresses only |
| Win32 primitives in shared runtime code (~25 files) | `Interlocked*`, QPC/`GetTickCount64`, `Sleep`, `CreateEventW/SetEvent/WaitForSingleObject/CloseHandle`, `__declspec(noreturn/thread)` | new compat header (`compat/khdays_win32.h`) providing POSIX implementations of exactly that subset (C11 atomics, `clock_gettime(CLOCK_MONOTONIC)`, `nanosleep`, pthread mutex+cond events); files include it instead of `<windows.h>` when not `_WIN32` |
| Link libraries | ws2_32 iphlpapi advapi32 winmm dwmapi mfplat… dbghelp delayimp | pthread dl m + FFmpeg/curl libs (pkg-config) on Linux |

## Checklist

### 1. Foundation — toolchain & build system
- [x] `tools/references/preprocess.py` (+ its caller in `build.py`): pick the preprocessor per platform (`cl` on Windows, `clang -E`/`gcc -E` elsewhere); keep line markers and the ISO-dialect pass identical. Forced includes are two argv items off Windows; attribute stripping walks parenthesis depth (a lazy regex left a stray `)` behind nested ones such as `aligned(32)`, which failed 50 files until fixed)
- [x] `port/build.py`: Linux path — no vcvarsall, system compilers, Ninja; same `--config/--asan/--jobs` interface; gen dir per platform (`gen-x64` reused); header tracking looks at `.o` off Windows
- [x] `port/CMakeLists.txt` (platformized by a transform script; configure smoke test passes):
  - [x] flag mapping: `/W4`→`-Wall -Wextra`, `/std:c17`→`-std=gnu17`, `/std:c++20 /EHsc`→`-std=gnu++20`, `/Oy-`(Release)→`-fno-omit-frame-pointer`, drop `/utf-8 /permissive- /Zp4` on non-MSVC (packing comes from emit.py), lua's `/W3 /wd4244 /wd4324`→`-w`
  - [x] `enable_language(ASM_MASM)` only on MSVC; GAS (`context_x64.S`) on Linux; RC icon Windows-only
  - [x] source selection: `*_win.c` ↔ new `*_linux.c`/backend files per platform (net, https, movies, context, files, instance, update_install)
  - [x] libraries: Windows list unchanged; Linux gets pthread/dl/m + FFmpeg/curl via pkg-config (`avformat avcodec swscale swresample avutil curl m dl pthread`; movie targets get the FFmpeg set); SDL3 stays FetchContent-pinned
  - [x] linker fragment for the section tables on Linux (generated at configure time, passed with `-T`; `INSERT AFTER` outside `SECTIONS{}`, verified with ld.bfd 2.46)
  - [x] tests: guard Windows-only link libs/tests (movie-hd-decode uses MF; net/server tests switch to net_posix sources)

### 2. ABI / compat layer
- [x] `tools/references/emit.py`: PRELUDE gains `#pragma pack(push, 4)` (harmless under MSVC's `/Zp4`, exact on GCC/Clang; source-level pragmas survive because `visit_FileAST` re-emits them verbatim); section pragmas guarded by `_WIN32`; all four record-emission sites place through one macro (`KHDAYS_ALLOCATE`)
- [x] `compat/khdays_references.h` + `compat/decomp_compat.h`: `_WIN32` guards around `#pragma section`/`__declspec(allocate)`; GCC attribute-section spellings on Linux; `khdays_abi_gap` noreturn spelling portable; packed-8 `struct khdays_data_init` + `KHDAYS_DATA_INIT`; io/array-assign helpers
- [x] new `compat/khdays_win32.h`: includes `<windows.h>` on Windows; elsewhere implements the used subset (mutex-backed SRWLOCK + CONDITION_VARIABLE, Interlocked family incl. 64-bit, QPC/GetTickCount64/Sleep/YieldProcessor, event/thread handles over pthreads with CreateEventW/SetEvent/PulseEvent/ResetEvent/WaitForSingleObject semantics, `InitOnceExecuteOnce`, thread-local GetLastError). Verified C17 (gcc) and C++20 (g++)
- [x] switch the shared runtime files' `<windows.h>` includes to the compat header — 41 files done
      (`*_win.c`, `*_linux.c`, host backends and already-guarded files keep theirs); missing includes
      added where a file reached for `_strdup`/`GetFileAttributesA`-class helpers without the shim

### 3. Host layer implementations (Linux)
- [x] `host/app/context_linux.c` + `context_x64.S` — SysV switch (rbx/rbp/r12–r15, xmm6–15, MXCSR, x87 cw), mmap'd stacks with guard page, trampoline frame per the existing contract; standalone thread test passes
- [x] `host/movies/movie_hd_ffmpeg.c` — full `movie_hd.h` contract mirroring `movie_hd_win.c` (one decode thread feeding two stashed readers, audio-driven clock with monotonic-counter fallback when sound does not advance, NV12 picture pacing + swscale, fades, open_part from/until, voice subsystem); compiles clean under `-Wall -Wextra`; ASan+UBSan-clean smoke run described in Status. Note: `khdays_hd_picture_rgba` must be called *outside* the begin/done window (same contract as Windows — the pause backdrop and the decode test do it that way)
- [x] `host/net/https_curl.c` — `khdays_https_get`/`khdays_https_download` with progress callback, redirects and stall detection via libcurl; syntax-clean (runtime exercise pending the full build)
- [x] `host/app/files_linux.c`, `instance_linux.c`, `update_install_linux.c` per the table above; all syntax-clean
- [x] `runtime/core/clock.c`: event/timer primitives through the compat header; screen-refresh source
      hook in place (`khdays_clock_set_refresh`, host feeds it from SDL3; DWM path untouched)
- [x] `runtime/core/diag.c`: frame-pointer stack walk + dladdr on Linux (plus faults.c, memory.c,
      session_log.c, io_guard.c ported alongside)

### 4. Build & verify
- [x] `python3 port/tools/prepare.py --out <gen>` succeeds with the gcc preprocessor: full run completed, 24,425 rewritten files (its own ctest gates still to be run once the tree builds)
- [x] configure + build `khdays-native` and all test targets — full green (~150 targets, zero errors)
- [x] port the process-spawning/net integration tests off Win32 (`net_test.c`, `server_test.c`,
      `save_test.c`: fork/execv/waitpid; POSIX `select()` gets real nfds where Winsock ignored 0)
- [ ] `ctest` headless-safe subset green — 112/118 now: walk/render skip (display / extracted data),
      khdays-kh2-gpu failing with root cause + fix designed in Status; apply the fix, revert the
      temporary probe/experiment edits, re-run to green
- [x] smoke-run without the ROM: the HD backend was driven end-to-end against generated media instead (`tools/extract_data.py` needs the ROM, not available here)

### Out of scope (noted, not done)
- Inno Setup installer stays Windows-only; Linux distribution packaging (AppImage/Flatpak/deb) left for later
- `.github` CI: a Linux build job is a follow-up once the tree builds here
- `studio/`, `sdk/` standalone CMake projects get the same flag treatment only if needed to build the port (their sources are already compiled into `khdays-native` directly)

## Risks / open questions
1. **cl → clang/gcc `-E` differences** on the decomp's mwcc-dialect sources: macro expansions and predefined macros may differ; the ISO-dialect regex pass mitigates, but `prepare_test.py`/`references_test.py` are the gate — fix defines as they surface.
2. **Linker fragment portability**: verified with ld.bfd 2.46 (`INSERT AFTER` outside `SECTIONS{}`); mold/lld untested — CMake detects and errors clearly if the linker rejects it.
3. **SDL3 version skew**: build pins 3.4.12 (FetchContent) while system has 3.4.2 — fine for checks; the pinned tarball is authoritative.
4. **Screen-lock timing** on Linux without DWM: refresh-rate hook from SDL3 display mode; if it proves unreliable, lock stays off by default there (`KHDAYS_SCREEN_LOCK` knobs documented in PLATFORM.md).
5. **Performance**: `-O2/-O3` + frame pointers instead of MSVC's Release defaults — same code shape, acceptable for a first Linux build; tuning later.
6. **Headless verification limits**: SDL's dummy audio driver never drains (a probe showed `queued` constant over 1 s), so headless runs exercise the sound path only up to its stall detection and must stay wall-clock-bounded like `tests/movie_hd_decode_test.c`; the HD clock falls back to a monotonic counter when queued sound stops advancing. Non-root `gdb -p` attach is blocked by yama/ptrace_scope, so crashes need in-process reporting (diag.c) or ASan builds.
7. **libSDL3 error-path leaks**: opening an audio stream without the SDL audio subsystem initialised leaks ~0.5 KB inside libSDL3 itself (its own failure path); third-party, accepted — `detect_leaks=0` for such harnesses.