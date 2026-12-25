/**
 * @file      aperture_data_cache.cpp
 * @brief     Implementation of ApertureDataCache
 * @date      Fri Mar 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if GTOPT_USE_ARROW
#  include <arrow/api.h>
#endif
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/compressed_text_file.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/utils.hpp>

#ifdef __APPLE__
#  include <mach/mach.h>
#endif

namespace gtopt
{

namespace
{

/// Read this process's current resident-set size in KiB from
/// ``/proc/self/status``.  Returns 0 on platforms or runtimes where
/// the file is unavailable (procfs not mounted, sandboxed Docker,
/// non-Linux).  Used for one-shot diagnostic deltas around large
/// load operations — not a hot path, so the file open/parse cost
/// is irrelevant.
[[nodiscard]] std::int64_t read_process_vmrss_kib() noexcept
{
#ifdef __APPLE__
  // No procfs: the task's resident size.
  mach_task_basic_info_data_t task {};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): Mach API
  if (::task_info(::mach_task_self(),
                  MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&task),
                  &count)
      == KERN_SUCCESS)
  {
    return static_cast<std::int64_t>(task.resident_size / 1024);
  }
  return 0;
#else
  try {
    std::ifstream f("/proc/self/status");
    std::string label;
    while (f >> label) {
      if (label == "VmRSS:") {
        std::int64_t kib {};
        f >> kib;
        return kib;
      }
      f.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
  } catch (...) {
    // Best-effort diagnostic — never let a failed read break the load.
  }
  return 0;
#endif
}

/// Info needed to load one parquet file.
struct FileInfo
{
  std::filesystem::path path;
  Name class_name;
  Name element_name;
};

/// Result of loading one parquet file: its ElementKey and pre-built map.
struct FileResult
{
  ApertureDataCache::ElementKey key;
  ApertureDataCache::LoadMap data;
};

/// Load a single parquet file and return its entries.
auto load_one_file(const FileInfo& info, std::optional<std::uint64_t> max_bytes)
    -> std::optional<FileResult>
{
  auto stem_path = info.path;
  stem_path.replace_extension();
#if GTOPT_USE_ARROW
  // parquet_read_table expects a stem (no .parquet extension)
  auto table_result =
      parquet_read_table(stem_path, manifest_role::aperture_table, max_bytes);
#else
  // No Arrow (issue #1053): aperture tables are read as CSV, the same
  // long/wide tables in the CSV variant of the same stem.
  auto table_result = csv_read_table(
      stem_path, manifest_role::aperture_table, max_bytes, InputOptions {});
#endif
  if (!table_result.has_value()) {
    SPDLOG_WARN("ApertureDataCache: failed to read {}: {}",
                info.path.string(),
                table_result.error());
    return std::nullopt;
  }
  // Every integer column (any width; pandas defaults to int64) becomes
  // int32 here, range-checked, so the readers below only handle int32.
  try {
    table_result =
        normalize_integer_columns_to_int32(*table_result, info.path.string());
  } catch (const std::runtime_error& e) {
    SPDLOG_WARN("ApertureDataCache: {}", e.what());
    return std::nullopt;
  }
  // Long-layout aperture files (`[stage, block, uid, value]`, the format
  // plp2gtopt now emits — `uid` is the scenario uid here) are consumed
  // DIRECTLY: each row already maps 1:1 to an `InnerKey{scenario, stage,
  // block} -> value`, so we build the map straight from the long rows.  This
  // avoids the earlier long->wide pivot (`pivot_long_to_wide` +
  // `assemble_wide`), which materialised a full wide table only for the
  // scenario-column loop below to iterate it straight back into this same
  // map — pure round-trip work now that the on-disk format is long.  Fall
  // back to the pivot only for the uncommon non-Int32/Double column types.
  if (is_long_layout(*table_result)) {
#if GTOPT_USE_ARROW
    ArrowTable lt = *table_result;
    if (auto combined = lt->CombineChunks(); combined.ok()) {
      lt = *combined;  // single contiguous chunk per column → chunk(0) is safe
    }
    const auto ls_stage = lt->GetColumnByName("stage");
    const auto ls_block = lt->GetColumnByName("block");
    const auto ls_uid = lt->GetColumnByName("uid");  // scenario uid
    const auto ls_value = lt->GetColumnByName("value");
    const bool direct_ok = ls_stage && ls_block && ls_uid && ls_value
        && ls_stage->type()->id() == arrow::Type::INT32
        && ls_block->type()->id() == arrow::Type::INT32
        && ls_uid->type()->id() == arrow::Type::INT32
        && ls_value->type()->id() == arrow::Type::DOUBLE
        && ls_stage->num_chunks() == 1 && ls_block->num_chunks() == 1
        && ls_uid->num_chunks() == 1 && ls_value->num_chunks() == 1;
    if (direct_ok) {
      const auto n_rows = lt->num_rows();
      const auto stage_a =
          std::static_pointer_cast<arrow::Int32Array>(ls_stage->chunk(0));
      const auto block_a =
          std::static_pointer_cast<arrow::Int32Array>(ls_block->chunk(0));
      const auto uid_a =
          std::static_pointer_cast<arrow::Int32Array>(ls_uid->chunk(0));
      const auto val_a =
          std::static_pointer_cast<arrow::DoubleArray>(ls_value->chunk(0));
      ApertureDataCache::LoadMap data;
      data.reserve(static_cast<size_t>(n_rows));
      for (int64_t row = 0; row < n_rows; ++row) {
        data.try_emplace(
            ApertureDataCache::InnerKey {
                .scenario_uid = make_uid<Scenario>(uid_a->Value(row)),
                .stage_uid = make_uid<Stage>(stage_a->Value(row)),
                .block_uid = make_uid<Block>(block_a->Value(row)),
            },
            val_a->Value(row));
      }
#else
    const auto& lt = *table_result;
    const auto ls_stage = lt->get_column("stage");
    const auto ls_block = lt->get_column("block");
    const auto ls_uid = lt->get_column("uid");  // scenario uid
    const auto ls_value = lt->get_column("value");
    const bool direct_ok = ls_stage && ls_block && ls_uid && ls_value
        && ls_stage->type() == ColumnType::int32
        && ls_block->type() == ColumnType::int32
        && ls_uid->type() == ColumnType::int32
        && ls_value->type() == ColumnType::float64
        && ls_stage->num_chunks() == 1 && ls_block->num_chunks() == 1
        && ls_uid->num_chunks() == 1 && ls_value->num_chunks() == 1;
    if (direct_ok) {
      const auto n_rows = lt->num_rows();
      const auto stage_a =
          std::static_pointer_cast<Int32Array>(ls_stage->chunk(0));
      const auto block_a =
          std::static_pointer_cast<Int32Array>(ls_block->chunk(0));
      const auto uid_a = std::static_pointer_cast<Int32Array>(ls_uid->chunk(0));
      const auto val_a =
          std::static_pointer_cast<DoubleArray>(ls_value->chunk(0));
      ApertureDataCache::LoadMap data;
      data.reserve(static_cast<size_t>(n_rows));
      for (int64_t row = 0; row < n_rows; ++row) {
        data.try_emplace(
            ApertureDataCache::InnerKey {
                .scenario_uid = make_uid<Scenario>(uid_a->value(row)),
                .stage_uid = make_uid<Stage>(stage_a->value(row)),
                .block_uid = make_uid<Block>(block_a->value(row)),
            },
            val_a->value(row));
      }
#endif
      return FileResult {
          .key =
              {
                  .class_name = info.class_name,
                  .element_name = info.element_name,
              },
          .data = std::move(data),
      };
    }
  }

  // Wide-layout (or non-standard long) files: use as-is, or pivot the rare
  // non-Int32/Double long file to the wide shape the loop below expects.
  ArrowTable table = is_long_layout(*table_result)
      ? pivot_long_to_wide(*table_result)
      : *table_result;

  // Input files are external: never trust the chunking or the column
  // types.  A multi-row-group Parquet file yields several chunks per
  // column (chunk(0) is shorter than num_rows), and a `uid:N` column may be
  // int / float32 / string.  Collapse the chunks and convert every column
  // through the type-checked casts; anything else is rejected.
#if GTOPT_USE_ARROW
  if (auto combined = table->CombineChunks(); combined.ok()) {
    table = *combined;
  } else {
    SPDLOG_WARN("ApertureDataCache: {}: cannot combine chunks: {}",
                info.path.string(),
                combined.status().ToString());
    return std::nullopt;
  }
#else
  // Native tables are single-chunk by construction; concatenate keeps a
  // foreign-derived multi-chunk table correct anyway.
  {
    std::vector<Field> fields;
    std::vector<std::shared_ptr<ChunkedArray>> cols;
    const auto& schema_fields = table->schema()->fields();
    for (std::size_t c = 0; c < schema_fields.size(); ++c) {
      const auto& col = *table->column(c);
      auto combined = concatenate_chunks(col.chunks(), col.type());
      if (!combined) {
        const auto& why = combined.error();
        SPDLOG_WARN("ApertureDataCache: {}: cannot combine chunks: {}",
                    info.path.string(),
                    why);
        return std::nullopt;
      }
      fields.push_back(schema_fields[c]);
      cols.push_back(std::make_shared<ChunkedArray>(std::move(*combined),
                                                    schema_fields[c].type));
    }
    table = std::make_shared<Table>(
        table->schema(), std::move(cols), table->num_rows());
  }
#endif

  const auto num_rows = table->num_rows();
  const auto single_chunk =
      [num_rows](const ArrowChunkedArray& col) -> ArrowArray
  {
    if (!col || col->num_chunks() != 1 || col->chunk(0)->length() != num_rows) {
      return nullptr;
    }
    return col->chunk(0);
  };

#if GTOPT_USE_ARROW
  const auto stage_col = table->GetColumnByName("stage");
  const auto block_col = table->GetColumnByName("block");
#else
  const auto stage_col = table->get_column("stage");
  const auto block_col = table->get_column("block");
#endif
  if (!stage_col || !block_col) {
    SPDLOG_WARN("ApertureDataCache: {} missing stage/block columns",
                info.path.string());
    return std::nullopt;
  }
  if (num_rows == 0) {
    return FileResult {
        .key =
            {
                .class_name = info.class_name,
                .element_name = info.element_name,
            },
        .data = {},
    };
  }

  const auto stage_arr = as_int32_array(single_chunk(stage_col));
  const auto block_arr = as_int32_array(single_chunk(block_col));
  if (!stage_arr || !block_arr) {
#if GTOPT_USE_ARROW
    const auto stage_type_text = stage_col->type()->ToString();
    const auto block_type_text = block_col->type()->ToString();
#else
    const auto stage_type_text =
        std::string(column_type_name(stage_col->type()));
    const auto block_type_text =
        std::string(column_type_name(block_col->type()));
#endif
    SPDLOG_WARN(
        "ApertureDataCache: {}: stage/block columns must be integer "
        "(got {} / {})",
        info.path.string(),
        stage_type_text,
        block_type_text);
    return std::nullopt;
  }

  // Count uid: columns to reserve capacity
  int uid_col_count = 0;
  for (ColumnIndex c = 0; c < table->num_columns(); ++c) {
#if GTOPT_USE_ARROW
    if (table->schema()->field(c)->name().starts_with("uid:")) {
#else
    if (table->schema()->field(c).name.starts_with("uid:")) {
#endif
      ++uid_col_count;
    }
  }

  // Build unordered_map directly — no sorting needed, O(1) per insert.
  ApertureDataCache::LoadMap data;
  data.reserve(static_cast<size_t>(num_rows)
               * static_cast<size_t>(uid_col_count));

  for (ColumnIndex c = 0; c < table->num_columns(); ++c) {
#if GTOPT_USE_ARROW
    const auto& col_name = table->schema()->field(c)->name();
#else
    const auto& col_name = table->schema()->field(c).name;
#endif
    if (!col_name.starts_with("uid:")) {
      continue;
    }

    const auto uid_str = col_name.substr(4);
    uid_t raw_uid {0};
    auto [ptr, ec] =
        std::from_chars(uid_str.data(),
                        std::next(uid_str.data(), std::ssize(uid_str)),
                        raw_uid);
    if (ec != std::errc {}) {
      continue;
    }
    const ScenarioUid scen_uid = make_uid<Scenario>(raw_uid);

    const auto val_chunk = single_chunk(table->column(c));
    const auto val_arr = cast_to_double_array(val_chunk);
    ArrowInt32Array ival_arr;
    if (!val_arr) {
      ival_arr = as_int32_array(val_chunk);
    }
    if (!val_arr && !ival_arr) {
#if GTOPT_USE_ARROW
      const auto col_type_text = table->column(c)->type()->ToString();
#else
      const auto col_type_text =
          std::string(column_type_name(table->column(c)->type()));
#endif
      SPDLOG_WARN("ApertureDataCache: {}: column '{}' has non-numeric type {}",
                  info.path.string(),
                  col_name,
                  col_type_text);
      return std::nullopt;
    }

    for (int64_t row = 0; row < num_rows; ++row) {
#if GTOPT_USE_ARROW
      const double value = val_arr ? val_arr->Value(row)
                                   : static_cast<double>(ival_arr->Value(row));
      data.try_emplace(
          ApertureDataCache::InnerKey {
              .scenario_uid = scen_uid,
              .stage_uid = make_uid<Stage>(stage_arr->Value(row)),
              .block_uid = make_uid<Block>(block_arr->Value(row)),
          },
          value);
#else
      const double value = val_arr ? val_arr->value(row)
                                   : static_cast<double>(ival_arr->value(row));
      data.try_emplace(
          ApertureDataCache::InnerKey {
              .scenario_uid = scen_uid,
              .stage_uid = make_uid<Stage>(stage_arr->value(row)),
              .block_uid = make_uid<Block>(block_arr->value(row)),
          },
          value);
#endif
    }
  }

  return FileResult {
      .key =
          {
              .class_name = info.class_name,
              .element_name = info.element_name,
          },
      .data = std::move(data),
  };
}

}  // namespace

ApertureDataCache::ApertureDataCache(const std::filesystem::path& aperture_dir,
                                     std::optional<std::uint64_t> max_bytes)
{
  // Error-code overloads throughout: this runs inside the noexcept
  // SDDPMethod constructor, so a throwing std::filesystem call (a path
  // longer than PATH_MAX, a permission error, a file where a directory
  // is expected) was std::terminate (SIGABRT; options fuzz after 1.4.0).
  std::error_code ec;
  const bool is_dir = std::filesystem::is_directory(aperture_dir, ec);
  if (ec && ec != std::errc::no_such_file_or_directory) {
    SPDLOG_WARN(
        "ApertureDataCache: sddp_options.aperture_directory '{}' cannot be "
        "read ({}); the backward-pass apertures read their data from "
        "input_directory instead",
        aperture_dir.string(),
        ec.message());
    return;
  }
  if (!is_dir) {
    // `sddp_options.aperture_directory` is set (the caller skips an empty
    // one) but names nothing: the apertures fall back to the forward
    // data of input_directory, which the user did not ask for.
    SPDLOG_WARN(
        "ApertureDataCache: sddp_options.aperture_directory '{}' does not "
        "exist or is not a directory; the backward-pass apertures read their "
        "data from "
        "input_directory instead",
        aperture_dir.string());
    return;
  }

  SPDLOG_INFO("ApertureDataCache: scanning '{}'", aperture_dir.string());

  const auto load_start = std::chrono::steady_clock::now();
  // Capture process RSS before the load so we can report the delta in
  // the completion line — answers "how much in-memory footprint does
  // the cache actually take?" with a single grep on the gtopt log.
  // Returns 0 on platforms without procfs; the delta line is then
  // suppressed.
  const auto rss_before_kib = read_process_vmrss_kib();

  // Phase 1: collect all file paths (fast, single-threaded)
  std::vector<FileInfo> file_list;
  for (const auto& class_entry :
       std::filesystem::directory_iterator(aperture_dir, ec))
  {
    if (std::error_code dir_ec; !class_entry.is_directory(dir_ec)) {
      continue;
    }
    const auto class_name = class_entry.path().filename().string();

    std::error_code class_ec;
    for (const auto& file_entry :
         std::filesystem::directory_iterator(class_entry.path(), class_ec))
    {
      if (std::error_code file_ec; !file_entry.is_regular_file(file_ec)) {
        continue;
      }
#if GTOPT_USE_ARROW
      if (file_entry.path().extension() != ".parquet") {
        continue;
      }
#else
      // CSV variant of the same stem (plain, .csv.gz or .csv.zst).
      if (!text_file_stem(file_entry.path(), ".csv").has_value()) {
        continue;
      }
#endif
      file_list.push_back({
          .path = file_entry.path(),
          .class_name = class_name,
          .element_name = file_entry.path().stem().string(),
      });
    }
  }

  // Phase 2: read parquet files in parallel; each worker turns its
  // file's load-time hash map into the compact sorted arrays at once, so
  // the maps never all coexist (lower load peak).
  struct CompactResult
  {
    ElementKey key;
    ElementData data;
  };
  std::vector<std::optional<CompactResult>> results(file_list.size());
  // One slot per file (written by the worker that loads it).  The loaders
  // throw on a malformed table (`pivot_long_to_wide`); an exception must
  // leave neither a worker thread nor this constructor, which runs inside
  // the noexcept SDDPMethod one: both are std::terminate.
  std::vector<std::optional<std::string>> errors(file_list.size());
  const auto load_file = [&](std::size_t i)
  {
    try {
      auto loaded = load_one_file(file_list[i], max_bytes);
      if (loaded) {
        results[i] = CompactResult {
            .key = std::move(loaded->key),
            .data = ElementData::from_map(std::move(loaded->data)),
        };
      }
    } catch (const std::exception& e) {
      errors[i] = e.what();
    }
  };
  const auto hw_threads = std::max(1U, std::thread::hardware_concurrency());
  const auto num_threads =
      std::min(static_cast<size_t>(hw_threads), file_list.size());

  if (num_threads <= 1) {
    // Single-threaded fallback
    for (std::size_t i = 0; i < file_list.size(); ++i) {
      load_file(i);
    }
  } else {
    // Parallel loading with simple work partitioning
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    const auto chunk_size = (file_list.size() + num_threads - 1) / num_threads;

    for (size_t t = 0; t < num_threads; ++t) {
      const auto begin = t * chunk_size;
      const auto end = std::min(begin + chunk_size, file_list.size());
      if (begin >= end) {
        break;
      }
      threads.emplace_back(
          [&, begin, end]
          {
            for (size_t i = begin; i < end; ++i) {
              load_file(i);
            }
          });
    }
    for (auto& th : threads) {
      th.join();
    }
  }

  // The first failed file in path order (the directory order is not
  // specified), so the message is the same in every run.
  {
    std::size_t failed = 0;
    std::optional<std::size_t> first;
    for (std::size_t i = 0; i < file_list.size(); ++i) {
      if (!errors[i].has_value()) {
        continue;
      }
      ++failed;
      if (!first || file_list[i].path < file_list[*first].path) {
        first = i;
      }
    }
    if (first) {
      m_load_error_ = std::format(
          "sddp_options.aperture_directory: cannot load '{}': {}{}",
          file_list[*first].path.string(),
          errors[*first].value_or(std::string {}),
          failed > 1 ? std::format(" ({} more file(s) failed)", failed - 1)
                     : std::string {});
      return;
    }
  }

  // Phase 3: merge pre-built flat_maps into two-level structure
  // Each file's data is already sorted and deduplicated from Phase 2.
  size_t total_entries = 0;
  for (auto& opt_result : results) {
    if (!opt_result) {
      continue;
    }
    auto& [key, data] = *opt_result;
    total_entries += data.size();

    auto [it, inserted] = m_elements_.try_emplace(key, std::move(data));
    if (!inserted) {
      // Multiple files for the same element: merge (existing wins).
      it->second.merge(data);
    }
  }
  results = {};  // the per-file arrays were moved out

  // Phase 3b: share one KeyGrid between the elements with the same keys
  // (one per directory in practice: every element has the same
  // scenarios x (stage, block) rows).
  {
    std::vector<std::shared_ptr<const KeyGrid>> distinct;
    for (auto& [key, data] : m_elements_) {
      if (data.grid == nullptr) {
        continue;
      }
      const auto it = std::ranges::find_if(
          distinct, [&data](const auto& g) { return *g == *data.grid; });
      if (it != distinct.end()) {
        data.grid = *it;
      } else {
        distinct.push_back(data.grid);
      }
    }
  }

  // Phase 4: drop the outer map's bucket slack (one-shot, read-only
  // thereafter).
  m_elements_.rehash(0);

  const auto load_s = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - load_start)
                          .count();
  const auto rss_after_kib = read_process_vmrss_kib();
  if (rss_before_kib > 0 && rss_after_kib > 0) {
    const auto delta_mib =
        static_cast<double>(rss_after_kib - rss_before_kib) / 1024.0;
    const auto bytes_per_entry = total_entries > 0
        ? static_cast<double>(rss_after_kib - rss_before_kib) * 1024.0
            / static_cast<double>(total_entries)
        : 0.0;
    const auto layout = layout_stats();
    SPDLOG_INFO(
        "ApertureDataCache: loaded {} entries across {} elements from {} "
        "({:.2f}s, {} threads, ΔRSS={:+.1f} MiB ≈ {:.0f} B/entry; held "
        "{:.1f} MiB: {} grid / {} sparse elements, {} float-exact, {} "
        "shared grid(s))",
        total_entries,
        m_elements_.size(),
        aperture_dir.string(),
        load_s,
        num_threads,
        delta_mib,
        bytes_per_entry,
        static_cast<double>(resident_bytes()) / (1024.0 * 1024.0),
        layout.grid_elements,
        layout.sparse_elements,
        layout.float_elements,
        layout.distinct_grids);
  } else {
    SPDLOG_INFO(
        "ApertureDataCache: loaded {} entries across {} elements from {} "
        "({:.2f}s, {} threads)",
        total_entries,
        m_elements_.size(),
        aperture_dir.string(),
        load_s,
        num_threads);
  }
}

auto ApertureDataCache::lookup(std::string_view class_name,
                               std::string_view element_name,
                               ScenarioUid scenario_uid,
                               StageUid stage_uid,
                               BlockUid block_uid) const
    -> std::optional<double>
{
  // Outer lookup: find the element's data
  const auto elem_it = m_elements_.find(ElementKey {
      .class_name = Name {class_name},
      .element_name = Name {element_name},
  });
  if (elem_it == m_elements_.end()) {
    return std::nullopt;
  }

  // Inner lookup: binary search of (scenario, stage, block).
  return elem_it->second.find(InnerKey {
      .scenario_uid = scenario_uid,
      .stage_uid = stage_uid,
      .block_uid = block_uid,
  });
}

bool ApertureDataCache::has_element(std::string_view class_name,
                                    std::string_view element_name) const
{
  return m_elements_.contains(ElementKey {
      .class_name = Name {class_name},
      .element_name = Name {element_name},
  });
}

auto ApertureDataCache::scenario_uids() const -> std::vector<ScenarioUid>
{
  std::set<ScenarioUid> uids;
  for (const auto& [elem_key, data] : m_elements_) {
    if (data.grid != nullptr) {
      // A grid holds only scenarios with at least one entry.
      uids.insert(data.grid->scenarios.begin(), data.grid->scenarios.end());
      continue;
    }
    for (const auto& inner_key : data.keys) {
      uids.insert(inner_key.scenario_uid);
    }
  }
  return {uids.begin(), uids.end()};
}

auto ApertureDataCache::num_entries() const noexcept -> std::size_t
{
  std::size_t n = 0;
  for (const auto& [key, data] : m_elements_) {
    n += data.size();
  }
  return n;
}

auto ApertureDataCache::resident_bytes() const noexcept -> std::size_t
{
  std::size_t bytes = m_elements_.bucket_count() * sizeof(void*);
  std::vector<const KeyGrid*> grids;
  for (const auto& [key, data] : m_elements_) {
    bytes += sizeof(key) + sizeof(data) + key.class_name.capacity()
        + key.element_name.capacity() + data.own_bytes();
    if (data.grid != nullptr) {
      grids.push_back(data.grid.get());
    }
  }
  std::ranges::sort(grids);
  const auto [first, last] = std::ranges::unique(grids);
  grids.erase(first, last);
  for (const auto* g : grids) {
    bytes += sizeof(KeyGrid) + g->heap_bytes();
  }
  return bytes;
}

auto ApertureDataCache::layout_stats() const -> LayoutStats
{
  LayoutStats out;
  std::vector<const KeyGrid*> grids;
  for (const auto& [key, data] : m_elements_) {
    if (data.grid != nullptr) {
      ++out.grid_elements;
      grids.push_back(data.grid.get());
    } else {
      ++out.sparse_elements;
    }
    out.float_elements += data.is_float() ? 1 : 0;
  }
  std::ranges::sort(grids);
  out.distinct_grids = static_cast<std::size_t>(
      std::distance(grids.begin(), std::ranges::unique(grids).begin()));
  return out;
}

// ── KeyGrid ────────────────────────────────────────────────────────────────

auto ApertureDataCache::KeyGrid::cell(const InnerKey& key) const noexcept
    -> std::optional<std::size_t>
{
  const auto s_it = std::ranges::lower_bound(scenarios, key.scenario_uid);
  if (s_it == scenarios.end() || *s_it != key.scenario_uid) {
    return std::nullopt;
  }
  const StageBlock row {.stage_uid = key.stage_uid, .block_uid = key.block_uid};
  const auto r_it = std::ranges::lower_bound(rows, row);
  if (r_it == rows.end() || *r_it != row) {
    return std::nullopt;
  }
  const auto s_pos =
      static_cast<std::size_t>(std::distance(scenarios.begin(), s_it));
  const auto r_pos =
      static_cast<std::size_t>(std::distance(rows.begin(), r_it));
  return (s_pos * rows.size()) + r_pos;
}

auto ApertureDataCache::KeyGrid::key_at(std::size_t cell) const noexcept
    -> InnerKey
{
  const auto& row = rows[cell % rows.size()];
  return InnerKey {
      .scenario_uid = scenarios[cell / rows.size()],
      .stage_uid = row.stage_uid,
      .block_uid = row.block_uid,
  };
}

// ── ElementData (compact grid / sparse arrays) ─────────────────────────────

namespace
{

/// True when @p v survives a round trip through float bit for bit (NaN
/// payloads and -0.0 included in the comparison, so a lookup returns the
/// loaded double exactly).
[[nodiscard]] bool aperture_exact_float(double v) noexcept
{
  const auto f = static_cast<float>(v);
  return std::bit_cast<std::uint64_t>(static_cast<double>(f))
      == std::bit_cast<std::uint64_t>(v);
}

}  // namespace

auto ApertureDataCache::ElementData::from_map(LoadMap map) -> ElementData
{
  std::vector<std::pair<InnerKey, double>> entries(map.begin(), map.end());
  map = {};  // free the hash nodes before the arrays grow
  std::ranges::sort(entries, {}, &std::pair<InnerKey, double>::first);
  ElementData out;
  out.count = entries.size();
  if (entries.empty()) {
    return out;
  }

  // The candidate grid: every scenario x every (stage, block) seen.
  auto grid = std::make_shared<KeyGrid>();
  for (const auto& [k, v] : entries) {
    grid->scenarios.push_back(k.scenario_uid);
    grid->rows.push_back(
        StageBlock {.stage_uid = k.stage_uid, .block_uid = k.block_uid});
  }
  // `entries` is sorted by scenario first: its scenarios are already in
  // order (unique drops the repeats); the rows need a sort.
  grid->scenarios.erase(std::ranges::unique(grid->scenarios).begin(),
                        grid->scenarios.end());
  std::ranges::sort(grid->rows);
  grid->rows.erase(std::ranges::unique(grid->rows).begin(), grid->rows.end());
  grid->scenarios.shrink_to_fit();
  grid->rows.shrink_to_fit();

  const bool as_float = std::ranges::all_of(
      entries, [](const auto& e) { return aperture_exact_float(e.second); });
  const std::size_t value_bytes = as_float ? sizeof(float) : sizeof(double);
  const std::size_t cells = grid->cells();
  const bool full = cells == entries.size();
  const std::size_t grid_bytes = (cells * value_bytes)
      + (full ? 0 : ((cells + 63) / 64) * sizeof(std::uint64_t))
      + grid->heap_bytes();
  const std::size_t sparse_bytes =
      entries.size() * (sizeof(InnerKey) + value_bytes);

  const auto put = [&out, as_float](std::size_t slot, double v)
  {
    if (as_float) {
      out.fvalues[slot] = static_cast<float>(v);
    } else {
      out.dvalues[slot] = v;
    }
  };
  const auto size_values = [&out, as_float](std::size_t n)
  {
    if (as_float) {
      out.fvalues.assign(n, 0.0F);
    } else {
      out.dvalues.assign(n, 0.0);
    }
  };

  if (grid_bytes <= sparse_bytes) {
    size_values(cells);
    if (!full) {
      out.present.assign((cells + 63) / 64, std::uint64_t {0});
    }
    for (const auto& [k, v] : entries) {
      const auto c = grid->cell(k).value_or(0);
      put(c, v);
      if (!full) {
        out.present[c / 64] |= std::uint64_t {1} << (c % 64);
      }
    }
    out.grid = std::move(grid);
    return out;
  }

  grid.reset();
  size_values(entries.size());
  out.keys.reserve(entries.size());
  for (const auto& [i, e] : enumerate(entries)) {
    out.keys.push_back(e.first);
    put(i, e.second);
  }
  return out;
}

void ApertureDataCache::ElementData::merge(const ElementData& other)
{
  if (other.count == 0) {
    return;
  }
  // Rare (several files for one element): rebuild through the load map,
  // the existing value winning, so the result picks its own layout.
  LoadMap map;
  map.reserve(count + other.count);
  for_each([&map](const InnerKey& k, double v) { map.try_emplace(k, v); });
  other.for_each([&map](const InnerKey& k, double v)
                 { map.try_emplace(k, v); });
  *this = from_map(std::move(map));
}

auto ApertureDataCache::ElementData::find(const InnerKey& key) const noexcept
    -> std::optional<double>
{
  std::size_t slot = 0;
  if (grid != nullptr) {
    const auto c = grid->cell(key);
    if (!c.has_value() || !has_cell(*c)) {
      return std::nullopt;
    }
    slot = *c;
  } else {
    const auto it = std::ranges::lower_bound(keys, key);
    if (it == keys.end() || *it != key) {
      return std::nullopt;
    }
    slot = static_cast<std::size_t>(std::distance(keys.begin(), it));
  }
  return fvalues.empty() ? dvalues[slot] : static_cast<double>(fvalues[slot]);
}

auto ApertureDataCache::ElementData::own_bytes() const noexcept -> std::size_t
{
  return (present.capacity() * sizeof(std::uint64_t))
      + (keys.capacity() * sizeof(InnerKey))
      + (fvalues.capacity() * sizeof(float))
      + (dvalues.capacity() * sizeof(double));
}

// ── Process-wide shared instance ───────────────────────────────────────────

namespace
{

/// One file of an aperture directory as the signature sees it.
struct ApertureDirFileSig
{
  std::string path;
  std::uintmax_t size {0};
  std::filesystem::file_time_type mtime {};

  bool operator==(const ApertureDirFileSig&) const = default;
};

/// Files of @p dir (two levels: class dirs, then files), sorted; empty
/// when the directory cannot be read.  Cheap: no file is opened.
[[nodiscard]] auto aperture_dir_signature(const std::filesystem::path& dir)
    -> std::vector<ApertureDirFileSig>
{
  std::vector<ApertureDirFileSig> out;
  std::error_code ec;
  for (const auto& class_entry : std::filesystem::directory_iterator(dir, ec)) {
    if (std::error_code dir_ec; !class_entry.is_directory(dir_ec)) {
      continue;
    }
    std::error_code class_ec;
    for (const auto& file_entry :
         std::filesystem::directory_iterator(class_entry.path(), class_ec))
    {
      std::error_code file_ec;
      if (!file_entry.is_regular_file(file_ec)) {
        continue;
      }
      // Relative to @p dir: the signature names the files, not the
      // spelling of the directory.
      ApertureDirFileSig sig {
          .path = file_entry.path().lexically_relative(dir).string(),
      };
      sig.size = file_entry.file_size(file_ec);
      sig.mtime = file_entry.last_write_time(file_ec);
      out.push_back(std::move(sig));
    }
  }
  std::ranges::sort(out, {}, &ApertureDirFileSig::path);
  return out;
}

struct ApertureCacheRegistry
{
  std::mutex mutex;
  std::string key;
  std::vector<ApertureDirFileSig> signature;
  std::shared_ptr<const ApertureDataCache> cache;
  std::atomic<std::size_t> loads {0};
};

[[nodiscard]] auto aperture_cache_registry() noexcept -> ApertureCacheRegistry&
{
  static ApertureCacheRegistry registry;
  return registry;
}

}  // namespace

auto ApertureDataCache::shared(const std::filesystem::path& aperture_dir,
                               std::optional<std::uint64_t> max_bytes)
    -> std::shared_ptr<const ApertureDataCache>
{
  std::error_code ec;
  auto abs = std::filesystem::absolute(aperture_dir, ec);
  if (ec) {
    abs = aperture_dir;
  }
  // Normalized BEFORE the signature: its file paths are spelled from the
  // directory, so `dir/./x` and `dir/a/../x` listed other paths than
  // `dir/x` and every spelling reloaded the same data.
  abs = abs.lexically_normal();
  auto key = abs.string();
  auto signature = aperture_dir_signature(abs);

  auto& reg = aperture_cache_registry();
  const std::scoped_lock lock(reg.mutex);
  if (reg.cache != nullptr && reg.key == key && reg.signature == signature) {
    SPDLOG_DEBUG("ApertureDataCache: reusing the loaded '{}'", key);
    return reg.cache;
  }
  // Another directory (or changed files): free the previous instance
  // first (its other holders keep it), then load.
  reg.cache.reset();
  auto cache = std::make_shared<const ApertureDataCache>(abs, max_bytes);
  reg.loads.fetch_add(1, std::memory_order_relaxed);
  reg.key = std::move(key);
  reg.signature = std::move(signature);
  reg.cache = cache;
  return cache;
}

void ApertureDataCache::release_shared() noexcept
{
  auto& reg = aperture_cache_registry();
  std::shared_ptr<const ApertureDataCache> drop;
  {
    const std::scoped_lock lock(reg.mutex);
    drop = std::move(reg.cache);
    reg.key.clear();
    reg.signature.clear();
  }
}

auto ApertureDataCache::shared_load_count() noexcept -> std::size_t
{
  return aperture_cache_registry().loads.load(std::memory_order_relaxed);
}

}  // namespace gtopt
