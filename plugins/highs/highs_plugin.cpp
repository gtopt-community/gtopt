/**
 * @file      highs_plugin.cpp
 * @brief     Plugin entry point for HiGHS solver backend
 * @date      Sun Mar 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstring>

#include <HConfig.h>
#include <Highs.h>
#include <gtopt/solver_backend.hpp>

#include "highs_solver_backend.hpp"

// The HiGHS release gtopt pins (CMake GTOPT_HIGHS_PIN_VERSION, baked in by
// plugins/highs/CMakeLists.txt) and whether the plugin was built with
// -DGTOPT_HIGHS_ALLOW_UNPINNED=ON.  -1 = not pinned.
#ifndef GTOPT_HIGHS_PIN_MAJOR
#  define GTOPT_HIGHS_PIN_MAJOR -1
#endif
#ifndef GTOPT_HIGHS_PIN_MINOR
#  define GTOPT_HIGHS_PIN_MINOR -1
#endif
#ifndef GTOPT_HIGHS_PIN_PATCH
#  define GTOPT_HIGHS_PIN_PATCH -1
#endif
#ifndef GTOPT_HIGHS_ALLOW_UNPINNED_BUILD
#  define GTOPT_HIGHS_ALLOW_UNPINNED_BUILD 0
#endif

namespace
{

// NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays)
const char* const k_solver_names[] = {
    "highs",
    nullptr,
};

}  // namespace

extern "C"
{
int gtopt_plugin_abi_version()  // NOLINT
{
  return gtopt::k_solver_abi_version;
}

const char* gtopt_plugin_name()  // NOLINT
{
  return "highs";
}

const char* const* gtopt_solver_names()  // NOLINT
{
  return k_solver_names;  // NOLINT
}

gtopt::SolverBackend* gtopt_create_backend(  // NOLINT
    const char* solver_name)
{
  if (std::strcmp(solver_name, "highs") == 0) {
    return new gtopt::HighsSolverBackend();  // NOLINT
  }
  return nullptr;
}

// Release this thread's HiGHS task executor (joins its worker threads)
// while the process still runs.  On Windows the executor's destructor
// otherwise runs in libhighs' DLL detach, after ExitProcess has already
// terminated the workers, and waits for them forever (exit hang seen in
// CI: ExitProcess -> LdrShutdownProcess -> libhighs -> winpthread join).
// A later run() rebuilds the executor.
void gtopt_plugin_shutdown()  // NOLINT
{
  Highs::resetGlobalScheduler(/*blocking=*/true);
}

// Plugin-level infinity query (no instance allocated).  Shares the
// `kHighsInf = 1e+30` constant with `HighsSolverBackend::infinity()`.
// Solve interrupt (signal manager): remember the host's interrupt words;
// the backend checks them while an interruptible solve runs.
void gtopt_solver_set_interrupt_flag(int* word)  // NOLINT
{
  gtopt::plugin_interrupt_slot().store(word, std::memory_order_release);
}

double gtopt_solver_infinity(const char* solver_name)  // NOLINT
{
  if (std::strcmp(solver_name, "highs") == 0) {
    return gtopt::HighsSolverBackend::plugin_infinity();
  }
  return 0.0;
}

// Solver-library identity: HiGHS version from the headers this plugin was
// compiled with vs the libhighs actually loaded (SolverRegistry refuses a
// major.minor mismatch, e.g. ~/.local/lib/libhighs.so.1 from HiGHS 1.10
// shadowing the 1.16 the plugin was built against).  The bounded write
// (`out_size` is the HOST's sizeof) keeps a newer, larger
// SolverBuildInfo from ever overflowing the host's buffer.
int gtopt_solver_build_info(const char* solver_name,  // NOLINT
                            gtopt::SolverBuildInfo* out,
                            int out_size)
{
  if (std::strcmp(solver_name, "highs") != 0) {
    return 0;
  }
  return gtopt::versioned_pod_write(
      gtopt::SolverBuildInfo {
          .struct_version = gtopt::k_solver_build_info_version,
          .compiled_major = HIGHS_VERSION_MAJOR,
          .compiled_minor = HIGHS_VERSION_MINOR,
          .compiled_patch = HIGHS_VERSION_PATCH,
          .runtime_major = static_cast<int>(highsVersionMajor()),
          .runtime_minor = static_cast<int>(highsVersionMinor()),
          .runtime_patch = static_cast<int>(highsVersionPatch()),
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
          .library_anchor = reinterpret_cast<const void*>(&highsVersionMajor),
      },
      out,
      out_size);
}

// What libhighs says about its own build, for `gtopt --version` /
// `--solvers`: version, the gtopt fork (gtopt-community/HiGHS-dse) when it
// is one, its githash and whether HiPO is built in.  Informative only.
int gtopt_solver_library_detail(const char* solver_name,  // NOLINT
                                gtopt::SolverLibraryDetail* out,
                                int out_size)
{
  if (std::strcmp(solver_name, "highs") != 0) {
    return 0;
  }
  gtopt::SolverLibraryDetail detail {
      .struct_version = gtopt::k_solver_library_detail_version,
  };
  try {
    gtopt::copy_c_text(detail.description,
                       gtopt::HighsSolverBackend::plugin_library_description());
    gtopt::copy_c_text(detail.build,
                       gtopt::HighsSolverBackend::plugin_githash());
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // Informative only: never let a formatting failure cross the C ABI.
  }
  return gtopt::versioned_pod_write(detail, out, out_size);
}

// The HiGHS release this gtopt pins: SolverRegistry refuses the plugin
// when the libhighs loaded at runtime is another release (unless built
// with -DGTOPT_HIGHS_ALLOW_UNPINNED=ON or $GTOPT_HIGHS_ALLOW_UNPINNED=1).
int gtopt_solver_version_pin(const char* solver_name,  // NOLINT
                             gtopt::SolverVersionPin* out,
                             int out_size)
{
  if (std::strcmp(solver_name, "highs") != 0) {
    return 0;
  }
  return gtopt::versioned_pod_write(
      gtopt::SolverVersionPin {
          .struct_version = gtopt::k_solver_version_pin_version,
          .pinned_major = GTOPT_HIGHS_PIN_MAJOR,
          .pinned_minor = GTOPT_HIGHS_PIN_MINOR,
          .pinned_patch = GTOPT_HIGHS_PIN_PATCH,
          .allow_unpinned = GTOPT_HIGHS_ALLOW_UNPINNED_BUILD,
      },
      out,
      out_size);
}
}
