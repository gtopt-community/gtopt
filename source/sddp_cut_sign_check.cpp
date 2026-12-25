/**
 * @file      sddp_cut_sign_check.cpp
 * @brief     Cheap sign check of the volume-like coefficients of SDDP cuts
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See sddp_cut_sign_check.hpp for the sign convention of the cut rows.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <string>

#include <gtopt/sddp_cut_sign_check.hpp>

namespace gtopt
{

std::string CutSignState::key() const
{
  return std::format("{}:{}:{}", class_name, name, attribute);
}

std::string_view cut_sign_state_unit(std::string_view class_name) noexcept
{
  // TODO: cut_audit.cpp `state_unit` returns hm3 for every non-Battery class.
  if (class_name == "Reservoir" || class_name == "VolumeRight") {
    return "hm3";
  }
  if (class_name == "Battery" || class_name == "ThermalStorage"
      || class_name == "HydrogenStorage" || class_name == "AmmoniaStorage")
  {
    return "MWh";
  }
  if (class_name == "LngTerminal" || class_name == "DieselTank"
      || class_name == "FuelOilTank")
  {
    return "m3";
  }
  if (class_name == "CoalStockpile") {
    return "t";
  }
  if (class_name == "AllowancePool" || class_name == "EmissionZone") {
    return "tCO2";
  }
  return "unit";
}

std::string_view cut_sign_state_purpose(std::string_view class_name) noexcept
{
  if (class_name == "Reservoir") {
    return "reservoir volume";
  }
  if (class_name == "VolumeRight") {
    return "water-right balance";
  }
  if (class_name == "Battery") {
    return "stored energy";
  }
  if (class_name == "ThermalStorage") {
    return "thermal storage energy";
  }
  if (class_name == "HydrogenStorage" || class_name == "AmmoniaStorage") {
    return "stored energy (LHV)";
  }
  if (class_name == "LngTerminal") {
    return "LNG tank level";
  }
  if (class_name == "DieselTank" || class_name == "FuelOilTank") {
    return "fuel tank level";
  }
  if (class_name == "CoalStockpile") {
    return "coal stockpile";
  }
  if (class_name == "GasPipe") {
    return "gas line pack";
  }
  if (class_name == "AllowancePool") {
    return "banked allowances";
  }
  if (class_name == "EmissionZone") {
    return "cumulative emissions (up-counter)";
  }
  return "storage level";
}

bool cut_sign_volume_like(std::string_view col_name) noexcept
{
  // `StorageLP::EfinName`: the end-of-phase stock of every StorageLP
  // element (Reservoir, Battery, VolumeRight, LngTerminal, the fuel and
  // carrier storages, AllowancePool, EmissionZone, GasPipe line pack).
  return col_name == "efin";
}

std::size_t CutSignReport::add_state(const CutSignState& state)
{
  auto key = state.key();
  if (const auto it = m_index_.find(key); it != m_index_.end()) {
    return it->second;
  }
  const auto idx = m_states_.size();
  m_states_.push_back(CutSignStateStats {
      .state = state,
  });
  m_index_.emplace(std::move(key), idx);
  return idx;
}

CutSignCutResult CutSignReport::add_cut(
    std::span<const std::pair<ColIndex, double>> coefficients,
    ColIndex alpha_col,
    const ColumnMap& columns,
    double probability)
{
  CutSignCutResult result;

  double a_alpha = 0.0;
  for (const auto& [col, coeff] : coefficients) {
    if (col == alpha_col) {
      a_alpha = coeff;
      break;
    }
  }
  if (!std::isfinite(a_alpha) || a_alpha <= 0.0) {
    ++m_cuts_skipped_;
    return result;
  }
  const double prob =
      (std::isfinite(probability) && probability > 0.0) ? probability : 1.0;

  // Magnitude of the cut: largest |slope| over its volume-like
  // coefficients (same units family, so the floor is meaningful).
  double max_abs = 0.0;
  for (const auto& [col, coeff] : coefficients) {
    if (col == alpha_col || !std::isfinite(coeff) || !columns.contains(col)) {
      continue;
    }
    max_abs = std::max(max_abs, std::abs(coeff / a_alpha));
  }
  // Roundoff floor c · eps × magnitude, never a bare eps.
  result.floor =
      m_roundoff_factor_ * std::numeric_limits<double>::epsilon() * max_abs;
  result.checked = true;
  ++m_cuts_checked_;

  for (const auto& [col, coeff] : coefficients) {
    if (col == alpha_col || !std::isfinite(coeff)) {
      continue;
    }
    const auto it = columns.find(col);
    if (it == columns.end() || it->second >= m_states_.size()) {
      continue;
    }
    // Stored row a_α α + a_j x_j ≥ b  ⇔  α ≥ … − (a_j / a_α) x_j:
    // d(α)/d(x_j) = −a_j / a_α.
    const double slope = -coeff / a_alpha;
    auto& st = m_states_[it->second];
    ++st.seen;
    ++result.volume_coefficients;
    ++m_coefficients_checked_;
    if (slope <= result.floor) {
      continue;
    }
    const double unit_slope = slope / prob;
    const double bound = st.state.expected_bound;
    if (bound > 0.0
        && unit_slope
            <= (bound * (1.0 + kCutSignBoundRelTol)) + (result.floor / prob))
    {
      // Within the state's own spill / forfeit cost: expected.
      ++st.expected;
      ++result.expected;
      ++m_coefficients_expected_;
      st.max_expected_slope = std::max(st.max_expected_slope, unit_slope);
      continue;
    }
    ++st.count;
    ++result.positive;
    ++m_coefficients_flagged_;
    st.max_slope = std::max(st.max_slope, unit_slope);
  }
  if (result.positive > 0) {
    ++m_cuts_flagged_;
  }
  if (result.expected > 0) {
    ++m_cuts_expected_;
  }
  return result;
}

void CutSignReport::merge(const CutSignReport& other)
{
  for (const auto& os : other.m_states_) {
    const auto idx = add_state(os.state);
    auto& st = m_states_[idx];
    st.count += os.count;
    st.seen += os.seen;
    st.max_slope = std::max(st.max_slope, os.max_slope);
    st.expected += os.expected;
    st.max_expected_slope =
        std::max(st.max_expected_slope, os.max_expected_slope);
  }
  m_cuts_expected_ += other.m_cuts_expected_;
  m_coefficients_expected_ += other.m_coefficients_expected_;
  m_cuts_checked_ += other.m_cuts_checked_;
  m_cuts_skipped_ += other.m_cuts_skipped_;
  m_cuts_flagged_ += other.m_cuts_flagged_;
  m_coefficients_checked_ += other.m_coefficients_checked_;
  m_coefficients_flagged_ += other.m_coefficients_flagged_;
}

void CutSignReport::clear() noexcept
{
  m_states_.clear();
  m_index_.clear();
  m_cuts_checked_ = 0;
  m_cuts_skipped_ = 0;
  m_cuts_flagged_ = 0;
  m_coefficients_checked_ = 0;
  m_coefficients_flagged_ = 0;
  m_cuts_expected_ = 0;
  m_coefficients_expected_ = 0;
}

std::vector<CutSignStateStats> CutSignReport::offenders(std::size_t top_n) const
{
  std::vector<CutSignStateStats> out;
  for (const auto& st : m_states_) {
    if (st.count > 0) {
      out.push_back(st);
    }
  }
  std::ranges::stable_sort(out,
                           [](const auto& a, const auto& b)
                           {
                             if (a.count != b.count) {
                               return a.count > b.count;
                             }
                             return a.max_slope > b.max_slope;
                           });
  if (top_n > 0 && out.size() > top_n) {
    out.resize(top_n);
  }
  return out;
}

std::vector<CutSignStateStats> CutSignReport::expected_states(
    std::size_t top_n) const
{
  std::vector<CutSignStateStats> out;
  for (const auto& st : m_states_) {
    if (st.expected > 0) {
      out.push_back(st);
    }
  }
  std::ranges::stable_sort(out,
                           [](const auto& a, const auto& b)
                           {
                             if (a.expected != b.expected) {
                               return a.expected > b.expected;
                             }
                             return a.max_expected_slope > b.max_expected_slope;
                           });
  if (top_n > 0 && out.size() > top_n) {
    out.resize(top_n);
  }
  return out;
}

std::string CutSignReport::describe_expected(std::size_t top_n) const
{
  if (m_coefficients_expected_ == 0) {
    return {};
  }
  const auto top = expected_states(top_n);
  std::string text = std::format(
      "{} of {} optimality cut(s) have a positive slope d(alpha)/d(state) "
      "within the state's own spill / forfeit cost, spill-cost bound "
      "(expected): {} coefficient(s) on {} state(s); top {}:",
      m_cuts_expected_,
      m_cuts_checked_,
      m_coefficients_expected_,
      expected_states().size(),
      top.size());
  for (const auto& st : top) {
    text += std::format(
        " {} '{}' {} [{}, spill-cost bound (expected) {:.6g} USD/{}]: {} "
        "of {} cut(s), max +{:.6g} USD/{};",
        st.state.class_name,
        st.state.name,
        st.state.attribute,
        st.state.purpose,
        st.state.expected_bound,
        st.state.unit,
        st.expected,
        st.seen,
        st.max_expected_slope,
        st.state.unit);
  }
  if (text.back() == ';') {
    text.pop_back();
  }
  return text;
}

std::size_t CutSignReport::offending_states() const noexcept
{
  return static_cast<std::size_t>(std::ranges::count_if(
      m_states_, [](const auto& st) { return st.count > 0; }));
}

std::string CutSignReport::describe(std::size_t top_n) const
{
  const auto skipped = m_cuts_skipped_ > 0
      ? std::format(", {} without an alpha coefficient skipped",
                    m_cuts_skipped_)
      : std::string {};
  if (clean()) {
    return std::format(
        "{} optimality cut(s), {} volume-like coefficient(s) on {} "
        "state(s): all d(alpha)/d(state) <= 0{}{}",
        m_cuts_checked_,
        m_coefficients_checked_,
        m_states_.size(),
        m_coefficients_expected_ > 0
            ? std::format(" or within the spill-cost bound ({} "
                          "coefficient(s), expected)",
                          m_coefficients_expected_)
            : std::string {},
        skipped);
  }
  const auto top = offenders(top_n);
  std::string text = std::format(
      "{} of {} optimality cut(s) have a POSITIVE future-cost slope "
      "d(alpha)/d(state) (more stored volume -> higher future cost, above "
      "any spill-cost bound) on "
      "{} of {} volume-like state(s), {} of {} coefficient(s){}; top {}:",
      m_cuts_flagged_,
      m_cuts_checked_,
      offending_states(),
      m_states_.size(),
      m_coefficients_flagged_,
      m_coefficients_checked_,
      skipped,
      top.size());
  for (const auto& st : top) {
    text +=
        std::format(" {} '{}' {} [{}]: {} of {} cut(s), max +{:.6g} USD/{};",
                    st.state.class_name,
                    st.state.name,
                    st.state.attribute,
                    st.state.purpose,
                    st.count,
                    st.seen,
                    st.max_slope,
                    st.state.unit);
  }
  if (!text.empty() && text.back() == ';') {
    text.pop_back();
  }
  return text;
}

}  // namespace gtopt
