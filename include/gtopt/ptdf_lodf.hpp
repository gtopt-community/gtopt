/**
 * @file      ptdf_lodf.hpp
 * @brief     DC power transfer and (generalised) line outage factors
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One `PtdfNetwork` is the factorised reduced susceptance matrix of one
 * DC topology (the in-service AC branches of a block).  With `H` the
 * PTDF matrix and branch k from bus a_k to b_k:
 *
 *   Φ_{m,k} = H_{m,a_k} − H_{m,b_k}       (flow on m per MW sent a_k→b_k)
 *   Δ_{m,k} = Φ_{m,k} / (1 − Φ_{k,k})     (LODF, single outage)
 *   Γ_{m,K} = Φ_{m,K} (I − Φ_{K,K})^{-1}   (GLODF, outage set K)
 *
 * so the post-outage flow of a surviving branch m is
 * `f_m + Σ_{k∈K} Γ_{m,k} f_k`.  Only the columns Φ_{·,k} of the outaged
 * branches are computed, one sparse solve `B̃ y = e_{a_k} − e_{b_k}` each
 * (`Φ_{m,k} = b_m (y_{a_m} − y_{b_m})`), with the builtin sparse LU of
 * `sparse_lu.hpp` in minimum-degree order.  Each island gets its own
 * reference bus (angle 0).  An outage set that splits an island makes
 * `I − Φ_{K,K}` singular (|1 − Φ_{k,k}| ≈ 0 for one branch): the result
 * is flagged `islanding`.  GLODF results are cached per outage set.
 *
 * Not thread-safe: one `PtdfNetwork` per thread (it owns the numeric
 * factors and their workspace).
 */

#pragma once

#include <expected>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace gtopt::ptdf
{

/// An AC branch of the DC model: terminals (bus indices) and its
/// susceptance `b = 1 / x_τ` (MW per rad, > 0).
struct Branch
{
  int from {-1};
  int to {-1};
  double b {0.0};
};

/// Generalised LODF of one outage set.
struct Glodf
{
  bool islanding {false};  ///< I − Φ_KK singular: the outage splits an island
  std::vector<int> outaged {};  ///< the outage set K (branch indices, sorted)
  /// Γ, row-major: `gamma[m * |K| + j]` = factor of branch m on the
  /// pre-outage flow of `outaged[j]` (empty when islanding).
  std::vector<double> gamma {};

  [[nodiscard]] double at(int m, std::size_t j) const noexcept
  {
    return gamma[(static_cast<std::size_t>(m) * outaged.size()) + j];
  }
};

class PtdfNetwork
{
public:
  /// Factorise the network.  `preferred_refs`: buses to use as island
  /// references, in priority order (an island without one uses its
  /// lowest bus index).  Errors: a terminal out of range, a self loop,
  /// a non-finite or non-positive susceptance, a singular factor.
  [[nodiscard]] static std::expected<PtdfNetwork, std::string> build(
      int num_buses,
      std::vector<Branch> branches,
      std::span<const int> preferred_refs = {});

  PtdfNetwork(PtdfNetwork&&) noexcept;
  PtdfNetwork& operator=(PtdfNetwork&&) noexcept;
  PtdfNetwork(const PtdfNetwork&) = delete;
  PtdfNetwork& operator=(const PtdfNetwork&) = delete;
  ~PtdfNetwork();

  [[nodiscard]] int num_buses() const noexcept { return m_num_buses_; }
  [[nodiscard]] int num_branches() const noexcept
  {
    return static_cast<int>(m_branches_.size());
  }
  [[nodiscard]] int num_islands() const noexcept { return m_num_islands_; }
  [[nodiscard]] int island_of(int bus) const
  {
    return m_island_[static_cast<std::size_t>(bus)];
  }
  /// Reference bus of `bus`'s island.
  [[nodiscard]] int reference_of(int bus) const
  {
    return m_ref_of_island_[static_cast<std::size_t>(island_of(bus))];
  }
  [[nodiscard]] const std::vector<Branch>& branches() const noexcept
  {
    return m_branches_;
  }

  /// Bus angles [rad] of the injection vector `p` (MW, one per bus); the
  /// reference buses take the island imbalance.
  [[nodiscard]] std::expected<std::vector<double>, std::string> angles(
      std::span<const double> p);

  /// Φ_{·,k}: flow on every branch per MW injected at `from(k)` and
  /// withdrawn at `to(k)`.
  [[nodiscard]] std::expected<std::vector<double>, std::string> phi_column(
      int k);

  /// Γ of the outage set `outaged` (cached; order and duplicates of the
  /// input do not matter).  `island_tol`: |pivot| of `I − Φ_KK` below it
  /// flags islanding.
  [[nodiscard]] std::expected<std::shared_ptr<const Glodf>, std::string> glodf(
      std::span<const int> outaged, double island_tol = 1e-8);

  /// Number of cached outage sets and Φ columns (for tests / stats).
  [[nodiscard]] std::size_t cached_sets() const noexcept
  {
    return m_glodf_.size();
  }
  [[nodiscard]] std::size_t cached_columns() const noexcept
  {
    return m_phi_.size();
  }
  /// Sparse solves done so far (one per Φ column / angle solve).
  [[nodiscard]] long solves() const noexcept { return m_solves_; }

private:
  struct Impl;
  PtdfNetwork() noexcept;

  [[nodiscard]] std::expected<void, std::string> solve(std::vector<double>& x);

  int m_num_buses_ {0};
  int m_num_islands_ {0};
  std::vector<Branch> m_branches_ {};
  std::vector<int> m_island_ {};
  std::vector<int> m_ref_of_island_ {};
  std::unique_ptr<Impl> m_impl_;
  std::map<int, std::vector<double>> m_phi_ {};
  std::map<std::vector<int>, std::shared_ptr<const Glodf>> m_glodf_ {};
  long m_solves_ {0};
};

/// Dense reference (tests, small networks): the full PTDF matrix
/// `H[m * num_buses + n]` by Gaussian elimination with partial pivoting,
/// the same island references as `PtdfNetwork::build`.
[[nodiscard]] std::expected<std::vector<double>, std::string> dense_ptdf(
    int num_buses,
    std::span<const Branch> branches,
    std::span<const int> preferred_refs = {});

}  // namespace gtopt::ptdf
