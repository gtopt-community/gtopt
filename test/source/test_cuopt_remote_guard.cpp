// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_remote_guard.cpp
 * @brief     cuOpt remote-execution guard (CUOPT_REMOTE_HOST / _PORT).
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * cuOpt >= 26.08 sends the whole problem to a gRPC server when
 * CUOPT_REMOTE_HOST / CUOPT_REMOTE_PORT are set (verified on 26.08.00:
 * "Using remote GPU backend" and an HTTP/2 connection to the given port,
 * even on a GPU-less host).  The cuOpt plugin refuses that unless
 * GTOPT_CUOPT_ALLOW_REMOTE=1.  The policy is tested through an injected
 * environment lookup, so it runs on any host without cuOpt.
 */

#include <map>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/cuopt_remote_guard.hpp>

using namespace gtopt;

namespace
{

// The lookup is a plain function pointer: its state is file-local.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::map<std::string, std::string> g_env;

const char* fake_env(const char* name)
{
  const auto it = g_env.find(name);
  return it != g_env.end() ? it->second.c_str() : nullptr;
}

}  // namespace

TEST_CASE("cuOpt remote guard - environment policy")  // NOLINT
{
  g_env.clear();

  SUBCASE("no remote variable: local execution")
  {
    const auto c = check_cuopt_remote_env(&fake_env);
    CHECK(c.verdict == CuOptRemoteVerdict::local);
    CHECK(c.message.empty());
  }

  SUBCASE("empty values count as unset")
  {
    g_env = {
        {"CUOPT_REMOTE_HOST", ""},
        {"CUOPT_REMOTE_PORT", ""},
    };
    CHECK(check_cuopt_remote_env(&fake_env).verdict
          == CuOptRemoteVerdict::local);
  }

  SUBCASE("host set without opt-in: refused, names host and plaintext")
  {
    g_env = {
        {"CUOPT_REMOTE_HOST", "10.0.0.9"},
        {"CUOPT_REMOTE_PORT", "5001"},
    };
    const auto c = check_cuopt_remote_env(&fake_env);
    CHECK(c.verdict == CuOptRemoteVerdict::refused);
    CHECK(c.message.contains("CUOPT_REMOTE_HOST=10.0.0.9"));
    CHECK(c.message.contains("CUOPT_REMOTE_PORT=5001"));
    CHECK(c.message.contains("plaintext"));
    CHECK(c.message.contains(k_cuopt_allow_remote_env));
  }

  SUBCASE("port alone is refused too")
  {
    g_env = {
        {"CUOPT_REMOTE_PORT", "5001"},
    };
    CHECK(check_cuopt_remote_env(&fake_env).verdict
          == CuOptRemoteVerdict::refused);
  }

  SUBCASE("opt-in must be exactly 1")
  {
    g_env = {
        {"CUOPT_REMOTE_HOST", "h"},
        {"GTOPT_CUOPT_ALLOW_REMOTE", "yes"},
    };
    CHECK(check_cuopt_remote_env(&fake_env).verdict
          == CuOptRemoteVerdict::refused);
    g_env["GTOPT_CUOPT_ALLOW_REMOTE"] = "0";
    CHECK(check_cuopt_remote_env(&fake_env).verdict
          == CuOptRemoteVerdict::refused);
  }

  SUBCASE("explicit opt-in: allowed with a warning text, TLS reported")
  {
    g_env = {
        {"CUOPT_REMOTE_HOST", "h"},
        {"CUOPT_REMOTE_PORT", "1"},
        {"CUOPT_TLS_ENABLED", "1"},
        {"GTOPT_CUOPT_ALLOW_REMOTE", "1"},
    };
    const auto c = check_cuopt_remote_env(&fake_env);
    CHECK(c.verdict == CuOptRemoteVerdict::allowed);
    CHECK(c.message.contains("over TLS"));
  }

  SUBCASE("a null lookup means an empty environment")
  {
    CHECK(check_cuopt_remote_env(nullptr).verdict == CuOptRemoteVerdict::local);
  }

  g_env.clear();
}
