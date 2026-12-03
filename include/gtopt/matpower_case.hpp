/**
 * @file      matpower_case.hpp
 * @brief     Reader of MATPOWER `.m` cases (PGLib-OPF) into an AC-OPF
 *            problem (acpf::Network + acopf::OpfData)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Powers in p.u. of `baseMVA` (so the AC-OPF prices are $/h per p.u.;
 * divide by baseMVA for $/MWh), impedances in p.u., angles in rad.
 * Supported: bus, gen, branch and polynomial gencost (model 2, up to
 * quadratic).  Out-of-service generators and branches are dropped;
 * isolated buses (type 4) are kept without branches.
 */

#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/ac_opf.hpp>

namespace gtopt::acopf
{

struct MatpowerCase
{
  std::string name;
  double base_mva {100.0};
  acpf::Network net;
  OpfData data;
  std::vector<int> bus_id;  ///< MATPOWER bus number per bus index
  std::vector<int> gen_row;  ///< MATPOWER gen row (0-based) per unit
  std::vector<int> branch_row;  ///< MATPOWER branch row per branch
  /// the case's own Vm / Va / Pg / Qg (a MATPOWER solution, if saved)
  WarmStart case_point;
};

[[nodiscard]] std::expected<MatpowerCase, std::string> parse_matpower(
    std::string_view text, std::string name = {});
[[nodiscard]] std::expected<MatpowerCase, std::string> read_matpower(
    const std::filesystem::path& path);

}  // namespace gtopt::acopf
