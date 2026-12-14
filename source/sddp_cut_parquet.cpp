/**
 * @file      sddp_cut_parquet.cpp
 * @brief     Apache Parquet save / load for SDDP cuts.
 * @date      2026-05-11
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The single canonical on-disk format for SDDP cuts.  Uses a typed
 * Arrow schema with a `list<struct<cls,var,uid,val>>` column for cut
 * coefficients — eliminating the variable-schema CSV tail and the
 * `{:.17g}` text-formatting dance.  Bit-exactness comes free from
 * float64 storage in Parquet.  The legacy CSV and JSON cut writers
 * were retired in 2026-05.
 *
 * On-disk schema (v4, 2026-06):
 *     type:      int8        (CutType enum's underlying uint8_t)
 *     phase:     int32
 *     scene:     int32
 *     iteration: int32       (direct, no longer extracted from a name field)
 *     extra:     int32       (4th element of IterationContext — multi-cut
 *                             sibling discriminator, sentinel -1 = unset)
 *     rhs:       float64
 *     coeffs:    list<struct<cls: utf8, var: utf8, uid: int32, val: float64>>
 *
 * Each coefficient identifies its state variable by the TYPED triple
 * (`cls` class name, `var` column name, `uid`).  All three are needed:
 * `uid` is namespaced by (class, var), not globally unique (e.g.
 * `Reservoir:efin:1` and `Sddp:alpha:1` coexist).  The low-cardinality
 * `cls`/`var` columns dictionary-compress to ~nothing.  Schema v4
 * replaced the v2/v3 packed `key: utf8` = "cls:var:uid" string, which
 * forced a split + `std::from_chars` re-parse on every load.  Cut files
 * are internal, single-version temporaries (written and read by the same
 * binary within one run / cascade), so NO legacy v2/v3 read path is kept.
 *
 * The legacy schema-v2 ``name: utf8`` column was dropped in 2026-05; cut
 * identity now lives in the structured ``CutKey {type, scene_uid,
 * phase_uid, iteration_index, extra}`` 5-tuple.  LP row labels are
 * still generated at install time by ``LabelMaker::make_row_label``
 * from the SparseRow metadata (class_name / constraint_name / uid /
 * context), but those are an LP-display concern and never serialised
 * back to the cut file.
 *
 * File metadata: KeyValueMetadata{version = "4", scale_objective = "<.17g>",
 * gtopt_fingerprint = <CutFingerprint::encode()>}.  The fingerprint records
 * the element name behind every state key, the scene / phase layout and
 * the cut space (physical), so a load can detect a reused uid, re-route a
 * multicut α by scene uid and resolve a renumbered element by name (see
 * `sddp_cut_transfer.hpp`).
 *
 * Append mode: Parquet has no row-level append, so `save_cuts_parquet(...,
 * append_mode=true)` writes a sibling file `<stem>.append-<stamp>.parquet`
 * in the same directory.  `load_cuts_parquet` globs `<stem>.parquet` and
 * every `<stem>.append-*.parquet` and merges them.
 */

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtopt/arrow_input_guards.hpp>
#include <gtopt/cut_seal.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/path_sandbox_arrow.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_io_internal.hpp>
#include <gtopt/sddp_cut_transfer.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/sha256.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>
#include <parquet/arrow/reader.h>
#include <parquet/arrow/writer.h>
#include <parquet/file_reader.h>

namespace gtopt
{
using namespace gtopt::detail;

namespace
{

auto make_io_error(const std::string& filepath, const std::string& detail)
    -> Error
{
  return Error {
      .code = ErrorCode::FileIOError,
      .message = std::format("{}: {}", filepath, detail),
  };
}

/// Coefficient struct type for the `coeffs` list column.
///
/// Schema v4 (post-2026-06): each coefficient stores the referenced state
/// variable's identity as THREE TYPED FIELDS — `cls` (class name), `var`
/// (column name) and `uid` (int32) — plus the `val`.  This replaces the
/// v2/v3 single packed `key: utf8` field that concatenated
/// ``"class:var:uid"`` and forced a string split + integer re-parse
/// (`std::from_chars`) on every load.  Typed columns are self-describing,
/// dictionary-compress the repetitive `cls`/`var` names, and remove the
/// brittle parse.  Legacy 2-field (`key`,`val`) files are still read (see
/// `load_cuts_parquet`).
auto make_coeff_struct_type() -> std::shared_ptr<arrow::DataType>
{
  return arrow::struct_({
      arrow::field("cls", arrow::utf8(), /*nullable=*/false),
      arrow::field("var", arrow::utf8(), /*nullable=*/false),
      arrow::field("uid", arrow::int32(), /*nullable=*/false),
      arrow::field("val", arrow::float64(), /*nullable=*/false),
  });
}

/// Build the Arrow schema for an SDDP cut file (with `scale_objective`
/// recorded in the file-level key-value metadata).
auto make_cuts_schema(const CutFingerprint& fingerprint)
    -> std::shared_ptr<arrow::Schema>
{
  const auto coeff_struct_type = make_coeff_struct_type();
  const auto kv = arrow::KeyValueMetadata::Make(
      {"version", "scale_objective", std::string {cut_fingerprint_meta_key}},
      {"4",
       std::format("{:.17g}", fingerprint.scale_objective),
       fingerprint.encode()});
  // Run manifest: tie the cut file to the run that wrote it.
  if (const auto id = active_manifest_id(); !id.empty()) {
    kv->Append(std::string {RunManifest::metadata_key}, id);
  }
  // Schema v3 (post-2026-05):
  //  * Drop the legacy ``name`` column — the 4-tuple
  //    ``(scene, phase, iteration, type)`` uniquely identifies every
  //    cut by construction (each SDDP iter's backward pass adds at
  //    most one optimality + one feasibility cut per
  //    ``(scene, phase)`` cell), so the human-readable name is
  //    redundant metadata for parquet.  Legacy ``name`` column is
  //    silently ignored on load.
  //  * ``type`` is the ``CutType`` enum's underlying ``uint8_t`` value
  //    (was previously a 1-char string "f"/"o"); see
  //    :enum:`gtopt::CutType` in
  //    ``include/gtopt/sddp_cut_store_enums.hpp``.  Legacy files
  //    written with the string form are tolerated on load via a
  //    runtime type check on the column.
  return arrow::schema(
      {
          arrow::field("type", arrow::int8(), /*nullable=*/false),
          arrow::field("phase", arrow::int32(), /*nullable=*/false),
          arrow::field("scene", arrow::int32(), /*nullable=*/false),
          arrow::field("iteration", arrow::int32(), /*nullable=*/false),
          // ``extra`` is :member:`StoredCut::extra` — the 4th element
          // of the source ``IterationContext``.  Required to keep
          // multi-cut feasibility siblings distinguishable on
          // save/load: forward-pass ``multi_cut`` mode emits multiple
          // fcuts per ``(scene, phase, iter)`` cell, all sharing
          // ``type=Feasibility``; the ``extra`` discriminator is
          // what makes the :class:`CutKey` 5-tuple unique.
          arrow::field("extra", arrow::int32(), /*nullable=*/false),
          arrow::field("rhs", arrow::float64(), /*nullable=*/false),
          arrow::field("coeffs",
                       arrow::list(coeff_struct_type),
                       /*nullable=*/false),
      },
      kv);
}

/// Hash chain over the cuts of one file, in file order (run manifest
/// only): `head_0 = SHA-256("gtopt-cut-chain-v1" NUL manifest_id)`,
/// `head_i = SHA-256(head_{i-1} || row_i)` with the canonical row
/// `type|scene|phase|iteration|extra|<rhs bits>|cls:var:uid=<bits>;...LF`
/// (IEEE-754 bits as 16 hex digits).  Cut files are rewritten in append
/// order, so the chain of an earlier save is a prefix of a later one:
/// recomputing it from the Parquet rows (gtopt_check_fingerprint) shows
/// that no cut was edited, dropped or inserted after the fact.
class CutChain
{
public:
  explicit CutChain(const std::string& manifest_id)
      : m_on_(!manifest_id.empty())
  {
    if (m_on_) {
      m_head_ =
          sha256_hex(std::string {"gtopt-cut-chain-v1"} + '\0' + manifest_id);
    }
  }

  [[nodiscard]] bool on() const noexcept { return m_on_; }

  void begin(
      int type, int scene, int phase, int iteration, int extra, double rhs)
  {
    m_row_ = std::format("{}|{}|{}|{}|{}|{:016x}|",
                         type,
                         scene,
                         phase,
                         iteration,
                         extra,
                         std::bit_cast<std::uint64_t>(rhs));
  }
  void coeff(std::string_view cls, std::string_view var, int uid, double v)
  {
    m_row_ += std::format(
        "{}:{}:{}={:016x};", cls, var, uid, std::bit_cast<std::uint64_t>(v));
  }
  void end()
  {
    m_row_ += '\n';
    m_head_ = sha256_hex(m_head_ + m_row_);
    ++m_count_;
  }

  [[nodiscard]] const std::string& head() const noexcept { return m_head_; }
  [[nodiscard]] std::size_t count() const noexcept { return m_count_; }

private:
  bool m_on_ {false};
  std::string m_head_;
  std::string m_row_;
  std::size_t m_count_ {0};
};

/// Fingerprint of the LP a cut file is written from: layout, sharing
/// mode and the element name behind every state key.
auto make_cut_fingerprint(
    const PlanningLP& planning_lp,
    double scale_objective,
    const flat_map<PhaseUid, PhaseIndex>& phase_map,
    const std::unordered_map<PhaseIndex, ColKeyMap>& phase_col_keys)
    -> CutFingerprint
{
  const auto& sim = planning_lp.simulation();
  CutFingerprint fp;
  fp.scale_objective = scale_objective;
  fp.sharing_mode = std::string {
      enum_name(planning_lp.options().sddp_cut_sharing_mode_enum())};
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    fp.scene_uids.push_back(static_cast<Uid>(sim.uid_of(si)));
  }
  std::vector<std::pair<PhaseIndex, PhaseUid>> phases;
  for (const auto& [uid, pi] : phase_map) {
    phases.emplace_back(pi, uid);
  }
  std::ranges::sort(phases);
  for (const auto& [pi, uid] : phases) {
    fp.phase_uids.push_back(static_cast<Uid>(uid));
  }
  // One pass over the name registry: (snake_case class, uid) → name.
  std::map<std::pair<std::string_view, Uid>, std::string_view> by_uid;
  for (const auto& [name_key, uid] : sim.ampl_element_names()) {
    by_uid.try_emplace({name_key.first, uid}, name_key.second);
  }
  for (const auto& [pi, col_keys] : phase_col_keys) {
    for (const auto& [col, info] : col_keys) {
      if (info.class_name == sddp_alpha_class_name) {
        continue;
      }
      auto key = std::pair {std::string {info.class_name}, info.uid};
      if (fp.names.contains(key)) {
        continue;
      }
      const LPClassName cls {info.class_name};
      const auto it = by_uid.find({cls.snake_case(), info.uid});
      if (it != by_uid.end() && !it->second.empty()) {
        fp.names.emplace(std::move(key), std::string {it->second});
      }
    }
  }
  return fp;
}

/// `gtopt.cut_seal.digest`: SHA-256 over `seal_digest_prefix` and one
/// canonical line per row (the `gtopt.cut_chain` row form,
/// `type|scene|phase|iteration|extra|<rhs bits>|cls:var:uid=<bits>;...`
/// with IEEE-754 bits as 16 hex digits).  Computed from the Arrow table on
/// both sides (writer and loader), so it is independent of how the rows
/// were built.  Returns the digest and the row count, or an error for an
/// unexpected layout.
auto cut_rows_digest(const arrow::Table& table)
    -> std::expected<std::pair<std::string, std::uint64_t>, std::string>
{
  Sha256 h;
  h.update(seal_digest_prefix);
  std::uint64_t count = 0;
  arrow::TableBatchReader reader {table};
  std::shared_ptr<arrow::RecordBatch> batch;
  std::string line;
  while (true) {
    if (const auto st = reader.ReadNext(&batch); !st.ok()) {
      return std::unexpected(st.ToString());
    }
    if (!batch) {
      break;
    }
    const auto type = std::dynamic_pointer_cast<arrow::Int8Array>(
        batch->GetColumnByName("type"));
    const auto phase = std::dynamic_pointer_cast<arrow::Int32Array>(
        batch->GetColumnByName("phase"));
    const auto scene = std::dynamic_pointer_cast<arrow::Int32Array>(
        batch->GetColumnByName("scene"));
    const auto iter = std::dynamic_pointer_cast<arrow::Int32Array>(
        batch->GetColumnByName("iteration"));
    const auto extra = std::dynamic_pointer_cast<arrow::Int32Array>(
        batch->GetColumnByName("extra"));
    const auto rhs = std::dynamic_pointer_cast<arrow::DoubleArray>(
        batch->GetColumnByName("rhs"));
    const auto coeffs = std::dynamic_pointer_cast<arrow::ListArray>(
        batch->GetColumnByName("coeffs"));
    if (!type || !phase || !scene || !iter || !extra || !rhs || !coeffs) {
      return std::unexpected("unexpected cut file layout (schema v4)");
    }
    const auto st =
        std::dynamic_pointer_cast<arrow::StructArray>(coeffs->values());
    if (!st) {
      return std::unexpected("coeffs column is not list<struct>");
    }
    const auto cls = std::dynamic_pointer_cast<arrow::StringArray>(
        st->GetFieldByName("cls"));
    const auto var = std::dynamic_pointer_cast<arrow::StringArray>(
        st->GetFieldByName("var"));
    const auto uid =
        std::dynamic_pointer_cast<arrow::Int32Array>(st->GetFieldByName("uid"));
    const auto val = std::dynamic_pointer_cast<arrow::DoubleArray>(
        st->GetFieldByName("val"));
    if (!cls || !var || !uid || !val) {
      return std::unexpected("coeffs struct missing cls/var/uid/val");
    }
    for (std::int64_t i = 0; i < batch->num_rows(); ++i) {
      line = std::format("{}|{}|{}|{}|{}|{:016x}|",
                         static_cast<int>(type->Value(i)),
                         scene->Value(i),
                         phase->Value(i),
                         iter->Value(i),
                         extra->Value(i),
                         std::bit_cast<std::uint64_t>(rhs->Value(i)));
      const auto b = coeffs->value_offset(i);
      const auto e = coeffs->value_offset(i + 1);
      if (b < 0 || e < b || e > st->length()) {
        return std::unexpected(std::format("bad list offsets at row {}", i));
      }
      for (auto k = b; k < e; ++k) {
        std::format_to(std::back_inserter(line),
                       "{}:{}:{}={:016x};",
                       cls->GetView(k),
                       var->GetView(k),
                       uid->Value(k),
                       std::bit_cast<std::uint64_t>(val->Value(k)));
      }
      line.push_back('\n');
      h.update(line);
      ++count;
    }
  }
  return std::pair {h.hex_digest(), count};
}

/// Check the seal of one loaded cut file: the row digest whenever the
/// file carries one, and the run id + HMAC when @p expect is set.
auto check_cut_seal(const arrow::Table& table,
                    const std::string& fname,
                    const CutSealKey* expect) -> std::expected<void, Error>
{
  const auto kv = table.schema()->metadata();
  const auto get = [&](std::string_view key) -> std::optional<std::string>
  {
    if (!kv) {
      return std::nullopt;
    }
    const auto i = kv->FindKey(key);
    return i < 0 ? std::nullopt : std::optional {kv->value(i)};
  };
  const auto digest = get(kv_seal_digest);
  if (!digest && expect == nullptr) {
    return {};
  }
  const auto fail = [&](std::string msg) -> std::expected<void, Error>
  {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message =
            std::format("cut seal: cut file {}: {}", fname, std::move(msg)),
    });
  };
  if (!digest) {
    return fail(
        "unsealed file where a sealed cascade hand-off was expected "
        "(no gtopt.cut_seal metadata)");
  }
  auto actual = cut_rows_digest(table);
  if (!actual) {
    return fail(
        std::format("cannot compute the row digest: {}", actual.error()));
  }
  if (actual->first != *digest) {
    return fail(std::format(
        "row digest mismatch: the metadata pins {} but the rows hash to {} "
        "(a cut was edited, added or removed)",
        *digest,
        actual->first));
  }
  const auto count = get(kv_seal_count);
  if (count && *count != std::format("{}", actual->second)) {
    return fail(std::format(
        "row count mismatch: {} declared, {} found", *count, actual->second));
  }
  if (expect == nullptr) {
    return {};
  }
  const auto run_id = get(kv_seal_run_id).value_or("");
  if (run_id != expect->run_id()) {
    return fail(std::format(
        "stale cut file from another run (run id '{}', this run '{}'): "
        "refused",
        run_id,
        expect->run_id()));
  }
  const auto hmac = get(kv_seal_hmac).value_or("");
  if (!expect->verify(seal_message(run_id, *digest, actual->second), hmac)) {
    return fail(
        "HMAC authentication failed: the file was not written by this run's "
        "cascade (forged or re-sealed)");
  }
  return {};
}

/// Build an Arrow Table from a span of StoredCut + a phase→ColKeyMap.
/// Returns the table or an Error.  The caller passes the fingerprint
/// so it can be stamped into the schema metadata.
auto build_cuts_table(
    std::span<const StoredCut> cuts,
    const flat_map<PhaseUid, PhaseIndex>& phase_map,
    const std::unordered_map<PhaseIndex, ColKeyMap>& phase_col_keys,
    const CutFingerprint& fingerprint,
    const std::string& filepath_for_error)
    -> std::expected<std::shared_ptr<arrow::Table>, Error>
{
  auto* pool = arrow::default_memory_pool();

  arrow::Int8Builder type_b {pool};
  arrow::Int32Builder phase_b {pool};
  arrow::Int32Builder scene_b {pool};
  arrow::Int32Builder iter_b {pool};
  arrow::Int32Builder extra_b {pool};
  arrow::DoubleBuilder rhs_b {pool};

  // List<Struct<cls, var, uid, val>> for coefficients (schema v4 —
  // typed columns replace the v2/v3 packed "cls:var:uid" key string).
  const auto coeff_struct_type = make_coeff_struct_type();
  const auto coeff_cls_b = std::make_shared<arrow::StringBuilder>(pool);
  const auto coeff_var_b = std::make_shared<arrow::StringBuilder>(pool);
  const auto coeff_uid_b = std::make_shared<arrow::Int32Builder>(pool);
  const auto coeff_val_b = std::make_shared<arrow::DoubleBuilder>(pool);
  const auto coeff_struct_b = std::make_shared<arrow::StructBuilder>(
      coeff_struct_type,
      pool,
      std::vector<std::shared_ptr<arrow::ArrayBuilder>> {
          coeff_cls_b,
          coeff_var_b,
          coeff_uid_b,
          coeff_val_b,
      });
  arrow::ListBuilder coeff_list_b {pool, coeff_struct_b};

  const auto reserve_status =
      [&](const arrow::Status& s) -> std::expected<void, Error>
  {
    if (!s.ok()) {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    return {};
  };
  if (auto e = reserve_status(type_b.Reserve(std::ssize(cuts))); !e) {
    return std::unexpected(e.error());
  }
  if (auto e = reserve_status(phase_b.Reserve(std::ssize(cuts))); !e) {
    return std::unexpected(e.error());
  }
  if (auto e = reserve_status(scene_b.Reserve(std::ssize(cuts))); !e) {
    return std::unexpected(e.error());
  }
  if (auto e = reserve_status(iter_b.Reserve(std::ssize(cuts))); !e) {
    return std::unexpected(e.error());
  }
  if (auto e = reserve_status(extra_b.Reserve(std::ssize(cuts))); !e) {
    return std::unexpected(e.error());
  }
  if (auto e = reserve_status(rhs_b.Reserve(std::ssize(cuts))); !e) {
    return std::unexpected(e.error());
  }

  CutChain chain {active_manifest_id()};

  for (const auto& cut : cuts) {
    if (chain.on()) {
      chain.begin(static_cast<int>(static_cast<std::uint8_t>(cut.type)),
                  static_cast<int>(cut.scene_uid),
                  static_cast<int>(cut.phase_uid),
                  static_cast<int>(uid_of(cut.iteration_index)),
                  cut.extra,
                  cut.rhs);
    }
    // Store the CutType enum directly as its underlying uint8_t
    // (matches the ``int8`` schema field); see
    // :enum:`gtopt::CutType`.
    if (const auto s = type_b.Append(
            static_cast<int8_t>(static_cast<std::uint8_t>(cut.type)));
        !s.ok())
    {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    if (const auto s = phase_b.Append(static_cast<int32_t>(cut.phase_uid));
        !s.ok())
    {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    if (const auto s = scene_b.Append(static_cast<int32_t>(cut.scene_uid));
        !s.ok())
    {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    if (const auto s =
            iter_b.Append(static_cast<int32_t>(uid_of(cut.iteration_index)));
        !s.ok())
    {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    if (const auto s = extra_b.Append(cut.extra); !s.ok()) {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    if (const auto s = rhs_b.Append(cut.rhs); !s.ok()) {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }

    // Start a new list element for this cut's coefficient vector.
    if (const auto s = coeff_list_b.Append(); !s.ok()) {
      return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
    }
    const auto pit = phase_map.find(cut.phase_uid);
    if (pit == phase_map.end()) {
      // Cut targets an unknown phase — write a non-resolving placeholder
      // for each coefficient so the file round-trips its structure but
      // the loader can surface the issue.  Empty `cls`/`var` never match
      // a registered state variable, so the loader skips (and warns on)
      // these — the same "surface the issue" semantics as the legacy
      // ``"{col}"`` packed key, now expressed in typed columns.
      for (const auto& [col, coeff] : cut.coefficients) {
        if (const auto s = coeff_struct_b->Append(); !s.ok()) {
          return std::unexpected(
              make_io_error(filepath_for_error, s.ToString()));
        }
        if (const auto s = coeff_cls_b->Append(std::string_view {}); !s.ok()) {
          return std::unexpected(
              make_io_error(filepath_for_error, s.ToString()));
        }
        if (const auto s = coeff_var_b->Append(std::string_view {}); !s.ok()) {
          return std::unexpected(
              make_io_error(filepath_for_error, s.ToString()));
        }
        if (const auto s =
                coeff_uid_b->Append(static_cast<int32_t>(col.value_of()));
            !s.ok())
        {
          return std::unexpected(
              make_io_error(filepath_for_error, s.ToString()));
        }
        if (const auto s = coeff_val_b->Append(coeff); !s.ok()) {
          return std::unexpected(
              make_io_error(filepath_for_error, s.ToString()));
        }
        if (chain.on()) {
          chain.coeff({}, {}, static_cast<int>(col.value_of()), coeff);
        }
      }
      if (chain.on()) {
        chain.end();
      }
      continue;
    }
    const auto& col_keys = phase_col_keys.at(pit->second);
    for (const auto& [col, coeff] : cut.coefficients) {
      const auto it = col_keys.find(col);
      if (it == col_keys.end()) {
        return std::unexpected(make_io_error(
            filepath_for_error,
            std::format("cut (phase={}, scene={}) references col {} that "
                        "is not a registered state variable",
                        cut.phase_uid,
                        cut.scene_uid,
                        col)));
      }
      // Typed coefficient identity: `cls` (class name), `var` (column
      // name) and `uid` are written as separate columns — no packed
      // ``cls:var:uid`` string and no integer re-parse on load.  All
      // three are needed to resolve the column: `uid` is namespaced by
      // (class, var), not globally unique.
      const auto& [cls, var, uid] = it->second;
      if (const auto s = coeff_struct_b->Append(); !s.ok()) {
        return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
      }
      if (const auto s = coeff_cls_b->Append(cls); !s.ok()) {
        return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
      }
      if (const auto s = coeff_var_b->Append(var); !s.ok()) {
        return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
      }
      if (const auto s = coeff_uid_b->Append(static_cast<int32_t>(uid));
          !s.ok())
      {
        return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
      }
      if (const auto s = coeff_val_b->Append(coeff); !s.ok()) {
        return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
      }
      if (chain.on()) {
        chain.coeff(cls, var, static_cast<int>(uid), coeff);
      }
    }
    if (chain.on()) {
      chain.end();
    }
  }

  std::shared_ptr<arrow::Array> type_a;
  std::shared_ptr<arrow::Array> phase_a;
  std::shared_ptr<arrow::Array> scene_a;
  std::shared_ptr<arrow::Array> iter_a;
  std::shared_ptr<arrow::Array> extra_a;
  std::shared_ptr<arrow::Array> rhs_a;
  std::shared_ptr<arrow::Array> coeffs_a;
  if (const auto s = type_b.Finish(&type_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }
  if (const auto s = phase_b.Finish(&phase_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }
  if (const auto s = scene_b.Finish(&scene_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }
  if (const auto s = iter_b.Finish(&iter_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }
  if (const auto s = extra_b.Finish(&extra_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }
  if (const auto s = rhs_b.Finish(&rhs_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }
  if (const auto s = coeff_list_b.Finish(&coeffs_a); !s.ok()) {
    return std::unexpected(make_io_error(filepath_for_error, s.ToString()));
  }

  auto schema = make_cuts_schema(fingerprint);
  if (chain.on()) {
    const auto kv = schema->metadata()->Copy();
    kv->Append("gtopt.cut_chain", chain.head());
    kv->Append("gtopt.cut_count", std::format("{}", chain.count()));
    schema = schema->WithMetadata(kv);
  }
  return arrow::Table::Make(
      std::move(schema),
      {type_a, phase_a, scene_a, iter_a, extra_a, rhs_a, coeffs_a});
}

/// Resolve the actual output path for a save call.  In append mode the
/// caller-supplied `filepath` is rewritten to a sibling with a unique
/// suffix so multiple appends never clobber each other.
auto resolve_save_path(const std::string& filepath, bool append_mode)
    -> std::string
{
  if (!append_mode) {
    return filepath;
  }
  const auto p = std::filesystem::path(filepath);
  const auto stamp =
      std::chrono::system_clock::now().time_since_epoch().count();
  const auto new_name =
      std::format("{}.append-{}.parquet", p.stem().string(), stamp);
  return (p.parent_path() / new_name).string();
}

}  // namespace

[[nodiscard]] auto save_cuts_parquet(std::span<const StoredCut> cuts,
                                     const PlanningLP& planning_lp,
                                     const std::string& filepath,
                                     bool append_mode,
                                     const CutParquetWriteOptions& extras)
    -> std::expected<void, Error>
{
  try {
    const auto parent = std::filesystem::path(filepath).parent_path();
    if (!parent.empty()) {
      sandbox_create_directories_or_throw(parent);
    }

    const auto& rep_li =
        planning_lp.system(first_scene_index(), first_phase_index())
            .linear_interface();
    const auto scale_obj = rep_li.scale_objective();

    const auto phase_map = build_phase_uid_map(planning_lp);
    const auto& sim = planning_lp.simulation();
    std::unordered_map<PhaseIndex, ColKeyMap> phase_col_keys;
    map_reserve(phase_col_keys, phase_map.size());
    for (const auto& [uid, pi] : phase_map) {
      phase_col_keys.try_emplace(
          pi, build_col_key_map(sim, first_scene_index(), pi));
    }

    auto table_result = build_cuts_table(
        cuts,
        phase_map,
        phase_col_keys,
        make_cut_fingerprint(planning_lp, scale_obj, phase_map, phase_col_keys),
        filepath);
    if (!table_result.has_value()) {
      return std::unexpected(table_result.error());
    }
    auto table = *table_result;
    if (extras.seal != nullptr && extras.seal->digest() != CutSealDigest::rows)
    {
      // The `file` seal covers the written bytes, so it is applied around
      // the writer (sealed_private_write), never inside it.
      return std::unexpected(make_io_error(
          filepath,
          "a 'file' cut seal is applied by sealed_private_write, not by the "
          "Parquet writer (pass the key there)"));
    }
    if (!extras.manifest_json.empty() || extras.seal != nullptr) {
      const auto kv = table->schema()->metadata()->Copy();
      if (!extras.manifest_json.empty()) {
        kv->Append("gtopt.cut_manifest", extras.manifest_json);
      }
      if (extras.seal != nullptr) {
        auto digest = cut_rows_digest(*table);
        if (!digest) {
          return std::unexpected(make_io_error(filepath, digest.error()));
        }
        kv->Append(std::string {kv_seal_run_id}, extras.seal->run_id());
        kv->Append(std::string {kv_seal_digest}, digest->first);
        kv->Append(std::string {kv_seal_count},
                   std::format("{}", digest->second));
        kv->Append(std::string {kv_seal_hmac},
                   extras.seal->hmac_hex(seal_message(
                       extras.seal->run_id(), digest->first, digest->second)));
      }
      table = table->ReplaceSchemaMetadata(kv);
    }

    const auto out_path = resolve_save_path(filepath, append_mode);

    parquet::WriterProperties::Builder props_builder;
    // Codecs (snappy / lz4 / zstd) give essentially zero size
    // reduction on cut tables — the row data is already mostly
    // dense small doubles after parquet's RLE_DICTIONARY encoding.
    // Skip the per-page codec framing overhead.
    props_builder.compression(parquet::Compression::UNCOMPRESSED);
    // Per-column min/max statistics are unused by the cut reader /
    // SDDP recovery path; disabling them trims the per-file metadata
    // footer.  Mirrors the same disable in `output_context.cpp`'s
    // per-(scene, phase) parquet writer — keeps all gtopt-emitted
    // parquets metadata-light by default.
    props_builder.disable_statistics();
    props_builder.disable_write_page_index();
    // Page CRC32 (`integrity_options.cut_page_checksum`, default on): the
    // loader verifies it, so a corrupted data page is reported as such.
    if (planning_lp.planning()
            .options.integrity_options.effective_cut_page_checksum())
    {
      props_builder.enable_page_checksum();
    }
    const auto props = props_builder.build();

    // `store_schema()` writes the Arrow schema (including its
    // KeyValueMetadata) into the Parquet file footer as
    // ``ARROW:schema``, so `version` / `scale_objective` survive the
    // write/read round-trip.  Without this flag, parquet::arrow
    // discards Arrow schema metadata on write.
    parquet::ArrowWriterProperties::Builder arrow_props_builder;
    arrow_props_builder.store_schema();
    const auto arrow_props = arrow_props_builder.build();

    if (extras.in_place) {
      // The caller's own atomic writer owns this path (a cascade
      // hand-off: `sealed_private_write`): write it in place.
      auto open_result = sandbox_open_output(out_path);
      if (!open_result.ok()) {
        return std::unexpected(
            make_io_error(out_path, open_result.status().ToString()));
      }
      const auto& out = *open_result;
      const auto s = parquet::arrow::WriteTable(*table,
                                                arrow::default_memory_pool(),
                                                out,
                                                /*chunk_size=*/1024UL * 1024UL,
                                                props,
                                                arrow_props);
      // Close in every case; the write error wins.
      const auto c = out->Close();
      if (!s.ok()) {
        return std::unexpected(make_io_error(out_path, s.ToString()));
      }
      if (!c.ok()) {
        return std::unexpected(make_io_error(out_path, c.ToString()));
      }
    } else if (auto w = fio::write_parquet_atomic(
                   out_path, *table, props, arrow_props, extras.file_class);
               !w)
    {
      // Atomic: the combined file is rewritten every
      // iteration; a full disk used to truncate the previous good cuts.
      return std::unexpected(make_io_error(out_path, w.error().message()));
    }

    SPDLOG_TRACE("SDDP: saved {} cuts to {}", cuts.size(), out_path);
    return {};
  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message =
            std::format("Error saving cuts to {}: {}", filepath, e.what()),
    });
  }
}

[[nodiscard]] auto save_scene_cuts_parquet(std::span<const StoredCut> cuts,
                                           SceneIndex scene_index,
                                           SceneUid scene_uid,
                                           const PlanningLP& planning_lp,
                                           const std::string& directory)
    -> std::expected<void, Error>
{
  try {
    sandbox_create_directories_or_throw(directory);

    const auto filepath = (std::filesystem::path(directory)
                           / std::format(sddp_file::scene_cuts_fmt, scene_uid))
                              .string();

    const auto& rep_li =
        planning_lp.system(scene_index, first_phase_index()).linear_interface();
    const auto scale_obj = rep_li.scale_objective();

    const auto phase_map = build_phase_uid_map(planning_lp);
    const auto& sim = planning_lp.simulation();
    std::unordered_map<PhaseIndex, ColKeyMap> phase_col_keys;
    map_reserve(phase_col_keys, phase_map.size());
    for (const auto& [uid, pi] : phase_map) {
      phase_col_keys.try_emplace(pi, build_col_key_map(sim, scene_index, pi));
    }

    auto table_result = build_cuts_table(
        cuts,
        phase_map,
        phase_col_keys,
        make_cut_fingerprint(planning_lp, scale_obj, phase_map, phase_col_keys),
        filepath);
    if (!table_result.has_value()) {
      return std::unexpected(table_result.error());
    }
    const auto& table = *table_result;

    parquet::WriterProperties::Builder props_builder;
    // Codecs (snappy / lz4 / zstd) give essentially zero size
    // reduction on cut tables — the row data is already mostly
    // dense small doubles after parquet's RLE_DICTIONARY encoding.
    // Skip the per-page codec framing overhead.
    props_builder.compression(parquet::Compression::UNCOMPRESSED);
    props_builder.disable_statistics();  // see rationale at first writer above
    props_builder.disable_write_page_index();
    if (planning_lp.planning()
            .options.integrity_options.effective_cut_page_checksum())
    {
      props_builder.enable_page_checksum();
    }
    const auto props = props_builder.build();
    // Keep the schema metadata (version, scale_objective, fingerprint).
    parquet::ArrowWriterProperties::Builder arrow_props_builder;
    arrow_props_builder.store_schema();
    const auto arrow_props = arrow_props_builder.build();
    // Atomic: a full disk keeps the previous per-scene
    // file instead of truncating it in place.
    if (auto w = fio::write_parquet_atomic(
            filepath, *table, props, arrow_props, fio::FileClass::bulk);
        !w)
    {
      return std::unexpected(make_io_error(filepath, w.error().message()));
    }

    SPDLOG_TRACE("SDDP: saved {} cuts for scene UID {} to {}",
                 cuts.size(),
                 scene_uid,
                 filepath);
    return {};
  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("Error saving scene UID {} cuts to {}: {}",
                               scene_uid,
                               directory,
                               e.what()),
    });
  }
}

// ─── Load ─────────────────────────────────────────────────────────────────

namespace
{

/// A load error of a cut seal (`cut seal: ` prefix: the cascade never
/// downgrades it to a warning).
auto seal_error(const std::string& fname, std::string_view detail) -> Error
{
  return Error {
      .code = ErrorCode::InvalidInput,
      .message = std::format("cut seal: cut file {}: {}", fname, detail),
  };
}

/// Open one Parquet file and return the materialised arrow::Table.
///
/// @param verify_crc  verify the Parquet page CRC32 of every page that
///        carries one (`integrity_options.cut_page_checksum`); a mismatch
///        is reported as "Parquet page CRC32 mismatch".
/// @param file_seal   when non-null (a `file` seal key), the file is read
///        once into memory, its `<file>.seal` MAC is checked over those
///        bytes and only then are the SAME bytes parsed.
///
/// ReadTable materialises the whole file, and a cut file can come from a
/// third party (copied between machines, hot-started from elsewhere):
/// bound the file bytes before a byte reaches the decoder and the row
/// count of the materialised table.
auto read_parquet_table(const std::string& filepath,
                        bool verify_crc,
                        const CutSealKey* file_seal)
    -> std::expected<std::shared_ptr<arrow::Table>, Error>
{
  constexpr std::int64_t max_cut_file_bytes =
      std::int64_t {1024} * 1024 * 1024;  // 1 GiB
  constexpr std::int64_t max_cut_rows = 50'000'000;

  auto open_result = sandbox_open_readable(filepath);
  if (!open_result.ok()) {
    return std::unexpected(
        make_io_error(filepath, open_result.status().ToString()));
  }
  record_input_file(manifest_role::cuts, filepath, "parquet");
  std::shared_ptr<arrow::io::RandomAccessFile> input = *open_result;
  // Close the OS handle on every exit, after the reader is gone: the
  // parquet reader's pre-buffer may keep a reference to the file past
  // ReadTable(), and Windows cannot delete a file that is still open.
  const ScopeExit close_input {[file = *open_result]
                               { std::ignore = file->Close(); }};

  auto size = input->GetSize();
  if (!size.ok()) {
    return std::unexpected(make_io_error(filepath, size.status().ToString()));
  }
  if (*size > max_cut_file_bytes) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = std::format(
            "{}: cut file is {} bytes, over the {}-byte limit: refused",
            filepath,
            *size,
            max_cut_file_bytes),
    });
  }

  if (file_seal != nullptr) {
    auto buffer = input->ReadAt(0, *size);
    if (!buffer.ok()) {
      return std::unexpected(
          make_io_error(filepath, buffer.status().ToString()));
    }
    const auto& buf = *buffer;
    const std::span<const std::uint8_t> bytes {
        buf->data(), static_cast<std::size_t>(buf->size())};
    if (auto ok = verify_file_seal(filepath, bytes, *file_seal); !ok) {
      return std::unexpected(seal_error(filepath, ok.error()));
    }
    input = std::make_shared<arrow::io::BufferReader>(buf);
  }

  auto reader_props = parquet::default_reader_properties();
  reader_props.set_page_checksum_verification(verify_crc);
  const auto crc_error = [&](const std::string& detail) -> Error
  {
    if (detail.contains("CRC")) {
      return Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "Parquet page CRC32 mismatch in cut file {}: a data page is "
              "corrupted ({})",
              filepath,
              detail),
      };
    }
    return make_io_error(filepath, detail);
  };

  parquet::arrow::FileReaderBuilder builder;
  if (const auto st = builder.Open(input, reader_props); !st.ok()) {
    return std::unexpected(crc_error(st.ToString()));
  }
  std::unique_ptr<parquet::arrow::FileReader> reader;
  if (const auto st =
          builder.memory_pool(arrow::default_memory_pool())->Build(&reader);
      !st.ok())
  {
    return std::unexpected(crc_error(st.ToString()));
  }

  std::shared_ptr<arrow::Table> table;
  try {
    auto otable = reader->ReadTable();
    if (!otable.ok()) {
      return std::unexpected(crc_error(otable.status().ToString()));
    }
    table = std::move(otable).ValueUnsafe();
  } catch (const std::exception& e) {
    return std::unexpected(crc_error(e.what()));
  }
  if (table->num_rows() > max_cut_rows) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = std::format(
            "{}: cut file has {} rows, over the {}-row limit: refused",
            filepath,
            table->num_rows(),
            max_cut_rows),
    });
  }
  reject_nan_in_float_columns(*table, filepath);
  return table;
}

/// Collect the main `<stem>.parquet` file plus every sibling
/// `<stem>.append-*.parquet` file in the same directory (sorted by name
/// for deterministic load order).
auto collect_parquet_files(const std::string& filepath)
    -> std::vector<std::string>
{
  const auto p = std::filesystem::path(filepath);
  const auto stem = p.stem().string();
  const auto dir = p.parent_path();

  std::vector<std::string> files;
  if (std::filesystem::exists(filepath)) {
    files.push_back(filepath);
  }
  if (std::filesystem::exists(dir)) {
    const auto prefix = stem + ".append-";
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      const auto name = entry.path().filename().string();
      if (name.starts_with(prefix) && name.ends_with(".parquet")) {
        files.push_back(entry.path().string());
      }
    }
  }
  std::ranges::sort(files);
  return files;
}

/// `"a, b, c"`.
auto join_keys(const std::vector<std::string>& keys) -> std::string
{
  std::string out;
  for (const auto& key : keys) {
    if (!out.empty()) {
      out += ", ";
    }
    out += key;
  }
  return out;
}

/// Add one cut row to the per-cell accumulator (matches the CSV loader's
/// pass-1 staging).
struct CellKey
{
  SceneIndex scene;
  PhaseIndex phase;
  friend constexpr auto operator<=>(const CellKey&, const CellKey&) = default;
};
struct CellCuts
{
  std::vector<SparseRow> opt;
  std::vector<SparseRow> feas;
};

}  // namespace

[[nodiscard]] auto load_cuts_parquet(
    PlanningLP& planning_lp,
    const std::string& filepath,
    [[maybe_unused]] double scale_alpha,
    [[maybe_unused]] const LabelMaker& label_maker,
    [[maybe_unused]] const StrongIndexVector<
        SceneIndex,
        StrongIndexVector<PhaseIndex, PhaseStateInfo>>* scene_phase_states,
    SDDPCutManager* cut_store,
    const CutLoadOptions& load_opts,
    const CutSealKey* expect_seal) -> std::expected<CutLoadResult, Error>
{
  const auto missing_key_mode = load_opts.missing_key_mode;
  try {
    const auto files = collect_parquet_files(filepath);
    if (files.empty()) {
      return std::unexpected(make_io_error(
          filepath,
          "no Parquet cut files found (looked for <stem>.parquet and "
          "sibling <stem>.append-*.parquet)"));
    }

    CutLoadResult result {};
    const auto& sim = planning_lp.simulation();
    const auto num_scenes = sim.scene_count();
    const auto phase_uid_to_index = build_phase_uid_map(planning_lp);

    // ── Key resolution in this LP (shared by every file) ──
    // Phase-state column of a key, memoised per (phase, key): the
    // registry scan is linear in the phase's state variables.
    std::map<std::pair<PhaseIndex, StateKey>, std::optional<int>> col_cache;
    const auto find_col = [&](PhaseIndex phase_index,
                              const StateKey& key) -> std::optional<int>
    {
      auto cache_key = std::pair {phase_index, key};
      if (const auto it = col_cache.find(cache_key); it != col_cache.end()) {
        return it->second;
      }
      const auto col = find_phase_state_col(sim,
                                            first_scene_index(),
                                            phase_index,
                                            key.cls,
                                            Uid {key.uid},
                                            [&key](std::string_view c)
                                            { return c == key.var; });
      const auto value = col
          ? std::optional<int> {static_cast<int>(col->value_of())}
          : std::nullopt;
      col_cache.emplace(std::move(cache_key), value);
      return value;
    };
    std::map<std::pair<std::string, Uid>, std::string> name_cache;
    const auto element_name_of = [&](std::string_view cls,
                                     Uid uid) -> std::string
    {
      auto key = std::pair {std::string {cls}, uid};
      if (const auto it = name_cache.find(key); it != name_cache.end()) {
        return it->second;
      }
      auto name =
          std::string {sim.lookup_ampl_element_name(LPClassName {cls}, uid)};
      name_cache.emplace(std::move(key), name);
      return name;
    };
    const auto element_uid_of = [&](std::string_view cls,
                                    std::string_view name) -> std::optional<Uid>
    {
      return sim.lookup_ampl_element_uid(LPClassName {cls}.snake_case(), name);
    };
    const auto current_sharing = std::string {
        enum_name(planning_lp.options().sddp_cut_sharing_mode_enum())};
    const auto multicut_name =
        std::string {enum_name(CutSharingMode::multicut)};

    // Per (scene, phase, type) accumulator — mirrors the CSV loader.
    flat_map<CellKey, CellCuts> accum;
    map_reserve(accum,
                static_cast<size_t>(num_scenes) * phase_uid_to_index.size());

    // Multicut cross-scene re-sharing of INHERITED optimality cuts.
    //
    // Under ``cut_sharing_mode=multicut`` each scene-LP carries the full
    // set of future-cost columns ``varphi_0..N-1`` (uid =
    // ``sddp_alpha_uid + source_scene``), priced at the M4 weight
    // ``w_r = p_s`` (``alpha_col_weights``; = 1/N under uniform
    // probabilities).  Within a level the
    // backward pass builds one cut on its own ``varphi_S`` and
    // ``share_cuts_for_phase`` BROADCASTS it onto ``varphi_S`` in EVERY
    // scene-LP — but that share is never persisted (only origin cuts go
    // through ``store_cut`` → the cut file).  So a naive per-scene load
    // routes each inherited cut back to ONLY its origin scene, leaving
    // ``varphi_s`` (s != self) UNCUT in every LP → those columns
    // free-fall to their 0 lower bound → the master future-cost term
    // ``(1/N)Σ_s varphi_s`` collapses → LB craters at iter-1 of every
    // cascade level (and on ``--recover`` reload).  Reconstruct the share
    // here: install each inherited optimality cut on its ``varphi_S`` in
    // ALL scene-LPs, but ``store_cut`` only the origin copy so the next
    // level's save stays origin-only (no N×-per-transition blow-up).
    //
    // ``markov`` shares the mechanics exactly: the broadcast must also be
    // reconstructed, and the cut's scene→state routing is resolved at
    // load time through the α coefficient's typed identity
    // (``Sddp:alpha:`` uid = ``sddp_alpha_uid + m(S)``), so no extra
    // routing logic is needed here (docs/formulation/sddp-markov.md §6).
    const auto load_sharing_mode =
        planning_lp.options().sddp_cut_sharing_mode_enum();
    const bool multicut_broadcast =
        load_sharing_mode == CutSharingMode::multicut
        || load_sharing_mode == CutSharingMode::markov;
    // Broadcast copies (install into the LP + replay buffer only — never
    // stored), keyed by DESTINATION (scene, phase) cell.
    flat_map<CellKey, CellCuts> accum_bcast;
    if (multicut_broadcast) {
      map_reserve(accum_bcast,
                  static_cast<size_t>(num_scenes) * phase_uid_to_index.size());
    }

    // De-dup across the full :class:`CutKey` 5-tuple — the same cut
    // may appear in multiple files (combined + append-deltas).  All
    // five components matter for uniqueness: ``scene_uid`` (so two
    // distinct cuts at the same (phase, iter) on different scenes
    // are kept separate), ``phase_uid``, ``iteration_index``,
    // ``type``, and ``extra`` (so multi-cut feasibility siblings
    // emitted by forward-pass ``multi_cut`` mode at the same
    // ``(scene, phase, iter, type=Feasibility)`` are not collapsed
    // into one on load).
    std::set<CutKey> loaded_keys;

    // `file` seal: MAC of the bytes in `<file>.seal`, checked before the
    // file is parsed; `rows` seal: the metadata digest + HMAC, checked
    // after.  The digest kind is the key's: a sidecar of another or an
    // unknown kind is refused.
    const CutSealKey* file_seal =
        expect_seal != nullptr && expect_seal->digest() == CutSealDigest::file
        ? expect_seal
        : nullptr;
    const CutSealKey* rows_seal = file_seal == nullptr ? expect_seal : nullptr;
    const bool verify_crc =
        planning_lp.planning()
            .options.integrity_options.effective_cut_page_checksum();
    for (const auto& fname : files) {
      if (rows_seal != nullptr) {
        auto sidecar = read_seal_sidecar(fname);
        if (!sidecar) {
          return std::unexpected(seal_error(fname, sidecar.error()));
        }
        if (sidecar->has_value()) {
          return std::unexpected(seal_error(
              fname,
              std::format("digest kind mismatch: a seal sidecar records "
                          "'{}', this run seals with '{}': refused",
                          (*sidecar)->kind,
                          seal_kind_tag(CutSealDigest::rows))));
        }
      }
      auto table_result = read_parquet_table(fname, verify_crc, file_seal);
      if (!table_result.has_value()) {
        return std::unexpected(table_result.error());
      }
      const auto& table = *table_result;
      if (auto sealed = check_cut_seal(*table, fname, rows_seal); !sealed) {
        return std::unexpected(std::move(sealed.error()));
      }

      // Fingerprint of the writer (absent in files from older binaries:
      // then uid-only matching, no name check, no α re-routing).
      std::optional<CutFingerprint> fingerprint;
      if (const auto& meta = table->schema()->metadata()) {
        const auto idx = meta->FindKey(cut_fingerprint_meta_key);
        if (idx >= 0) {
          auto decoded = CutFingerprint::decode(meta->value(idx));
          if (!decoded) {
            return std::unexpected(Error {
                .code = ErrorCode::InvalidInput,
                .message = std::format(
                    "{}: corrupt cut fingerprint: {}", fname, decoded.error()),
                .status = cut_transfer_refused_status,
            });
          }
          fingerprint = std::move(*decoded);
        }
      }
      if (fingerprint) {
        result.fingerprinted = true;
        // Coefficients and rhs must be physical: then neither the
        // writer's `scale_objective` nor its column scales enter, and a
        // level with another scaling reads them exactly (no rescale).
        if (fingerprint->cut_space != CutFingerprint::physical_space) {
          return std::unexpected(Error {
              .code = ErrorCode::InvalidInput,
              .message = std::format(
                  "{}: cuts are in '{}' space, only '{}' cuts can be "
                  "loaded",
                  fname,
                  fingerprint->cut_space,
                  CutFingerprint::physical_space),
              .status = cut_transfer_refused_status,
          });
        }
      } else {
        ++result.legacy_files;
      }
      // Multicut α columns are keyed by the writer's scene INDEX
      // (`sddp_alpha_uid + i`): re-route each by its scene UID so a
      // reordered or reduced scene array keeps every cut on its scene.
      std::function<std::optional<Uid>(Uid)> remap_alpha;
      if (fingerprint && fingerprint->sharing_mode == multicut_name
          && current_sharing == multicut_name)
      {
        remap_alpha = [&sim, &fp = *fingerprint, num_scenes](
                          Uid file_uid) -> std::optional<Uid>
        {
          const auto offset = file_uid - sddp_alpha_uid;
          if (offset < 0
              || std::cmp_greater_equal(offset, fp.scene_uids.size()))
          {
            return std::nullopt;
          }
          const auto scene_uid =
              fp.scene_uids[static_cast<std::size_t>(offset)];
          for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
            if (static_cast<Uid>(sim.uid_of(si)) == scene_uid) {
              return sddp_alpha_uid + static_cast<Uid>(to_size(si));
            }
          }
          return std::nullopt;
        };
      }
      const CutFingerprint* const fp_ptr =
          fingerprint ? &*fingerprint : nullptr;

      const auto type_col = table->GetColumnByName("type");
      const auto phase_col = table->GetColumnByName("phase");
      const auto scene_col = table->GetColumnByName("scene");
      const auto iter_col = table->GetColumnByName("iteration");
      const auto extra_col = table->GetColumnByName("extra");
      const auto rhs_col = table->GetColumnByName("rhs");
      const auto coeffs_col = table->GetColumnByName("coeffs");
      if (!type_col || !phase_col || !rhs_col || !coeffs_col) {
        return std::unexpected(make_io_error(
            fname, "missing one of required columns (type/phase/rhs/coeffs)"));
      }
      // ``scene`` and ``iteration`` are optional only for back-compat
      // with legacy parquet files that pre-date the schema v3 update.
      // For schema v3+ files (post-2026-05) both columns are present;
      // ``scene`` is required for per-scene routing (otherwise we
      // broadcast, multiplying cut counts by N_scenes per level) and
      // ``iteration`` replaces the dropped ``name`` column.  Legacy
      // ``name`` column (when present) is silently ignored.

      // Walk the rows in record batches: `TableBatchReader` re-slices every
      // column to common batch boundaries, so all arrays of a batch have
      // its length even when the columns are chunked differently (a
      // foreign / hand-made file, or a column Arrow split in one row
      // group).  Indexing every column with the `type` column's chunks
      // read out of range on such files.
      arrow::TableBatchReader batch_reader {*table};
      std::shared_ptr<arrow::RecordBatch> batch;
      int64_t row_base = 0;
      while (true) {
        if (const auto st = batch_reader.ReadNext(&batch); !st.ok()) {
          return std::unexpected(make_io_error(fname, st.ToString()));
        }
        if (!batch) {
          break;
        }
        // Schema v3 stores ``type`` as int8 (CutType enum's underlying
        // uint8_t); legacy files used a 1-char utf8 string ("f"/"o").
        // Detect both at runtime so old parquet files still load.
        const auto type_batch_col = batch->GetColumnByName("type");
        const auto type_int_arr =
            std::dynamic_pointer_cast<arrow::Int8Array>(type_batch_col);
        std::shared_ptr<arrow::StringArray> type_str_arr;
        if (!type_int_arr) {
          type_str_arr =
              std::dynamic_pointer_cast<arrow::StringArray>(type_batch_col);
        }
        const auto phase_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
            batch->GetColumnByName("phase"));
        std::shared_ptr<arrow::Int32Array> scene_arr;
        if (scene_col) {
          scene_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
              batch->GetColumnByName("scene"));
        }
        std::shared_ptr<arrow::Int32Array> iter_arr;
        if (iter_col) {
          iter_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
              batch->GetColumnByName("iteration"));
        }
        std::shared_ptr<arrow::Int32Array> extra_arr;
        if (extra_col) {
          extra_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
              batch->GetColumnByName("extra"));
        }
        const auto rhs_arr = std::dynamic_pointer_cast<arrow::DoubleArray>(
            batch->GetColumnByName("rhs"));
        const auto coeffs_arr = std::dynamic_pointer_cast<arrow::ListArray>(
            batch->GetColumnByName("coeffs"));
        if ((!type_int_arr && !type_str_arr) || !phase_arr || !rhs_arr
            || !coeffs_arr || (scene_col && !scene_arr)
            || (iter_col && !iter_arr) || (extra_col && !extra_arr))
        {
          return std::unexpected(make_io_error(
              fname, "unexpected column types — schema mismatch"));
        }
        const auto coeffs_struct =
            std::dynamic_pointer_cast<arrow::StructArray>(coeffs_arr->values());
        if (!coeffs_struct) {
          return std::unexpected(
              make_io_error(fname, "coeffs column is not list<struct>"));
        }
        // Schema v4 typed coeff columns (cls/var/uid/val).  Looked up by
        // NAME (no positional assumptions).  Cut files are internal,
        // single-version temporaries — no legacy (packed-key) fallback.
        const auto coeff_val_arr =
            std::dynamic_pointer_cast<arrow::DoubleArray>(
                coeffs_struct->GetFieldByName("val"));
        const auto coeff_cls_arr =
            std::dynamic_pointer_cast<arrow::StringArray>(
                coeffs_struct->GetFieldByName("cls"));
        const auto coeff_var_arr =
            std::dynamic_pointer_cast<arrow::StringArray>(
                coeffs_struct->GetFieldByName("var"));
        const auto coeff_uid_arr = std::dynamic_pointer_cast<arrow::Int32Array>(
            coeffs_struct->GetFieldByName("uid"));
        if (!coeff_val_arr || !coeff_cls_arr || !coeff_var_arr
            || !coeff_uid_arr)
        {
          return std::unexpected(make_io_error(
              fname, "coeffs struct missing cls/var/uid/val fields"));
        }

        const auto nrows = batch->num_rows();
        const auto coeff_len = coeff_val_arr->length();
        if (coeff_cls_arr->length() != coeff_len
            || coeff_var_arr->length() != coeff_len
            || coeff_uid_arr->length() != coeff_len)
        {
          return std::unexpected(make_io_error(
              fname, "coeffs struct fields have different lengths"));
        }
        const auto batch_base = row_base;
        row_base += nrows;
        for (int64_t i = 0; i < nrows; ++i) {
          // Schema v3 (int8): the CutType enumerator value; any other
          // byte is a corrupt file.  Legacy schema (utf8): map "f" →
          // Feasibility, anything else → Optimality.
          CutType cut_type = CutType::Optimality;
          if (type_int_arr) {
            const auto raw = type_int_arr->Value(i);
            if (std::cmp_equal(raw, std::to_underlying(CutType::Optimality))) {
              cut_type = CutType::Optimality;
            } else if (std::cmp_equal(raw,
                                      std::to_underlying(CutType::Feasibility)))
            {
              cut_type = CutType::Feasibility;
            } else {
              return std::unexpected(make_io_error(
                  fname,
                  std::format("row {}: invalid cut type {} (expected {} = "
                              "optimality or {} = feasibility)",
                              batch_base + i,
                              static_cast<int>(raw),
                              std::to_underlying(CutType::Optimality),
                              std::to_underlying(CutType::Feasibility))));
            }
          } else if (type_str_arr->GetView(i) == "f") {
            cut_type = CutType::Feasibility;
          }
          // The coefficient list of this row must lie inside the struct
          // children (checked here, before the row is routed anywhere).
          const auto list_start = coeffs_arr->value_offset(i);
          const auto list_end = coeffs_arr->value_offset(i + 1);
          if (list_start < 0 || list_end < list_start || list_end > coeff_len) {
            return std::unexpected(make_io_error(
                fname,
                std::format("row {}: coeffs list offsets [{}, {}) outside "
                            "the {} stored coefficients",
                            batch_base + i,
                            list_start,
                            list_end,
                            coeff_len)));
          }
          const auto phase_uid = make_uid<Phase>(phase_arr->Value(i));
          const auto rhs = rhs_arr->Value(i);

          // Read scene_uid (sentinel 0 if column absent → legacy file).
          const auto row_scene_uid =
              scene_arr ? make_uid<Scene>(scene_arr->Value(i)) : SceneUid {};
          // Read the iteration from the ``iteration`` column (schema
          // v3+).  The WRITER stores the 1-based ``IterationUid``
          // (``uid_of(cut.iteration_index)`` above), so convert back to
          // the 0-based ``IterationIndex`` via ``index_of`` — reading
          // the uid AS an index (pre-2026-07-08 behaviour) shifted
          // every loaded cut's iteration by +1 per save/load cycle
          // (caught by the AR Parquet round-trip test).  ``max(…, 1)``
          // guards a hypothetical 0 value in a hand-written file.
          // Legacy parquet files that pre-date the schema update don't
          // have this column and report iter 0 — the caller's
          // ``max_iteration`` tracker would then under-count for
          // hot-start offset, but the routing + dedup still works
          // correctly.
          const auto cut_iter_idx = load_opts.iteration_shift
              + (iter_arr ? index_of(make_uid<Iteration>(
                                std::max(iter_arr->Value(i), int32_t {1})))
                          : IterationIndex {});
          // ``extra`` defaults to 0 for legacy files (schema v3+
          // emits this column; older files don't).  Zero is a safe
          // default for single-cut paths; multi-cut feasibility cuts
          // would have unique non-zero ``extra`` values when written
          // by a current emitter.
          const auto cut_extra = extra_arr ? extra_arr->Value(i) : 0;
          const auto row_key = CutKey {
              .type = cut_type,
              .scene_uid = row_scene_uid,
              .phase_uid = phase_uid,
              .iteration_index = cut_iter_idx,
              .extra = cut_extra,
          };
          if (!loaded_keys.insert(row_key).second) {
            continue;  // already seen (combined + append duplicate)
          }
          // Check before recording: `read_keys_out` may alias `skip_keys`.
          const bool skip_row = load_opts.skip_keys != nullptr
              && load_opts.skip_keys->contains(row_key);
          if (load_opts.read_keys_out != nullptr) {
            load_opts.read_keys_out->insert(row_key);
          }
          if (skip_row) {
            ++result.duplicates_skipped;  // already installed in this LP
            continue;
          }
          ++result.rows_read;

          const auto pit = phase_uid_to_index.find(phase_uid);
          if (pit == phase_uid_to_index.end()) {
            // Counted and reported by the caller's transfer report.
            ++result.cuts_phase_lost;
            if (result.lost_phase_uids.size()
                    < CutLoadResult::max_reported_missing_keys
                && std::ranges::find(result.lost_phase_uids, phase_uid)
                    == result.lost_phase_uids.end())
            {
              result.lost_phase_uids.push_back(phase_uid);
            }
            SPDLOG_DEBUG(
                "SDDP load_cuts_parquet: unknown phase UID {} in {} at row "
                "{}, skipping",
                phase_uid,
                fname,
                i);
            continue;
          }
          const auto phase_index = pit->second;

          result.max_iteration = std::max(result.max_iteration, cut_iter_idx);

          // Resolve coefficient list for this row: by uid, by element
          // name, then through the transition's state map
          // (`transform_cut_coefficients`).
          std::vector<std::pair<StateKey, double>> file_coeffs;
          file_coeffs.reserve(static_cast<size_t>(list_end - list_start));
          for (int64_t k = list_start; k < list_end; ++k) {
            // Schema v4 — the typed (class, var, uid) identity.  All three
            // are needed: ``uid`` is namespaced by (class, var), not
            // globally unique (``Reservoir:efin:1`` and ``Sddp:alpha:1``
            // coexist).
            file_coeffs.emplace_back(
                StateKey {
                    .cls = std::string {coeff_cls_arr->GetView(k)},
                    .var = std::string {coeff_var_arr->GetView(k)},
                    .uid = coeff_uid_arr->Value(k),
                },
                coeff_val_arr->Value(k));
          }
          const CutKeyResolver resolver {
              .find_col = [&find_col, phase_index](const StateKey& key)
              { return find_col(phase_index, key); },
              .name_of = element_name_of,
              .uid_of = element_uid_of,
              .remap_alpha = remap_alpha,
          };
          auto transformed = transform_cut_coefficients(
              file_coeffs, fp_ptr, load_opts, resolver);
          result.coeffs_total += transformed.total;
          result.coeffs_identity += transformed.identity;
          result.coeffs_by_name += transformed.by_name;
          result.coeffs_mapped += transformed.mapped;
          result.coeffs_unmapped += transformed.unmapped;
          result.alpha_remapped += transformed.alpha_remapped;
          if (transformed.mapped > 0 || transformed.by_name > 0) {
            ++result.cuts_transformed;
          }
          for (auto& key : transformed.mismatch_keys) {
            ++result.key_mismatches;
            if (result.mismatch_keys.size()
                < CutLoadResult::max_reported_missing_keys)
            {
              result.mismatch_keys.push_back(std::move(key));
            }
          }
          for (auto& key : transformed.unmapped_keys) {
            if (result.missing_keys.size()
                    < CutLoadResult::max_reported_missing_keys
                && std::ranges::find(result.missing_keys, key)
                    == result.missing_keys.end())
            {
              result.missing_keys.push_back(std::move(key));
            }
          }
          // A key mismatch (reused uid) under `key_mismatch = error` is
          // never installed; under `warn` it was re-resolved by name or
          // counted as unmapped.
          const int row_mismatched =
              load_opts.key_mismatch == CutKeyMismatchMode::error
              ? transformed.mismatched
              : 0;
          const int row_missing = transformed.unmapped + row_mismatched;
          if (row_missing > 0) {
            ++result.cuts_with_missing_keys;
            if (missing_key_mode != CutMissingKeyMode::drop
                || row_mismatched > 0)
            {
              // skip_cut: leaving the cut out keeps the inherited set a
              // valid relaxation.  error (and every key mismatch): counted
              // here, reported after the scan (nothing is installed).
              ++result.cuts_skipped;
              continue;
            }
            result.coeffs_dropped += row_missing;
          }
          struct ResolvedCoeff
          {
            ColIndex col;
            double coeff;
          };
          std::vector<ResolvedCoeff> resolved_coeffs;
          resolved_coeffs.reserve(transformed.cols.size());
          for (const auto& [col, coeff] : transformed.cols) {
            resolved_coeffs.push_back({.col = ColIndex {col}, .coeff = coeff});
          }

          // Apply the loader-side noise filter (same logic as CSV path).
          if (!resolved_coeffs.empty()) {
            const auto cut_coeff_eps =
                planning_lp.options().sddp_cut_coeff_eps();
            double row_max = 0.0;
            for (const auto& rc : resolved_coeffs) {
              row_max = std::max(row_max, std::abs(rc.coeff));
            }
            const double drop_threshold = cut_coeff_eps * row_max;
            // Legacy plain drop (can invalidate the cut).  Under
            // `cut_coeff_safe_drop` the install-time filter
            // (`LinearInterface::filter_cut_row`) drops these terms and
            // relaxes the bound by their worst case over the box.
            if (drop_threshold > 0.0
                && !planning_lp.options().sddp_cut_coeff_safe_drop())
            {
              std::erase_if(resolved_coeffs,
                            [drop_threshold](const ResolvedCoeff& rc)
                            { return std::abs(rc.coeff) < drop_threshold; });
            }
          }

          // Build the SparseRow template.
          auto row = SparseRow {
              .lowb = rhs,
              .uppb = LinearProblem::DblMax,
              .variable_uid = phase_uid,
          };
          // A feasibility cut gets its own constraint name: an optimality
          // and a feasibility cut of one (scene, phase, iteration, extra)
          // otherwise share the row label and the second one is refused
          // as a duplicate (every file holding both types failed to load).
          (cut_type == CutType::Feasibility ? sddp_loaded_fcut_tag
                                            : sddp_loaded_cut_tag)
              .apply_to(row);

          // Preserve the original ``extra`` discriminator (from the
          // parquet column).  Falls back to ``result.count`` for
          // legacy files that lack the ``extra`` column — preserves
          // per-load uniqueness even when on-disk metadata is
          // incomplete.
          const auto cut_offset = extra_arr ? cut_extra : result.count;
          const auto phase_uid_ctx = sim.uid_of(phase_index);

          // Build a row destined for ``dest_scene`` with an explicit
          // ``ctx_extra`` context discriminator.  ``ctx_extra`` ENCODES
          // THE ORIGIN scene (not the destination) so that, when a cut
          // is broadcast under multicut, the N copies landing on one
          // destination LP — one per origin scene — carry distinct
          // ``(scene_uid, phase_uid, iter_uid, extra)`` contexts and so
          // never collide on the duplicate-label invariant.
          const auto build_dest_row = [&](SceneIndex dest_scene, int ctx_extra)
          {
            auto scene_row = row;
            scene_row.context = make_iteration_context(sim.uid_of(dest_scene),
                                                       phase_uid_ctx,
                                                       uid_of(cut_iter_idx),
                                                       ctx_extra);
            for (const auto& [col, coeff] : resolved_coeffs) {
              scene_row[col] = coeff;
            }
            return scene_row;
          };

          const auto push_to = [&](flat_map<CellKey, CellCuts>& dst,
                                   SceneIndex scene_idx,
                                   SparseRow&& scene_row)
          {
            auto& cell =
                dst[CellKey {.scene = scene_idx, .phase = phase_index}];
            if (cut_type == CutType::Optimality) {
              cell.opt.push_back(std::move(scene_row));
            } else {
              cell.feas.push_back(std::move(scene_row));
            }
          };

          if (scene_arr) {
            // Per-scene routing (the file has a ``scene`` column).  This
            // sends each inherited cut to its ORIGIN scene's cell — the
            // copy that is both installed AND ``store_cut``'d (so the
            // next save stays origin-only).  Without per-scene routing
            // for the stored copy, each cut would be persisted N× and
            // the cut file would explode by N_scenes at every level
            // transition (observed 6 400 → 104 800 → 1 679 560 across
            // the large hydrothermal case's 3 transitions).
            const auto scene_uid_val = make_uid<Scene>(scene_arr->Value(i));
            // Resolve scene_uid → scene_index.  Skip the cut when the
            // uid doesn't match any scene in the current simulation
            // (e.g. saved from a run with a different scene_array).
            SceneIndex target_scene {};
            bool scene_found = false;
            for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes))
            {
              if (sim.uid_of(scene_index) == scene_uid_val) {
                target_scene = scene_index;
                scene_found = true;
                break;
              }
            }
            if (!scene_found) {
              // Counted and reported by the caller's transfer report.
              ++result.cuts_scene_lost;
              SPDLOG_DEBUG(
                  "SDDP load_cuts_parquet: unknown scene UID {} in {}, "
                  "skipping cut at iter {}",
                  scene_uid_val,
                  fname,
                  cut_iter_idx);
              continue;
            }
            // Origin-encoded context discriminator: shared by the origin
            // install below and every broadcast copy of THIS cut, so all
            // copies of one origin cut differ only by destination scene
            // — and copies from different origins differ in ``ctx_extra``.
            const auto origin_idx = static_cast<int>(target_scene.value_of());
            const int ctx_extra =
                (cut_offset * static_cast<int>(num_scenes)) + origin_idx;
            push_to(
                accum, target_scene, build_dest_row(target_scene, ctx_extra));
            // Multicut: reconstruct ``share_cuts_for_phase`` for this
            // inherited optimality cut — install (LP + replay only, never
            // stored) on its ``varphi_S`` in every OTHER scene-LP.
            if (multicut_broadcast && cut_type == CutType::Optimality) {
              for (const auto dest : iota_range<SceneIndex>(0, num_scenes)) {
                if (dest == target_scene) {
                  continue;  // origin already pushed (+ stored) above
                }
                push_to(accum_bcast, dest, build_dest_row(dest, ctx_extra));
              }
            }
          } else {
            // Legacy fallback: broadcast to every scene.
            for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes))
            {
              push_to(
                  accum, scene_index, build_dest_row(scene_index, cut_offset));
            }
          }
          ++result.count;
        }
      }
    }

    if (load_opts.key_mismatch == CutKeyMismatchMode::error
        && result.key_mismatches > 0)
    {
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "cuts in {} name state keys whose uid now belongs to a "
              "DIFFERENT element ({} coefficient(s): {}{}); the cuts would "
              "be applied to the wrong element.  Keep element uids stable "
              "across the transition, or set inherit_cuts_key_mismatch = "
              "warn to re-resolve them by name",
              filepath,
              result.key_mismatches,
              join_keys(result.mismatch_keys),
              std::cmp_greater(result.key_mismatches,
                               result.mismatch_keys.size())
                  ? ", ..."
                  : ""),
          .status = cut_transfer_refused_status,
      });
    }

    if (missing_key_mode == CutMissingKeyMode::error
        && result.cuts_with_missing_keys > 0)
    {
      result.cuts_skipped = 0;
      return std::unexpected(Error {
          .code = ErrorCode::InvalidInput,
          .message = std::format(
              "cuts in {} reference state keys that do not resolve in this "
              "LP ({}); set inherit_cuts_missing_key = skip_cut or drop to "
              "load them anyway",
              filepath,
              format_missing_key_summary(result)),
          .status = cut_transfer_refused_status,
      });
    }

    // Bulk install per cell (mirrors the CSV loader's pass 2).
    //
    // When ``cut_store`` is non-null we also push each loaded cut into
    // the manager via ``store_cut`` so its per-scene vectors include
    // these inherited cuts.  Without this, downstream operations like
    // ``SDDPCutManager::forget_first_cuts(N)`` walk a store that
    // doesn't know about the loaded rows and delete the wrong LP rows
    // — root cause of the cascade ``forget`` + compress-mode crash.
    for (auto&& [cell_key, cell_cuts] : accum) {
      const auto [scene_index, phase_index] =
          std::pair {cell_key.scene, cell_key.phase};
      const auto scene_uid_val = sim.uid_of(scene_index);
      const auto phase_uid_val = sim.uid_of(phase_index);

      if (!cell_cuts.opt.empty()) {
        auto& li =
            planning_lp.system(scene_index, phase_index).linear_interface();
        // Capture base row index BEFORE add_rows so each cut's
        // assigned row index can be reconstructed as ``base + i``.
        const auto base_row = static_cast<std::size_t>(li.get_numrows());
        for (auto& cut : cell_cuts.opt) {
          std::ignore = li.filter_cut_row(
              cut, planning_lp.options().sddp_cut_coeff_eps());
        }
        li.add_rows(cell_cuts.opt);
        for (const auto& cut : cell_cuts.opt) {
          li.record_cut_row(cut);
        }
        // Release / floor α only once the rows are in `active_cuts()`:
        // the floor is derived from them (see `add_cut_row`).
        bound_alpha_for_cuts(
            planning_lp, scene_index, phase_index, cell_cuts.opt);
        if (cut_store != nullptr) {
          for (std::size_t i = 0; i < cell_cuts.opt.size(); ++i) {
            cut_store->store_cut(scene_index,
                                 phase_index,
                                 cell_cuts.opt[i],
                                 CutType::Optimality,
                                 RowIndex {static_cast<int>(base_row + i)},
                                 scene_uid_val,
                                 phase_uid_val);
          }
        }
      }

      if (!cell_cuts.feas.empty()) {
        auto& li =
            planning_lp.system(scene_index, phase_index).linear_interface();
        const auto base_row = static_cast<std::size_t>(li.get_numrows());
        for (auto& cut : cell_cuts.feas) {
          std::ignore = li.filter_cut_row(
              cut, planning_lp.options().sddp_cut_coeff_eps());
        }
        li.add_rows(cell_cuts.feas);
        for (const auto& cut : cell_cuts.feas) {
          li.record_cut_row(cut);
        }
        if (cut_store != nullptr) {
          for (std::size_t i = 0; i < cell_cuts.feas.size(); ++i) {
            cut_store->store_cut(scene_index,
                                 phase_index,
                                 cell_cuts.feas[i],
                                 CutType::Feasibility,
                                 RowIndex {static_cast<int>(base_row + i)},
                                 scene_uid_val,
                                 phase_uid_val);
          }
        }
      }
    }

    // Multicut share reconstruction (install-only — NEVER stored): add
    // each inherited optimality cut to its ``varphi_S`` in every
    // non-origin scene-LP.  These rows mirror ``share_cuts_for_phase``;
    // they live only in the live LP + the low-memory replay buffer (via
    // ``record_cut_row``), exactly as the within-level broadcast does, so
    // the cut store stays origin-only and the next level's save does not
    // multiply by N_scenes.  ``bound_alpha_for_cut`` releases whichever
    // ``varphi_s`` each cut references in the destination LP.
    for (auto&& [cell_key, cell_cuts] : accum_bcast) {
      if (cell_cuts.opt.empty()) {
        continue;
      }
      const auto [scene_index, phase_index] =
          std::pair {cell_key.scene, cell_key.phase};
      auto& li =
          planning_lp.system(scene_index, phase_index).linear_interface();
      for (auto& cut : cell_cuts.opt) {
        std::ignore =
            li.filter_cut_row(cut, planning_lp.options().sddp_cut_coeff_eps());
      }
      li.add_rows(cell_cuts.opt);
      for (const auto& cut : cell_cuts.opt) {
        li.record_cut_row(cut);
      }
      bound_alpha_for_cuts(
          planning_lp, scene_index, phase_index, cell_cuts.opt);
    }

    SPDLOG_TRACE("SDDP: loaded {} cuts from {} parquet file(s)",
                 result.count,
                 files.size());
    return result;
  } catch (const std::exception& e) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message =
            std::format("Error loading cuts from {}: {}", filepath, e.what()),
    });
  }
}

auto format_missing_key_summary(const CutLoadResult& result) -> std::string
{
  if (result.cuts_with_missing_keys == 0) {
    return {};
  }
  auto keys = join_keys(result.missing_keys);
  if (result.missing_keys.size() >= CutLoadResult::max_reported_missing_keys) {
    keys += ", ...";
  }
  return std::format(
      "{} cut(s) reference unresolved state keys [{}]: {} coefficient(s) "
      "dropped, {} cut(s) skipped",
      result.cuts_with_missing_keys,
      keys,
      result.coeffs_dropped,
      result.cuts_skipped);
}

auto format_cut_transfer_report(const CutLoadResult& result) -> std::string
{
  const auto pct = [](int part, int whole)
  { return whole > 0 ? 100.0 * part / whole : 0.0; };
  const int lost = result.cuts_lost();
  std::string out = std::format(
      "{} cut row(s) read, {} installed, {} LOST ({:.1f}%: {} skipped for "
      "unresolved keys, {} unknown phase, {} unknown scene)",
      result.rows_read,
      result.count,
      lost,
      pct(lost, result.rows_read),
      result.cuts_skipped,
      result.cuts_phase_lost,
      result.cuts_scene_lost);
  out += std::format(
      "\n    coefficients: {} = {} by uid + {} by name + {} through the "
      "state map + {} UNMAPPED ({:.1f}%){}",
      result.coeffs_total,
      result.coeffs_identity,
      result.coeffs_by_name,
      result.coeffs_mapped,
      result.coeffs_unmapped,
      pct(result.coeffs_unmapped, result.coeffs_total),
      result.coeffs_dropped > 0
          ? std::format(", {} dropped from kept cuts (drop mode)",
                        result.coeffs_dropped)
          : std::string {});
  if (result.alpha_remapped > 0) {
    out +=
        std::format("\n    {} multicut α coefficient(s) re-routed by scene uid",
                    result.alpha_remapped);
  }
  if (!result.missing_keys.empty()) {
    out += std::format(
        "\n    first unresolved keys: {}{}",
        join_keys(result.missing_keys),
        result.missing_keys.size() >= CutLoadResult::max_reported_missing_keys
            ? ", ..."
            : "");
  }
  if (result.key_mismatches > 0) {
    out +=
        std::format("\n    {} key(s) whose uid names a DIFFERENT element: {}",
                    result.key_mismatches,
                    join_keys(result.mismatch_keys));
  }
  if (!result.lost_phase_uids.empty()) {
    std::string phases;
    for (const auto uid : result.lost_phase_uids) {
      phases += phases.empty() ? "" : ", ";
      phases += std::to_string(static_cast<Uid>(uid));
    }
    out += std::format("\n    phase uid(s) not in this LP: {}", phases);
  }
  if (result.legacy_files > 0) {
    out += std::format(
        "\n    {} file(s) without a fingerprint: uid-only matching, no "
        "element-name check",
        result.legacy_files);
  }
  return out;
}

auto cut_transfer_needs_report(const CutLoadResult& result) noexcept -> bool
{
  return result.cuts_lost() > 0 || result.coeffs_unmapped > 0
      || result.coeffs_by_name > 0 || result.coeffs_mapped > 0
      || result.key_mismatches > 0 || result.alpha_remapped > 0;
}

[[nodiscard]] auto load_scene_cuts_from_directory_parquet(
    PlanningLP& planning_lp,
    const std::string& directory,
    double scale_alpha,
    const LabelMaker& label_maker,
    const StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, PhaseStateInfo>>*
        scene_phase_states,
    SDDPCutManager* cut_store) -> std::expected<CutLoadResult, Error>
{
  CutLoadResult total {};

  if (!std::filesystem::exists(directory)) {
    return total;  // No directory = no cuts to load (not an error)
  }

  // The combined `sddp_cuts.parquet` and the `scene_*.parquet` files hold
  // the same cuts: one key set across the files installs each cut once
  // (a second copy collided on its row label and dropped the rest of
  // that file).
  std::set<CutKey> seen_keys;
  const CutLoadOptions dir_load_opts {
      .skip_keys = &seen_keys,
      .read_keys_out = &seen_keys,
  };

  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const auto filename = entry.path().filename().string();

    // Skip error files from infeasible scenes (previous runs).
    if (filename.starts_with("error_")) {
      SPDLOG_INFO("SDDP hot-start: skipping error file {}", filename);
      continue;
    }

    // Only consider `scene_*.parquet` plus the combined `sddp_cuts.parquet`.
    // `*.append-*.parquet` siblings of the combined file are handled
    // internally by `load_cuts_parquet`, so we only invoke the loader on
    // the primary stem here.
    if (!filename.ends_with(".parquet")) {
      continue;
    }
    if (filename.contains(".append-")) {
      continue;  // picked up automatically by the primary loader
    }
    if (!filename.starts_with("scene_") && filename != sddp_file::combined_cuts)
    {
      continue;
    }

    auto result = load_cuts_parquet(planning_lp,
                                    entry.path().string(),
                                    scale_alpha,
                                    label_maker,
                                    scene_phase_states,
                                    cut_store,
                                    dir_load_opts);
    if (result.has_value()) {
      if (cut_transfer_needs_report(*result)) {
        SPDLOG_WARN("SDDP hot-start: {}: inherited-cut transfer\n    {}",
                    filename,
                    format_cut_transfer_report(*result));
      }
      total.count += result->count;
      total.duplicates_skipped += result->duplicates_skipped;
      total.max_iteration =
          std::max(total.max_iteration, result->max_iteration);
      SPDLOG_TRACE(
          "SDDP hot-start: loaded {} cuts from {}", result->count, filename);
    } else {
      SPDLOG_WARN("SDDP hot-start: could not load {}: {}",
                  filename,
                  result.error().message);
    }
  }

  return total;
}

}  // namespace gtopt
