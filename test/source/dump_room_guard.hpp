// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      dump_room_guard.hpp
 * @brief     RAII: pin ample free disk for the SDDP failure / loop dumps
 * @date      2026-12-16
 *
 * `SddpDumpWriter` skips a dump when the dump volume is short of room
 * (`dump_disk_has_room`: below max(5 GiB, 5 %) free).  A test that reads
 * the dumps must not depend on the host's free disk (a 16 TB volume with
 * 3 % free skips them all), so it pins a large free figure through the
 * `sddp_dump_detail::set_disk_space_override` seam for its scope.
 */

#pragma once

#include <cstdint>
#include <optional>

#include <gtopt/sddp_failure_dump.hpp>

namespace gtopt::test
{

class DumpRoomGuard
{
public:
  DumpRoomGuard()
  {
    sddp_dump_detail::set_disk_space_override(fio::DiskSpace {
        .available_bytes = std::uint64_t {1} << 50U,
        .capacity_bytes = std::uint64_t {1} << 50U,
    });
  }
  DumpRoomGuard(const DumpRoomGuard&) = delete;
  DumpRoomGuard& operator=(const DumpRoomGuard&) = delete;
  DumpRoomGuard(DumpRoomGuard&&) = delete;
  DumpRoomGuard& operator=(DumpRoomGuard&&) = delete;
  ~DumpRoomGuard() { sddp_dump_detail::set_disk_space_override(std::nullopt); }
};

}  // namespace gtopt::test
