// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_unavailable.cpp
 * @brief     "Solver unavailable on this host" probe outcome + GPU probe.
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A solver that cannot run on this host (cuOpt with no NVIDIA GPU) throws
 * `SolverUnavailableError`; the validation probe classifies it as the
 * definitive `solver_probe::unavailable` (exit code 5, no retry), like a
 * missing license.  The CUDA GPU probe of the cuOpt plugin is tested
 * through an injected loader, so the no-library / cuInit-failure /
 * zero-device paths run on any host.
 */

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cuda_gpu_probe.hpp>
#include <gtopt/exit_code.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/solver_unavailable_error.hpp>

using namespace gtopt;

namespace
{

// ---- fake CUDA driver ------------------------------------------------------
// The fake entry points are plain C function pointers (no captures), so
// their state lives in file-local globals.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)

int g_init_rc = 0;
int g_count_rc = 0;
int g_device_count = 1;
bool g_has_error_name = true;
bool g_has_count_symbol = true;

int fake_cu_init(unsigned int /*flags*/)
{
  return g_init_rc;
}

int fake_cu_device_get_count(int* count)
{
  *count = g_device_count;
  return g_count_rc;
}

int fake_cu_get_error_name(int rc, const char** name)
{
  *name = rc == 100 ? "CUDA_ERROR_NO_DEVICE" : "CUDA_ERROR_UNKNOWN";
  return 0;
}

int g_fake_lib = 0;

// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void* fake_open(const char* /*name*/)
{
  return &g_fake_lib;
}

void* missing_open(const char* /*name*/)
{
  return nullptr;
}

// NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
void* fake_symbol(void* /*handle*/, const char* symbol)
{
  const std::string_view s {symbol};
  if (s == "cuInit") {
    return reinterpret_cast<void*>(&fake_cu_init);
  }
  if (s == "cuDeviceGetCount" && g_has_count_symbol) {
    return reinterpret_cast<void*>(&fake_cu_device_get_count);
  }
  if (s == "cuGetErrorName" && g_has_error_name) {
    return reinterpret_cast<void*>(&fake_cu_get_error_name);
  }
  return nullptr;
}
// NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)

void reset_fake_driver()
{
  g_init_rc = 0;
  g_count_rc = 0;
  g_device_count = 1;
  g_has_error_name = true;
  g_has_count_symbol = true;
}

constexpr CudaDriverLoader fake_loader {
    .open = &fake_open,
    .symbol = &fake_symbol,
};

}  // namespace

TEST_CASE("probe_cuda_gpu - injected driver loader")  // NOLINT
{
  reset_fake_driver();

  SUBCASE("a GPU is present: no reason, the backend proceeds unchanged")
  {
    CHECK_FALSE(probe_cuda_gpu(fake_loader).has_value());
  }

  SUBCASE("no driver library")
  {
    const CudaDriverLoader none {
        .open = &missing_open,
        .symbol = &fake_symbol,
    };
    const auto why = probe_cuda_gpu(none);
    REQUIRE(why.has_value());
    CHECK(why.value_or("") == "CUDA driver libcuda.so.1 not found");
    CHECK(no_gpu_message(why.value_or(""))
          == "cuOpt: no NVIDIA GPU available on this host (CUDA driver "
             "libcuda.so.1 not found)");
  }

  SUBCASE("a loader without entry points counts as no driver")
  {
    CHECK(probe_cuda_gpu(CudaDriverLoader {}).value_or("")
          == "CUDA driver libcuda.so.1 not found");
  }

  SUBCASE("cuInit fails: the code and its name are reported")
  {
    g_init_rc = 100;
    CHECK(probe_cuda_gpu(fake_loader).value_or("")
          == "cuInit failed: 100 (CUDA_ERROR_NO_DEVICE)");
    g_has_error_name = false;
    CHECK(probe_cuda_gpu(fake_loader).value_or("") == "cuInit failed: 100");
  }

  SUBCASE("zero CUDA devices")
  {
    g_device_count = 0;
    const auto why = probe_cuda_gpu(fake_loader).value_or("");
    CHECK(why == "0 CUDA devices");
    CHECK(no_gpu_message(why)
          == "cuOpt: no NVIDIA GPU available on this host (0 CUDA devices)");
  }

  SUBCASE("cuDeviceGetCount fails")
  {
    g_count_rc = 999;
    CHECK(probe_cuda_gpu(fake_loader).value_or("")
          == "cuDeviceGetCount failed: 999 (CUDA_ERROR_UNKNOWN)");
  }

  SUBCASE("driver without cuDeviceGetCount")
  {
    g_has_count_symbol = false;
    CHECK(probe_cuda_gpu(fake_loader).value_or("").contains("lacks"));
  }

  reset_fake_driver();
}

TEST_CASE("solver_probe - unavailable is its own definitive outcome")  // NOLINT
{
  const std::string no_gpu =
      "cuOpt: no NVIDIA GPU available on this host (0 CUDA devices)";

  SUBCASE("classification: by type, not by message")
  {
    CHECK(solver_probe::classify_exception(SolverUnavailableError {no_gpu})
          == solver_probe::unavailable);
    // The same text in a plain runtime_error is NOT the unavailable outcome.
    CHECK(solver_probe::classify_exception(std::runtime_error {no_gpu})
          == solver_probe::failed);
    CHECK(solver_probe::classify_exception(
              std::runtime_error {"Gurobi: no license file found."})
          == solver_probe::license);
    CHECK(solver_probe::classify_exception(std::runtime_error {"boom"})
          == solver_probe::failed);
  }

  SUBCASE("log_and_throw_unavailable throws the typed error")
  {
    CHECK_THROWS_AS(log_and_throw_unavailable(no_gpu), SolverUnavailableError);
  }

  SUBCASE("exit codes stay stable")
  {
    CHECK(solver_probe::ok == 0);
    CHECK(solver_probe::license == 3);
    CHECK(solver_probe::unavailable == 5);
  }

  SUBCASE("description")
  {
    CHECK(solver_probe::describe_code(solver_probe::unavailable, no_gpu)
          == "unavailable on this host (exit code 5): " + no_gpu);
    CHECK(solver_probe::describe_code(solver_probe::unavailable, "")
          == "unavailable on this host (exit code 5)");
    CHECK(solver_probe::describe_code(solver_probe::license, "x")
          == "license unavailable (exit code 3): x");
    CHECK(solver_probe::describe_code(solver_probe::not_optimal, "")
          == "test LP not proven optimal (exit code 2)");
    CHECK(solver_probe::describe_code(42, "") == "probe failed (exit code 42)");
    CHECK(solver_probe::describe_code(solver_probe::unavailable, no_gpu)
              .contains(k_solver_unavailable_marker));
  }

  SUBCASE("retry: definitive outcomes are not retried")
  {
    CHECK_FALSE(solver_probe::code_retryable(solver_probe::ok));
    CHECK_FALSE(solver_probe::code_retryable(solver_probe::license));
    CHECK_FALSE(solver_probe::code_retryable(solver_probe::orphan));
    CHECK_FALSE(solver_probe::code_retryable(solver_probe::unavailable));
    CHECK(solver_probe::code_retryable(solver_probe::failed));
    CHECK(solver_probe::code_retryable(solver_probe::not_optimal));
    CHECK(solver_probe::code_retryable(std::nullopt));
  }
}

TEST_CASE("env_solver_must_fail - solver unavailable on this host")  // NOLINT
{
  const std::vector<std::string> no_gpu {
      "Solver 'cuopt' removed: failed subprocess validation (unavailable on "
      "this host (exit code 5): cuOpt: no NVIDIA GPU available on this host "
      "(CUDA driver libcuda.so.1 not found))",
  };
  // GTOPT_SOLVER=cuopt on a GPU-less host fails, like --solver cuopt.
  CHECK(env_solver_must_fail("cuopt", no_gpu, /*fallback_on_refused=*/false));
  // Another solver is not concerned.
  CHECK_FALSE(env_solver_must_fail("highs", no_gpu, false));
  // $GTOPT_SOLVER_FALLBACK_ON_REFUSED=1 keeps the old fall-back behaviour.
  CHECK_FALSE(
      env_solver_must_fail("cuopt", no_gpu, /*fallback_on_refused=*/true));
}

TEST_CASE("env_solver_must_fail - licensed solver without a license")  // NOLINT
{
  const std::vector<std::string> no_license {
      "Solver 'gurobi' removed: failed subprocess validation (license "
      "unavailable (exit code 3): Gurobi: no license file found. Set "
      "GRB_LICENSE_FILE or place gurobi.lic under $GUROBI_HOME or $HOME.)",
  };
  // The load error carries the marker written by describe_code.
  CHECK(solver_probe::describe_code(solver_probe::license, "x")
            .contains(k_solver_license_marker));
  // GTOPT_SOLVER=gurobi without a license fails, like --solver gurobi.
  CHECK(env_solver_must_fail(
      "gurobi", no_license, /*fallback_on_refused=*/false));
  CHECK_FALSE(env_solver_must_fail("highs", no_license, false));
  // $GTOPT_SOLVER_FALLBACK_ON_REFUSED=1 keeps the old fall-back behaviour.
  CHECK_FALSE(
      env_solver_must_fail("gurobi", no_license, /*fallback_on_refused=*/true));
}

TEST_CASE(
    "classify_error_exit_code - solver unavailable / unlicensed")  // NOLINT
{
  //: every "cannot run here" case gets the same exit code
  // (2, environment / configuration), whatever the reason's own wording.
  // The texts are those `solver_unavailable_message` prints for a solver
  // the probe dropped.
  const auto removed =
      [](std::string_view solver, int code, std::string_view why)
  {
    return std::string {"Solver '"} + std::string {solver}
    + "' not available.\n  Solver '" + std::string {solver}
    + "' removed: failed subprocess validation ("
        + solver_probe::describe_code(code, why)
        + ")\nAvailable solvers: cplex, highs";
  };
  const auto cuopt = [&](std::string_view reason)
  {
    return removed("cuopt",
                   solver_probe::unavailable,
                   no_gpu_message(std::string {reason}));
  };

  SUBCASE("cuOpt: no driver library")
  {
    CHECK(classify_error_exit_code(cuopt("CUDA driver libcuda.so.1 not found"))
          == exit_code::input_error);
  }
  SUBCASE("cuOpt: cuInit failed")
  {
    CHECK(classify_error_exit_code(
              cuopt("cuInit failed: 100 (CUDA_ERROR_NO_DEVICE)"))
          == exit_code::input_error);
  }
  SUBCASE("cuOpt: zero devices")
  {
    CHECK(classify_error_exit_code(cuopt("0 CUDA devices"))
          == exit_code::input_error);
  }
  SUBCASE("licensed solver without a license")
  {
    CHECK(classify_error_exit_code(removed(
              "gurobi",
              solver_probe::license,
              "Gurobi: no license file found. Set GRB_LICENSE_FILE or place "
              "gurobi.lic under $GUROBI_HOME or $HOME."))
          == exit_code::input_error);
  }
  SUBCASE("the fixed code is 2")
  {
    CHECK(exit_code::input_error == 2);
  }
  SUBCASE("an ordinary probe failure stays an internal error")
  {
    CHECK(classify_error_exit_code(removed("highs", 2, ""))
          == exit_code::internal_error);
  }
}
