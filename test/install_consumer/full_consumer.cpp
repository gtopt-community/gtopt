// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// Links gtopt::gtopt (and through it gtopt::gtopt_core) from an install
/// prefix: the planning JSON round trip.
#include <cstdio>

#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning.hpp>

int main()
{
  const gtopt::Planning planning {};
  if (gtopt::planning_to_json_string(planning).empty()) {
    std::fputs("planning_to_json_string\n", stderr);  // NOLINT
    return 1;
  }
  return 0;
}
