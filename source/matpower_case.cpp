/**
 * @file      matpower_case.cpp
 * @brief     MATPOWER `.m` reader (see matpower_case.hpp)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <numbers>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <gtopt/matpower_case.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::acopf
{

namespace
{

using Matrix = std::vector<std::vector<double>>;

/// The numeric rows of `mpc.<field> = [ ... ];` (comments stripped).
[[nodiscard]] std::expected<Matrix, std::string> matrix(std::string_view text,
                                                        std::string_view field,
                                                        bool required)
{
  const std::string key = std::format("mpc.{}", field);
  std::size_t pos = 0;
  while (true) {
    pos = text.find(key, pos);
    if (pos == std::string_view::npos) {
      if (required) {
        return std::unexpected(std::format("no {} in the case", key));
      }
      return Matrix {};
    }
    const auto after = pos + key.size();
    const auto rest = text.substr(after);
    const auto eq = rest.find_first_not_of(" \t");
    if (eq != std::string_view::npos && rest[eq] == '=') {
      pos = after + eq + 1;
      break;
    }
    pos = after;
  }
  const auto open = text.find('[', pos);
  const auto close = text.find(']', open);
  if (open == std::string_view::npos || close == std::string_view::npos) {
    return std::unexpected(std::format("malformed {}", key));
  }
  Matrix out;
  std::vector<double> row;
  const auto body = text.substr(open + 1, close - open - 1);
  std::size_t i = 0;
  const auto flush = [&]
  {
    if (!row.empty()) {
      out.push_back(std::move(row));
      row.clear();
    }
  };
  while (i < body.size()) {
    const char ch = body[i];
    if (ch == '%') {
      while (i < body.size() && body[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (ch == ';' || ch == '\n') {
      flush();
      ++i;
      continue;
    }
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == ',') {
      ++i;
      continue;
    }
    std::size_t j = i;
    while (j < body.size() && body[j] != ' ' && body[j] != '\t'
           && body[j] != ';' && body[j] != '\n' && body[j] != ','
           && body[j] != '\r' && body[j] != '%')
    {
      ++j;
    }
    const auto tok = body.substr(i, j - i);
    double v = 0.0;
    if (tok == "Inf" || tok == "inf") {
      v = std::numeric_limits<double>::infinity();
    } else if (tok == "-Inf" || tok == "-inf") {
      v = -std::numeric_limits<double>::infinity();
    } else {
      const auto [p, ec] =
          std::from_chars(tok.data(), tok.data() + tok.size(), v);
      if (ec != std::errc {} || p != tok.data() + tok.size()) {
        return std::unexpected(std::format("bad number '{}' in {}", tok, key));
      }
    }
    row.push_back(v);
    i = j;
  }
  flush();
  return out;
}

/// `mpc.<field> = <number>;`, @p def when the field is absent.  A field
/// without `= <number>` or with a malformed number is an error.
[[nodiscard]] std::expected<double, std::string> scalar(std::string_view text,
                                                        std::string_view field,
                                                        double def)
{
  const std::string key = std::format("mpc.{}", field);
  const auto pos = text.find(key);
  if (pos == std::string_view::npos) {
    return def;
  }
  const auto rest = text.substr(pos + key.size());
  const auto eq = rest.find_first_not_of(" \t");
  if (eq == std::string_view::npos || rest[eq] != '=') {
    return std::unexpected(std::format("malformed {}: no '=' value", key));
  }
  auto value = rest.substr(eq + 1);
  value = value.substr(0, value.find_first_of(";\n%"));
  const auto first = value.find_first_not_of(" \t\r");
  const auto last = value.find_last_not_of(" \t\r");
  if (first == std::string_view::npos) {
    return std::unexpected(std::format("malformed {}: no value", key));
  }
  value = value.substr(first, last - first + 1);
  double v = def;
  const auto [p, ec] =
      std::from_chars(value.data(), value.data() + value.size(), v);
  if (ec != std::errc {} || p != value.data() + value.size()) {
    return std::unexpected(
        std::format("malformed {}: bad number '{}'", key, value));
  }
  return v;
}

/// A MATPOWER integer column (bus number, type, NCOST, ...): the reader
/// accepts Inf / nan / 1e300 tokens, and float->int of such a value is
/// undefined behaviour, so it is checked here.
[[nodiscard]] std::expected<int, std::string> as_int(double v,
                                                     std::string_view what)
{
  if (const auto i = checked_integral<int>(v)) {
    return *i;
  }
  return std::unexpected(std::format("{} {} is not an integer", what, v));
}

}  // namespace

std::expected<MatpowerCase, std::string> parse_matpower(std::string_view text,
                                                        std::string name)
{
  MatpowerCase c;
  c.name = std::move(name);
  const auto base_mva = scalar(text, "baseMVA", 100.0);
  if (!base_mva) {
    return std::unexpected(base_mva.error());
  }
  if (!std::isfinite(*base_mva) || *base_mva <= 0.0) {
    return std::unexpected(
        std::format("mpc.baseMVA {} must be a positive number", *base_mva));
  }
  c.base_mva = *base_mva;
  const double base = c.base_mva;
  auto bus = matrix(text, "bus", /*required=*/true);
  auto gen = matrix(text, "gen", /*required=*/true);
  auto branch = matrix(text, "branch", /*required=*/true);
  auto cost = matrix(text, "gencost", /*required=*/false);
  if (!bus) {
    return std::unexpected(bus.error());
  }
  if (!gen) {
    return std::unexpected(gen.error());
  }
  if (!branch) {
    return std::unexpected(branch.error());
  }
  if (!cost) {
    return std::unexpected(cost.error());
  }
  std::map<int, int> index;
  auto& net = c.net;
  auto& d = c.data;
  constexpr double deg = std::numbers::pi / 180.0;
  int slack = -1;
  for (const auto& row : *bus) {
    if (row.size() < 13) {
      return std::unexpected("bus row with fewer than 13 columns");
    }
    const auto id = as_int(row[0], "bus number");
    const auto type = as_int(row[1], "bus type");
    if (!id || !type) {
      return std::unexpected(!id ? id.error() : type.error());
    }
    const int i = static_cast<int>(c.bus_id.size());
    // a repeated number used to overwrite the first row's index: gens
    // and branches then attached to the second row only
    if (!index.emplace(*id, i).second) {
      return std::unexpected(std::format("duplicate bus number {}", *id));
    }
    c.bus_id.push_back(*id);
    if (*type == 3 && slack < 0) {
      slack = i;
    }
    net.s_load.emplace_back(row[2] / base, row[3] / base);
    d.g_shunt.push_back(row[4] / base);
    net.b_shunt.push_back(row[5] / base);
    c.case_point.vm.push_back(row[7]);
    c.case_point.va.push_back(row[8] * deg);
    d.vmax.push_back(row[11]);
    d.vmin.push_back(row[12]);
  }
  net.slack = slack < 0 ? 0 : slack;
  for (std::size_t g = 0; g < gen->size(); ++g) {
    const auto& row = (*gen)[g];
    if (row.size() < 10) {
      return std::unexpected("gen row with fewer than 10 columns");
    }
    if (row[7] <= 0.0) {
      continue;  // out of service
    }
    const auto gbus = as_int(row[0], "gen bus");
    if (!gbus) {
      return std::unexpected(gbus.error());
    }
    const auto it = index.find(*gbus);
    if (it == index.end()) {
      return std::unexpected(std::format("gen at unknown bus {}", row[0]));
    }
    Unit u {
        .bus = it->second,
        .pmin = row[9] / base,
        .pmax = row[8] / base,
        .qmin = row[4] / base,
        .qmax = row[3] / base,
    };
    if (g < cost->size()) {
      const auto& cr = (*cost)[g];
      if (cr.size() < 4 || cr[0] != 2.0) {
        return std::unexpected(
            std::format("gen {}: only polynomial gencost (model 2)", g + 1));
      }
      const auto ncost = as_int(cr[3], "gencost NCOST");
      if (!ncost) {
        return std::unexpected(std::format("gen {}: {}", g + 1, ncost.error()));
      }
      const int n = *ncost;
      if (n < 0) {
        return std::unexpected(
            std::format("gen {}: gencost NCOST {} is negative", g + 1, n));
      }
      if (n > 3 || std::cmp_less(cr.size(), 4 + n)) {
        return std::unexpected(
            std::format("gen {}: gencost of degree {} > 2", g + 1, n - 1));
      }
      // coefficients highest degree first, P in MW → p.u.
      std::vector<double> co(static_cast<std::size_t>(n));
      for (int j = 0; j < n; ++j) {
        co[static_cast<std::size_t>(j)] = cr[4 + static_cast<std::size_t>(j)];
      }
      const auto coef = [&](int degree)
      {
        const int j = n - 1 - degree;
        return j >= 0 && j < n ? co[static_cast<std::size_t>(j)] : 0.0;
      };
      u.c0 = coef(0);
      u.c1 = coef(1) * base;
      u.c2 = coef(2) * base * base;
    }
    c.gen_row.push_back(static_cast<int>(g));
    c.case_point.pg.push_back(row[1] / base);
    c.case_point.qg.push_back(row[2] / base);
    d.units.push_back(u);
  }
  for (std::size_t l = 0; l < branch->size(); ++l) {
    const auto& row = (*branch)[l];
    if (row.size() < 11) {
      return std::unexpected("branch row with fewer than 11 columns");
    }
    if (row[10] <= 0.0) {
      continue;
    }
    const auto fbus = as_int(row[0], "branch from bus");
    const auto tbus = as_int(row[1], "branch to bus");
    if (!fbus || !tbus) {
      return std::unexpected(!fbus ? fbus.error() : tbus.error());
    }
    const auto fi = index.find(*fbus);
    const auto ti = index.find(*tbus);
    if (fi == index.end() || ti == index.end()) {
      return std::unexpected("branch at an unknown bus");
    }
    net.branches.push_back({
        .from = fi->second,
        .to = ti->second,
        .r = row[2],
        .x = row[3],
        .tap = row[8] > 0.0 ? row[8] : 1.0,
        .b = row[4],
        .shift = row[9] * deg,
    });
    d.rate.push_back(row[5] > 0.0 ? row[5] / base : 0.0);
    const double amin = row.size() > 11 ? row[11] : -360.0;
    const double amax = row.size() > 12 ? row[12] : 360.0;
    d.angmin.push_back(amin > -360.0 ? amin * deg : k_nan);
    d.angmax.push_back(amax < 360.0 ? amax * deg : k_nan);
    c.branch_row.push_back(static_cast<int>(l));
  }
  return c;
}

std::expected<MatpowerCase, std::string> read_matpower(
    const std::filesystem::path& path)
{
  // A MATPOWER case is a text .m of a few MB; the cap only stops a
  // pathological file before the slurp (the caller confines the path).
  constexpr std::uintmax_t max_matpower_bytes =
      std::uintmax_t {64} * 1024 * 1024;
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (!ec && size > max_matpower_bytes) {
    return std::unexpected(
        std::format("{} is {} bytes, over the {}-byte limit: refused",
                    path.string(),
                    size,
                    max_matpower_bytes));
  }
  const std::ifstream in(path);
  if (!in) {
    return std::unexpected(std::format("cannot open {}", path.string()));
  }
  std::stringstream ss;
  ss << in.rdbuf();
  return parse_matpower(ss.str(), path.stem().string());
}

}  // namespace gtopt::acopf
