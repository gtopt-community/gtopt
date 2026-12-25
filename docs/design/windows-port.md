# Design note: native Windows port

Status: **in progress** (owner request 2026-12-04).  Branch
`feat/windows-build`.  M1 started: a platform layer, CMake
presets, a vcpkg manifest and a manual Windows workflow are in the
branch; a first native compile of the core library ran on a Windows 11
host (results below).

Today gtopt runs on Windows only through WSL2 (`install-wsl.ps1`).  The
goal is a native `gtopt.exe` with the same LP, the same results and the
same plugin and integrity rules, so a planning office can run gtopt on a
locked-down Windows desktop without WSL.

## 1. Toolchain decision

**Recommendation: MinGW-w64 GCC 15 with the UCRT runtime (MSYS2
`ucrt64`), Ninja, dependencies from vcpkg (`x64-mingw-dynamic` triplet)
for pinned builds and from MSYS2 `pacman` for developer convenience.**
Keep clang-cl / MSVC as a second target once the MSVC STL catches up.

What gtopt's C++26 code needs from the standard library (counted in
`source/`, `include/gtopt/`, `standalone/`, `plugins/`):

| Feature | Files | libstdc++ 15 | MSVC STL (VS 2022 17.14) | libc++ 20 |
|---------|------:|:---:|:---:|:---:|
| `std::flat_map` (P0429) | 7 | yes | **no** (merged upstream 2026, PR #6071) | yes |
| `std::expected` | 134 | yes | yes | yes |
| `std::ranges::to` | 18 | yes | yes | yes |
| `views::enumerate` / `zip` / `cartesian_product` | 15 / 8 / 1 | yes | yes | to check (`enumerate`, `cartesian_product`) |
| `std::move_only_function` | 1 | yes | yes | yes (20+) |
| `std::print` | 1 | yes (`-lstdc++exp` on MinGW) | yes | yes |
| pack indexing `...[` (P2662) | 1 | GCC 15 | **no** (cl) / yes (clang-cl 19+) | Clang 19+ |
| `std::format`, `from_chars` (double) | many | yes | yes | yes |

- **MinGW-w64 GCC 15 (UCRT)** compiles all of it today.  It is the same
  compiler and standard library as the Linux g++-15 build (same
  diagnostics, same `-Werror` set), MSYS2 ships every dependency
  (Arrow, Parquet, Boost, spdlog, COIN-OR, HiGHS, OpenBLAS, zstd, lz4,
  snappy, zlib, libsodium, xxHash, doctest), and the first native compile
  below was done with it.  Measured on the test host: a C++26 probe with
  `<flat_map>`, `<expected>`, `<print>` and Arrow compiled and linked
  (`std::print` needs `-lstdc++exp` on MinGW).
- **MSVC 17.14 / clang-cl + MSVC STL**: blocked by `<flat_map>` (not in
  the MSVC STL of VS 2022 17.14; microsoft/STL merged P0429R9/P1222R4
  in PR #6071, 2026, so it should ship with a VS 2026 18.x toolset; the
  exact release was not confirmed) and, for `cl`, by pack indexing.
  clang-cl fixes the language side but not the library.  Re-evaluate on
  the first VS toolset whose `<version>` defines `__cpp_lib_flat_map`;
  the preset `windows-clang-cl-vcpkg` is already there.
- **LLVM-MinGW / MSYS2 `clang64` (clang + libc++)**: a viable second
  choice (libc++ 20 has `flat_map`), useful for clang-tidy parity, but
  libc++'s ranges coverage (`views::enumerate`, `cartesian_product`)
  must be checked against the libc++ release first.

**ABI note and CPLEX.**  The commercial solvers ship MSVC-built DLLs
for Windows (cuOpt is Linux only).  CPLEX for Windows ships an
MSVC-built `cplex2211.dll` plus its import library `cplex2211.lib`,
with the same `ilcplex/cplex.h` as the Linux 22.1.1 install used today.
**The CPLEX plugin (`libgtopt_solver_cplex.dll`) is built with MSVC or
clang-cl, not MinGW** (owner decision 2026-12-04): it links the vendor
import library directly and shares the vendor's CRT/ABI assumptions.
So the Windows build has two toolchains:

- MinGW-w64 GCC 15: the library, `gtopt.exe`, the HiGHS / COIN-OR
  plugins and the tests;
- MSVC or clang-cl: the CPLEX plugin (and later Gurobi / MindOpt),
  which only needs the plugin ABI of gtopt (a C entry point and plain
  data across the DLL boundary, no C++ objects, no `FILE*`, no CRT heap
  ownership crossing it; UCRT on both sides).  This keeps the plugin
  boundary C-only, which the MSVC/MinGW mix requires anyway, and means
  the plugin TU must compile with the MSVC STL (no `<flat_map>` in the
  plugin and the headers it includes).

The CPLEX Windows installer is a separate IBM download that the owner
installs; agents never install it.  HiGHS and COIN-OR are built with
the same toolchain as gtopt.

## 2. Dependency sources

| Dependency | Pin (`tools/dep_audit.lock`) | vcpkg port (`vcpkg.json`) | MSYS2 UCRT64 package (2026-12-04) |
|------------|------|------|------|
| Arrow + Parquet | 26.0.1 | `arrow[parquet,filesystem,csv,json]` override 26.0.1 | `mingw-w64-ucrt-x86_64-arrow` 23.0.1 (**below pin**) |
| zstd / lz4 / snappy / zlib | 1.5.7 / 1.10.0 / 1.2.2 / 1.3.1 | yes, overrides | 1.5.7 / 1.10.0 / 1.2.2 / 1.3.2 |
| Boost.Container | - | `boost-container` | 1.90.0 |
| libsodium (minisign policy verify) | >= 1.0.18 | `libsodium` | `mingw-w64-ucrt-x86_64-libsodium` (or the upstream `libsodium-1.0.20-mingw.tar.gz`) |
| OpenBLAS / LAPACK | - | `openblas`, `lapack` | 0.3.32 |
| HiGHS | 1.16.1 | feature `highs`, override 1.16.1 | 1.14.0 (**below pin**: build 1.16.1 from source) |
| COIN-OR CLP/CBC | - | feature `coin` | CBC 2.10.13, CLP 1.17.11 |
| spdlog 1.17, daw_json_link 3.31, strong_type 16, xxHash 0.8.4 | CPM commit pins | (CPM, unchanged) | (CPM) |
| doctest | CPM | `doctest` | 2.4.12 |
| jemalloc | optional | - | - (`GTOPT_USE_JEMALLOC=OFF`; mimalloc is the Windows candidate) |
| CPLEX / Gurobi / MindOpt | vendor | - | vendor Windows DLLs (MSVC ABI, C API) |

vcpkg is preferred for release and CI builds because a manifest with a
committed baseline plus `overrides` pins exact versions (MSYS2 is a
rolling repository and cannot pin; its Arrow 23 fails
`cmake_local/ArrowPin.cmake` unless `GTOPT_ALLOW_UNPINNED_ARROW=ON`).
The baseline is added at the first bootstrap:
`vcpkg x-update-baseline --add-initial-baseline`.

## 3. Inventory of POSIX / Linux-only constructs

Effort: S = hours, M = a day or two, L = a week, XL = design work.

### 3.1 C++ (source/, include/gtopt/, standalone/, plugins/)

| Construct | Files | Windows replacement | Effort |
|-----------|-------|---------------------|:---:|
| `dlopen` / `dlsym` / `dlclose` / `dlerror` | solver_registry.cpp, nlp_registry.cpp, sparse_lu.cpp (**done**), gpu_monitor.cpp (**done**), sealed_loader.cpp | `platform::dynlib_*`: `LoadLibraryExW(LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR \| LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`, `GetProcAddress`, `FreeLibrary`; process start: `SetDefaultDllDirectories` + `AddDllDirectory(plugin dir)` | M |
| Plugin file names `libgtopt_solver_*.so`, `libgtopt_sparse_lu_*.so` (**done**), `libgtopt_nlp_*.so` | solver_registry.cpp, nlp_registry.cpp, sparse_lu.cpp | `platform::shared_library_suffix` (`.dll`; CMake keeps the `lib` prefix for MinGW MODULE libraries) | S |
| `fork` + `waitpid` + `prctl(PR_SET_PDEATHSIG)` (solver validation probe) | solver_registry.cpp, solver_registry.hpp | in-process probe (as TSan builds already do) or `CreateProcessW` of `gtopt --probe-solver` inside a Job object (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`) | M |
| `posix_spawn` + `waitpid` (gtopt_check_lp, zstd/gzip helpers) | check_lp.cpp, lp_debug_writer.cpp, process_util.cpp | `CreateProcessW` with an argv quoted by the MSVC rules, never `cmd /c`; or Boost.Process v2 | M |
| `/proc/self/exe` | process_util.cpp, sealed_loader.cpp, install_manifest.cpp, run_policy.cpp, nlp_registry.cpp | `GetModuleFileNameW(nullptr)` | S |
| `/proc/meminfo`, `/proc/self/status`, `/proc/vmstat` | memory_monitor.cpp, aperture_data_cache.cpp, gtopt_main.hpp, sparse_lu_backend.hpp | `GlobalMemoryStatusEx`, `GetProcessMemoryInfo` (`PROCESS_MEMORY_COUNTERS_EX`); swap I/O: performance counters (`\Memory\Pages/sec`) or 0.  The `/proc` readers compile on Windows and return the fallbacks, so this is behaviour, not a compile blocker | M |
| `/proc/stat` (system CPU %) | cpu_monitor.cpp | `GetSystemTimes` | S |
| `/proc/cpuinfo`, sysfs topology (physical cores) | hardware_info.cpp | `GetLogicalProcessorInformationEx(RelationProcessorCore)`; fallback already `hardware_concurrency()` | S |
| `/proc/self/fd/N` (path of an fd, dlopen of a verified fd) | sealed_loader.cpp, path_sandbox.cpp, output_cert.cpp, solver_registry.cpp | `GetFinalPathNameByHandleW`; loading a DLL from a handle does not exist: see 3.4 | L |
| `getrusage`, `getrlimit`/`setrlimit` (core dumps off), `prctl(PR_SET_DUMPABLE)` | confidential_mode.cpp | `SetErrorMode` + `WerAddExcludedApplication` / no minidump for confidential runs; `SetProcessMitigationPolicy` | M |
| `sched_getaffinity` / cgroup quota | hardware_info.cpp | `GetProcessAffinityMask`, Job object CPU rate | S |
| `pthread_setname_np` | work_pool.hpp, solver_monitor.hpp (**done**) | `platform::set_current_thread_name` → `SetThreadDescription` | done |
| `getpid` | run_manifest.cpp, attestation.cpp, solver_status.cpp, solver_registry.cpp | `platform::current_pid` → `GetCurrentProcessId` | S |
| `kill(pid, 0)` (is a status-file owner alive) | solver_status.cpp | `OpenProcess(SYNCHRONIZE)` + `WaitForSingleObject(h, 0)` | S |
| `isatty` | standalone main.cpp (**done**), gtopt_cli.hpp | `platform::stdout_is_terminal` → `_isatty`; ANSI colours need `ENABLE_VIRTUAL_TERMINAL_PROCESSING` | S |
| `setenv` | gtopt_cli.cpp (**done**), cuopt plugin, mindopt plugin | `platform::set_env` → `_putenv_s` | done/S |
| `::open` + `O_NOFOLLOW` / `O_CLOEXEC` / `O_DIRECTORY`, `fsync`, `fchmod`, `lstat`/`S_ISLNK`, `mkstemp` | attestation.cpp, cut_seal.cpp, secure_file.cpp, sealed_file.cpp, path_sandbox.cpp, process_util.cpp, csv_table_writer.cpp, output_context.cpp | `CreateFileW` (`FILE_FLAG_OPEN_REPARSE_POINT` = no-follow; handles are not inherited by default = cloexec), `FlushFileBuffers`, `GetFileInformationByHandleEx(FileAttributeTagInfo)` for reparse points, `CREATE_NEW` for exclusive create | L |
| Atomic replace via `rename` over an existing file | run_manifest.cpp, attestation.cpp, cut_seal.cpp, cascade_progress.cpp, ... (all moving into `fix/atomic-write-unify`) | `platform::replace_file` → `MoveFileExW(MOVEFILE_REPLACE_EXISTING \| MOVEFILE_WRITE_THROUGH)` (or `ReplaceFileW` when the target's ACL/attributes must be kept) | S (done) + M |
| `mkostemps` / `O_TMPFILE` + `linkat` (shared atomic writer, `fix/atomic-write-unify`) | atomic_file.cpp (branch) | `CreateFileW(CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY)` of `.<name>.<pid>.<rand>.tmp`, write, `FlushFileBuffers`, close, `replace_file`; no anonymous-file path (O_TMPFILE does not exist) | M |
| `fsync` of a directory | atomic_file.cpp (branch), cut_seal.cpp | not needed on NTFS (`MOVEFILE_WRITE_THROUGH` flushes the rename) - no-op | S |
| File modes / `umask` / `geteuid` ownership checks | sealed_file.cpp, sealed_loader.cpp, secure_file.cpp, run_policy.cpp, process_util.cpp (`is_world_writable_directory`) | owner SID + DACL checks (`GetSecurityInfo`, no `Everyone`/`Users` write ACE); the 0600 create = explicit DACL for the current user | L |
| `<elf.h>`, `<link.h>`, `dl_iterate_phdr`, GNU build-id | plugin_integrity.cpp, output_cert.cpp, solver_registry.cpp | PE: `EnumProcessModules` + `GetModuleInformation`; identity = the PE `IMAGE_DEBUG_TYPE_CODEVIEW` GUID+age (RSDS, the PE "build-id") or the SHA-256 of the file (already the no-build-id fallback) | M |
| `<sys/syscall.h>` (`openat2` `RESOLVE_BENEATH` in the path sandbox) | path_sandbox.cpp, path_sandbox_arrow.hpp | resolve with `GetFinalPathNameByHandleW` after opening each component with `FILE_FLAG_OPEN_REPARSE_POINT`; refuse reparse points (symlinks, junctions) | L |
| `ScopedStdoutSilencer` (`dup`/`dup2` of fd 1) | scoped_stdout_silencer.hpp | `_dup` / `_dup2` + `SetStdHandle`; header must not include `<unistd.h>` | S |
| `log_flush.hpp` `fork` mention | log_flush.hpp | comment only | - |
| `__attribute__((target("sha,sse4.1,ssse3")))` | sha256.cpp | works with GCC/Clang on MinGW; MSVC would need a separate TU | - |
| `__attribute__((visibility("default")))` plugin exports | plugins/common/plugin_build_tag.cpp, sparse_lu plugins | `GTOPT_PLUGIN_EXPORT` macro: `__declspec(dllexport)` on Windows | S |
| `long` (32-bit on LLP64) | ac_check.cpp, ac_power_flow.hpp (counters), hardware_info.cpp, commitment_lp.cpp, storage_integration.hpp | counters fit; replace by `std::int64_t` / `std::ptrdiff_t` as touched; no file offsets or sizes in `long` were found | S |
| `#pragma GCC` / `alloca` | none found | - | - |
| Signals: `::signal(SIGABRT/SIGSEGV/SIGFPE, SIG_DFL)` in the probe child | solver_registry.cpp | n/a with the in-process probe | S |
| Signal manager (`feat/signal-manager`, POSIX `sigwait` thread) | (branch) | `SetConsoleCtrlHandler` for Ctrl-C / Ctrl-Break / close / logoff / shutdown; no SIGTERM/SIGUSR1: a named event `Local\gtopt-stop-<pid>` (and the existing `sentinel_file`) requests the graceful stop, a second event the status dump | M |

### 3.2 CMake (cmake_local/, all/, CMakeLists.txt, standalone/, plugins/)

| Construct | Files | Windows replacement | Effort |
|-----------|-------|---------------------|:---:|
| `-Wl,-z,relro/now/noexecstack` | Hardening.cmake | **done**: `--dynamicbase --nxcompat --high-entropy-va` on WIN32 | done |
| `--gc-sections` (CIFast) | BuildTypeDefault.cmake | works with MinGW ld; MSVC `/OPT:REF` | - |
| `--build-id=sha1` | GtoptPlugin.cmake, SealedBuild.cmake | MinGW ld `--build-id` writes a PE debug directory entry; or rely on the SHA-256 | S |
| `--defsym=gtopt_sealed_marker=main` | SealedBuild.cmake | a `.def`/exported symbol or a marker section; sealed mode is M6 | M |
| RUNPATH / `$ORIGIN` / `file(RPATH_SET)` | InstallRpath.cmake, standalone, GtoptPlugin.cmake | none on PE: DLLs next to `gtopt.exe` (`bin/`), plugins in `lib/gtopt/plugins/` with `AddDllDirectory`; skip the module on WIN32 | S |
| `readelf` checks | CheckElfSecurity.cmake, CheckSealedBinary.cmake, PluginBuildIdManifest.cmake, PluginLinkedLibraries.cmake | `objdump -p` (MinGW) / `dumpbin /headers /dependents`: DLL characteristics (DYNAMIC_BASE, NX_COMPAT, HIGH_ENTROPY_VA, GUARD_CF), import table | M |
| jemalloc | standalone/CMakeLists.txt | OFF on Windows (preset); mimalloc override later if the heap shows up in SDDP profiles | S |
| lld fast linker | FastLinker.cmake | `GTOPT_FAST_LINKER=OFF` in the preset first; `ld.lld` (MinGW mode) works later | S |
| COFF section limit ("file too big" in gtopt_json_io_*.cpp, system_lp.cpp) | CMakeLists.txt | **done**: `-Wa,-mbig-obj` when `MINGW` (`/bigobj` for MSVC) | done |
| `${CMAKE_DL_LIBS}`, `m` | CMakeLists.txt | empty / `libm.a` exists in MinGW: no change | - |
| spdlog shared build (`.so` for plugins) | CMakeLists.txt | `spdlog.dll` next to `gtopt.exe`; plugins link the import library | S |
| `pkg_check_modules` (lz4, snappy, libsodium) | CMakeLists.txt | pkgconf works in MSYS2; vcpkg ships `.pc` files and CMake configs | S |
| Plugin MODULE libraries | GtoptPlugin.cmake | MODULE → `libgtopt_solver_<x>.dll` (MinGW keeps the `lib` prefix; set `PREFIX "lib"` for clang-cl) | S |

### 3.3 Python (scripts/, guiservice/)

| Construct | Where | Windows | Effort |
|-----------|-------|---------|:---:|
| `start_new_session`, `os.killpg`, `os.getpgid` | run_gtopt/_process.py, guiservice/gtopt_gui.py | `creationflags=CREATE_NEW_PROCESS_GROUP`, stop with `CTRL_BREAK_EVENT`, kill the tree with a Job object (`psutil` or `subprocess` + `taskkill /T`) | M |
| `preexec_fn` + `prctl(PR_SET_PDEATHSIG)` | run_gtopt/_process.py | Job object with `KILL_ON_JOB_CLOSE` (child dies with the parent) | M |
| `signal.SIGTERM` / `SIGKILL` handlers and sends | run_gtopt/main.py, _interrupt.py, gtopt_mcp/_jobs.py, gtopt_shared/cli_signals.py, guiservice/app.py | `SIGTERM` handler is accepted but never delivered; use `SIGBREAK` + `CTRL_BREAK_EVENT`, `Popen.terminate()` (= TerminateProcess) | M |
| `resource.getrlimit/setrlimit` (core dumps) | gtopt_check_cases/checks.py | guard with `sys.platform != "win32"` (module missing on Windows) | S |
| `os.geteuid` ownership checks | gtopt_shared/sealed_file.py, gtopt_sealed/_install.py | `hasattr(os, "geteuid")` guard already in one place; ACL owner check for sealed mode (M6) | S |
| `/tmp` candidates | scripts/conftest.py | `tempfile.gettempdir()` already in the list | S |
| `install.sh` (bash) | install.sh | `install.ps1`: unzip the release, `py -m venv`, `pip install --require-hashes`, add `bin` to the user PATH; `install-wsl.ps1` stays for the WSL route | M |
| `.sh` helpers called from Python | various tools/ | only dev tooling; not needed on a Windows user install | - |

No `shell=True`, `fcntl` or `/proc` reads were found in scripts/ or
guiservice/ (tests excluded).

### 3.4 Linux-only security features

| Feature | Linux mechanism | Windows plan |
|---------|-----------------|--------------|
| Verified plugin load (`sealed::dlopen_running`, load from the verified fd) | `open` + hash + `dlopen("/proc/self/fd/N")` | open the DLL with `FILE_SHARE_READ` only (no writer/deleter can swap it while held), hash it from that handle, `LoadLibraryExW` the same path while the handle is held; same TOCTOU guarantee as the fd route.  M6 |
| Plugin identity (build-id manifest, `gtopt_plugin_linked_libraries`) | ELF GNU build-id, `dl_iterate_phdr` | PE CodeView GUID+age or SHA-256 of each loaded module (`EnumProcessModules`); the SHA-256 path exists already |
| Sealed binary (`--defsym` marker, static link, no RUNPATH) | ELF | Authenticode-signed `gtopt.exe` + DLLs; the marker as an exported data symbol; check via `WinVerifyTrust` of the loaded modules.  M6 |
| `O_TMPFILE` anonymous temp files | Linux 3.11+ | not available: named `CREATE_NEW` temp + `FILE_ATTRIBUTE_TEMPORARY` + replace; the atomic writer already falls back to the named path |
| Path sandbox (`openat2` `RESOLVE_BENEATH \| RESOLVE_NO_SYMLINKS`) | Linux 5.6+ | component-wise open with `FILE_FLAG_OPEN_REPARSE_POINT`, refuse reparse points, compare `GetFinalPathNameByHandleW` with the root.  Weaker against races; document it |
| Core dumps off in confidential mode (`prctl(PR_SET_DUMPABLE, 0)`, `RLIMIT_CORE`) | Linux | `WerAddExcludedApplication` + `SetErrorMode(SEM_NOGPFAULTERRORBOX)`; document that an admin can still dump the process |
| `/proc`-based monitors | Linux | Win32 APIs above; until then the monitors report 0 and the adaptive pool falls back to its defaults |

Rule: a feature that is not yet ported is **disabled with a clear error
or warning on Windows**, never silently weakened.  Sealed mode refuses
to start on Windows until M6 (`--sealed` → error "sealed mode is not
available on Windows yet").

## 4. Platform layer

`include/gtopt/platform/` (added in this branch) is the only place
where OS APIs differ:

- `platform.hpp`: `GTOPT_PLATFORM_WINDOWS` / `GTOPT_PLATFORM_POSIX`,
  `shared_library_suffix`, `path_list_separator`;
- `dynlib.hpp`: `dynlib_open/symbol/close/last_error`,
  `restrict_dll_search_path`;
- `process.hpp`: `current_pid`, `stdout_is_terminal`,
  `stderr_is_terminal`, `set_env`, `set_current_thread_name`;
- `file_ops.hpp`: `replace_file`.

Each POSIX implementation is the call gtopt made before, moved
unchanged, so the Linux build and behaviour do not change
(`test/source/test_platform_layer.cpp` pins it).  Next additions, in
this order: `system_info.hpp` (memory, CPU times, physical cores,
executable path), `spawn.hpp` (`posix_spawn` / `CreateProcessW` with
argv quoting and a Job object), `secure_open.hpp` (no-follow open, sync,
exclusive create, owner/permission checks), `console_signals.hpp` (the
Windows half of `feat/signal-manager`).

Coordination with in-flight branches (not edited here):

- `fix/atomic-write-unify` (`source/atomic_file.cpp`): its last step
  should call `platform::replace_file`; on Windows the `O_TMPFILE`
  branch compiles out and the `mkostemps` branch becomes `CreateFileW`
  with `CREATE_NEW`.  Its files (attestation.cpp, cut_seal.cpp,
  cut_audit*, run_manifest.cpp, solver_status.cpp,
  cascade_progress.cpp) are left alone in this branch.
- `feat/signal-manager`: keep the POSIX `sigwait` thread behind
  `GTOPT_PLATFORM_POSIX`; the Windows backend is a
  `SetConsoleCtrlHandler` routine that sets the same stop flag (Ctrl-C,
  Ctrl-Break, console close), plus a named event for the "SIGTERM" and
  "SIGUSR1" roles and the existing `sentinel_file`.
- `feat/closed-by-default` (plugin directories, no `LD_*`): on Windows
  call `restrict_dll_search_path(plugin_dir)` at start-up, never put
  plugin directories in `PATH`; `GTOPT_PLUGIN_DIR` is split on `;`.

## 5. First native compile (M1 probe, 2026-12-04)

Host: the Windows dev box, Windows 11 (10.0.26200), MSYS2 already installed with
UCRT64 GCC 15.2.0, Ninja 1.13.2, Arrow 23.0.1, Boost 1.90, COIN-OR,
HiGHS 1.14, OpenBLAS, zstd/lz4/snappy/zlib, xxHash, doctest.  Not
installed: Visual Studio / Build Tools, clang-cl, vcpkg, Kitware CMake,
libsodium (the upstream `libsodium-1.0.20-mingw.tar.gz` was unpacked in
the build directory, user level).

**Smart App Control is ON (enforce) on that host.**  It blocks unsigned
binaries without reputation: MSYS2's `cmake.exe` cannot start (it loads
an unsigned `librhash.dll`, Code Integrity event 3077), and any
freshly built, unsigned `gtopt.exe` or test binary is refused
("Permission denied").  `gcc`/`g++`/`ninja` run.  Consequences:

- the probe compiled the library without CMake: the compile commands of
  `build-tidy/compile_commands.json` were translated to a hand-written
  `build.ninja` (g++, same defines and flags minus clang-only ones,
  `-Werror` off to see every error);
- running anything built locally (M2, M3) needs either Smart App
  Control turned off (historically a one-way switch in Windows 11 that
  only a reset could undo; check the host's Windows build; owner
  decision, admin), a
  code-signing certificate (M6 work brought forward), or another Windows
  host / the GitHub `windows-2025` runner.

### 5.1 Results and first errors by category

Probe: the 221 library translation units of `source/` (the 218 of
master plus the three `source/platform/*.cpp`), g++ 15.2.0 UCRT64,
`-std=c++26 -Wall -Wpedantic -Wextra` (`-Werror` off), `ninja -j6` at
low priority, Arrow 23.0.1 from MSYS2.

- **207 of 221 compile** (93.7 %) with **zero warnings**: all LP
  assembly, SDDP, cascade, JSON (daw_json_link), Parquet/Arrow I/O
  except the 5 files below, the monitors, work pool, and the new
  platform layer.  The heavy C++26 code needs no change for GCC on
  Windows.
- Fixed in the branch while probing: `gtopt_cli.cpp` (`setenv`),
  `sparse_lu.cpp` (`<dlfcn.h>`), `gpu_monitor.cpp` (NVML) through the
  platform layer; four large TUs (`gtopt_json_io_{parse,set,write}.cpp`,
  `system_lp.cpp`) hit the COFF section limit ("file too big") and
  build with `-Wa,-mbig-obj` (now set for `MINGW` in `CMakeLists.txt`).

The 14 files that still fail, by category:

| Category | Files | First errors | Fix (milestone) |
|----------|-------|--------------|-----------------|
| A. Arrow API below the pin | array_index_traits.cpp, cut_audit_parquet.cpp, reserve_market_tables.cpp, sddp_cut_parquet.cpp | `no matching function for call to parquet::arrow::FileReader::ReadTable()` (Arrow 26 API, MSYS2 has 23) | none in code: Arrow 26.0.1 from vcpkg (M1) |
| B. `<dlfcn.h>` dynamic loading | solver_registry.cpp, nlp_registry.cpp, sealed_loader.cpp | `fatal error: dlfcn.h: No such file or directory` | `platform::dynlib_*` (M1); sealed loader compiled out on Windows until M6 |
| C. POSIX file API (`O_NOFOLLOW`, `O_CLOEXEC`, `O_DIRECTORY`, `fsync`, `fchmod`, `lstat`/`S_ISLNK`, `path::c_str()` is `wchar_t*`) | attestation.cpp, cut_seal.cpp, process_util.cpp | `'O_NOFOLLOW' was not declared`, `'::fsync' has not been declared`, `cannot convert const wchar_t* to const char*` | attestation/cut_seal move to the shared atomic writer (`fix/atomic-write-unify`) + `platform::secure_open`; process_util: `CreateFileW(CREATE_NEW)` (M1) |
| D. Process spawning (`<spawn.h>`) | check_lp.cpp, lp_debug_writer.cpp | `fatal error: spawn.h: No such file or directory` | `platform::spawn` (`CreateProcessW`) (M1) |
| E. Linux kernel interfaces | path_sandbox.cpp (`<sys/syscall.h>`, `openat2`), plugin_integrity.cpp (`<elf.h>`, `dl_iterate_phdr`) | `fatal error: sys/syscall.h`, `elf.h: No such file or directory` | path sandbox: component-wise reparse-point check (M1 stub, M6 hardening); plugin identity: PE/SHA-256 (M2) |

Not reached by the probe (they come after the library): the standalone
link, the plugins (`__attribute__((visibility))` → `dllexport`), the
test suite, and CMake itself (blocked by Smart App Control on the host).

## 6. Milestones

| | Goal | Contents | Exit criterion |
|-|------|----------|----------------|
| **M1** | library compiles | platform layer (dynlib, process, file_ops **done**; system_info, spawn, secure_open), `#if` guards for ELF/`/proc`/`fork` code, Arrow 26 via vcpkg, presets (**done**), `GTOPT_PLUGIN_EXPORT` | `libgtopt.a` builds with `-Werror` under `windows-mingw-vcpkg` |
| **M2** | standalone + HiGHS plugin run `ieee_4b_ori` | plugin discovery (`.dll`, `;` lists, `AddDllDirectory`), in-process solver probe, `GetModuleFileNameW`, PE identity (SHA-256), spdlog DLL layout, console colours | `gtopt.exe --solver highs cases/ieee_4b_ori/ieee_4b_ori.json` matches the Linux objective and output files |
| **M2b** | CPLEX plugin | MSVC/clang-cl build of `libgtopt_solver_cplex.dll` against `cplex2211.lib` (22.1.1), C-only plugin boundary, `AddDllDirectory(CPLEX bin)`; IBM Windows installer by the owner | `ieee_4b_ori` with `--solver cplex` matches Linux |
| **M3** | unit tests green | doctest suite under ctest; Linux-only tests (ELF, `/proc`, fork, `O_TMPFILE`, sealed) tagged and skipped on Windows with a reason; path tests with `\` and drive letters | `ctest -LE "slow\|diag\|heavy\|perf\|solver_matrix"` green on `windows-2025` (manual workflow) |
| **M4** | Python tools | process groups / Job objects in `run_gtopt` and `guiservice`, signal mapping, `resource` guard, Windows CI leg for pytest (`scripts.yml` matrix) | `plp2gtopt` + `run_gtopt` end to end on Windows; pytest green |
| **M5** | installer + signing | zip (portable) and MSI (WiX) with `bin/gtopt.exe`, DLLs, `lib/gtopt/plugins/`, `share/gtopt`; Authenticode signing (`signtool`, timestamped) of every PE; minisign signature + SHA-256 of the archive as on Linux; `install.ps1` for Python tools | signed release asset; installs on a clean Windows 11 with Smart App Control on |
| **M6** | sealed mode on Windows | verified DLL load (share-read handle + hash), PE identity in the install manifest, `WinVerifyTrust` of the loaded modules, ACL-based ownership checks, confidential-mode WER exclusion | sealed tests (`test_sealed_*`) pass on Windows |

The commercial plugins come after the HiGHS path works (M2-M3).
**M2b: CPLEX plugin on Windows**: built with MSVC or clang-cl against
`cplex2211.lib` / `ilcplex/cplex.h` (22.1.1), loaded by the MinGW
`gtopt.exe` through the C plugin entry point; the plugin header set
must compile with the MSVC STL.  The DLL directory comes from the
CPLEX install (`CPLEX_STUDIO_DIR2211`) through `AddDllDirectory`,
never `PATH`.  Exit: `ieee_4b_ori` and the CPLEX solver-matrix tests
give the Linux results.  Needs the IBM Windows installer (owner
download).  Gurobi / MindOpt follow the same pattern later.

## 7. CI

`.github/workflows/windows.yml` (manual only, `workflow_dispatch`):
MSYS2 UCRT64 on `windows-2025`, HiGHS only, builds the library,
standalone and unit tests, runs the `ieee_4b_ori` smoke and the fast
ctest tier.  HiGHS is the gtopt fork of `tools/highs_pin.sh`, built from
source with HiPO and MSYS2's OpenBLAS (cached by fork tag, commit, GCC
and OpenBLAS; checked on every run, `highs.exe --solver hipo` must log
"Running HiPO"); the zip bundles `libhighs.dll`, `highs_extras.dll` and
`libopenblas.dll`, and its smoke checks the `gtopt --version` HiGHS line
and a `barrier_solver=hipo` solve (internal #1118).  MSYS2's own
`mingw-w64-ucrt-x86_64-highs` (upstream, no HiPO) is not used.  It lives on the dev branch only and is not pushed to the
public repository until M3; dev CI is off.  The pinned variant switches
to the `windows-mingw-vcpkg` preset once the vcpkg baseline is
committed.

## 8. Installing the toolchain on a Windows host (needs owner approval)

What a host needs, none of it installed by agents without approval
(some steps need administrator rights):

```powershell
# MSYS2 (already on the Windows dev box) + the UCRT64 toolchain and deps, user level
winget install --id MSYS2.MSYS2 -e
C:\msys64\usr\bin\bash.exe -lc "pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,ccache,pkgconf,arrow,boost,highs,coin-or-cbc,openblas,zstd,lz4,snappy,zlib,libsodium,xxhash,doctest}"
# vcpkg (pinned builds), user level
git clone https://github.com/microsoft/vcpkg $env:USERPROFILE\vcpkg
& $env:USERPROFILE\vcpkg\bootstrap-vcpkg.bat -disableMetrics
setx VCPKG_ROOT "$env:USERPROFILE\vcpkg"
# Kitware CMake (signed; works under Smart App Control), user scope
winget install --id Kitware.CMake -e --scope user
# MSVC-ABI work (CPLEX plugin, M2b; admin): VS 2022 Build Tools + clang-cl
winget install --id Microsoft.VisualStudio.2022.BuildTools -e --override "--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Llvm.Clang --add Microsoft.VisualStudio.Component.Windows11SDK.26100 --includeRecommended"
```

Build:

```bash
# MSYS2 UCRT64 shell
cmake -S all --preset windows-msys2       # or windows-mingw-vcpkg
cmake --build --preset windows-msys2
```

## 9. Validating under Wine (cross build from Linux)

Owner guidance: gtopt's kernel calls are basic, so a Linux
host running the MinGW binaries under Wine is the first Windows
validation; a Windows VM / the `windows-2025` runner comes after.

### 9.1 Toolchain used (2026-12-05)

- Compiler: the host's **clang-22 + lld in MinGW mode**
  (`--target=x86_64-w64-mingw32`, `-fuse-ld=lld`, `llvm-windres-22`),
  toolchain file `cmake_local/toolchains/mingw-w64-clang-msys2.cmake`.
  Ubuntu's own `g++-mingw-w64` is GCC 13 (no C++26), so it is not used.
- Sysroot: MSYS2 `ucrt64` binary packages, unpacked user level (no
  pacman, no MSYS2 runtime): **libstdc++ 16.2** (GCC 16.2.0),
  mingw-w64 CRT/headers 14.0, winpthreads, and the dependencies
  **Arrow/Parquet 26.0.1** (= the pin), **HiGHS 1.16.1** (= the pin),
  Boost 1.92, CBC 2.10.13 / CLP 1.17.11, zstd, lz4, snappy, zlib,
  libsodium, OpenBLAS, xxHash, doctest.  MSYS2 now ships the pinned
  Arrow and HiGHS, so no vcpkg build was needed for this validation.
  Every package's sha256 is checked against `ucrt64.db` before
  unpacking; archives are kept with a `SOURCES.txt` next to them.
- Link: `-lstdc++exp` (`std::print`, `<stacktrace>`) and `-lpthread`
  (libstdc++'s gthreads on MinGW are winpthreads).
- Wine 10.0 (Ubuntu 26.04 `wine`, `wine64`).
- Runtime DLLs: `cmake_local/WindowsRuntimeDlls.cmake` adds one target
  `gtopt_windows_runtime_dlls_<exe>` per executable that builds it and
  the plugins, resolves their imports (`file(GET_RUNTIME_DEPENDENCIES)`,
  PE, `llvm-objdump`) and copies the DLLs next to the executable, as an
  installed `bin/` has them.  Needed because plugins load through
  `LoadLibraryExW(LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
  LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`, which never searches `PATH`: a
  build tree otherwise fails every plugin with "Module not found" (on
  a native MSYS2 shell too).

```bash
SYSROOT=/path/to/msys2-ucrt64-<date>/ucrt64  # unpacked ucrt64 packages
BUILD_DIR=$(bash tools/mk_scratch_build.sh --in-tree win)
GTOPT_MSYS2_SYSROOT=$SYSROOT cmake -S all -B "$BUILD_DIR" -G Ninja \
  --toolchain "$PWD/cmake_local/toolchains/mingw-w64-clang-msys2.cmake" \
  -DCMAKE_BUILD_TYPE=CIFast \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
  -DGTOPT_BUILD_WEBSERVICE=OFF -DGTOPT_BUILD_GUISERVICE=OFF \
  -DGTOPT_BUILD_SCRIPTS=OFF -DGTOPT_USE_JEMALLOC=OFF \
  -DGTOPT_FAST_LINKER=OFF -DGTOPT_DISABLE_CUOPT=ON \
  -DGTOPT_DISABLE_SCIP=ON -DGTOPT_DISABLE_IPOPT=ON
cmake --build "$BUILD_DIR" -j6 --target \
  gtopt_windows_runtime_dlls_gtoptStandalone \
  gtopt_windows_runtime_dlls_gtoptTests
tools/windows_wine_check.sh -B "$BUILD_DIR" --linux-gtopt build/standalone/gtopt
```

### 9.2 What `tools/windows_wine_check.sh` checks

1. `gtopt.exe --version`, `gtopt.exe --solvers`: start-up (UCRT,
   winpthreads, spdlog DLL), `GetModuleFileNameW`, plugin discovery
   (`libgtopt_solver_*.dll`), `LoadLibraryExW` with
   `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS`,
   the in-process solver probe;
2. `cases/ieee_9b_ori` with `--solver highs`, CSV output: JSON parse,
   LP build, HiGHS solve, the atomic writer (`_wopen(O_EXCL)` temporary
   + `MoveFileExW(MOVEFILE_REPLACE_EXISTING)`), and the objective
   compared with a Linux gtopt (relative tolerance 1e-9);
3. `gtoptTests.exe -tc='*platform*'` (the platform layer, incl.
   `test_platform_windows_port.cpp`: posix_io, spawn with a Job object,
   `process_may_be_alive`, `GetThreadDescription` of a named thread,
   the named events of the signal manager, env vars, `isatty`), then a
   fast subset (`*json*,*output*,*atomic*` by default).

The script sets `ulimit -c unlimited`, keeps the `WINEPREFIX` under
`~/tmp` (refuses one in the checkout), and has no timeout on solves.

### 9.3 What Wine does NOT prove

- **Code signing, SmartScreen, Smart App Control**: Wine has none of
  them.  An unsigned `gtopt.exe` that runs under Wine is still refused
  on a Windows 11 host with Smart App Control on (section 5); only a
  signed build tested on real Windows closes M5.
- **NTFS semantics**: Wine maps files onto the Linux file system.
  Sharing modes (`FILE_SHARE_*`, a file open in another process
  blocking `MoveFileExW` / delete), `MOVEFILE_WRITE_THROUGH` durability,
  ACLs/owner SIDs (`GetNamedSecurityInfoW` returns Wine's synthetic
  descriptors), reparse points and junctions, case-insensitive names,
  `MAX_PATH` / long-path behaviour and antivirus scanners holding
  freshly written files all differ from a real NTFS volume.
- **Console and process control**: Wine's console, `CTRL_C_EVENT` /
  `CTRL_BREAK_EVENT` delivery, `GenerateConsoleCtrlEvent` between
  process groups, Job objects and Windows Error Reporting are
  approximations; the named-event path is the one exercised.
- **Loader security**: `SetDefaultDllDirectories` / `AddDllDirectory`
  are implemented by Wine, but the KnownDLLs list, DLL redirection,
  CFG (`/guard:cf`) and the `DYNAMIC_BASE` / `HIGH_ENTROPY_VA`
  enforcement are the kernel's, not Wine's.
- **Performance and memory**: timings, thread scheduling and the
  `/proc`-replacement monitors (still Linux-only readers, reporting
  their fallbacks) say nothing about a native Windows run.
- **The MSVC-built CPLEX plugin (M2b)** is out of scope here.

So Wine validates that the port **builds, links, loads and computes
the same answer**; the M3/M5/M6 exit criteria still need a real
Windows host.

### 9.4 Results (2026-12-07, Wine 10.0 on Ubuntu 26.04)

Built from this branch: `libgtopt.a`, `gtopt.exe`, `gtoptTests.exe`
(6889 test cases; 26 POSIX-only test files left out),
`libgtopt_solver_highs.dll`, `libgtopt_solver_osi.dll`.  The same
sources also build for Linux (g++-15) unchanged.

| Step | Result |
|------|--------|
| `gtopt.exe --version` | pass; the defaults file is verified |
| `gtopt.exe --solvers` | pass: highs (1.16.1, the pin), clp, cbc; each plugin's build tag matches the binary |
| `gtoptTests.exe -tc='*platform*'` | 19/19 test cases, 197 assertions |
| `test_platform_windows_port.cpp` | 9/9 test cases, incl. spawn + Job object, named-event signals, `GetThreadDescription` |
| `ieee_4b_ori`, `--solver highs` | objective 5000 = Linux; all 9 output CSVs byte-identical |
| `ieee_9b_ori`, `--solver highs` | objective 7000 = Linux; all 9 output CSVs byte-identical |
| `c0` (multi-stage expansion) | objective 23163.424133184086 = Linux; all outputs identical |
| `gtoptTests.exe -tc='*json*,*output*,*atomic*'` | 614/615 test cases |
| `tools/windows_wine_check.sh` end to end | every step passes except that one subset case |

The remaining failure is known: the cascade level directory named
`L0_2node "q"` is invalid on Windows.  Wine cannot create symlinks,
so the output-certificate case skips that part.
`Storage auto-scale - written outputs are identical` failed in one
run and passed in the next: it depends on a degenerate optimum.

Bugs that the Wine runs found, each with its own fix:

- gtopt.exe never exited: ExitProcess kills the async logger's workers
  before spdlog.dll's destructors join them;
- build-tree plugins failed with "Module not found", because their
  imports were not next to the executable;
- every file read as "writable by others", because `perms` is fake
  on Windows;
- the solver library identity read the plugin's import thunk;
- tests deleted files they still held open, and put Windows paths into
  JSON text;
- found while building: `std::add_sat` is gone in libstdc++ 16, the
  Windows `SetThreadDescription` call never compiled, and
  `-fstack-clash-protection` broke clang MinGW.

Notes for whoever runs it:

- Start one persistent `wineserver -p` with its output detached (the
  script does).  Otherwise the wineserver that the first `wine` of a
  step spawns inherits that step's stdout, and a pipe (`| tee`) never
  sees EOF: the step hangs after the program has exited.
- Wine resolves `zlib1.dll` to its own builtin, not to MSYS2's copy.
- Use one `WINEPREFIX` per host: the wineserver socket is per host,
  the prefix on a shared home is not.
