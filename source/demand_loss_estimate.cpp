/**
 * @file      demand_loss_estimate.cpp
 * @brief     Analytic line losses of a cascade level as a demand factor
 * @date      2026-12-21
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/csv_table_writer.hpp>
#include <gtopt/demand_loss_estimate.hpp>
#include <gtopt/whole_number.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] double demand_loss_ratio(const DemandLossEstimate::Entry& e,
                                       double scale) noexcept
{
  return e.demand > 0.0 ? scale * e.loss / e.demand : 0.0;
}

}  // namespace

void DemandLossPlan::begin_cell(StageUid stage,
                                BlockUid block,
                                double probability,
                                double duration)
{
  m_cells_.push_back({
      .stage = stage,
      .block = block,
      .probability = probability,
      .duration = duration,
      .load_offset = 0.0,
      .lines_end = static_cast<std::uint32_t>(m_lines_.size()),
      .loads_end = static_cast<std::uint32_t>(m_load_cols_.size()),
  });
}

void DemandLossPlan::add_line(std::span<const std::pair<ColIndex, double>> flow,
                              const line_losses::AnalyticLoss& loss)
{
  const auto [it, inserted] =
      m_loss_index_.try_emplace(std::pair {loss.quadratic, loss.linear},
                                static_cast<std::uint32_t>(m_losses_.size()));
  if (inserted) {
    m_losses_.push_back(loss);
  }
  for (const auto& [col, sign] : flow) {
    const Index c = value_of(col);
    m_flow_cols_.push_back(sign < 0.0 ? -c - 1 : c);
  }
  m_lines_.push_back({
      .loss = it->second,
      .flow_end = static_cast<std::uint32_t>(m_flow_cols_.size()),
  });
  m_cells_.back().lines_end = static_cast<std::uint32_t>(m_lines_.size());
}

void DemandLossPlan::add_demand(std::span<const ColIndex> cols, double offset)
{
  for (const auto& col : cols) {
    m_load_cols_.push_back(value_of(col));
  }
  m_cells_.back().load_offset += offset;
  m_cells_.back().loads_end = static_cast<std::uint32_t>(m_load_cols_.size());
}

void DemandLossPlan::shrink_to_fit()
{
  m_loss_index_.clear();
  m_cells_.shrink_to_fit();
  m_lines_.shrink_to_fit();
  m_losses_.shrink_to_fit();
  m_flow_cols_.shrink_to_fit();
  m_load_cols_.shrink_to_fit();
}

std::vector<DemandLossCell> DemandLossPlan::evaluate(
    const ScaledView& col_sol) const
{
  std::vector<DemandLossCell> out;
  out.reserve(m_cells_.size());
  std::size_t line = 0;
  std::size_t flow_col = 0;
  std::size_t load_col = 0;
  for (const auto& c : m_cells_) {
    DemandLossCell cell {
        .stage = c.stage,
        .block = c.block,
        .probability = c.probability,
        .duration = c.duration,
        .loss = 0.0,
        .demand = c.load_offset,
        .flows = c.lines_end - line,
    };
    for (; line < c.lines_end; ++line) {
      double flow = 0.0;
      for (; flow_col < m_lines_[line].flow_end; ++flow_col) {
        const auto col = m_flow_cols_[flow_col];
        flow += col < 0 ? -col_sol[-col - 1] : col_sol[col];
      }
      cell.loss += m_losses_[m_lines_[line].loss](flow);
    }
    for (; load_col < c.loads_end; ++load_col) {
      cell.demand += col_sol[m_load_cols_[load_col]];
    }
    out.push_back(cell);
  }
  return out;
}

std::size_t DemandLossPlan::bytes() const noexcept
{
  return (m_cells_.capacity() * sizeof(Cell))
      + (m_lines_.capacity() * sizeof(LineRef))
      + (m_losses_.capacity() * sizeof(line_losses::AnalyticLoss))
      + ((m_flow_cols_.capacity() + m_load_cols_.capacity()) * sizeof(Index));
}

DemandLossEstimate::DemandLossEstimate(double scale) noexcept
    : m_scale_(std::isfinite(scale) && scale >= 0.0 ? scale : 1.0)
{
}

void DemandLossEstimate::add(std::span<const DemandLossCell> cells)
{
  for (const auto& c : cells) {
    auto& e = m_entries_[Key {c.stage, c.block}];
    e.duration = c.duration;
    e.probability += c.probability;
    e.loss += c.probability * c.loss;
    e.demand += c.probability * c.demand;
    m_has_flows_ = m_has_flows_ || c.flows > 0;
  }
}

double DemandLossEstimate::factor(StageUid stage, BlockUid block) const noexcept
{
  const auto it = m_entries_.find(Key {stage, block});
  return it == m_entries_.end() ? 0.0 : demand_loss_ratio(it->second, m_scale_);
}

DemandLossEstimate DemandLossEstimate::with_scale(double scale) const
{
  DemandLossEstimate out {scale};
  out.m_entries_ = m_entries_;
  out.m_has_flows_ = m_has_flows_;
  return out;
}

DemandLossEstimate::Summary DemandLossEstimate::summary() const noexcept
{
  double loss = 0.0;
  double demand = 0.0;
  double lo = std::numeric_limits<double>::infinity();
  double hi = 0.0;
  for (const auto& [_, e] : m_entries_) {
    if (!(e.demand > 0.0)) {
      continue;
    }
    // unweighted by the discount, weighted by the block hours
    loss += e.duration * e.loss;
    demand += e.duration * e.demand;
    const double f = demand_loss_ratio(e, m_scale_);
    lo = std::min(lo, f);
    hi = std::max(hi, f);
  }
  if (!(demand > 0.0)) {
    return {};
  }
  return {
      .mean = m_scale_ * loss / demand,
      .min = lo,
      .max = hi,
  };
}

double DemandLossEstimate::expected_demand() const noexcept
{
  double energy = 0.0;
  for (const auto& [_, e] : m_entries_) {
    energy += e.duration * e.demand;
  }
  return energy;
}

std::expected<void, std::string> DemandLossEstimate::write_csv(
    const std::filesystem::path& path) const
{
  using enum CsvRows::Kind;
  CsvRows rows {
      {
          {"stage", integer},
          {"block", integer},
          {"duration", real},
          {"probability", real},
          {"loss_mw", real},
          {"demand_mw", real},
          {"scale", real},
          {"lossfactor", real},
      },
  };
  for (const auto& [key, e] : m_entries_) {
    // expected MW over the scenarios present
    const double p = e.probability > 0.0 ? e.probability : 1.0;
    rows.integer(value_of(key.first))
        .integer(value_of(key.second))
        .real(e.duration)
        .real(e.probability)
        .real(e.loss / p)
        .real(e.demand / p)
        .real(m_scale_)
        .real(demand_loss_ratio(e, m_scale_));
  }
  return rows.write(path);
}

std::expected<DemandLossEstimate, Error> DemandLossEstimate::load_csv(
    const std::filesystem::path& path, double scale)
{
  const auto fail = [&](std::string_view what)
  {
    return std::unexpected(Error {
        .code = ErrorCode::FileIOError,
        .message =
            std::format("demand loss estimate '{}': {}", path.string(), what),
    });
  };
  const auto csv = read_csv_strings_file(path);
  if (!csv) {
    return fail(csv.error());
  }
  for (const std::string_view name :
       {"stage", "block", "duration", "probability", "loss_mw", "demand_mw"})
  {
    if (!csv->column(name)) {
      return fail(std::format("no column '{}'", name));
    }
  }

  DemandLossEstimate out {scale};
  for (std::size_t row = 0; row < csv->rows.size(); ++row) {
    const auto number = [&](std::string_view name) -> std::optional<double>
    {
      const auto v = parse_whole_number<double>(csv->at(row, name));
      return v && std::isfinite(*v) && *v >= 0.0 ? v : std::nullopt;
    };
    const auto stage = parse_whole_number<uid_t>(csv->at(row, "stage"));
    const auto block = parse_whole_number<uid_t>(csv->at(row, "block"));
    const auto duration = number("duration");
    const auto probability = number("probability");
    const auto loss = number("loss_mw");
    const auto demand = number("demand_mw");
    if (!stage || !block || !duration || !probability || !loss || !demand) {
      return fail(std::format("bad number in row {}", row + 1));
    }
    const double p = *probability > 0.0 ? *probability : 1.0;
    // no flow column in the table: a source without flows has no loss
    out.m_has_flows_ = out.m_has_flows_ || *loss > 0.0;
    out.m_entries_[Key {make_uid<Stage>(*stage), make_uid<Block>(*block)}] = {
        .probability = *probability,
        .duration = *duration,
        .loss = p * *loss,
        .demand = p * *demand,
    };
  }
  return out;
}

}  // namespace gtopt
