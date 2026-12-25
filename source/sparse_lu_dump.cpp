// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      sparse_lu_dump.cpp
 * @brief     Opt-in Matrix Market dump of the matrices the sparse LU gets
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <atomic>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/file_io.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/sparse_lu_dump.hpp>

namespace gtopt::sparse_lu
{

namespace
{

struct DumpState
{
  std::mutex mutex;
  bool initialised {false};
  DumpConfig cfg;
  std::set<std::string> written;  ///< "<label>_<kind>" already dumped
  std::map<std::string, std::size_t> seq_count;  ///< sequence mode counters
  std::size_t files {0};
  bool io_error_logged {false};
};

DumpState& dump_state()
{
  static DumpState s;
  return s;
}

/// Append @p comment as Matrix Market comment lines ("% ...").
void append_mm_comment(std::string& text, std::string_view comment)
{
  std::string_view rest = comment;
  while (!rest.empty()) {
    const auto eol = rest.find('\n');
    text += "% ";
    text += rest.substr(0, eol);
    text += '\n';
    rest = eol == std::string_view::npos ? std::string_view {}
                                         : rest.substr(eol + 1);
  }
}

/// 0 = not read yet, 1 = off, 2 = on
std::atomic<int>& dump_on_flag() noexcept
{
  static std::atomic<int> flag {0};
  return flag;
}

/// The calling thread's label (empty: none).
std::string& thread_label() noexcept
{
  thread_local std::string label {};
  return label;
}

DumpConfig config_from_env()
{
  DumpConfig cfg;
  // read once, under the state mutex
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  if (const char* dir = std::getenv("GTOPT_LU_DUMP_DIR");
      dir != nullptr && *dir != '\0')
  {
    cfg.dir = dir;
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  if (const char* mx = std::getenv("GTOPT_LU_DUMP_MAX");
      mx != nullptr && *mx != '\0')
  {
    std::size_t v {};
    const std::string_view s {mx};
    if (auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
        ec == std::errc {})
    {
      cfg.max_files = v;
    }
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  if (const char* sq = std::getenv("GTOPT_LU_DUMP_SEQ");
      sq != nullptr && std::string_view {sq} == "1")
  {
    cfg.sequence = true;
  }
  return cfg;
}

/// Lock held: initialise from the environment once.
void ensure_initialised(DumpState& s)
{
  if (!s.initialised) {
    s.cfg = config_from_env();
    s.initialised = true;
    dump_on_flag().store(s.cfg.dir.empty() ? 1 : 2, std::memory_order_release);
  }
}

std::string sanitize(std::string_view in)
{
  std::string out(in);
  for (auto& c : out) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
        || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    if (!ok) {
      c = '_';
    }
  }
  return out;
}

}  // namespace

DumpConfig dump_config()
{
  auto& s = dump_state();
  const std::scoped_lock lock(s.mutex);
  ensure_initialised(s);
  return s.cfg;
}

void set_dump_config(DumpConfig cfg)
{
  auto& s = dump_state();
  const std::scoped_lock lock(s.mutex);
  s.cfg = std::move(cfg);
  s.initialised = true;
  s.written.clear();
  s.seq_count.clear();
  s.files = 0;
  s.io_error_logged = false;
  dump_on_flag().store(s.cfg.dir.empty() ? 1 : 2, std::memory_order_release);
}

bool dump_enabled() noexcept
{
  const int on = dump_on_flag().load(std::memory_order_acquire);
  if (on != 0) {
    return on == 2;
  }
  try {
    return !dump_config().dir.empty();
  } catch (...) {
    return false;
  }
}

DumpLabel::DumpLabel(std::string_view label)
    : m_prev_(std::exchange(thread_label(), sanitize(label)))
{
}

DumpLabel::~DumpLabel()
{
  thread_label() = std::move(m_prev_);
}

std::string current_dump_label()
{
  const auto& label = thread_label();
  return label.empty() ? std::string {"lu"} : label;
}

namespace
{

/// The Matrix Market text of @p pattern with @p values; empty on a size
/// mismatch.
std::string matrix_market_text(const Pattern& pattern,
                               std::span<const double> values,
                               std::string_view comment)
{
  const auto n = static_cast<std::size_t>(pattern.n);
  const auto nnz = static_cast<std::size_t>(pattern.nnz());
  if (values.size() != nnz
      || static_cast<std::size_t>(pattern.col_ptr.size()) != n + 1)
  {
    return {};
  }
  std::string text {"%%MatrixMarket matrix coordinate real general\n"};
  append_mm_comment(text, comment);
  const auto out = std::back_inserter(text);
  std::format_to(out, "{} {} {}\n", n, n, nnz);
  for (Index c = 0; c < pattern.n; ++c) {
    for (Index q = pattern.col_ptr[c]; q < pattern.col_ptr[c + 1]; ++q) {
      // shortest round-trip representation of the value
      std::format_to(out,
                     "{} {} {}\n",
                     pattern.row_idx[q] + 1,
                     c + 1,
                     values[static_cast<std::size_t>(q)]);
    }
  }
  return text;
}

std::string matrix_market_vector_text(std::span<const double> v,
                                      std::string_view comment)
{
  std::string text {"%%MatrixMarket matrix array real general\n"};
  append_mm_comment(text, comment);
  const auto out = std::back_inserter(text);
  std::format_to(out, "{} 1\n", v.size());
  for (const double x : v) {
    std::format_to(out, "{}\n", x);
  }
  return text;
}

/// Write @p text atomically; empty on success, else the file layer's
/// message (path, operation and errno text).
std::string write_mm_text(const std::filesystem::path& path,
                          std::string_view text)
{
  if (text.empty()) {
    return std::format("cannot write {}: size mismatch", path.string());
  }
  if (auto r = fio::write_atomic(path, text, fio::FileClass::bulk); !r) {
    return r.error().message();
  }
  return {};
}

/// Log the first I/O failure of the process (the dumps are a debugging
/// aid: one warning, never a failed run).
void warn_dump_failure_once(DumpState& s, std::string_view what)
{
  const std::scoped_lock lock(s.mutex);
  if (!std::exchange(s.io_error_logged, true)) {
    SPDLOG_WARN("sparse LU dump: {}", what);
  }
}

}  // namespace

bool write_matrix_market(const std::filesystem::path& path,
                         const Pattern& pattern,
                         std::span<const double> values,
                         std::string_view comment)
{
  const auto text = matrix_market_text(pattern, values, comment);
  return !text.empty() && write_mm_text(path, text).empty();
}

bool write_matrix_market_vector(const std::filesystem::path& path,
                                std::span<const double> v,
                                std::string_view comment)
{
  return write_mm_text(path, matrix_market_vector_text(v, comment)).empty();
}

std::filesystem::path dump_matrix(const Pattern& pattern,
                                  std::span<const double> values,
                                  std::string_view kind,
                                  std::span<const double> row_scale,
                                  std::span<const double> col_scale) noexcept
{
  if (!dump_enabled()) {
    return {};
  }
  try {
    const auto n = static_cast<std::size_t>(pattern.n);
    if ((!row_scale.empty() && row_scale.size() != n)
        || (!col_scale.empty() && col_scale.size() != n)
        || values.size() != static_cast<std::size_t>(pattern.nnz()))
    {
      return {};
    }
    auto& s = dump_state();
    auto key = std::format("{}_{}", current_dump_label(), sanitize(kind));
    std::filesystem::path path;
    bool scaled_only = false;
    {
      const std::scoped_lock lock(s.mutex);
      ensure_initialised(s);
      // sequence mode with identity scales: raw = scaled, one file;
      // otherwise four (scaled, raw, Dr, Dc).  `max_files` caps files,
      // and a dump is written whole or not at all.
      scaled_only = s.cfg.sequence && row_scale.empty() && col_scale.empty();
      const std::size_t n_files = scaled_only ? 1 : 4;
      if (s.cfg.dir.empty() || s.files + n_files > s.cfg.max_files
          || (!s.cfg.sequence && s.written.contains(key)))
      {
        return {};
      }
      if (s.cfg.sequence) {
        key = std::format("{}_k{:06}", key, s.seq_count[key]++);
      } else {
        s.written.insert(key);
      }
      s.files += n_files;
      path = s.cfg.dir / (key + ".mtx");
    }
    if (auto r = fio::ensure_dir(path.parent_path()); !r) {
      warn_dump_failure_once(s, r.error().message());
      return {};
    }
    const auto what =
        std::format("gtopt sparse LU dump: kind={} label={} n={} nnz={}",
                    kind,
                    current_dump_label(),
                    pattern.n,
                    pattern.nnz());
    // the first failure of this dump, with the file layer's message
    std::string error = write_mm_text(
        path,
        matrix_market_text(
            pattern,
            values,
            std::format("{}\nscaled: the matrix the LU gets", what)));
    const auto note = [&error](std::string e)
    {
      if (error.empty()) {
        error = std::move(e);
      }
    };
    if (!scaled_only) {
      const std::vector<double> dr = row_scale.empty()
          ? std::vector<double>(n, 1.0)
          : std::vector<double>(row_scale.begin(), row_scale.end());
      const std::vector<double> dc = col_scale.empty()
          ? std::vector<double>(n, 1.0)
          : std::vector<double>(col_scale.begin(), col_scale.end());
      std::vector<double> raw(values.size());
      for (Index c = 0; c < pattern.n; ++c) {
        for (Index q = pattern.col_ptr[c]; q < pattern.col_ptr[c + 1]; ++q) {
          const auto uq = static_cast<std::size_t>(q);
          raw[uq] = values[uq]
              / (dr[static_cast<std::size_t>(pattern.row_idx[q])] * dc[c]);
        }
      }
      const auto stem = path.parent_path() / key;
      note(write_mm_text(
          stem.string() + "_raw.mtx",
          matrix_market_text(
              pattern,
              raw,
              std::format("{}\nraw: physical units, scaled = Dr*raw*Dc",
                          what))));
      note(write_mm_text(
          stem.string() + "_dr.mtx",
          matrix_market_vector_text(dr, std::format("{}\nDr (rows)", what))));
      note(write_mm_text(stem.string() + "_dc.mtx",
                         matrix_market_vector_text(
                             dc, std::format("{}\nDc (columns)", what))));
    }
    if (error.empty()) {
      if (!scaled_only) {
        SPDLOG_INFO("sparse LU dump: wrote {}", path.string());
      }
      return path;
    }
    warn_dump_failure_once(s, error);
  } catch (...) {  // NOLINT(bugprone-empty-catch): a dump never fails a run
  }
  return {};
}

}  // namespace gtopt::sparse_lu
