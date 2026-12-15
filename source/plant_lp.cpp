/**
 * @file      plant_lp.cpp
 * @brief     LP build path for Plant elements
 * @date      Sat May 30 12:55:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Emits Σ-capacity (per-block), Σ-commit and Σ-status ≤ 1 (per
 * commitment period: per block, deduplicated across blocks sharing one
 * status column) rows for each `Plant` element.  Reuses already-built
 * `GeneratorLP.generation_cols` and `CommitmentLP.lookup_status_col` —
 * no new LP columns are introduced.
 *
 * Wired into `SystemLP::collections_t` AFTER `CommitmentLP` so the
 * status columns are guaranteed to exist before the commit / uniq rows
 * reference them.
 */

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include <gtopt/commitment_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/plant_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

PlantLP::PlantLP(const Plant& plant, const InputContext& ic)
    : ObjectLP<Plant>(plant, ic, Element::class_name)
{
  generator_indices_.reserve(this->plant().generator_names.size());
  for (const auto& gname : this->plant().generator_names) {
    try {
      const auto idx = ic.element_index(ObjectSingleId<GeneratorLP> {gname});
      generator_indices_.emplace_back(idx);
    } catch (const std::exception&) {
      warn_once_per_key(
          std::format("Plant:{}:unknown_generator:{}", uid(), gname),
          "Plant '{}' references unknown generator '{}'; the variant will "
          "be skipped at LP build.  Logged once per element.",
          this->plant().name,
          gname);
      generator_indices_.emplace_back();
    }
  }
}

bool PlantLP::add_to_lp(const SystemContext& sc,
                        const ScenarioLP& scenario,
                        const StageLP& stage,
                        LinearProblem& lp)
{
  if (!is_active(stage)) {
    return true;
  }

  const auto& blocks = stage.blocks();
  if (blocks.empty()) {
    return true;
  }
  if (generator_indices_.empty()) {
    return true;
  }

  static constexpr std::string_view cname = Element::class_name.full_name();

  const auto opt_pmax = plant().pmax;
  const auto opt_n_units = plant().n_units;
  const auto want_uniq = plant().uniq_mutex.value_or(false);

  // Early out when nothing to enforce.
  if (!opt_pmax && !opt_n_units && !want_uniq) {
    return true;
  }

  // Resolve generation_cols for every known generator variant.
  std::vector<const BIndexHolder<ColIndex>*> gen_cols_per_variant;
  gen_cols_per_variant.reserve(generator_indices_.size());
  for (const auto& gidx : generator_indices_) {
    if (gidx == ElementIndex<GeneratorLP> {}) {
      gen_cols_per_variant.push_back(nullptr);
      continue;
    }
    auto&& glp = sc.element(gidx);
    if (!glp.is_active(stage)) {
      gen_cols_per_variant.push_back(nullptr);
      continue;
    }
    gen_cols_per_variant.push_back(
        &glp.lookup_generation_cols(scenario, stage));
  }

  // ── Σ-capacity rows: one per (stage, block) ───────────────────────────
  if (opt_pmax) {
    const auto pmax_val = *opt_pmax;
    BIndexHolder<RowIndex> brows;
    map_reserve(brows, blocks.size());
    for (const auto& block : blocks) {
      const auto buid = block.uid();
      SparseRow row {
          .class_name = cname,
          .constraint_name = CapacityName,
          .variable_uid = uid(),
          .context = make_block_context(scenario.uid(), stage.uid(), buid),
      };
      row.less_equal(pmax_val);
      bool has_term = false;
      for (const auto* gcols : gen_cols_per_variant) {
        if (gcols == nullptr) {
          continue;
        }
        const auto it = gcols->find(buid);
        if (it == gcols->end()) {
          continue;
        }
        row[it->second] += 1.0;
        has_term = true;
      }
      if (!has_term) {
        continue;
      }
      brows[buid] = lp.add_row(std::move(row));
    }
    if (!brows.empty()) {
      capacity_rows_[{scenario.uid(), stage.uid()}] = std::move(brows);
    }
  }

  // Count / mutex rows couple the variants' status columns u.  A
  // commitment status is per COMMITMENT PERIOD — one column per block by
  // default (chronological and non-chronological stages alike), shared
  // by every block of a `commitment_period` / `commitment_breaks`
  // window.  The rows are therefore emitted per block on the status
  // column each variant uses there, and a block whose status tuple is
  // the same as the previous block's (all variants inside one period)
  // reuses that row instead of duplicating it.  With stage-wide periods
  // this is one row per stage; with per-block status one per block
  // (issue #774: a first-block-only row left later blocks free).
  if (opt_n_units || want_uniq) {
    // Resolve each variant's CommitmentLP once (nullptr when none).
    std::vector<const CommitmentLP*> cmt_per_variant;
    cmt_per_variant.reserve(generator_indices_.size());
    for (const auto& gidx : generator_indices_) {
      const CommitmentLP* found = nullptr;
      if (gidx != ElementIndex<GeneratorLP> {}) {
        const ObjectSingleId<GeneratorLP> gsid {sc.element(gidx).uid()};
        for (const auto& cmt : sc.elements<CommitmentLP>()) {
          if (cmt.targets_generator() && cmt.generator_sid() == gsid) {
            found = &cmt;
            break;
          }
        }
      }
      cmt_per_variant.push_back(found);
    }

    const auto& coeffs = plant().commit_coeffs;
    const bool unit_coeffs = std::ranges::all_of(
        coeffs, [](double c) { return std::abs(c) == 1.0; });

    BIndexHolder<RowIndex> commit_brows;
    BIndexHolder<RowIndex> uniq_brows;
    if (opt_n_units) {
      map_reserve(commit_brows, blocks.size());
    }
    if (want_uniq) {
      map_reserve(uniq_brows, blocks.size());
    }
    std::vector<std::optional<ColIndex>> prev_status;
    std::vector<std::optional<ColIndex>> status;
    status.reserve(cmt_per_variant.size());

    for (const auto& block : blocks) {
      const auto buid = block.uid();
      status.clear();
      for (const auto* cmt : cmt_per_variant) {
        status.push_back(cmt != nullptr
                             ? cmt->lookup_status_col(scenario, stage, buid)
                             : std::nullopt);
      }
      if (std::ranges::none_of(status,
                               [](const auto& c) { return c.has_value(); }))
      {
        continue;
      }
      if (status == prev_status) {
        continue;  // same commitment period for every variant
      }
      prev_status = status;
      const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);

      if (opt_n_units) {
        SparseRow row {
            // Pure commitment logic; pinned only with unit coefficients
            // (a weighted count keeps the usual row balancing).
            .pin_scale = unit_coeffs,
            .class_name = cname,
            .constraint_name = CommitName,
            .variable_uid = uid(),
            .context = ctx,
        };
        row.less_equal(static_cast<double>(*opt_n_units));
        for (std::size_t i = 0; i < status.size(); ++i) {
          if (const auto& col = status[i]; col.has_value()) {
            row[*col] += (i < coeffs.size()) ? coeffs[i] : 1.0;
          }
        }
        commit_brows[buid] = lp.add_row(std::move(row));
      }

      if (want_uniq) {
        SparseRow row {
            .pin_scale = true,  // pure commitment logic
            .class_name = cname,
            .constraint_name = UniqName,
            .variable_uid = uid(),
            .context = ctx,
        };
        row.less_equal(1.0);
        for (const auto& col : status) {
          if (col) {
            row[*col] += 1.0;
          }
        }
        uniq_brows[buid] = lp.add_row(std::move(row));
      }
    }

    if (!commit_brows.empty()) {
      commit_rows_[{scenario.uid(), stage.uid()}] = std::move(commit_brows);
    }
    if (!uniq_brows.empty()) {
      uniq_rows_[{scenario.uid(), stage.uid()}] = std::move(uniq_brows);
    }
  }

  return true;
}

bool PlantLP::add_to_output(OutputContext& /*out*/)
{
  // Plant rows currently emit no per-cell output (the duals on
  // `plant_cap_*` / `plant_commit_*` / `plant_uniq_*` are already
  // visible via the standard solver-row dual export).  Hook left for
  // future per-stage Plant-specific metrics.
  return true;
}

}  // namespace gtopt
