/**
 * @file      mip_start.cpp
 * @brief     Initial-MIP-solution (warm-start) pipeline implementation
 * @date      2026-06-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>

#include <arrow/api.h>
#include <arrow/csv/api.h>
#include <arrow/io/api.h>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/mip_start.hpp>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/path_sandbox_arrow.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/whole_number.hpp>

namespace gtopt
{

namespace detail
{

/// Round a relaxed value to its nearest feasible integer, biased by
/// `threshold`: a relaxed binary at `v` rounds up iff `v >= threshold`
/// (`floor(v + 1 - threshold)`), then clamp to `[lb, ub]`.
[[nodiscard]] double round_with_threshold(double v,
                                          double threshold,
                                          double lb,
                                          double ub) noexcept
{
  const double r = std::floor(v + (1.0 - threshold));
  return std::clamp(r, lb, ub);
}

/// Stage 1 (round) + stage 2 (domain rules: commitment repair) shared
/// by every base generator.  Rounds the relaxation's integer columns and runs
/// the default `DomainRulePipeline` (min-up/down, … — see
/// domain_rules.hpp) over the result; continuous columns keep their
/// relaxation value.  @return the dense raw candidate start (empty iff the
/// relaxation produced no primal — the caller skips).
/// Stage 2 — apply the seed + domain-rule pipeline in place on `start`.
/// Loads the optional external commitment seed (registered FIRST so it is the
/// base the remaining rules repair) and runs the default `DomainRulePipeline`
/// (min-up/down, commitment-logic v/w, …).  Shared by the round-from-relaxation
/// generator and the seed-only (no-relaxation) path.
namespace
{
void apply_seed_and_domain_rules(const MipStartContext& ctx,
                                 std::vector<double>& start,
                                 std::string_view generator_name)
{
  SeedCommitmentMap seed;
  if (const auto& sf = ctx.opts.seed_solution_file;
      sf.has_value() && !sf->empty())
  {
    if (auto loaded = load_seed_commitment(*sf)) {
      seed = std::move(*loaded);
    } else {
      SPDLOG_WARN("MIP-start[{}]: seed_solution_file '{}' not loaded: {}",
                  generator_name,
                  *sf,
                  loaded.error().message);
    }
  }
  const DomainRulePipeline pipeline =
      make_default_domain_rules(ctx.opts.domain_rules, std::move(seed));
  const int flipped = pipeline.apply(start,
                                     DomainRuleContext {
                                         .commitments = ctx.commitments,
                                         .injections = ctx.injections,
                                     });
  if (flipped > 0) {
    SPDLOG_INFO("MIP-start[{}]: domain rules flipped {} status values",
                generator_name,
                flipped);
  }
}

/// Seed-only start: no LP relaxation.  Builds a zero base of width `ncols`
/// and lets the seed + commitment-logic domain rules set every integer
/// commitment column directly.  Continuous columns stay at 0 (a
/// sparse-injecting backend like CPLEX drops them and completes the dispatch
/// as its warm root LP).
[[nodiscard]] std::vector<double> seed_only_start(
    const MipStartContext& ctx, std::string_view generator_name)
{
  const auto ncols = static_cast<std::size_t>(ctx.li.get_numcols());
  std::vector<double> start(ncols, 0.0);
  apply_seed_and_domain_rules(ctx, start, generator_name);
  return start;
}

}  // namespace

[[nodiscard]] std::vector<double> rounded_start_with_rules(
    const MipStartContext& ctx, std::string_view generator_name)
{
  const auto& li = ctx.li;
  const auto sol = ctx.relax_sol.empty() ? li.get_col_sol_raw() : ctx.relax_sol;
  std::vector<double> start(sol.begin(), sol.end());
  if (sol.empty()) {
    return start;
  }
  // Stage 1 — generic rounding of the integer columns.
  const auto lb = li.get_col_low_raw();
  const auto ub = li.get_col_upp_raw();
  const double threshold = ctx.opts.round.threshold.value_or(0.5);
  for (const int i : ctx.int_cols) {
    const auto u = static_cast<std::size_t>(i);
    const double l = (u < lb.size()) ? lb[u] : 0.0;
    const double h = (u < ub.size()) ? ub[u] : 1.0;
    start[u] = round_with_threshold(sol[u], threshold, l, h);
  }
  // Stage 2 — domain rules (power-system knowledge: min-up/down, …).
  apply_seed_and_domain_rules(ctx, start, generator_name);
  return start;
}

}  // namespace detail

namespace
{

/// P1 generator: round the integer columns of the solved LP relaxation,
/// leaving the continuous (dispatch) columns at their relaxation value.
/// Storage-safe — operates on the whole-horizon relaxation, no time chunking.
class WarmStartGenerator final : public MipStartGenerator
{
public:
  [[nodiscard]] std::string_view name() const noexcept override
  {
    return "warmstart";
  }

  [[nodiscard]] std::optional<std::vector<double>> generate(
      MipStartContext& ctx) override
  {
    // Stage 1 (round) + stage 2 (domain rules); nothing else.
    auto start = detail::rounded_start_with_rules(ctx, "warmstart");
    if (start.empty()) {
      return std::nullopt;
    }
    return start;
  }
};

/// Default generator: relaxation-guided propagation dive + fixed-integer LP
/// verification + elastic / sub-MIP repair (mip_start_dive.hpp).  Produces a
/// start that is FEASIBLE for the MIP whenever the repair succeeds, with the
/// complete (integer + continuous) solution of its fixed-integer LP.
class DiveGenerator final : public MipStartGenerator
{
public:
  [[nodiscard]] std::string_view name() const noexcept override
  {
    return "dive";
  }

  [[nodiscard]] std::optional<std::vector<double>> generate(
      MipStartContext& ctx) override
  {
    return dive_mip_start(ctx, m_summary_);
  }

  [[nodiscard]] const DiveSummary& summary() const noexcept
  {
    return m_summary_;
  }

private:
  DiveSummary m_summary_ {};
};

/// File generator: replay a solution dumped by a previous solve
/// (`dump_integer_solution`).  The dumped `<index> <value>` lines carry the
/// COMPLETE raw solution (integer AND continuous columns) found by another
/// run; every dumped column overlays the start, so replaying a complete
/// optimal dump reconstructs the exact optimum — a CONSISTENT start that a
/// strict backend feasibility check (CPLEX CHECKFEAS) accepts.  Legacy
/// integer-only dumps still work: columns absent from the file keep this
/// solver's own LP-relaxation primal when one is available (the pre-2026-07
/// behaviour), and a zero base otherwise.  Overlaying optimal integers onto
/// the RELAXATION continuous produced a mutually inconsistent start that
/// CPLEX rejected with "No solution found from 1 MIP starts" even when the
/// integers were the exact optimum — the CEN UC round-trip bug.  Both runs
/// build the identical deterministic flat LP, so raw column indices match
/// 1:1 — validated by the `ncols` header (a mismatched dump is refused).
class FileMipStart final : public MipStartGenerator
{
public:
  [[nodiscard]] std::string_view name() const noexcept override
  {
    return "file";
  }

  [[nodiscard]] std::optional<std::vector<double>> generate(
      MipStartContext& ctx) override
  {
    const auto& path = ctx.opts.from_file;
    if (!path.has_value() || path->empty()) {
      SPDLOG_WARN(
          "MIP-start[file]: no mip_start.from_file configured; nothing to "
          "replay");
      return std::nullopt;
    }
    auto in = sandbox_ifstream(*path);
    if (!in) {
      SPDLOG_ERROR("MIP-start[file]: cannot open '{}' for reading", *path);
      return std::nullopt;
    }
    record_input_file(manifest_role::mip_start, *path);

    const auto ncols = static_cast<std::size_t>(ctx.li.get_numcols());
    const std::unordered_set<int> int_set(ctx.int_cols.begin(),
                                          ctx.int_cols.end());

    // Base for columns the dump does not cover (legacy integer-only dumps):
    // the destination's own relaxation primal when available, zeros
    // otherwise.  MUST NOT bail on an empty primal — the dump itself is the
    // start; bailing here silently dropped the file replay (and the pipeline
    // fell back to the round candidate).  A complete dump overlays every
    // column, so the base then only pads structural gaps.
    const auto sol = ctx.li.get_col_sol_raw();
    std::vector<double> start;
    if (sol.size() == ncols) {
      start.assign(sol.begin(), sol.end());
    } else {
      if (!sol.empty()) {
        SPDLOG_WARN(
            "MIP-start[file]: relaxation primal size {} != ncols {}; using a "
            "zero base under the dumped values",
            sol.size(),
            ncols);
      }
      start.assign(ncols, 0.0);
    }

    std::size_t file_ncols = 0;
    std::size_t placed_int = 0;
    std::size_t placed_cont = 0;
    std::size_t skipped = 0;
    std::string token;
    while (in >> token) {
      if (token == "ncols") {
        in >> file_ncols;
        if (file_ncols != ncols) {
          SPDLOG_ERROR(
              "MIP-start[file]: column-count mismatch (dump ncols={}, this LP "
              "ncols={}); refusing to replay a start built for a different LP",
              file_ncols,
              ncols);
          return std::nullopt;
        }
        continue;
      }
      if (token == "nint") {
        in >> token;  // value consumed, informational only
        continue;
      }
      if (!token.empty() && token.front() == '#') {
        std::getline(in, token);  // comment line — discard remainder
        continue;
      }
      // Otherwise `token` is a column index; the next token is its value.
      double value = 0.0;
      if (token.front() != '-' && (token.front() < '0' || token.front() > '9'))
      {
        continue;  // not an index token; skip
      }
      // The whole token: `std::stoi` read "12abc" as column 12.  A
      // malformed index drops its value too, keeping the pairs aligned.
      const auto parsed = parse_whole_number<int>(token);
      in >> value;
      if (in.fail()) {
        break;
      }
      if (!parsed) {
        ++skipped;
        continue;
      }
      const int idx = *parsed;
      const auto u = static_cast<std::size_t>(idx);
      if (idx < 0 || u >= ncols) {
        ++skipped;
        continue;
      }
      start[u] = value;
      if (int_set.contains(idx)) {
        ++placed_int;
      } else {
        ++placed_cont;
      }
    }

    if (placed_int == 0) {
      SPDLOG_ERROR(
          "MIP-start[file]: dump '{}' yielded no usable integer values "
          "(continuous placed={}, out-of-range skipped={})",
          *path,
          placed_cont,
          skipped);
      return std::nullopt;
    }
    SPDLOG_INFO(
        "MIP-start[file]: replayed {} integer + {} continuous values from "
        "'{}' ({} skipped, {} integer cols in this LP)",
        placed_int,
        placed_cont,
        *path,
        skipped,
        ctx.int_cols.size());
    return start;
  }
};

/// Report the saturated / binding constraints (nonzero dual) of the solved LP
/// relaxation — solver-agnostic, read from the row duals.
void report_saturated_rows(LinearInterface& li, int max_items)
{
  const auto duals = li.get_row_dual_raw();
  if (duals.empty()) {
    SPDLOG_INFO("MIP-start: no row duals available; cannot report saturation");
    return;
  }
  constexpr double tol = 1e-7;

  struct Hit
  {
    double mag {};
    double dual {};
    int row {};
  };
  std::vector<Hit> hits;
  for (std::size_t i = 0; i < duals.size(); ++i) {
    const double d = duals[i];
    if (std::abs(d) > tol) {
      hits.push_back({
          .mag = std::abs(d),
          .dual = d,
          .row = static_cast<int>(i),
      });
    }
  }
  if (hits.empty()) {
    SPDLOG_INFO("MIP-start: LP relaxation has no binding (saturated) rows");
    return;
  }
  std::ranges::sort(hits,
                    [](const Hit& a, const Hit& b) { return a.mag > b.mag; });

  const int n = std::min<int>(static_cast<int>(hits.size()), max_items);
  SPDLOG_INFO(
      "MIP-start: {} binding (saturated) rows in LP relaxation (top {}):",
      hits.size(),
      n);
  for (int k = 0; k < n; ++k) {
    const auto& hit = hits[static_cast<std::size_t>(k)];
    const auto* lbl = li.row_label_at(RowIndex {hit.row});
    if (lbl != nullptr) {
      SPDLOG_INFO("  [{}] {}:{} dual={:.6g}",
                  hit.row,
                  lbl->class_name,
                  lbl->constraint_name,
                  hit.dual);
    } else {
      SPDLOG_INFO("  [{}] row_{} dual={:.6g}", hit.row, hit.row, hit.dual);
    }
  }
}

/// One served-load floor of the unserved-energy guard: the column and its
/// original lower bound (restored by `lift_floors`).
struct ServedLoadFloor
{
  ColIndex col {};
  double old_low {};
};

/// Unserved-energy guard: raise each served-load column's lower bound
/// to its relaxation value minus `tol` (never above its upper bound), so the
/// start may not shed more load than the relaxation does.  Columns already at
/// or below their lower bound are skipped.  @return the floors applied.
[[nodiscard]] std::vector<ServedLoadFloor> apply_served_load_floors(
    LinearInterface& li,
    std::span<const int> cols,
    std::span<const double> relax,
    double tol)
{
  const auto lo = li.get_col_low_raw();
  const auto up = li.get_col_upp_raw();
  std::vector<ServedLoadFloor> floors;
  std::vector<ColIndex> idx;
  std::vector<char> lu;
  std::vector<double> vals;
  for (const int jj : cols) {
    const auto j = static_cast<std::size_t>(jj);
    if (jj < 0 || j >= relax.size() || j >= lo.size() || j >= up.size()) {
      continue;
    }
    const double floor = std::min(up[j], relax[j] - tol);
    if (floor <= lo[j]) {
      continue;
    }
    floors.push_back({
        .col = ColIndex {jj},
        .old_low = lo[j],
    });
    idx.emplace_back(jj);
    lu.push_back('L');
    vals.push_back(floor);
  }
  li.set_col_bounds_raw(idx, lu, vals);
  return floors;
}

/// Restore the lower bounds `apply_served_load_floors` raised.
void lift_floors(LinearInterface& li, std::vector<ServedLoadFloor>& floors)
{
  if (floors.empty()) {
    return;
  }
  std::vector<ColIndex> idx;
  std::vector<double> vals;
  idx.reserve(floors.size());
  vals.reserve(floors.size());
  for (const auto& f : floors) {
    idx.push_back(f.col);
    vals.push_back(f.old_low);
  }
  const std::vector<char> lu(floors.size(), 'L');
  li.set_col_bounds_raw(idx, lu, vals);
  floors.clear();
}

/// Guard repair of an UNVERIFIED candidate (the legacy `warmstart` one) while
/// the served-load floors are in place: verify it with the fixed-integer LP;
/// when infeasible (the commitment cannot serve the relaxation's load), let a
/// pure-feasibility elastic LP move the fewest integer cells, round the moved
/// cells away from the candidate (a unit the elastic LP partly commits is
/// committed), re-apply the domain rules (run lengths, v/w logic) and retry.
/// @return the verified fixed-LP result, or nullopt after `rounds` repairs.
[[nodiscard]] std::optional<FixedLpResult> guard_repair_candidate(
    const MipStartContext& ctx, std::vector<double> cand, int rounds)
{
  auto& li = ctx.li;
  // Same LP options as the dive's verify / elastic solves.
  SolverOptions lp_opts = ctx.relax_opts;
  lp_opts.max_fallbacks = 0;
  lp_opts.param_file.reset();
  lp_opts.algorithm = LPAlgo::dual;
  SolverOptions elastic_opts = lp_opts;
  elastic_opts.algorithm = LPAlgo::primal;
  lp_opts.force_barrier_crossover = true;
  lp_opts.advanced_basis = false;

  const DomainRulePipeline pipeline =
      make_default_domain_rules(ctx.opts.domain_rules);
  constexpr double int_tol = 1e-6;
  for (int r = 0;; ++r) {
    auto fx = solve_fixed_integer_lp(li, ctx.int_cols, cand, lp_opts);
    if (fx.feasible) {
      SPDLOG_INFO(
          "MIP-start[guard]: start serves the relaxation's load after {} "
          "repair round(s) (fixed-integer LP obj={})",
          r,
          confidential_value(fx.obj.value_or(0.0), 10));
      return fx;
    }
    if (r >= rounds) {
      break;
    }
    const auto el = solve_elastic_lp(li, ctx.int_cols, cand, 0.0, elastic_opts);
    if (el.size() != cand.size()) {
      SPDLOG_WARN("MIP-start[guard]: elastic LP failed; stopping repair");
      break;
    }
    int moved = 0;
    for (const int jj : ctx.int_cols) {
      const auto j = static_cast<std::size_t>(jj);
      const double d = el[j] - cand[j];
      if (std::abs(d) <= int_tol) {
        continue;
      }
      cand[j] =
          (d > 0.0) ? std::ceil(el[j] - int_tol) : std::floor(el[j] + int_tol);
      ++moved;
    }
    SPDLOG_INFO(
        "MIP-start[guard]: repair round {}: elastic LP moves {} "
        "integer cells",
        r + 1,
        moved);
    if (moved == 0) {
      break;
    }
    (void)pipeline.apply(cand,
                         DomainRuleContext {
                             .commitments = ctx.commitments,
                             .injections = ctx.injections,
                         });
  }
  return std::nullopt;
}
}  // namespace

std::unique_ptr<MipStartGenerator> make_mip_start_generator(
    const MipStartOptions& opts)
{
  // `from_file` set → replay a dumped integer solution; otherwise the default
  // round + domain-rules candidate.
  if (opts.from_file.has_value() && !opts.from_file->empty()) {
    return std::make_unique<FileMipStart>();
  }
  if (opts.dive.enabled.value_or(true)) {
    return std::make_unique<DiveGenerator>();
  }
  return std::make_unique<WarmStartGenerator>();
}

std::expected<void, Error> dump_integer_solution(const LinearInterface& li,
                                                 const std::string& path)
{
  const auto sol = li.get_col_sol_raw();
  if (sol.empty()) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = "MIP-start dump: no primal solution to dump",
    });
  }
  const int ncols = static_cast<int>(li.get_numcols());

  // Count the integer columns for the informational `nint` header
  // (integrality must still be intact at the call site — before any
  // dual-recovery relaxation).
  std::size_t nint = 0;
  for (int i = 0; i < ncols; ++i) {
    if (li.is_integer(ColIndex {i})) {
      ++nint;
    }
  }

  // The dump carries the COMPLETE solution — every column, integer AND
  // continuous — so a replay (`FileMipStart`) reconstructs a CONSISTENT
  // start.  Dumping only the integers forced the replay to complete the
  // start with the RELAXATION continuous, a mutually inconsistent vector
  // that strict backend feasibility checks (CPLEX CHECKFEAS) reject even
  // when the integers are the exact optimum.
  std::string text;
  text += "# gtopt mip_start complete solution (index value)\n";
  text += std::format("ncols {}\n", ncols);
  text += std::format("nint {}\n", nint);
  for (int i = 0; i < ncols; ++i) {
    // `{}` renders the shortest round-trippable representation of the double.
    text += std::format("{} {}\n", i, sol[static_cast<std::size_t>(i)]);
  }
  // Atomic: the former ofstream checked the stream before
  // its close, so a full disk at the final flush left a truncated dump.
  if (auto w = fio::write_atomic(path, text, fio::FileClass::bulk); !w) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start dump: {}", w.error().message()),
    });
  }
  SPDLOG_INFO("MIP-start dump: wrote {} columns ({} integer) to '{}'",
              ncols,
              nint,
              path);
  return {};
}

std::expected<SeedCommitmentMap, Error> load_seed_commitment(
    const std::string& path)
{
  // Reuse the Arrow CSV reader — the same path boundary_cuts.csv takes
  // (`sddp_cut_io.cpp`) — so header detection, CRLF, quoting, blank-line
  // skipping and type inference are handled by a battle-tested reader instead
  // of a bespoke parser.  Required header + columns: `generator_uid` (int),
  // `block_uid` (int), `u` (0/1 status).
  // `x.csv` named but `x.csv.zst` / `x.csv.gz` present reads the
  // compressed file; `.gz` / `.zst` are decompressed (resolve_csv_file).
  const auto resolved = resolve_csv_file(path).string();
  auto text = read_csv_file_text(resolved);
  if (!text) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format(
            "MIP-start seed: cannot open '{}': {}", path, text.error()),
    });
  }
  record_input_file(manifest_role::mip_start, resolved, "seed_csv");

  const auto read_options = arrow::csv::ReadOptions::Defaults();
  const auto parse_options = arrow::csv::ParseOptions::Defaults();
  auto convert_options = arrow::csv::ConvertOptions::Defaults();
  convert_options.column_types["generator_uid"] = arrow::int32();
  convert_options.column_types["block_uid"] = arrow::int32();
  convert_options.column_types["u"] = arrow::float64();
  convert_options.include_missing_columns = false;

  auto maybe_reader = arrow::csv::TableReader::Make(
      arrow::io::default_io_context(),
      std::make_shared<arrow::io::BufferReader>(
          arrow::Buffer::FromString(std::move(*text))),
      read_options,
      parse_options,
      convert_options);
  if (!maybe_reader.ok()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start seed: unreadable CSV '{}': {}",
                               path,
                               maybe_reader.status().ToString()),
    });
  }
  const auto& table_reader = *maybe_reader;
  auto maybe_table = table_reader->Read();
  if (!maybe_table.ok()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start seed: parse failed on '{}': {}",
                               path,
                               maybe_table.status().ToString()),
    });
  }
  // Combine chunks so the three columns are single, row-aligned arrays.
  const auto& raw_table = *maybe_table;
  auto maybe_combined = raw_table->CombineChunks();
  if (!maybe_combined.ok()) {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message = std::format("MIP-start seed: combine failed on '{}': {}",
                               path,
                               maybe_combined.status().ToString()),
    });
  }
  const auto& table = *maybe_combined;

  const auto gcol = table->GetColumnByName("generator_uid");
  const auto bcol = table->GetColumnByName("block_uid");
  const auto ucol = table->GetColumnByName("u");
  if (gcol == nullptr || bcol == nullptr || ucol == nullptr) {
    return std::unexpected(Error {
        .code = ErrorCode::InvalidInput,
        .message = std::format(
            "MIP-start seed '{}': need columns generator_uid, block_uid, u",
            path),
    });
  }

  SeedCommitmentMap seed;
  seed.reserve(static_cast<std::size_t>(table->num_rows()));
  for (int ci = 0; ci < gcol->num_chunks(); ++ci) {
    const auto ga =
        std::dynamic_pointer_cast<arrow::Int32Array>(gcol->chunk(ci));
    const auto ba =
        std::dynamic_pointer_cast<arrow::Int32Array>(bcol->chunk(ci));
    const auto ua =
        std::dynamic_pointer_cast<arrow::DoubleArray>(ucol->chunk(ci));
    if (!ga || !ba || !ua) {
      continue;
    }
    for (int64_t i = 0; i < ga->length(); ++i) {
      if (ga->IsValid(i) && ba->IsValid(i) && ua->IsValid(i)) {
        seed[seed_commitment_key(ga->Value(i), ba->Value(i))] = ua->Value(i);
      }
    }
  }
  SPDLOG_INFO("MIP-start seed: loaded {} (generator,block) statuses from '{}'",
              seed.size(),
              path);
  return seed;
}

std::expected<MipStartReport, Error> apply_mip_start(
    LinearInterface& li,
    const SolverOptions& base_opts,
    const MipStartOptions& opts,
    std::span<const CommitmentRunInfo> commitments,
    std::span<const PeakInjectionInfo> injections,
    const FlatLinearProblem* flat_lp,
    std::span<const int> served_load_cols)
{
  MipStartReport report;

  const bool enabled = opts.enabled.value_or(false);
  const bool relax_check = opts.relax.check.value_or(false);
  if (!enabled && !relax_check) {
    return report;  // feature off
  }

  // Snapshot the integer columns BEFORE relaxing — relaxation hides
  // integrality, so this must run first.
  std::vector<int> int_cols;
  const int ncols = static_cast<int>(li.get_numcols());
  for (int i = 0; i < ncols; ++i) {
    if (li.is_integer(ColIndex {i})) {
      int_cols.push_back(i);
    }
  }
  if (int_cols.empty()) {
    return report;  // pure LP — nothing to seed or diagnose
  }
  // Restore integrality via the backend's bulk path (one CPXchgprobtype on
  // CPLEX, a per-column loop otherwise).  Done in place (no clone) — cloning
  // the full monolithic LP per scene would re-trigger the known CPXcloneprob
  // global-side-effect crash.
  bool integrality_restored = false;
  const auto restore_integrality = [&]
  {
    li.restore_integers(int_cols);
    integrality_restored = true;
  };

  // ── Fast path: seed / file replay, no throwaway relaxation ──────────────
  // When `skip_relaxation` is set and either a seed CSV fully specifies the
  // integer commitment or a dumped solution is being replayed (`from_file`),
  // skip Stage 0 entirely: the relaxation's only surviving output is the
  // rounded integers, which the seed/dump overrides anyway — so solving it
  // is a throwaway LP the MIP root then repeats.  Build the start directly
  // and inject; a complete dump already carries a consistent continuous
  // dispatch, and a seed-only start lets the backend complete it as its
  // single warm root LP (effort defaults to `solve_fixed` → dual simplex off
  // the fixed integers, no crossover).
  const bool has_from_file =
      opts.from_file.has_value() && !opts.from_file->empty();
  const bool has_seed_file =
      opts.seed_solution_file.has_value() && !opts.seed_solution_file->empty();
  if (enabled && opts.skip_relaxation.value_or(false)
      && (has_from_file || has_seed_file))
  {
    MipStartContext ctx {
        .li = li,
        .relax_opts = base_opts,
        .int_cols = int_cols,
        .opts = opts,
        .commitments = commitments,
        .injections = injections,
        .flat_lp = flat_lp,
    };
    std::optional<std::vector<double>> start;
    std::string source;
    if (has_from_file) {
      auto gen = make_mip_start_generator(opts);  // → FileMipStart
      start = gen->generate(ctx);
      source = std::string {gen->name()};
    } else {
      start = detail::seed_only_start(ctx, "seed");
      source = "seed";
    }
    if (!start.has_value()) {
      SPDLOG_WARN(
          "MIP-start[{}]: produced no start under skip_relaxation; skipping "
          "injection",
          source);
      return report;
    }
    const auto effort =
        opts.inject.effort.value_or(MipStartEffort::solve_fixed);
    report.injected = li.set_mip_start(*start, effort);
    report.source = source;
    SPDLOG_INFO(
        "MIP-start[{}]: {} ({} integer cols, effort={}, skip_relaxation — "
        "no relaxation solve)",
        source,
        report.injected ? "injected" : "backend declined",
        int_cols.size(),
        enum_name(effort));
    return report;
  }

  // Relaxation solve options: base overlaid with the relax-specific overrides
  // so the relaxation can use a different algorithm / params than the MIP.
  SolverOptions relax_opts = base_opts;
  if (opts.relax.solver_options.has_value()) {
    relax_opts.overlay(*opts.relax.solver_options);
  }

  // ── Stage A: solve & analyze the LP relaxation ──────────────────────────
  li.relax_integers();
  // Every exit restores integrality, also an exception out of a solve or a
  // generator: the caller solves this same LP as the real MIP next.  The
  // normal paths restore it explicitly (before injecting); the guard then
  // does nothing, so a start already injected is never disturbed.
  const ScopeExit integrality_guard {[&]
                                     {
                                       if (!integrality_restored) {
                                         restore_integrality();
                                       }
                                     }};
  const auto rr = li.resolve(relax_opts);
  report.relaxation_solved = true;
  const bool feasible = rr.has_value() && li.is_optimal();
  report.relaxation_feasible = feasible;
  if (feasible) {
    report.relax_obj = li.get_obj_value();
  }

  if (!feasible) {
    const auto action =
        opts.relax.on_infeasible.value_or(RelaxInfeasibleAction::stop);
    if (action == RelaxInfeasibleAction::feasopt) {
      if (auto conflicts = li.diagnose_infeasibility()) {
        SPDLOG_ERROR(
            "MIP-start: LP relaxation INFEASIBLE — {} conflicting constraints "
            "(minimal infeasible subsystem):",
            conflicts->size());
        for (const auto& c : *conflicts) {
          SPDLOG_ERROR("  conflict: {}", c);
        }
      } else {
        SPDLOG_ERROR(
            "MIP-start: LP relaxation INFEASIBLE — backend cannot diagnose the "
            "conflict on this solver");
      }
    }
    restore_integrality();
    if (action == RelaxInfeasibleAction::warn) {
      SPDLOG_WARN(
          "MIP-start: LP relaxation infeasible; proceeding to the MIP solve "
          "anyway (on_infeasible=warn)");
      return report;
    }
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = std::string {"MIP-start: LP relaxation is infeasible "
                                "(on_infeasible="}
            + std::string {enum_name(action)} + ")",
    });
  }

  // Feasible: optional saturated-row report.
  if (opts.relax.report_saturated.value_or(false)) {
    report_saturated_rows(li, 50);
  }

  // The relaxation's served load: the post-MIP unserved check's reference.
  if (!served_load_cols.empty()) {
    const auto sol = li.get_col_sol_raw();
    report.relax_served_load.reserve(served_load_cols.size());
    for (const int j : served_load_cols) {
      const auto ju = static_cast<std::size_t>(j);
      report.relax_served_load.push_back((j >= 0 && ju < sol.size()) ? sol[ju]
                                                                     : 0.0);
    }
  }

  // ── Stage B: integer-solution generation & injection ────────────────────
  if (!enabled) {
    restore_integrality();  // diagnosis-only run (relax.check)
    return report;
  }

  // Snapshot the relaxation primal: the generators read it from here, so the
  // unserved-energy guard's bound edits below cannot invalidate it.
  const auto relax_span = li.get_col_sol_raw();
  const std::vector<double> relax_sol(relax_span.begin(), relax_span.end());

  MipStartContext ctx {
      .li = li,
      .relax_opts = relax_opts,
      .int_cols = int_cols,
      .opts = opts,
      .commitments = commitments,
      .injections = injections,
      .flat_lp = flat_lp,
      .served_load_cols = served_load_cols,
      .relax_sol = relax_sol,
  };

  // Build one candidate with a fresh generator; fills the dive fields of the
  // report.  @return {start, generator name, verified}.
  struct Candidate
  {
    std::optional<std::vector<double>> start;
    std::string source;
    bool verified {false};
  };
  const auto run_generator = [&]
  {
    const auto gen = make_mip_start_generator(opts);
    Candidate c {
        .start = gen->generate(ctx),
        .source = std::string {gen->name()},
    };
    if (const auto* dive = dynamic_cast<const DiveGenerator*>(gen.get());
        dive != nullptr)
    {
      const auto& sm = dive->summary();
      c.verified = sm.verified;
      report.start_verified = sm.verified;
      report.start_obj = sm.start_obj;
      report.repair_rounds = sm.repair_rounds;
      report.sub_mip_used = sm.sub_mip_used;
      report.violated_int_rows_rounded = sm.violated_int_rows_rounded;
      report.violated_int_rows_dive = sm.violated_int_rows_dive;
    }
    return c;
  };

  // Stage 3b — unserved-energy guard.  Build the start with every
  // penalised served-load column floored at its relaxation value, so a
  // rounded commitment that is short of capacity cannot be "repaired" by
  // shedding load; the floors are lifted before injection.  A `from_file`
  // replay is the user's explicit start and is never guarded.
  const auto& gopts = opts.unserved_guard;
  auto floors = (gopts.enabled.value_or(true) && !has_from_file)
      ? apply_served_load_floors(
            li, served_load_cols, relax_sol, gopts.tolerance.value_or(1e-6))
      : std::vector<ServedLoadFloor> {};
  // The floors are lifted on every exit (`lift_floors` is idempotent: the
  // normal path below lifts them before injecting).
  const ScopeExit floors_guard {[&] { lift_floors(li, floors); }};
  const bool guarding = !floors.empty();
  if (guarding) {
    SPDLOG_INFO(
        "MIP-start[guard]: start may not shed more load than the relaxation "
        "({} served-load columns floored)",
        floors.size());
  }

  auto cand = run_generator();
  if (guarding) {
    // The dive verifies (and repairs) under the floors itself; a legacy
    // `warmstart` candidate (or an unverified dive with verify off) gets the
    // guard's own fixed-LP check + elastic repair.
    const bool dive_verifies =
        opts.dive.enabled.value_or(true) && opts.dive.verify.value_or(true);
    if (cand.start && !cand.verified && !dive_verifies) {
      if (auto fx = guard_repair_candidate(
              ctx, *cand.start, std::max(0, gopts.repair_rounds.value_or(3))))
      {
        cand.start = std::move(fx->solution);
        cand.verified = true;
        report.start_verified = true;
        report.start_obj = fx->obj;
      }
    }
    lift_floors(li, floors);
    report.unserved_guard_ok = cand.start.has_value() && cand.verified;
    if (!*report.unserved_guard_ok) {
      if (gopts.drop_on_fail.value_or(false)) {
        SPDLOG_WARN(
            "MIP-start[guard]: no start serving the relaxation's load found; "
            "injecting nothing (unserved_guard.drop_on_fail)");
        restore_integrality();
        return report;
      }
      SPDLOG_WARN(
          "MIP-start[guard]: no start serving the relaxation's load found; "
          "falling back to the unguarded start (it may shed load)");
      report.start_verified = false;
      report.start_obj.reset();
      cand = run_generator();
    }
  }
  auto& start = cand.start;
  auto& source = cand.source;
  const bool verified = cand.verified;

  // Stage 4 (optional): SCIP repair.  Composable with any base candidate and
  // any active solver — turns the round+rules candidate into a genuinely
  // feasible integer solution via SCIP's completesol/repair.  On failure (no
  // SCIP plugin / no flat LP / nothing feasible) keep the pre-SCIP candidate.
  if (start && !verified && opts.scip_repair.enabled.value_or(false)) {
    if (auto repaired = scip_repair_candidate(ctx, *start)) {
      start = std::move(repaired);
      source += "+scip";
    } else {
      SPDLOG_WARN(
          "MIP-start[scip]: repair stage produced no result; keeping the "
          "round+rules candidate from '{}'",
          source);
    }
  }

  // Re-establish integrality BEFORE injecting: the backend MIP-start API
  // requires the problem to be a MIP (CPXaddmipstarts needs integer columns).
  restore_integrality();

  if (!start) {
    SPDLOG_WARN("MIP-start[{}]: produced no start", source);
    return report;
  }

  // Stage 5 — inject with `effort` ("solver repair").  Default `repair`: the
  // candidate is near-feasible but typically still nicks a few Pmin /
  // user-constraint / reserve rows, so CHECKFEAS would discard it; `repair`
  // lets the active backend mend those residuals (and on CPLEX this composes
  // with the SCIP stage as structural-then-numerical repair).  SystemLP then
  // runs the MIP solve (the "resolve").
  //
  // A VERIFIED dive start is a complete, feasible solution: `solve_fixed`
  // (the default then) lets the backend re-derive the dispatch from the
  // integers alone, which is immune to tolerance noise in the continuous
  // part; an unverified candidate keeps the legacy `repair` default.
  const auto effort = opts.inject.effort.value_or(
      verified ? MipStartEffort::solve_fixed : MipStartEffort::repair);
  report.injected = li.set_mip_start(*start, effort);
  report.source = source;
  if (verified && li.sos2_set_count() > 0) {
    // The dive verifies its start with a fixed-integer LP, and an SOS
    // declaration is inert in an LP: the start's continuous part (and
    // `start_obj`) may violate the SOS2 sets.  The backend re-solves the
    // fixed problem with the sets (`solve_fixed`), so the MIP stays
    // correct; only the "verified" objective below is a relaxation value.
    SPDLOG_WARN(
        "MIP-start[{}]: the fixed-integer LP ignores the {} SOS2 set(s); "
        "start_obj below is an SOS2-relaxed value, not a verified MIP "
        "objective",
        source,
        li.sos2_set_count());
  }
  if (verified) {
    const double relax = report.relax_obj.value_or(0.0);
    const double sobj = report.start_obj.value_or(0.0);
    const double gap =
        (std::abs(sobj) > 0.0) ? 100.0 * (sobj - relax) / std::abs(sobj) : 0.0;
    SPDLOG_INFO(
        "MIP-start[{}]: {} VERIFIED start ({} integer cols, effort={}, "
        "start_obj={}, relax_obj={}, gap={:.3f}%, repair_rounds={}, "
        "sub_mip={})",
        source,
        report.injected ? "injected" : "backend declined",
        int_cols.size(),
        enum_name(effort),
        confidential_value(sobj, 10),
        confidential_value(relax, 10),
        gap,
        report.repair_rounds,
        report.sub_mip_used);
    return report;
  }
  SPDLOG_INFO("MIP-start[{}]: {} ({} integer cols, effort={}, relax_obj={})",
              source,
              report.injected ? "injected" : "backend declined",
              int_cols.size(),
              enum_name(effort),
              confidential_value(report.relax_obj.value_or(0.0), 6));
  return report;
}

namespace
{

/// Unserved energy of the live solution below the reference.
struct UnservedMeasure
{
  double mwh {0.0};  ///< excess unserved energy (physical MWh)
  double cost {0.0};  ///< its objective cost (physical units)
};

[[nodiscard]] UnservedMeasure measure_unserved(
    const LinearInterface& li,
    std::span<const int> cols,
    std::span<const double> durations,
    std::span<const double> relax_ref,
    double tol)
{
  const auto x = li.get_col_sol_raw();
  const auto up = li.get_col_upp_raw();
  const bool use_relax = relax_ref.size() == cols.size();
  const auto shed_of = [&](std::size_t k) -> double
  {
    const int jj = cols[k];
    const auto j = static_cast<std::size_t>(jj);
    if (jj < 0 || j >= x.size() || j >= up.size()) {
      return 0.0;
    }
    const double ref = use_relax ? std::min(up[j], relax_ref[k]) : up[j];
    return std::max(0.0, ref - tol - x[j]);
  };
  UnservedMeasure m;
  // The objective coefficients are read only when something is shed (the
  // common shed-free case reads cached primal / bounds alone).
  std::span<const double> cost {};
  for (std::size_t k = 0; k < cols.size(); ++k) {
    const double shed_raw = shed_of(k);
    if (shed_raw <= 0.0) {
      continue;
    }
    if (cost.empty()) {
      cost = li.get_obj_coeff();  // raw objective coefficients
    }
    const int jj = cols[k];
    const auto j = static_cast<std::size_t>(jj);
    const double dur = k < durations.size() ? durations[k] : 1.0;
    m.mwh += shed_raw * li.get_col_scale(ColIndex {jj}) * dur;
    if (j < cost.size()) {
      m.cost += shed_raw * std::max(0.0, -cost[j]);
    }
  }
  m.cost *= li.scale_objective();
  return m;
}

}  // namespace

std::expected<UnservedCheckReport, Error> check_unserved_after_mip(
    LinearInterface& li,
    const SolverOptions& mip_opts,
    const MipUnservedCheck& opts,
    std::span<const int> served_load_cols,
    std::span<const double> durations,
    std::span<const double> relax_ref)
{
  UnservedCheckReport rep;
  if (!opts.enabled.value_or(true) || served_load_cols.empty()
      || !li.has_integer_cols())
  {
    return rep;
  }
  const double tol = opts.tolerance.value_or(1e-6);
  const double min_mwh = opts.min_unserved.value_or(1e-3);
  const double fraction = opts.gap_fraction.value_or(0.5);
  const double min_gap = opts.min_gap.value_or(1e-6);
  const int max_rounds = std::max(0, opts.max_rounds.value_or(3));
  const bool tighten = opts.tighten.value_or(true);

  rep.ran = true;
  rep.relaxation_reference = relax_ref.size() == served_load_cols.size();
  const std::string_view ref_name =
      rep.relaxation_reference ? "beyond the LP relaxation" : "in total";

  auto m = measure_unserved(li, served_load_cols, durations, relax_ref, tol);
  rep.initial_unserved_mwh = m.mwh;
  rep.initial_cost = m.cost;

  SolverOptions cur = mip_opts;
  // Relative gap the solver stopped at: the requested one or the backends'
  // common default (CPLEX / HiGHS / Gurobi: 1e-4).
  double gap = cur.mip_gap.value_or(1e-4);
  while (m.mwh > min_mwh && m.cost > 0.0) {
    const double obj = std::abs(li.get_obj_value());
    const double slack = gap * obj;
    const double target_gap =
        std::max(min_gap, fraction * m.cost / std::max(obj, 1e-12));
    if (target_gap >= gap) {
      // The shedding costs more than the gap can hide: it is economic
      // within the requested tolerance (or the gap cannot go lower).
      SPDLOG_INFO(
          "MIP unserved-check: {:.3f} MWh unserved {} (cost {:.6g}) exceed "
          "what the {:.4g} relative gap can hide (slack {:.6g}); kept",
          m.mwh,
          ref_name,
          m.cost,
          gap,
          slack);
      break;
    }
    if (!tighten || rep.rounds >= max_rounds) {
      rep.accepted_with_unserved = true;
      SPDLOG_WARN(
          "MIP unserved-check: the result sheds {:.3f} MWh {} (cost {:.6g}) "
          "inside the {:.4g} relative MIP gap (slack {:.6g}) — a commitment "
          "serving it may exist; {}",
          m.mwh,
          ref_name,
          m.cost,
          gap,
          slack,
          tighten ? "max_rounds reached"
                  : "not re-solved (unserved_check.tighten=false)");
      break;
    }

    // Re-solve with the gap tightened below the shedding cost, starting
    // from the current incumbent (an upper bound; the MIP is unchanged).
    const auto x0 = li.get_col_sol_raw();
    const std::vector<double> incumbent(x0.begin(), x0.end());
    SPDLOG_WARN(
        "MIP unserved-check: the result sheds {:.3f} MWh {} (cost {:.6g}) "
        "inside the {:.4g} relative MIP gap (slack {:.6g}); re-solving at "
        "gap {:.4g} (round {}/{})",
        m.mwh,
        ref_name,
        m.cost,
        gap,
        slack,
        target_gap,
        rep.rounds + 1,
        max_rounds);
    cur.mip_gap = target_gap;
    if (cur.mip_gap_abs.has_value()) {
      cur.mip_gap_abs = std::min(*cur.mip_gap_abs, fraction * m.cost);
    }
    std::ignore = li.set_mip_start(incumbent, MipStartEffort::solve_fixed);
    ++rep.rounds;
    gap = target_gap;
    rep.final_mip_gap = gap;
    if (auto r = li.resolve(cur); !r || !li.is_optimal()) {
      // Keep the run's verdict: restore the pre-round incumbent under the
      // caller's options (accepted at the root, already within that gap).
      SPDLOG_WARN(
          "MIP unserved-check: the tightened re-solve failed ({}); restoring "
          "the previous incumbent",
          r ? std::string {"non-optimal"} : r.error().message);
      std::ignore = li.set_mip_start(incumbent, MipStartEffort::solve_fixed);
      if (auto back = li.resolve(mip_opts); !back) {
        return std::unexpected(std::move(back.error()));
      }
      rep.accepted_with_unserved = true;
      m = measure_unserved(li, served_load_cols, durations, relax_ref, tol);
      break;
    }
    m = measure_unserved(li, served_load_cols, durations, relax_ref, tol);
    SPDLOG_INFO(
        "MIP unserved-check: round {} at gap {:.4g}: objective {}, "
        "{:.3f} MWh unserved {}",
        rep.rounds,
        gap,
        confidential_value(li.get_obj_value(), 10),
        m.mwh,
        ref_name);
  }
  rep.final_unserved_mwh = m.mwh;
  rep.final_cost = m.cost;
  return rep;
}

}  // namespace gtopt
