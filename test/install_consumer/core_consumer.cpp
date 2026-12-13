// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// Links gtopt::gtopt_core from an install prefix: the canonical JSON,
/// the AC power flow, a generated header (kappa_mode_default.hpp through
/// kappa_mode.hpp), the bundled daw / strong_type headers.
#include <complex>
#include <cstdio>

#include <gtopt/ac_power_flow.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/kappa_mode.hpp>

int main()
{
  using namespace gtopt;
  int failures = 0;
  if (!jcs::parse(R"({"b":1.5,"a":[true,null]})")) {
    std::fputs("jcs::parse\n", stderr);  // NOLINT
    ++failures;
  }
  acpf::Network net;
  net.slack = 0;
  net.s_load = {{0.0, 0.0}, {0.5, 0.1}};
  net.b_shunt = {0.0, 0.0};
  net.branches = {{.from = 0, .to = 1, .r = 0.01, .x = 0.1}};
  const auto res = acpf::solve(net);
  if (!res.converged) {
    std::fputs("acpf::solve\n", stderr);  // NOLINT
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}
