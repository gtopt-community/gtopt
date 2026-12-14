// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_build_info.cpp
 * @brief     Bounded plugin→host writes of the versioned identity PODs
 *            (audit 2026-12, P1): the plugin writes at most the host's
 *            sizeof, reports its own struct_version, and the host accepts
 *            only the layouts it knows
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <doctest/doctest.h>
#include <gtopt/solver_build_info.hpp>

using namespace gtopt;

namespace
{

/// A stand-in for a FUTURE gtopt's larger SolverBuildInfo (v2): the exact
/// scenario the bounded write protects against — a plugin built against
/// newer headers writing into a host that only knows v1.
struct SolverBuildInfoV2
{
  int struct_version {0};
  int compiled_major {-1};
  int compiled_minor {-1};
  int compiled_patch {-1};
  int runtime_major {-1};
  int runtime_minor {-1};
  int runtime_patch {-1};
  const void* library_anchor {nullptr};
  std::uint64_t new_field {0};  ///< v2 addition
};

constexpr SolverBuildInfoV2 k_v2_value {
    .struct_version = 2,
    .compiled_major = 1,
    .compiled_minor = 16,
    .compiled_patch = 0,
    .runtime_major = 1,
    .runtime_minor = 16,
    .runtime_patch = 0,
    .library_anchor = nullptr,
    .new_field = 0xDEADBEEF,
};

}  // namespace

TEST_CASE("versioned_pod_write: full-size host buffer")  // NOLINT
{
  SolverBuildInfo out {};
  const int rc = versioned_pod_write(
      SolverBuildInfo {
          .struct_version = k_solver_build_info_version,
          .compiled_major = 1,
          .compiled_minor = 16,
          .compiled_patch = 0,
          .runtime_major = 1,
          .runtime_minor = 16,
          .runtime_patch = 3,
          .library_anchor = nullptr,
      },
      &out,
      static_cast<int>(sizeof out));
  CHECK(rc == k_solver_build_info_version);
  CHECK(out.struct_version == k_solver_build_info_version);
  CHECK(out.compiled_major == 1);
  CHECK(out.compiled_minor == 16);
  CHECK(out.runtime_patch == 3);
}

TEST_CASE(
    "versioned_pod_write: newer larger struct into a v1 host buffer")  // NOLINT
{
  // The overflow the audit flagged: a v2 plugin writing into a v1-sized
  // host buffer.  The write must stop at out_size, the leading
  // struct_version must still land (the host needs it to refuse), and the
  // bytes beyond out_size must be untouched.
  std::array<std::uint8_t, sizeof(SolverBuildInfo) + 16> page {};
  page.fill(0xAB);  // canary fill

  const int rc = versioned_pod_write(
      k_v2_value, page.data(), static_cast<int>(sizeof(SolverBuildInfo)));
  // The plugin reports ITS version (2): the host sees an unknown layout
  // and refuses — it never reads the v2-only tail.
  CHECK(rc == 2);
  CHECK_FALSE(versioned_layout_known(rc, k_solver_build_info_version));
  // Exactly sizeof(SolverBuildInfo) bytes were written, no more.
  for (std::size_t i = sizeof(SolverBuildInfo); i < page.size(); ++i) {
    CHECK(page.at(i) == 0xAB);
  }
  // The v1 prefix the host does read is the v2 value's prefix (read back
  // the way a host does: a copy, no alignment assumption on the buffer).
  SolverBuildInfo host_view {};
  std::memcpy(&host_view, page.data(), sizeof host_view);
  CHECK(host_view.struct_version == 2);
  CHECK(host_view.compiled_major == 1);
  CHECK(host_view.compiled_minor == 16);
}

TEST_CASE(
    "versioned_pod_write: buffer too small for the version field")  // NOLINT
{
  // out_size < offsetof(struct_version)+sizeof(int): the plugin cannot
  // report anything — it must refuse and write NOTHING.
  std::array<std::uint8_t, 16> page {};
  page.fill(0xCD);
  const int rc = versioned_pod_write(k_v2_value, page.data(), 2);
  CHECK(rc == -1);
  for (const auto b : page) {
    CHECK(b == 0xCD);  // untouched
  }
}

TEST_CASE("versioned_pod_write: null or non-positive output")  // NOLINT
{
  SolverBuildInfo out {};
  CHECK(versioned_pod_write(k_v2_value, nullptr, 100) == 0);
  CHECK(versioned_pod_write(k_v2_value, &out, 0) == 0);
  CHECK(versioned_pod_write(k_v2_value, &out, -5) == 0);
  CHECK(out.struct_version == 0);  // never touched
}

TEST_CASE(
    "versioned_layout_known: the host accepts only known versions")  // NOLINT
{
  CHECK(versioned_layout_known(1, k_solver_build_info_version));
  CHECK(versioned_layout_known(k_solver_build_info_version,
                               k_solver_build_info_version));
  // Unknown solver / null out / too-small buffer: not a readable layout.
  CHECK_FALSE(versioned_layout_known(0, k_solver_build_info_version));
  CHECK_FALSE(versioned_layout_known(-1, k_solver_build_info_version));
  // A plugin built against newer headers: refused, not read.
  CHECK_FALSE(versioned_layout_known(k_solver_build_info_version + 1,
                                     k_solver_build_info_version));
  CHECK_FALSE(versioned_layout_known(99, k_solver_build_info_version));

  CHECK(versioned_layout_known(1, k_solver_version_pin_version));
  CHECK_FALSE(versioned_layout_known(k_solver_version_pin_version + 1,
                                     k_solver_version_pin_version));
}

TEST_CASE(
    "versioned_pod_write: the pin POD honours the same contract")  // NOLINT
{
  SolverVersionPin out {};
  const int rc = versioned_pod_write(
      SolverVersionPin {
          .struct_version = k_solver_version_pin_version,
          .pinned_major = 1,
          .pinned_minor = 16,
          .pinned_patch = 0,
          .allow_unpinned = 1,
      },
      &out,
      static_cast<int>(sizeof out));
  CHECK(rc == k_solver_version_pin_version);
  CHECK(out.pinned_major == 1);
  CHECK(out.allow_unpinned == 1);

  std::array<std::uint8_t, 16> page {};
  page.fill(0x77);
  CHECK(versioned_pod_write(SolverVersionPin {}, page.data(), 1) == -1);
  for (const auto b : page) {
    CHECK(b == 0x77);  // untouched
  }
}
