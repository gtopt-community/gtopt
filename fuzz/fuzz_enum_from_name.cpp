/**
 * @file      fuzz_enum_from_name.cpp
 * @brief     Fuzz the NamedEnum name parse/lookup used by every JSON enum
 * @date      Mon Dec 15 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `enum_from_name<E>` turns the fuel_carrier / option strings of the
 * planning JSON into enum values.  It must never crash on arbitrary
 * input, and every value it accepts must be a real enumerator that
 * round-trips through `enum_name` (a parse that invents values would
 * silently miswire a case — the fuel-oil fuel_schedule incident).
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <string_view>

#include <gtopt/capacity_profile.hpp>
#include <gtopt/carrier.hpp>
#include <gtopt/cycle_close.hpp>
#include <gtopt/datacenter_priority.hpp>
#include <gtopt/enum_option.hpp>

#include "fuzz_common.hpp"

namespace
{

template<typename E>
void fuzz_one_enum(std::string_view input)
{
  if (const auto v = gtopt::enum_from_name<E>(input)) {
    // Whatever parses must be a real enumerator with a canonical name.
    if (gtopt::enum_name(*v) == "unknown") {
      __builtin_abort();
    }
  }
}

template<typename E>
void fuzz_enum_family(std::string_view input)
{
  fuzz_one_enum<E>(input);
  // Near-miss probes around every known name: truncations, case flips,
  // junk prefix/suffix — the classic parser edge cases.
  for (const auto& e : gtopt::enum_entries(E {})) {
    const std::string n {e.name};
    fuzz_one_enum<E>(n.substr(0, n.size() / 2));
    std::string flipped = n.empty() ? n : n;
    if (!flipped.empty()) {
      flipped.front() = flipped.front() ^ 0x20;
      fuzz_one_enum<E>(flipped);
    }
    fuzz_one_enum<E>(std::string {input} + n);
    fuzz_one_enum<E>(n + std::string {input});
  }
  // Round-trip invariant: every canonical name parses back to itself.
  for (const auto& e : gtopt::enum_entries(E {})) {
    const auto back = gtopt::enum_from_name<E>(gtopt::enum_name(e.value));
    if (!back || *back != e.value) {
      __builtin_abort();
    }
  }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/)
{
  gtopt::fuzz::quiet_logging();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size)
{
  const std::string input(reinterpret_cast<const char*>(data),
                          std::min(size, std::size_t {64}));
  try {
    fuzz_enum_family<gtopt::Carrier>(input);
    fuzz_enum_family<gtopt::ProfileOwnerKind>(input);
    fuzz_enum_family<gtopt::CycleClose>(input);
    fuzz_enum_family<gtopt::DataCenterPriority>(input);
  } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
  }
  return 0;
}
