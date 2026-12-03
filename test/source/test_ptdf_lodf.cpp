// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ptdf_lodf.cpp
 * @brief     PTDF / LODF / GLODF of `ptdf_lodf.hpp` against hand values,
 *            a dense oracle and post-outage DC power flows
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/ptdf_lodf.hpp>

using namespace gtopt;
using ptdf::Branch;
using ptdf::PtdfNetwork;

namespace
{
namespace ptdf_test
{

/// Branch flows b_m (θ_a − θ_b) of the injections `p` on `branches`.
std::vector<double> dc_flows(int nbus,
                             const std::vector<Branch>& branches,
                             const std::vector<double>& p)
{
  auto net = PtdfNetwork::build(nbus, branches);
  REQUIRE(net.has_value());
  auto th = net->angles(p);
  REQUIRE(th.has_value());
  std::vector<double> f;
  f.reserve(branches.size());
  for (const auto& br : branches) {
    f.push_back(br.b
                * ((*th)[static_cast<std::size_t>(br.from)]
                   - (*th)[static_cast<std::size_t>(br.to)]));
  }
  return f;
}

/// The 3-bus ring of unit susceptances: l0 = 0-1, l1 = 1-2, l2 = 0-2.
std::vector<Branch> ring3()
{
  return {
      {.from = 0, .to = 1, .b = 1.0},
      {.from = 1, .to = 2, .b = 1.0},
      {.from = 0, .to = 2, .b = 1.0},
  };
}

/// A 5-bus meshed grid with a double circuit 0-1 (l0, l1) and mixed
/// susceptances.
std::vector<Branch> grid5()
{
  return {
      {.from = 0, .to = 1, .b = 10.0},
      {.from = 0, .to = 1, .b = 8.0},
      {.from = 1, .to = 2, .b = 5.0},
      {.from = 2, .to = 3, .b = 4.0},
      {.from = 3, .to = 4, .b = 6.0},
      {.from = 4, .to = 0, .b = 3.0},
      {.from = 1, .to = 3, .b = 2.5},
      {.from = 0, .to = 2, .b = 7.0},
  };
}

}  // namespace ptdf_test
}  // namespace

TEST_CASE("PTDF/LODF 3-bus ring matches hand values")  // NOLINT
{
  auto net = PtdfNetwork::build(3, ptdf_test::ring3());
  REQUIRE(net.has_value());
  CHECK(net->num_islands() == 1);
  CHECK(net->reference_of(2) == 0);

  // Φ_{·,0}: 1 MW sent 0 -> 1 splits 2/3 direct, 1/3 around
  const auto phi = net->phi_column(0);
  REQUIRE(phi.has_value());
  CHECK((*phi)[0] == doctest::Approx(2.0 / 3.0));
  CHECK((*phi)[1] == doctest::Approx(-1.0 / 3.0));
  CHECK((*phi)[2] == doctest::Approx(1.0 / 3.0));

  // LODF of l0: the flow goes around 0 -> 2 -> 1
  const auto g = net->glodf(std::vector {0});
  REQUIRE(g.has_value());
  REQUIRE_FALSE((*g)->islanding);
  CHECK((*g)->at(1, 0) == doctest::Approx(-1.0));
  CHECK((*g)->at(2, 0) == doctest::Approx(1.0));
}

TEST_CASE("PTDF matches a dense oracle and is reference independent")  // NOLINT
{
  const auto br = ptdf_test::grid5();
  const auto dense = ptdf::dense_ptdf(5, br);
  REQUIRE(dense.has_value());
  auto net = PtdfNetwork::build(5, br);
  REQUIRE(net.has_value());
  for (int k = 0; std::cmp_less(k, br.size()); ++k) {
    const auto col = net->phi_column(k);
    REQUIRE(col.has_value());
    const auto& bk = br[static_cast<std::size_t>(k)];
    for (std::size_t m = 0; m < br.size(); ++m) {
      const double want = (*dense)[(m * 5) + static_cast<std::size_t>(bk.from)]
          - (*dense)[(m * 5) + static_cast<std::size_t>(bk.to)];
      CHECK((*col)[m] == doctest::Approx(want).epsilon(1e-10));
    }
  }
  // Φ (a bus-to-bus transfer) does not depend on the reference
  const std::vector refs {3};
  auto net3 = PtdfNetwork::build(5, br, refs);
  REQUIRE(net3.has_value());
  CHECK(net3->reference_of(0) == 3);
  const auto a = net->phi_column(6);
  const auto b = net3->phi_column(6);
  REQUIRE(a.has_value());
  REQUIRE(b.has_value());
  for (std::size_t m = 0; m < br.size(); ++m) {
    CHECK((*a)[m] == doctest::Approx((*b)[m]).epsilon(1e-10));
  }
}

TEST_CASE("LODF/GLODF reproduce post-outage DC power flows")  // NOLINT
{
  const auto br = ptdf_test::grid5();
  const std::vector p {150.0, -40.0, -70.0, 30.0, -70.0};
  const auto f = ptdf_test::dc_flows(5, br, p);
  auto net = PtdfNetwork::build(5, br);
  REQUIRE(net.has_value());

  const auto check_outage = [&](const std::vector<int>& out)
  {
    std::vector<Branch> rest;
    std::vector<int> idx;
    for (int m = 0; std::cmp_less(m, br.size()); ++m) {
      if (std::ranges::find(out, m) == out.end()) {
        rest.push_back(br[static_cast<std::size_t>(m)]);
        idx.push_back(m);
      }
    }
    const auto post = ptdf_test::dc_flows(5, rest, p);
    const auto g = net->glodf(out);
    REQUIRE(g.has_value());
    REQUIRE_FALSE((*g)->islanding);
    for (std::size_t r = 0; r < idx.size(); ++r) {
      double est = f[static_cast<std::size_t>(idx[r])];
      for (std::size_t j = 0; j < (*g)->outaged.size(); ++j) {
        est +=
            (*g)->at(idx[r], j) * f[static_cast<std::size_t>((*g)->outaged[j])];
      }
      CHECK(est == doctest::Approx(post[r]).epsilon(1e-9));
    }
  };

  SUBCASE("every single outage (N-1)")
  {
    for (int k = 0; std::cmp_less(k, br.size()); ++k) {
      check_outage({k});
    }
  }
  SUBCASE("double circuit 0-1 (N-2 via GLODF)")
  {
    check_outage({0, 1});
  }
  SUBCASE("two remote branches (N-2)")
  {
    check_outage({3, 7});
  }
}

TEST_CASE("Islanding outages are flagged")  // NOLINT
{
  SUBCASE("radial branch")
  {
    // 0 - 1 - 2 chain plus a ring 0-3-1: l1 (1-2) is a bridge
    const std::vector<Branch> br {
        {.from = 0, .to = 1, .b = 1.0},
        {.from = 1, .to = 2, .b = 2.0},
        {.from = 0, .to = 3, .b = 1.0},
        {.from = 3, .to = 1, .b = 1.0},
    };
    auto net = PtdfNetwork::build(4, br);
    REQUIRE(net.has_value());
    const auto bridge = net->glodf(std::vector {1});
    REQUIRE(bridge.has_value());
    CHECK((*bridge)->islanding);
    CHECK((*bridge)->gamma.empty());
    const auto mesh = net->glodf(std::vector {0});
    REQUIRE(mesh.has_value());
    CHECK_FALSE((*mesh)->islanding);
  }
  SUBCASE("a cut set of two branches")
  {
    // buses 0-1 joined only by the double circuit l0, l1
    const std::vector<Branch> br {
        {.from = 0, .to = 1, .b = 1.0},
        {.from = 0, .to = 1, .b = 1.0},
        {.from = 1, .to = 2, .b = 1.0},
        {.from = 2, .to = 3, .b = 1.0},
        {.from = 3, .to = 1, .b = 1.0},
    };
    auto net = PtdfNetwork::build(4, br);
    REQUIRE(net.has_value());
    const auto one = net->glodf(std::vector {0});
    REQUIRE(one.has_value());
    CHECK_FALSE((*one)->islanding);
    CHECK((*one)->at(1, 0) == doctest::Approx(1.0));  // all to the twin
    const auto both = net->glodf(std::vector {1, 0});
    REQUIRE(both.has_value());
    CHECK((*both)->islanding);
  }
}

TEST_CASE("PTDF network with several islands")  // NOLINT
{
  // island A: 0-1-2 ring; island B: 3-4; bus 5 isolated
  const std::vector<Branch> br {
      {.from = 0, .to = 1, .b = 1.0},
      {.from = 1, .to = 2, .b = 1.0},
      {.from = 2, .to = 0, .b = 1.0},
      {.from = 3, .to = 4, .b = 2.0},
  };
  const std::vector refs {4, 1};
  auto net = PtdfNetwork::build(6, br, refs);
  REQUIRE(net.has_value());
  CHECK(net->num_islands() == 3);
  CHECK(net->reference_of(0) == 1);
  CHECK(net->reference_of(3) == 4);
  CHECK(net->reference_of(5) == 5);
  const auto col = net->phi_column(0);
  REQUIRE(col.has_value());
  CHECK((*col)[3] == doctest::Approx(0.0));  // no effect across islands
  const auto g = net->glodf(std::vector {3});
  REQUIRE(g.has_value());
  CHECK((*g)->islanding);  // 3-4 is a bridge of island B

  const auto dense = ptdf::dense_ptdf(6, br, refs);
  REQUIRE(dense.has_value());
  CHECK((*dense)[(0 * 6) + 0] - (*dense)[(0 * 6) + 1]
        == doctest::Approx((*col)[0]));
}

TEST_CASE("GLODF cache is keyed by the outage set")  // NOLINT
{
  auto net = PtdfNetwork::build(5, ptdf_test::grid5());
  REQUIRE(net.has_value());
  const auto a = net->glodf(std::vector {2, 5});
  REQUIRE(a.has_value());
  const auto solves = net->solves();
  CHECK(solves == 2);
  CHECK(net->cached_sets() == 1);
  CHECK(net->cached_columns() == 2);

  SUBCASE("order and duplicates do not matter")
  {
    const auto b = net->glodf(std::vector {5, 2, 5});
    REQUIRE(b.has_value());
    CHECK(b->get() == a->get());
    CHECK(net->solves() == solves);
    CHECK(net->cached_sets() == 1);
  }
  SUBCASE("a new set reuses the cached columns")
  {
    const auto c = net->glodf(std::vector {2});
    REQUIRE(c.has_value());
    CHECK(net->solves() == solves);
    CHECK(net->cached_sets() == 2);
    const auto d = net->glodf(std::vector {2, 3});
    REQUIRE(d.has_value());
    CHECK(net->solves() == solves + 1);
    CHECK(net->cached_columns() == 3);
  }
  SUBCASE("sorted outage set is stored")
  {
    REQUIRE((*a)->outaged.size() == 2);
    CHECK((*a)->outaged[0] == 2);
    CHECK((*a)->outaged[1] == 5);
    CHECK((*a)->gamma.size() == 2 * ptdf_test::grid5().size());
  }
  SUBCASE("an empty outage set is an error")
  {
    CHECK_FALSE(net->glodf(std::span<const int> {}).has_value());
  }
}

TEST_CASE("PTDF network rejects bad input")  // NOLINT
{
  CHECK_FALSE(
      PtdfNetwork::build(2, {{.from = 0, .to = 0, .b = 1.0}}).has_value());
  CHECK_FALSE(
      PtdfNetwork::build(2, {{.from = 0, .to = 2, .b = 1.0}}).has_value());
  CHECK_FALSE(
      PtdfNetwork::build(2, {{.from = 0, .to = 1, .b = 0.0}}).has_value());
  CHECK_FALSE(
      PtdfNetwork::build(2, {{.from = 0, .to = 1, .b = NAN}}).has_value());
  auto net = PtdfNetwork::build(2, {{.from = 0, .to = 1, .b = 1.0}});
  REQUIRE(net.has_value());
  CHECK_FALSE(net->phi_column(5).has_value());
  CHECK_FALSE(net->angles(std::vector {1.0}).has_value());
  // a single bus: no unknowns, every angle 0
  auto one = PtdfNetwork::build(1, {});
  REQUIRE(one.has_value());
  const auto th = one->angles(std::vector {5.0});
  REQUIRE(th.has_value());
  CHECK((*th)[0] == doctest::Approx(0.0));
}
