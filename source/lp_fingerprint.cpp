/**
 * @file      lp_fingerprint.cpp
 * @brief     LP structural fingerprint computation and JSON output
 * @date      Mon Apr  7 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// ── Context type name mapping
// ─────────────────────────────────────────────────

auto context_type_name(const LpContext& context) -> std::string_view
{
  return std::visit(
      []<typename T>(const T& /*unused*/) -> std::string_view
      {
        if constexpr (std::same_as<T, std::monostate>) {
          return "monostate";
        } else if constexpr (std::same_as<T, StageContext>) {
          return "StageContext";
        } else if constexpr (std::same_as<T, BlockContext>) {
          return "BlockContext";
        } else if constexpr (std::same_as<T, BlockExContext>) {
          return "BlockExContext";
        } else if constexpr (std::same_as<T, ScenePhaseContext>) {
          return "ScenePhaseContext";
        } else if constexpr (std::same_as<T, PhaseContext>) {
          return "PhaseContext";
        } else if constexpr (std::same_as<T, IterationContext>) {
          return "IterationContext";
        } else if constexpr (std::same_as<T, ApertureContext>) {
          return "ApertureContext";
        } else {
          return "unknown";
        }
      },
      context);
}

namespace
{

/// Compute SHA-256 hash of a sorted template vector.
auto hash_template(const std::vector<FingerprintEntry>& entries) -> std::string
{
  std::string data;
  for (const auto& e : entries) {
    data += e.class_name;
    data += '\0';
    data += e.variable_name;
    data += '\0';
    data += e.context_type;
    data += '\n';
  }
  return sha256_hex(data);
}

}  // namespace

// ── Fingerprint computation
// ───────────────────────────────────────────────────

namespace
{

// ── Level 2: value Merkle tree ──────────────────────────────────────────

/// LP label of a column / row (`class_variable_uid_ctx...`, lower-case
/// class), the identity the value digests are keyed by.
template<typename Tuple, std::size_t... Is>
[[nodiscard]] auto label_with_context(std::string_view class_name,
                                      std::string_view name,
                                      Uid uid,
                                      const Tuple& context,
                                      std::index_sequence<Is...> /*unused*/)
    -> std::string
{
  return as_label(lowercase(class_name), name, uid, std::get<Is>(context)...);
}

[[nodiscard]] auto element_label(std::string_view class_name,
                                 std::string_view name,
                                 Uid uid,
                                 const LpContext& context) -> std::string
{
  return std::visit(
      [&]<typename T>(const T& ctx) -> std::string
      {
        if constexpr (std::same_as<T, std::monostate>) {
          return as_label(lowercase(class_name), name, uid);
        } else {
          return label_with_context(
              class_name,
              name,
              uid,
              ctx,
              std::make_index_sequence<std::tuple_size_v<T>> {});
        }
      },
      context);
}

void feed_exact(Sha256& h, double v) noexcept
{
  const auto bits = std::bit_cast<std::uint64_t>(v);
  std::array<std::byte, 8> b {};
  for (std::size_t i = 0; i < 8; ++i) {
    b[i] = static_cast<std::byte>(bits >> (i * 8U));
  }
  h.update(b);
}

void feed_rounded(Sha256& h, double v)
{
  std::array<char, 40> buf {};
  const auto res = std::to_chars(
      buf.data(), buf.data() + buf.size(), v, std::chars_format::general, 12);
  h.update(std::string_view(buf.data(), res.ptr));
  h.update(";");
}

/// Two hashers (exact / rounded) plus counts for one element.
struct ElementHasher
{
  Sha256 exact;
  Sha256 rounded;
  std::size_t cols {0};
  std::size_t rows {0};

  void feed_label(std::string_view tag, std::string_view label)
  {
    for (auto* h : {&exact, &rounded}) {
      h->update(tag);
      h->update(label);
      h->update(std::string_view {"\0", 1});
    }
  }
  void feed_value(double v)
  {
    feed_exact(exact, v);
    feed_rounded(rounded, v);
  }
};

template<typename Cols, typename Rows>
void compute_value_digests(const Cols& cols,
                           const Rows& rows,
                           LpFingerprint& fp)
{
  using ElementKey = std::pair<std::string, Uid>;
  std::map<ElementKey, ElementHasher> elements;
  const auto element_of = [&](std::string_view cls, Uid uid) -> ElementHasher&
  { return elements[ElementKey {std::string {cls}, uid}]; };

  // Column identity: its label, and a 64-bit prefix of its SHA-256 used
  // to order row coefficients without re-formatting labels per nonzero.
  std::vector<std::string> col_labels;
  std::vector<std::uint64_t> col_keys;
  col_labels.reserve(cols.size());
  col_keys.reserve(cols.size());
  for (std::size_t j = 0; j < cols.size(); ++j) {
    const auto& col = cols[j];
    auto label = col.class_name.empty()
        ? std::format("?col{}", j)
        : element_label(
              col.class_name, col.variable_name, col.variable_uid, col.context);
    const auto digest = sha256_hex(label);
    std::uint64_t key = 0;
    std::from_chars(digest.data(), digest.data() + 16, key, 16);
    col_keys.push_back(key);
    col_labels.push_back(std::move(label));
  }

  for (std::size_t j = 0; j < cols.size(); ++j) {
    const auto& col = cols[j];
    auto& eh = element_of(col.class_name, col.variable_uid);
    ++eh.cols;
    eh.feed_label("C", col_labels[j]);
    eh.feed_value(col.lowb);
    eh.feed_value(col.uppb);
    eh.feed_value(col.cost);
    eh.feed_label("I", col.is_integer ? "1" : "0");
  }

  std::map<std::pair<std::string, std::string>, std::size_t> incidence;
  std::vector<std::pair<std::uint64_t, std::size_t>> order;  // key, pos
  std::vector<std::pair<std::size_t, double>> coeffs;  // col, value
  for (std::size_t i = 0; i < rows.size(); ++i) {
    const auto& row = rows[i];
    auto& eh = element_of(row.class_name, row.variable_uid);
    ++eh.rows;
    eh.feed_label("R",
                  row.class_name.empty() ? std::format("?row{}", i)
                                         : element_label(row.class_name,
                                                         row.constraint_name,
                                                         row.variable_uid,
                                                         row.context));
    eh.feed_value(row.lowb);
    eh.feed_value(row.uppb);

    coeffs.clear();
    order.clear();
    for (const auto& [j, v] : row.cmap) {
      const auto c = static_cast<std::size_t>(j);
      if (c >= cols.size()) {
        continue;
      }
      order.emplace_back(col_keys[c], coeffs.size());
      coeffs.emplace_back(c, v);
      ++incidence[{std::string {row.class_name},
                   std::string {cols[c].class_name}}];
    }
    std::ranges::sort(order);
    for (const auto& pos : order | std::views::values) {
      const auto& [c, v] = coeffs[pos];
      eh.feed_label("A", col_labels[c]);
      eh.feed_value(v);
    }
  }

  fp.incidence.clear();
  for (const auto& [key, nnz] : incidence) {
    fp.incidence.push_back(FingerprintIncidence {
        .row_class = key.first,
        .col_class = key.second,
        .nnz = nnz,
    });
  }

  // Element -> class -> root.  `elements` is ordered by (class, uid).
  fp.value_classes.clear();
  for (auto& [key, eh] : elements) {
    if (fp.value_classes.empty()
        || fp.value_classes.back().class_name != key.first)
    {
      fp.value_classes.push_back(FingerprintClassDigest {
          .class_name = key.first,
          .exact = {},
          .rounded = {},
          .elements = {},
      });
    }
    fp.value_classes.back().elements.push_back(FingerprintElementDigest {
        .uid = key.second,
        .cols = eh.cols,
        .rows = eh.rows,
        .exact = eh.exact.hex_digest(),
        .rounded = eh.rounded.hex_digest(),
    });
  }
  Sha256 root_exact;
  Sha256 root_rounded;
  for (auto& cls : fp.value_classes) {
    Sha256 ce;
    Sha256 cr;
    for (const auto& e : cls.elements) {
      ce.update(std::format("{}:{}\n", e.uid, e.exact));
      cr.update(std::format("{}:{}\n", e.uid, e.rounded));
    }
    cls.exact = ce.hex_digest();
    cls.rounded = cr.hex_digest();
    root_exact.update(std::format("{}:{}\n", cls.class_name, cls.exact));
    root_rounded.update(std::format("{}:{}\n", cls.class_name, cls.rounded));
  }
  fp.values_exact = root_exact.hex_digest();
  fp.values_rounded = root_rounded.hex_digest();
}

template<typename Cols, typename Rows>
auto fingerprint_of(const Cols& cols, const Rows& rows, int level)
    -> LpFingerprint
{
  LpFingerprint fingerprint;
  fingerprint.level = level;

  // -- Collect column template and stats --
  std::set<FingerprintEntry> col_set;
  fingerprint.stats.total_cols = cols.size();

  for (const auto& col : cols) {
    if (col.class_name.empty()
        || std::holds_alternative<std::monostate>(col.context))
    {
      ++fingerprint.untracked_cols;
      continue;
    }
    col_set.insert(FingerprintEntry {
        .class_name = std::string(col.class_name),
        .variable_name = std::string(col.variable_name),
        .context_type = std::string(context_type_name(col.context)),
    });
    ++fingerprint.stats.cols_by_class[std::string(col.class_name)];
  }
  fingerprint.col_template.assign(col_set.begin(), col_set.end());

  // -- Collect row template and stats --
  std::set<FingerprintEntry> row_set;
  fingerprint.stats.total_rows = rows.size();

  for (const auto& row : rows) {
    if (row.class_name.empty()
        || std::holds_alternative<std::monostate>(row.context))
    {
      ++fingerprint.untracked_rows;
      continue;
    }
    row_set.insert(FingerprintEntry {
        .class_name = std::string(row.class_name),
        .variable_name = std::string(row.constraint_name),
        .context_type = std::string(context_type_name(row.context)),
    });
    ++fingerprint.stats.rows_by_class[std::string(row.class_name)];
  }
  fingerprint.row_template.assign(row_set.begin(), row_set.end());

  // -- Compute hashes --
  fingerprint.col_hash = hash_template(fingerprint.col_template);
  fingerprint.row_hash = hash_template(fingerprint.row_template);
  fingerprint.structural_hash =
      sha256_hex(fingerprint.col_hash + fingerprint.row_hash);

  if (level >= 2) {
    compute_value_digests(cols, rows, fingerprint);
  }
  return fingerprint;
}

}  // namespace

auto compute_lp_fingerprint(const std::vector<SparseCol>& cols,
                            const std::vector<SparseRow>& rows,
                            int level) -> LpFingerprint
{
  return fingerprint_of(cols, rows, level);
}

auto compute_lp_fingerprint(const StableVector<SparseCol>& cols,
                            const StableVector<SparseRow>& rows,
                            int level) -> LpFingerprint
{
  return fingerprint_of(cols, rows, level);
}

namespace
{

template<typename T>
void feed_vector(Sha256& h, std::string_view tag, const std::vector<T>& v)
{
  static_assert(std::is_trivially_copyable_v<T>);
  static_assert(std::endian::native == std::endian::little,
                "flat_lp_hash hashes little-endian bytes");
  h.update(tag);
  h.update(std::format(":{}:", v.size()));
  h.update(std::as_bytes(std::span(v)));
}

}  // namespace

std::string flat_lp_hash(const FlatLinearProblem& flat)
{
  Sha256 h;
  h.update(std::format("gtopt-flat-lp-v1:{}:{}:", flat.ncols, flat.nrows));
  feed_vector(h, "matbeg", flat.matbeg);
  feed_vector(h, "matind", flat.matind);
  feed_vector(h, "matval", flat.matval);
  feed_vector(h, "collb", flat.collb);
  feed_vector(h, "colub", flat.colub);
  feed_vector(h, "objval", flat.objval);
  feed_vector(h, "rowlb", flat.rowlb);
  feed_vector(h, "rowub", flat.rowub);
  feed_vector(h, "colint", flat.colint);
  feed_vector(h, "col_scales", flat.col_scales);
  feed_vector(h, "row_scales", flat.row_scales);
  feed_vector(h, "fast_start", flat.fast_start_cols);
  h.update(std::format("sos2:{}:", flat.sos2_sets.size()));
  for (const auto& set : flat.sos2_sets) {
    feed_vector(h, "set", set);
  }
  const std::vector<double> scalars {flat.scale_objective};
  feed_vector(h, "scale_objective", scalars);
  return h.hex_digest();
}

std::string fingerprint_summary_json(const LpFingerprint& fp)
{
  std::string out = std::format(
      R"({{"level": {}, "structural": "{}")", fp.level, fp.structural_hash);
  if (!fp.values_exact.empty()) {
    out += std::format(R"(, "values_exact": "{}", "values_rounded": "{}")",
                       fp.values_exact,
                       fp.values_rounded);
  }
  if (!fp.flat_hash.empty()) {
    out += std::format(R"(, "flat": "{}")", fp.flat_hash);
  }
  out += '}';
  return out;
}

// ── JSON output
// ───────────────────────────────────────────────────────────────

namespace
{

/// Escape a string for JSON output (handles quotes and backslashes).
auto fp_json_escape(std::string_view s) -> std::string
{
  // Names may come from Parquet / CSV: invalid UTF-8 becomes U+FFFD, so
  // the fingerprint file stays valid JSON.
  const auto repaired = repaired_utf8(s);
  std::string result;
  result.reserve(repaired.size());
  for (const char c : repaired) {
    if (c == '"' || c == '\\') {
      result += '\\';
    }
    result += c;
  }
  return result;
}

}  // namespace

void write_lp_fingerprint(const LpFingerprint& fingerprint,
                          const std::string& filepath,
                          int scene_uid,
                          int phase_uid)
{
  // Built in memory, committed atomically: the former
  // ofstream was never checked, and a missing directory threw.
  std::ostringstream out;

  out << "{\n";
  if (fingerprint.level >= 2) {
    out << "  \"version\": 2,\n";
    out << std::format("  \"level\": {},\n", fingerprint.level);
  } else {
    out << "  \"version\": 1,\n";
  }
  out << "  \"scene_uid\": " << as_label(scene_uid) << ",\n";
  out << "  \"phase_uid\": " << as_label(phase_uid) << ",\n";

  // -- structural section --
  out << "  \"structural\": {\n";

  // columns
  out << "    \"columns\": {\n";
  out << "      \"template\": [\n";
  for (const auto& [i, e] : enumerate(fingerprint.col_template)) {
    out << std::format(
        "        {{\"class\": \"{}\", \"variable\": \"{}\", "
        "\"context_type\": \"{}\"}}",
        fp_json_escape(e.class_name),
        fp_json_escape(e.variable_name),
        fp_json_escape(e.context_type));
    out << (i + 1 < fingerprint.col_template.size() ? ",\n" : "\n");
  }
  out << "      ],\n";
  out << std::format("      \"untracked_count\": {},\n",
                     fingerprint.untracked_cols);
  out << std::format("      \"hash\": \"{}\"\n", fingerprint.col_hash);
  out << "    },\n";

  // rows
  out << "    \"rows\": {\n";
  out << "      \"template\": [\n";
  for (const auto& [i, e] : enumerate(fingerprint.row_template)) {
    out << std::format(
        "        {{\"class\": \"{}\", \"constraint\": \"{}\", "
        "\"context_type\": \"{}\"}}",
        fp_json_escape(e.class_name),
        fp_json_escape(e.variable_name),
        fp_json_escape(e.context_type));
    out << (i + 1 < fingerprint.row_template.size() ? ",\n" : "\n");
  }
  out << "      ],\n";
  out << std::format("      \"untracked_count\": {},\n",
                     fingerprint.untracked_rows);
  out << std::format("      \"hash\": \"{}\"\n", fingerprint.row_hash);
  out << "    },\n";

  out << std::format("    \"hash\": \"{}\"\n", fingerprint.structural_hash);
  out << "  },\n";

  // -- stats section --
  out << "  \"stats\": {\n";
  out << std::format("    \"total_cols\": {},\n", fingerprint.stats.total_cols);
  out << std::format("    \"total_rows\": {},\n", fingerprint.stats.total_rows);

  // cols_by_class
  out << "    \"cols_by_class\": {\n";
  {
    size_t i = 0;
    for (const auto& [cls, count] : fingerprint.stats.cols_by_class) {
      out << std::format("      \"{}\": {}", fp_json_escape(cls), count);
      out << (++i < fingerprint.stats.cols_by_class.size() ? ",\n" : "\n");
    }
  }
  out << "    },\n";

  // rows_by_class
  out << "    \"rows_by_class\": {\n";
  {
    size_t i = 0;
    for (const auto& [cls, count] : fingerprint.stats.rows_by_class) {
      out << std::format("      \"{}\": {}", fp_json_escape(cls), count);
      out << (++i < fingerprint.stats.rows_by_class.size() ? ",\n" : "\n");
    }
  }
  out << "    }\n";

  out << "  }";

  // -- level 2: incidence + value Merkle tree --
  if (fingerprint.level >= 2) {
    out << ",\n  \"incidence\": [\n";
    for (const auto& [i, inc] : enumerate(fingerprint.incidence)) {
      out << std::format(
          R"(    {{"row_class": "{}", "col_class": "{}", "nnz": {}}})",
          fp_json_escape(inc.row_class),
          fp_json_escape(inc.col_class),
          inc.nnz);
      out << (i + 1 < fingerprint.incidence.size() ? ",\n" : "\n");
    }
    out << "  ],\n";
    out << "  \"values\": {\n";
    out << std::format("    \"exact\": \"{}\",\n", fingerprint.values_exact);
    out << std::format("    \"rounded\": \"{}\",\n",
                       fingerprint.values_rounded);
    out << "    \"classes\": [\n";
    for (const auto& [ci, cls] : enumerate(fingerprint.value_classes)) {
      out << std::format(
          "      {{\"class\": \"{}\", \"exact\": \"{}\", \"rounded\": \"{}\", "
          "\"elements\": [\n",
          fp_json_escape(cls.class_name),
          cls.exact,
          cls.rounded);
      for (const auto& [ei, e] : enumerate(cls.elements)) {
        out << std::format(
            "        {{\"uid\": {}, \"cols\": {}, \"rows\": {}, "
            "\"exact\": \"{}\", \"rounded\": \"{}\"}}",
            as_label(e.uid),
            e.cols,
            e.rows,
            e.exact,
            e.rounded);
        out << (ei + 1 < cls.elements.size() ? ",\n" : "\n");
      }
      out << "      ]}";
      out << (ci + 1 < fingerprint.value_classes.size() ? ",\n" : "\n");
    }
    out << "    ]\n";
    out << "  }";
  }

  // -- level 3: flat LP --
  if (!fingerprint.flat_hash.empty()) {
    out << ",\n  \"flat\": {\n";
    out << std::format("    \"sha256\": \"{}\",\n", fingerprint.flat_hash);
    out << std::format("    \"nnz\": {}\n", fingerprint.flat_nnz);
    out << "  }";
  }

  out << "\n}\n";

  // The parent directory is created by the atomic writer; a failure is
  // reported and counted (exit 7), never thrown out of the solve.
  if (auto w = fio::write_atomic(filepath, out.view(), fio::FileClass::bulk);
      !w)
  {
    record_output_write_failure(filepath, w.error().message());
  }
}

}  // namespace gtopt
