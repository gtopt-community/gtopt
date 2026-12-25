/**
 * @file      signed_flow_pair.hpp
 * @brief     A pair of opposite flows carried by one signed LP column
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <optional>
#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt
{

/// Labels of the LP objects created for one signed flow.
struct SignedFlowLabels
{
  std::string_view class_name;
  Uid uid;
  BlockContext context;
};

/// One signed flow p: `flow` = p, positive in the forward direction
/// (discharge, generation, turbined water).  The column of the opposite
/// direction stays in the LP closed at 0; the rows that name it are
/// rewritten by `resolve_signed_flows`.
struct SignedFlowPair
{
  ColIndex flow;
  ColIndex closed;
  /// Units of `closed` per unit of `flow`: `closed = ratio · max(−p, 0)`.
  double ratio {1.0};
  /// Expandable rating shared by both directions: `|p| ≤ capacity_ratio · C`.
  std::optional<ColIndex> capacity_col {};
  double capacity_ratio {1.0};
  SignedFlowLabels labels;
};

}  // namespace gtopt
