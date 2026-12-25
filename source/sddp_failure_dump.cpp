/**
 * @file      sddp_failure_dump.cpp
 * @brief     SDDP debug dumps of failed apertures and infeasibility loops
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/json/json_sddp_failure_dump.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/sddp_failure_dump.hpp>

namespace gtopt
{

namespace
{

namespace fs = std::filesystem;

/// Size of @p p, 0 when unknown.
[[nodiscard]] std::uint64_t sfd_file_size(const fs::path& p) noexcept
{
  std::error_code ec;
  const auto n = fs::file_size(p, ec);
  return ec ? 0 : static_cast<std::uint64_t>(n);
}

/// Bytes of every regular file below @p dir.
[[nodiscard]] std::uint64_t sfd_dir_size(const fs::path& dir) noexcept
{
  std::uint64_t total = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it {dir, ec}, end; !ec && it != end;
       it.increment(ec))
  {
    if (it->is_regular_file(ec)) {
      total += sfd_file_size(it->path());
    }
  }
  return total;
}

/// Remove the dump directory @p dir (its files through the file layer).
void sfd_remove_dump(const fs::path& dir) noexcept
{
  try {
    std::error_code ec;
    for (fs::directory_iterator it {dir, ec}, end; !ec && it != end;
         it.increment(ec))
    {
      if (const auto r = fio::remove_file(it->path()); !r) {
        SPDLOG_WARN("SDDP dump: {}", r.error().message());
      }
    }
    fs::remove(dir, ec);
  } catch (...) {  // NOLINT(bugprone-empty-catch)
    // Best effort: a dump that cannot be evicted only costs disk.
  }
}

}  // namespace

std::string to_json_text(const ApertureFailureRecord& r)
{
  return gtopt::to_json_text(r, "SDDP aperture failure dump");
}

std::string to_json_text(const InfeasibilityLoopRecord& r)
{
  return gtopt::to_json_text(r, "SDDP infeasibility loop dump");
}

std::string to_json_text(const LoopSourceCuts& r)
{
  return gtopt::to_json_text(r, "SDDP loop source cuts");
}

namespace
{
std::mutex
    g_sfd_space_mutex;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
std::optional<fio::DiskSpace>
    g_sfd_space_override;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
}  // namespace

void sddp_dump_detail::set_disk_space_override(
    std::optional<fio::DiskSpace> space) noexcept
{
  const std::scoped_lock lock {g_sfd_space_mutex};
  g_sfd_space_override = space;
}

bool dump_disk_has_room(const fs::path& dir)
{
  std::optional<fio::DiskSpace> space;
  {
    const std::scoped_lock lock {g_sfd_space_mutex};
    space = g_sfd_space_override;
  }
  if (!space) {
    auto probe = dir;
    std::error_code ec;
    while (!probe.empty() && !fs::exists(probe, ec)) {
      probe = probe.parent_path();
    }
    auto real = fio::disk_space(probe.empty() ? fs::path {"."} : probe);
    if (!real) {
      return true;  // no figure (some FUSE mounts): do not block the dump
    }
    space = *real;
  }
  if (!dump_space_ok(*space)) {
    SPDLOG_WARN(
        "SDDP dump skipped: only {} MiB free on the volume of {} (needs "
        "max(5 GiB, 5 %) of {} MiB)",
        space->available_bytes >> 20U,
        dir.string(),
        space->capacity_bytes >> 20U);
    return false;
  }
  return true;
}

void SddpDumpWriter::configure(SddpDumpConfig config)
{
  m_config_ = std::move(config);
  m_aperture_claimed_.store(0);
  m_aperture_cut_claimed_.store(0);
  m_aperture_written_.store(0);
  m_aperture_cap_warned_.store(false);
  m_aperture_cut_cap_warned_.store(false);
  m_loop_claimed_.store(0);
  m_loop_written_.store(0);
  m_loop_bytes_.store(0);
  m_loop_cap_warned_.store(false);
  const std::scoped_lock lock {m_loop_mutex_};
  m_loops_.clear();
}

bool SddpDumpWriter::wants_aperture_dump(bool no_valid_cut,
                                         bool timed_out) const noexcept
{
  if (m_config_.log_directory.empty()) {
    return false;
  }
  switch (m_config_.aperture_mode) {
    case ApertureFailureDump::none:
      return false;
    case ApertureFailureDump::no_cut:
      return no_valid_cut;
    case ApertureFailureDump::all:
      return true;
    case ApertureFailureDump::timed_out:
      return timed_out;
  }
  return false;
}

std::optional<fs::path> SddpDumpWriter::dump_aperture_failure(
    const LinearInterface& li, ApertureFailureRecord record) noexcept
{
  try {
    if (confidential_mode_active()) {
      return std::nullopt;  // no model file in confidential mode
    }
    // Apertures that left no valid cut (dropped) and proven-infeasible
    // apertures that were cut (`all` only) have separate caps, so the
    // cut ones of the first iterations never use up the budget of the
    // dropped ones.
    const bool no_valid_cut = record.kind != "infeasible";
    auto& claimed =
        no_valid_cut ? m_aperture_claimed_ : m_aperture_cut_claimed_;
    auto& warned =
        no_valid_cut ? m_aperture_cap_warned_ : m_aperture_cut_cap_warned_;
    const int slot = claimed.fetch_add(1);
    if (slot >= m_config_.max_dumps) {
      if (!warned.exchange(true)) {
        SPDLOG_WARN(
            "SDDP Aperture: aperture_failure_dump_max = {} reached for {} "
            "apertures; later ones are not dumped",
            m_config_.max_dumps,
            no_valid_cut ? "dropped (no valid cut)" : "cut infeasible");
      }
      return std::nullopt;
    }
    const auto dir = m_config_.log_directory / "aperture_failures";
    if (auto d = fio::ensure_dir(dir); !d) {
      SPDLOG_WARN("SDDP Aperture: failure dump skipped: {}",
                  d.error().message());
      return std::nullopt;
    }
    if (!dump_disk_has_room(dir)) {
      return std::nullopt;
    }
    const auto stem = dir
        / std::format("i{}_s{}_p{}_a{}",
                      record.iteration,
                      record.scene,
                      record.phase,
                      record.aperture);
    auto lp = li.write_lp(stem.string());
    if (!lp) {
      SPDLOG_WARN("SDDP Aperture [i{} s{} p{} a{}]: failure dump failed: {}",
                  record.iteration,
                  record.scene,
                  record.phase,
                  record.aperture,
                  lp.error().message);
      return std::nullopt;
    }
    record.lp_file = fs::path(*lp).filename().string();
    auto side = stem;
    side += ".json";
    if (auto w =
            fio::write_atomic(side, to_json_text(record), fio::FileClass::bulk);
        !w)
    {
      SPDLOG_WARN("SDDP Aperture: failure dump sidecar: {}",
                  w.error().message());
    }
    m_aperture_written_.fetch_add(1);
    SPDLOG_INFO("SDDP Aperture [i{} s{} p{} a{}]: {} — LP saved to {}",
                record.iteration,
                record.scene,
                record.phase,
                record.aperture,
                record.kind,
                *lp);
    return fs::path {*lp};
  } catch (const std::exception& e) {
    try {
      SPDLOG_WARN("SDDP Aperture: failure dump failed: {}", e.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
  return std::nullopt;
}

int SddpDumpWriter::loop_threshold(int m) const noexcept
{
  if (m_config_.loop_after == 0 || m_config_.log_directory.empty()) {
    return 0;
  }
  if (m_config_.loop_after > 0) {
    return m_config_.loop_after;
  }
  const auto t = std::ceil(m_config_.loop_factor * static_cast<double>(m));
  return std::max(1, static_cast<int>(t));
}

std::optional<int> SddpDumpWriter::loop_event(std::string_view pass,
                                              int /*iteration*/,
                                              int scene,
                                              int phase,
                                              int aperture,
                                              int state_dimension)
{
  const int threshold = loop_threshold(state_dimension);
  if (threshold <= 0) {
    return std::nullopt;
  }
  int count = 0;
  {
    const std::scoped_lock lock {m_loop_mutex_};
    count =
        ++m_loops_[LoopKey {std::string {pass}, scene, phase, aperture}].count;
  }
  if (count % threshold != 0) {
    return std::nullopt;
  }
  return count;
}

namespace
{

/// The one WARNING of a due infeasibility-loop dump.
void sfd_log_loop(const InfeasibilityLoopRecord& r, std::string_view outcome)
{
  SPDLOG_WARN(
      "SDDP {} [i{} s{} p{}{}]: {} infeasibilities >= threshold {} (M={} "
      "state variables); feasibility cuts are not removing the state; {}",
      r.pass == "forward" ? "Forward" : "Aperture",
      r.iteration,
      r.scene,
      r.phase,
      r.aperture >= 0 ? std::format(" a{}", r.aperture) : std::string {},
      r.count,
      r.threshold,
      r.state_dimension,
      outcome);
}

}  // namespace

std::optional<fs::path> SddpDumpWriter::dump_loop(
    InfeasibilityLoopRecord record, const LoopDumpContent& content) noexcept
{
  try {
    if (confidential_mode_active()) {
      sfd_log_loop(record, "dump not written (confidential mode)");
      return std::nullopt;
    }
    if (content.li == nullptr) {
      sfd_log_loop(record, "dump not written (no LP)");
      return std::nullopt;
    }
    const auto over_cap = [&]
    {
      return m_loop_claimed_.load() >= m_config_.max_dumps
          || m_loop_bytes_.load() >= m_config_.loop_max_bytes;
    };
    if (over_cap()) {
      sfd_log_loop(record, "dump not written (dump cap reached)");
      if (!m_loop_cap_warned_.exchange(true)) {
        SPDLOG_WARN(
            "SDDP: infeasibility-loop dump cap reached ({} dumps / {} MiB); "
            "loops are still counted and logged, not written",
            m_config_.max_dumps,
            m_config_.loop_max_bytes >> 20U);
      }
      return std::nullopt;
    }
    m_loop_claimed_.fetch_add(1);
    const auto key_name = record.aperture >= 0
        ? std::format("{}_s{}_p{}_a{}",
                      record.pass,
                      record.scene,
                      record.phase,
                      record.aperture)
        : std::format("{}_s{}_p{}", record.pass, record.scene, record.phase);
    auto dir = m_config_.log_directory / "infeasibility_loops" / key_name
        / std::format("n{}_i{}", record.count, record.iteration);
    if (auto d = fio::ensure_dir(dir); !d) {
      sfd_log_loop(record,
                   std::format("dump not written ({})", d.error().message()));
      return std::nullopt;
    }
    if (!dump_disk_has_room(dir)) {
      sfd_remove_dump(dir);
      sfd_log_loop(record, "dump not written (low disk space)");
      return std::nullopt;
    }
    auto lp = content.li->write_lp((dir / "lp").string());
    if (!lp) {
      SPDLOG_WARN("SDDP: infeasibility-loop dump of {}: {}",
                  key_name,
                  lp.error().message);
    } else {
      record.lp_file = fs::path(*lp).filename().string();
    }
    if (m_config_.loop_iis) {
      if (auto conflict = content.li->diagnose_infeasibility(/*max_items=*/200);
          conflict)
      {
        record.conflict = std::move(*conflict);
      }
    }
    record.trial_state = content.trial_state;
    record.feasibility_cuts = content.feasibility_cuts;
    record.violated_cuts = static_cast<int>(std::ranges::count_if(
        record.feasibility_cuts, [](const auto& c) { return c.violated; }));
    if (auto w = fio::write_atomic(
            dir / "dump.json", to_json_text(record), fio::FileClass::bulk);
        !w)
    {
      SPDLOG_WARN("SDDP: infeasibility-loop dump sidecar: {}",
                  w.error().message());
    }
    m_loop_bytes_.fetch_add(sfd_dir_size(dir));
    m_loop_written_.fetch_add(1);

    // Ring per key: the first dump plus the latest K-1.
    std::vector<fs::path> evict;
    {
      const std::scoped_lock lock {m_loop_mutex_};
      auto& st = m_loops_[LoopKey {
          record.pass, record.scene, record.phase, record.aperture}];
      if (!st.first) {
        st.first = dir;
      } else {
        st.recent.push_back(dir);
        const auto keep_recent =
            static_cast<std::size_t>(std::max(0, m_config_.loop_keep - 1));
        while (st.recent.size() > keep_recent) {
          evict.push_back(st.recent.front());
          st.recent.pop_front();
        }
      }
    }
    for (const auto& old : evict) {
      sfd_remove_dump(old);
    }
    sfd_log_loop(record, std::format("dump in {}", dir.string()));
    return dir;
  } catch (const std::exception& e) {
    try {
      SPDLOG_WARN("SDDP: infeasibility-loop dump failed: {}", e.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
  return std::nullopt;
}

void SddpDumpWriter::add_source_elastic(
    const fs::path& dir,
    LinearInterface& elastic,
    std::vector<LoopFeasibilityCut> cuts) noexcept
{
  try {
    if (confidential_mode_active()) {
      return;
    }
    if (m_loop_bytes_.load() >= m_config_.loop_max_bytes) {
      SPDLOG_WARN("SDDP: source elastic LP of {} not written (dump size cap)",
                  dir.string());
      return;
    }
    const auto before = sfd_dir_size(dir);
    LoopSourceCuts side {.cuts = std::move(cuts)};
    if (auto lp = elastic.write_lp((dir / "elastic").string()); lp) {
      side.elastic_lp_file = fs::path(*lp).filename().string();
    } else {
      SPDLOG_WARN("SDDP: source elastic LP of {}: {}",
                  dir.string(),
                  lp.error().message);
    }
    if (auto w = fio::write_atomic(
            dir / "cuts.json", to_json_text(side), fio::FileClass::bulk);
        !w)
    {
      SPDLOG_WARN(
          "SDDP: source cut rows of {}: {}", dir.string(), w.error().message());
    }
    const auto after = sfd_dir_size(dir);
    m_loop_bytes_.fetch_add(after > before ? after - before : 0);
  } catch (const std::exception& e) {
    try {
      SPDLOG_WARN("SDDP: source elastic dump failed: {}", e.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
}

}  // namespace gtopt
