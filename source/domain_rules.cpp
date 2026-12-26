/**
 * @file      domain_rules.cpp
 * @brief     Domain (power-system) commitment-repair rules + pipeline
 * @date      2026-06-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <unordered_set>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/monolithic_options.hpp>

namespace gtopt
{

int MinUpDownRule::apply(std::span<double> values,
                         const DomainRuleContext& ctx) const
{
  constexpr double eps = 1e-9;
  int flipped = 0;
  for (const auto& c : ctx.commitments) {
    const std::size_t n = c.status_cols.size();
    if (n < 2 || (c.min_up_hours <= 0.0 && c.min_down_hours <= 0.0)) {
      continue;
    }
    // Defensive: status_cols holds internal raw indices, but never index
    // outside the value vector (a negative or past-the-end index would be
    // UB) — skip the unit, as the sibling rules' guards do.
    const bool cols_in_range = std::ranges::all_of(
        c.status_cols,
        [&](int col) { return static_cast<std::size_t>(col) < values.size(); });
    if (!cols_in_range) {
      continue;
    }
    const auto val = [&](std::size_t t) -> double&
    { return values[static_cast<std::size_t>(c.status_cols[t])]; };

    int state = (val(0) >= 0.5) ? 1 : 0;
    double run = c.durations[0];
    for (std::size_t t = 1; t < n; ++t) {
      const int u = (val(t) >= 0.5) ? 1 : 0;
      if (u == state) {
        run += c.durations[t];
        continue;
      }
      const double min_run = (state == 1) ? c.min_up_hours : c.min_down_hours;
      // A column bound that forbids keeping `state` (fixed_status, the
      // initial carry-over window, must-run) wins: accept the transition.
      const auto col = static_cast<std::size_t>(c.status_cols[t]);
      const bool bound_forbids = (state == 1)
          ? (col < ctx.col_upper.size() && ctx.col_upper[col] < 0.5)
          : (col < ctx.col_lower.size() && ctx.col_lower[col] > 0.5);
      if (run + eps < min_run && !bound_forbids) {
        // Premature transition — extend the current run by suppressing it.
        val(t) = static_cast<double>(state);
        run += c.durations[t];
        ++flipped;
      } else {
        state = u;
        run = c.durations[t];
      }
    }
  }
  return flipped;
}

int PeakInjectionRule::apply(std::span<double> values,
                             const DomainRuleContext& ctx) const
{
  int flipped = 0;
  for (const auto& inj : ctx.injections) {
    const std::size_t n = inj.status_cols.size();
    // Parallel arrays — guard against a malformed entry (defensive; the hook
    // always builds them in lockstep).
    const std::size_t m = std::min(n, inj.is_peak.size());
    for (std::size_t t = 0; t < m; ++t) {
      if (inj.is_peak[t] == 0) {
        continue;  // off-peak block — leave the rounded value untouched
      }
      if (static_cast<std::size_t>(inj.status_cols[t]) >= values.size()) {
        continue;  // defensive: never index outside the value vector
      }
      auto& v = values[static_cast<std::size_t>(inj.status_cols[t])];
      // Conservative: only nudge an idle/ambiguous unit ON; never turn a
      // committed (>= 0.5) unit OFF, so a decisive LP-relaxation signal stands.
      if (v < 0.5) {
        v = 1.0;
        ++flipped;
      }
    }
  }
  return flipped;
}

int CommitmentLogicRule::apply(std::span<double> values,
                               const DomainRuleContext& ctx) const
{
  int flipped = 0;
  for (const auto& c : ctx.commitments) {
    const std::size_t n = c.status_cols.size();
    // Parallel arrays — only proceed where v/w line up with u in lockstep (the
    // hook builds them together; this is a defensive guard).
    if (n == 0 || c.startup_cols.size() != n || c.shutdown_cols.size() != n) {
      continue;
    }
    double prev_u = (c.initial_status >= 0.5) ? 1.0 : 0.0;
    for (std::size_t t = 0; t < n; ++t) {
      if (static_cast<std::size_t>(c.status_cols[t]) >= values.size()) {
        continue;  // defensive: never index outside the value vector
      }
      const double u =
          (values[static_cast<std::size_t>(c.status_cols[t])] >= 0.5) ? 1.0
                                                                      : 0.0;
      // C1 logic: u - prev_u = v - w, with v,w in {0,1} and at most one of
      // them ON.  The unique consistent assignment is the half-wave rectified
      // transition.
      const double v = (u > prev_u) ? 1.0 : 0.0;  // 0 -> 1 transition = startup
      const double w =
          (prev_u > u) ? 1.0 : 0.0;  // 1 -> 0 transition = shutdown
      const int vcol = c.startup_cols[t];
      const int wcol = c.shutdown_cols[t];
      if (vcol >= 0) {
        auto& vref = values[static_cast<std::size_t>(vcol)];
        if (vref != v) {
          vref = v;
          ++flipped;
        }
      }
      if (wcol >= 0) {
        auto& wref = values[static_cast<std::size_t>(wcol)];
        if (wref != w) {
          wref = w;
          ++flipped;
        }
      }
      prev_u = u;
    }
  }
  return flipped;
}

void DomainRulePipeline::add(std::unique_ptr<DomainRule> rule)
{
  if (rule) {
    m_rules_.push_back(std::move(rule));
  }
}

int DomainRulePipeline::apply(std::span<double> values,
                              const DomainRuleContext& ctx,
                              int max_passes) const
{
  int total = 0;
  const int passes = (max_passes < 1) ? 1 : max_passes;
  for (int p = 0; p < passes; ++p) {
    int pass_flips = 0;
    for (const auto& rule : m_rules_) {
      pass_flips += rule->apply(values, ctx);
    }
    total += pass_flips;
    if (pass_flips == 0) {
      break;  // fixpoint — no rule changed anything this pass
    }
  }
  return total;
}

namespace
{
/// Clamp a 0/1 target to the RAW column bounds of `ctx` (when given): a
/// fixed-on column (lb > 0.5) stays on, a fixed-off one (ub < 0.5) stays off.
[[nodiscard]] bool seed_clamp_on(bool want_on,
                                 std::size_t col,
                                 const DomainRuleContext& ctx) noexcept
{
  if (want_on && col < ctx.col_upper.size() && ctx.col_upper[col] < 0.5) {
    return false;
  }
  if (!want_on && col < ctx.col_lower.size() && ctx.col_lower[col] > 0.5) {
    return true;
  }
  return want_on;
}

/// The seed value of block `t` of unit `c`, or nullptr when the seed has
/// none: the commitment-keyed row wins over the generator-keyed one.  A
/// member share is never seeded; a non-integer unit only by generator (the
/// legacy generator form, unchanged).
[[nodiscard]] const double* seed_value_of(const CommitmentSeed& seed,
                                          const CommitmentRunInfo& c,
                                          std::size_t t)
{
  if (c.is_member) {
    return nullptr;
  }
  if (c.is_integer && c.commitment_uid != unknown_uid
      && !seed.by_commitment.empty())
  {
    const auto it = seed.by_commitment.find(
        seed_commitment_key(c.commitment_uid, c.block_uids[t]));
    if (it != seed.by_commitment.end()) {
      return &it->second;
    }
  }
  if (c.uid != unknown_uid && !seed.by_generator.empty()) {
    const auto it =
        seed.by_generator.find(seed_commitment_key(c.uid, c.block_uids[t]));
    if (it != seed.by_generator.end()) {
      return &it->second;
    }
  }
  return nullptr;
}
}  // namespace

int SeedCommitmentRule::apply(std::span<double> values,
                              const DomainRuleContext& ctx) const
{
  if (m_seed_.empty()) {
    return 0;
  }
  int flipped = 0;
  for (const auto& c : ctx.commitments) {
    const std::size_t n = std::min(c.status_cols.size(), c.block_uids.size());
    for (std::size_t t = 0; t < n; ++t) {
      const double* seeded = seed_value_of(m_seed_, c, t);
      if (seeded == nullptr) {
        continue;  // this (unit, block) is absent from the seed →
                   // keep the rounded-relaxation value ("existing elements")
      }
      const auto col = static_cast<std::size_t>(c.status_cols[t]);
      if (col >= values.size()) {
        continue;  // defensive: never index outside the value vector
      }
      const bool want_on = seed_clamp_on(*seeded >= 0.5, col, ctx);
      auto& v = values[col];
      if ((v >= 0.5) != want_on) {
        ++flipped;
      }
      v = want_on ? 1.0 : 0.0;
    }
  }
  return flipped;
}

CommitmentSeedStats SeedCommitmentRule::stats(
    const DomainRuleContext& ctx) const
{
  CommitmentSeedStats out;
  if (m_seed_.empty()) {
    return out;
  }
  std::unordered_set<std::uint64_t> gen_hit;
  std::unordered_set<std::uint64_t> comm_hit;
  std::unordered_set<std::uint64_t> comm_nonint;
  for (const auto& c : ctx.commitments) {
    const std::size_t n = std::min(c.status_cols.size(), c.block_uids.size());
    for (std::size_t t = 0; t < n; ++t) {
      if (!c.is_member && c.uid != unknown_uid) {
        const auto key = seed_commitment_key(c.uid, c.block_uids[t]);
        if (m_seed_.by_generator.contains(key)) {
          gen_hit.insert(key);
        }
      }
      if (c.commitment_uid == unknown_uid) {
        continue;
      }
      const auto key = seed_commitment_key(c.commitment_uid, c.block_uids[t]);
      if (!m_seed_.by_commitment.contains(key)) {
        continue;
      }
      if (c.is_integer && !c.is_member) {
        comm_hit.insert(key);
      } else {
        comm_nonint.insert(key);
      }
    }
  }
  // A key both integer in one scenario and not in another cannot happen (one
  // commitment, one domain); count it as matched if it ever is.
  for (const auto key : comm_hit) {
    comm_nonint.erase(key);
  }
  out.generator_matched = gen_hit.size();
  out.generator_unmatched = m_seed_.by_generator.size() - gen_hit.size();
  out.commitment_matched = comm_hit.size();
  out.non_integer = comm_nonint.size();
  out.commitment_unknown =
      m_seed_.by_commitment.size() - comm_hit.size() - comm_nonint.size();
  return out;
}

DomainRulePipeline make_default_domain_rules(const MipStartDomainRules& opts,
                                             CommitmentSeed seed)
{
  DomainRulePipeline pipeline;
  // External commitment seed runs FIRST: it lays down the base commitment that
  // every following rule then repairs (v/w consistency via CommitmentLogicRule,
  // run-length via MinUpDownRule).  An empty seed is skipped, reproducing the
  // legacy pipeline exactly.
  if (!seed.empty()) {
    pipeline.add(std::make_unique<SeedCommitmentRule>(std::move(seed)));
  }
  if (opts.min_up_down.value_or(DefaultRef<Bool> {
          "monolithic.mip-start.domain-rules", "min-up-down"}))
  {
    pipeline.add(std::make_unique<MinUpDownRule>());
  }
  // Peak-injection bias runs AFTER run-length repair: it only forces u ON at
  // peak (never OFF), so it cannot create a sub-min-up run; a following pass of
  // MinUpDownRule (max_passes > 1) would absorb any min-down it shortens.
  if (opts.peak_injection.enabled.value_or(DefaultRef<Bool> {
          "monolithic.mip-start.domain-rules.peak-injection", "enabled"}))
  {
    pipeline.add(std::make_unique<PeakInjectionRule>());
  }
  // Commitment-logic repair runs LAST: it derives the startup/shutdown (v/w)
  // binaries from the FINAL status (u), so it must see every preceding rule's
  // u edits.  Without it the independently-rounded v/w violate the C1 logic
  // equality and CHECKFEAS rejects the whole start.
  if (opts.commitment_logic.value_or(DefaultRef<Bool> {
          "monolithic.mip-start.domain-rules", "commitment-logic"}))
  {
    pipeline.add(std::make_unique<CommitmentLogicRule>());
  }
  // Future domain rules register here — each one encodes more
  // power-system knowledge into the initial integer guess, e.g.:
  //   pipeline.add(std::make_unique<RampFeasibilityRule>());
  //   pipeline.add(std::make_unique<MustRunRule>());
  //   pipeline.add(std::make_unique<ReserveCoverageRule>());
  return pipeline;
}

}  // namespace gtopt
