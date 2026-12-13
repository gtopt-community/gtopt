/**
 * @file      cuopt_remote_guard.hpp
 * @brief     Refuse cuOpt's environment-driven remote (gRPC) execution.
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt's C library (>= 26.08) embeds a gRPC client: when
 * `CUOPT_REMOTE_HOST` and `CUOPT_REMOTE_PORT` are set in the environment,
 * `cuOptSolve` ships the whole optimization problem (matrix, bounds,
 * costs, names) to that server and reads the solution back from it --
 * plaintext HTTP/2 unless `CUOPT_TLS_ENABLED` is also set, and even on a
 * host without a GPU ("Using remote GPU backend").  For gtopt that is an
 * environment-controlled exfiltration of the case data and an injection
 * point for foreign solutions, the opposite of the closed-by-default rule
 * (docs/security.md).
 *
 * The cuOpt plugin therefore refuses to create a backend while either
 * variable is set, with a `SolverUnavailableError` (the validation probe
 * drops the solver without a retry).  `GTOPT_CUOPT_ALLOW_REMOTE=1` is the
 * explicit, manual opt-in; the plugin then warns on every process.
 *
 * Header-only and free of cuOpt headers, with an injectable environment
 * lookup, so the policy is unit-tested on any host.
 */

#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>

namespace gtopt
{

/// Environment variables that turn cuOpt's local solve into a remote one.
inline constexpr auto k_cuopt_remote_env = std::to_array<const char*>({
    "CUOPT_REMOTE_HOST",
    "CUOPT_REMOTE_PORT",
});

/// Explicit opt-in to cuOpt remote execution (value must be exactly "1").
inline constexpr const char* k_cuopt_allow_remote_env =
    "GTOPT_CUOPT_ALLOW_REMOTE";

/// Environment lookup: `getenv`-shaped, injectable for tests.
using cuopt_env_lookup_fn = const char* (*)(const char*);

/// The process environment.
[[nodiscard]] inline const char* cuopt_process_env(const char* name) noexcept
{
  return std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
}

/// Outcome of @ref check_cuopt_remote_env.
enum class CuOptRemoteVerdict : std::uint8_t
{
  local,  ///< no remote variable set: cuOpt solves on the local GPU
  allowed,  ///< remote variables set and explicitly allowed: warn
  refused,  ///< remote variables set without the opt-in: refuse
};

struct CuOptRemoteCheck
{
  CuOptRemoteVerdict verdict {CuOptRemoteVerdict::local};
  /// Refusal or warning text; empty for `local`.
  std::string message {};
};

/// Decide whether cuOpt may run with the current environment.
[[nodiscard]] inline CuOptRemoteCheck check_cuopt_remote_env(
    cuopt_env_lookup_fn lookup = &cuopt_process_env)
{
  const auto value = [&](const char* name) -> std::string_view
  {
    const char* v = lookup != nullptr ? lookup(name) : nullptr;
    return v != nullptr ? std::string_view {v} : std::string_view {};
  };

  std::string set_vars;
  for (const char* name : k_cuopt_remote_env) {
    if (const auto v = value(name); !v.empty()) {
      if (!set_vars.empty()) {
        set_vars += ", ";
      }
      set_vars += std::format("{}={}", name, v);
    }
  }
  if (set_vars.empty()) {
    return {};
  }

  const bool tls =
      !value("CUOPT_TLS_ENABLED").empty() && value("CUOPT_TLS_ENABLED") != "0";
  const auto transport =
      tls ? std::string_view {"over TLS"} : std::string_view {"in plaintext"};

  if (value(k_cuopt_allow_remote_env) == "1") {
    return {
        .verdict = CuOptRemoteVerdict::allowed,
        .message = std::format(
            "cuOpt: remote execution enabled by {} and {}=1: every LP / MIP "
            "is sent to that server {}",
            set_vars,
            k_cuopt_allow_remote_env,
            transport),
    };
  }
  return {
      .verdict = CuOptRemoteVerdict::refused,
      .message = std::format(
          "cuOpt: refusing remote execution ({} is set): cuOpt would send "
          "the whole problem to that server {} instead of solving on the "
          "local GPU.  Unset it, or set {}=1 to allow remote solves "
          "explicitly",
          set_vars,
          transport,
          k_cuopt_allow_remote_env),
  };
}

}  // namespace gtopt
