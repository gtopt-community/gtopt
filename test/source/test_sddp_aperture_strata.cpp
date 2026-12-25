// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_strata.cpp
 * @brief     `aperture_selection_mode = strata`: ranges around the
 *            quantile points of the wetness order, each with its natural
 *            probability, represented by its median rank, moved wetter
 *            only as far as needed so the subset is never drier than the
 *            whole aperture list
 */

#include <algorithm>
#include <cstddef>
#include <limits>
#include <numeric>
#include <optional>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/aperture.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_enums.hpp>

using namespace gtopt;

namespace
{

/// Σ p E of a whole list (equal weights when @p p is empty).
[[nodiscard]] double expectation(const std::vector<double>& e,
                                 const std::vector<double>& p = {})
{
  double sum = 0.0;
  double mass = 0.0;
  for (std::size_t r = 0; r < e.size(); ++r) {
    const double w = p.empty() ? 1.0 : p[r];
    sum += w * e[r];
    mass += w;
  }
  return sum / mass;
}

/// Σ w E of a strata pick over the rank energies @p e.
[[nodiscard]] double expectation(const ApertureStrata& s,
                                 const std::vector<double>& e)
{
  double sum = 0.0;
  for (std::size_t j = 0; j < s.ranks.size(); ++j) {
    sum += s.weights[j] * e[s.ranks[j]];
  }
  return sum;
}

/// Weights sum to 1, none negative, ranks strictly ascending.
void check_well_formed(const ApertureStrata& s)
{
  REQUIRE(s.ranks.size() == s.weights.size());
  CHECK(std::accumulate(s.weights.begin(), s.weights.end(), 0.0)
        == doctest::Approx(1.0));
  CHECK(std::ranges::all_of(s.weights, [](double w) { return w > 0.0; }));
  CHECK(std::ranges::is_sorted(s.ranks));
  CHECK(std::ranges::adjacent_find(s.ranks) == s.ranks.end());
}

/// Energies of 18 ranks, wettest first.
[[nodiscard]] std::vector<double> energies(double (*f)(double))
{
  std::vector<double> e(18);
  for (std::size_t r = 0; r < e.size(); ++r) {
    e[r] = f(static_cast<double>(r));
  }
  return e;
}

/// Brute-force reference of the strata rule, written from its
/// definition: the range probabilities, the energy of the natural
/// (median) representatives and the least Σ w E ≥ the list's water over
/// every choice of one representative per range among the natural one
/// and the wetter ranks the range overlaps.  All probabilities positive.
struct StrataReference
{
  std::vector<double> range_weights {};
  double natural_energy {};
  double min_energy {};
};

[[nodiscard]] StrataReference reference_strata(const std::vector<double>& e,
                                               const std::vector<double>& pin,
                                               std::size_t num,
                                               StrataBasis basis)
{
  const auto total = e.size();
  std::vector<double> p = pin.empty() ? std::vector<double>(total, 1.0) : pin;
  const double mass = std::accumulate(p.begin(), p.end(), 0.0);
  for (auto& x : p) {
    x /= mass;
  }
  std::vector<double> hi(total);
  std::vector<double> mid(total);
  double cum = 0.0;
  for (std::size_t r = 0; r < total; ++r) {
    mid[r] = cum + (0.5 * p[r]);
    cum += p[r];
    hi[r] = cum;
  }
  std::vector<double> axis = hi;
  double water = 0.0;
  for (std::size_t r = 0; r < total; ++r) {
    water += p[r] * std::max(0.0, e[r]);
  }
  if (basis == StrataBasis::water && water > 0.0) {
    double run = 0.0;
    for (std::size_t r = 0; r < total; ++r) {
      run += p[r] * std::max(0.0, e[r]);
      axis[r] = run / water;
    }
  }
  std::vector<std::size_t> points;
  for (std::size_t j = 0; j < num; ++j) {
    std::size_t rank = total - 1;
    if (j + 1 < num) {
      const double q = static_cast<double>(j) / static_cast<double>(num - 1);
      rank = static_cast<std::size_t>(std::ranges::distance(
          axis.begin(),
          std::ranges::find_if(axis, [q](double a) { return q < a; })));
    }
    if (points.empty() || points.back() != rank) {
      points.push_back(rank);
    }
  }
  constexpr double tol = 1e-12;
  StrataReference ref;
  std::vector<std::vector<double>> values;  // w E per candidate
  double lower = 0.0;
  for (std::size_t j = 0; j < points.size(); ++j) {
    const double upper = j + 1 < points.size()
        ? 0.5 * (mid[points[j]] + mid[points[j + 1]])
        : 1.0;
    const double w = upper - lower;
    const double median = 0.5 * (lower + upper);
    std::size_t natural = total - 1;
    for (std::size_t r = 0; r < total; ++r) {
      if (median < hi[r] - tol) {
        natural = r;
        break;
      }
    }
    std::vector<double> v {w * e[natural]};
    for (std::size_t r = 0; r < total; ++r) {
      const double overlap =
          std::min(hi[r], upper) - std::max(hi[r] - p[r], lower);
      if (r != natural && overlap > tol && e[r] > e[natural]) {
        v.push_back(w * e[r]);
      }
    }
    ref.range_weights.push_back(w);
    ref.natural_energy += v.front();
    values.push_back(std::move(v));
    lower = upper;
  }
  const double target = expectation(e, p);
  const double need = target - (1e-9 * std::max(1.0, std::abs(target)));
  // Odometer over every combination.
  ref.min_energy = std::numeric_limits<double>::infinity();
  std::vector<std::size_t> idx(values.size(), 0);
  while (true) {
    double sum = 0.0;
    for (std::size_t j = 0; j < values.size(); ++j) {
      sum += values[j][idx[j]];
    }
    if (sum >= need) {
      ref.min_energy = std::min(ref.min_energy, sum);
    }
    std::size_t j = 0;
    while (j < idx.size() && ++idx[j] == values[j].size()) {
      idx[j] = 0;
      ++j;
    }
    if (j == idx.size()) {
      break;
    }
  }
  return ref;
}

/// The pick against the brute-force reference: natural range weights
/// (exactly, when no two ranges share a rank), never drier than the
/// list, and the least such energy.
void check_against_reference(const std::vector<double>& e,
                             const std::vector<double>& p,
                             std::size_t num,
                             StrataBasis basis)
{
  const auto s = select_aperture_strata(e, p, num, basis);
  check_well_formed(s);
  CHECK(s.ranks.size() <= num);
  const auto ref = reference_strata(e, p, num, basis);
  if (s.ranks.size() == ref.range_weights.size()) {
    for (std::size_t j = 0; j < s.weights.size(); ++j) {
      CHECK(s.weights[j] == doctest::Approx(ref.range_weights[j]));
    }
  }
  const double target = expectation(e, p);
  CHECK(expectation(s, e) >= doctest::Approx(target).epsilon(1e-12));
  CHECK(expectation(s, e) == doctest::Approx(ref.min_energy).epsilon(1e-12));
  if (ref.natural_energy >= target) {
    // Not drier as it stands: the natural representatives stay.
    CHECK(expectation(s, e) == doctest::Approx(ref.natural_energy));
  }
}

}  // namespace

TEST_CASE("select_aperture_strata — never drier, least excess")  // NOLINT
{
  const auto convex = energies([](double r) { return 100.0 / (1.0 + r); });
  const auto concave = energies([](double r) { return 400.0 - (r * r); });
  const auto linear = energies([](double r) { return 100.0 - (3.0 * r); });

  for (const auto* e : {&convex, &concave, &linear}) {
    for (const auto basis : {StrataBasis::water, StrataBasis::probability}) {
      for (const std::size_t n : {2U, 3U, 4U, 5U, 8U, 9U, 16U, 17U}) {
        CAPTURE(n);
        check_against_reference(*e, {}, n, basis);
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "select_aperture_strata — brute force on a permuted list")
{
  // Twelve energies and probabilities from fixed permutations (no RNG),
  // the energies sorted wettest first.
  std::vector<double> e {
      37.0,
      81.0,
      12.0,
      64.0,
      45.0,
      93.0,
      28.0,
      70.0,
      55.0,
      19.0,
      88.0,
      7.0,
  };
  std::ranges::sort(e, std::ranges::greater {});
  const std::vector<double> p {
      3.0,
      1.0,
      4.0,
      1.0,
      5.0,
      9.0,
      2.0,
      6.0,
      5.0,
      3.0,
      5.0,
      8.0,
  };
  for (const auto basis : {StrataBasis::water, StrataBasis::probability}) {
    for (std::size_t n = 2; n < e.size(); ++n) {
      CAPTURE(n);
      check_against_reference(e, p, n, basis);
    }
  }
}

TEST_CASE(  // NOLINT
    "select_aperture_strata — natural weights are the range probabilities")
{
  // Five equal ranks, three points on the probability axis (ranks 0, 2,
  // 4; midpoints 0.1, 0.5, 0.9): the ranges end midway, at 0.3 and 0.7,
  // and their medians 0.15, 0.5, 0.85 fall in ranks 0, 2, 4.  The water
  // is the list's 30: nothing moves.
  const std::vector<double> e {50.0, 40.0, 30.0, 20.0, 10.0};
  const auto s = select_aperture_strata(e, {}, 3, StrataBasis::probability);
  REQUIRE(s.ranks == std::vector<std::size_t> {0, 2, 4});
  CHECK(s.weights[0] == doctest::Approx(0.3));
  CHECK(s.weights[1] == doctest::Approx(0.4));
  CHECK(s.weights[2] == doctest::Approx(0.3));
  CHECK(expectation(s, e) == doctest::Approx(30.0));
}

TEST_CASE(  // NOLINT
    "select_aperture_strata — a drier pick moves wetter, weights stay")
{
  // Five equal ranks; water shares 10, 8, 6, 4, 2 of 30: cumulative
  // 0.333, 0.6, 0.8, 0.933, 1.  Three points: q = 0 -> rank 0, q = 0.5
  // -> rank 1, the driest rank 4.  Ranges (midpoints 0.1, 0.3, 0.9):
  // [0, 0.2), [0.2, 0.6), [0.6, 1), weights 0.2, 0.4, 0.4.  Medians
  // 0.1, 0.4, 0.8: ranks 0, 2 (0.4 is a boundary: the drier rank) and 4
  // -> 0.2*50 + 0.4*30 + 0.4*10 = 26, drier than the list's 30.  The
  // least wetter move: the dry range's representative to rank 3 (20),
  // exactly 30.  The weights are not touched.
  const std::vector<double> e {50.0, 40.0, 30.0, 20.0, 10.0};
  const auto s = select_aperture_strata(e, {}, 3);
  REQUIRE(s.ranks == std::vector<std::size_t> {0, 2, 3});
  CHECK(s.weights[0] == doctest::Approx(0.2));
  CHECK(s.weights[1] == doctest::Approx(0.4));
  CHECK(s.weights[2] == doctest::Approx(0.4));
  CHECK(expectation(s, e) == doctest::Approx(30.0));

  SUBCASE("no positive water: the probability axis")
  {
    const std::vector<double> zero(5, 0.0);
    const auto z = select_aperture_strata(zero, {}, 3);
    CHECK(z.ranks == std::vector<std::size_t> {0, 2, 4});
  }
}

TEST_CASE(  // NOLINT
    "select_aperture_strata — the dry range is not its driest hydrology")
{
  // 18 equal ranks from 150 down to 50: the driest is half the mean 100.
  // Five water points: 0, 3, 6, 11, 17; the dry range [14.5/18, 1) has
  // weight 3.5/18 and its median at rank 16, not the extreme rank 17.
  // The medians (1, 3, 7, 11, 16) hold 99.18, drier than the list: the
  // least wetter move is the second range's representative 3 -> 2, at
  // 100.16.
  std::vector<double> e(18);
  for (std::size_t r = 0; r < e.size(); ++r) {
    e[r] = 150.0 - (100.0 * static_cast<double>(r) / 17.0);
  }
  const auto s = select_aperture_strata(e, {}, 5);
  check_well_formed(s);
  REQUIRE(s.ranks == std::vector<std::size_t> {1, 2, 7, 11, 16});
  CHECK(s.weights.back() == doctest::Approx(3.5 / 18.0));
  CHECK(s.weights[1] == doctest::Approx(3.0 / 18.0));
  CHECK(std::ranges::find(s.ranks, std::size_t {17}) == s.ranks.end());
  CHECK(expectation(s, e) >= 100.0);
  check_against_reference(e, {}, 5, StrataBasis::water);
  check_against_reference(e, {}, 9, StrataBasis::water);
}

TEST_CASE(  // NOLINT
    "select_aperture_strata — two points: medians, kept or moved wetter")
{
  // Two points: ranges [0, 0.5) and [0.5, 1), medians at ranks 4 and 13
  // (the wettest and the driest are not forced in), weights 0.5 each.
  SUBCASE("concave: the medians are wetter than the list and stay")
  {
    const auto e = energies([](double r) { return 400.0 - (r * r); });
    const auto s = select_aperture_strata(e, {}, 2, StrataBasis::probability);
    REQUIRE(s.ranks == std::vector<std::size_t> {4, 13});
    CHECK(s.weights[0] == doctest::Approx(0.5));
    CHECK(s.weights[1] == doctest::Approx(0.5));
    CHECK(expectation(s, e) == doctest::Approx(307.5));
    CHECK(expectation(s, e) > expectation(e));
  }
  SUBCASE("convex: the medians are drier; the wet one moves to rank 2")
  {
    // 0.5 * (20 + 7.14) = 13.57 < 19.42: rank 4 -> 3 gives 16.07, still
    // drier; rank 2 gives 20.24, the least that is not drier.
    const auto e = energies([](double r) { return 100.0 / (1.0 + r); });
    const auto s = select_aperture_strata(e, {}, 2, StrataBasis::probability);
    REQUIRE(s.ranks == std::vector<std::size_t> {2, 13});
    CHECK(s.weights[0] == doctest::Approx(0.5));
    CHECK(s.weights[1] == doctest::Approx(0.5));
    CHECK(expectation(s, e) >= expectation(e));
  }
}

TEST_CASE("select_aperture_strata — strata_probability, same rule")  // NOLINT
{
  // The probability axis with uneven probabilities: natural range
  // weights, never drier, least excess.
  const auto concave = energies([](double r) { return 400.0 - (r * r); });
  std::vector<double> p(concave.size());
  for (std::size_t r = 0; r < p.size(); ++r) {
    p[r] = 1.0 + static_cast<double>(r % 3);  // uneven, not normalised
  }
  for (const std::size_t n : {2U, 3U, 5U, 9U}) {
    CAPTURE(n);
    check_against_reference(concave, p, n, StrataBasis::probability);
    check_against_reference(concave, p, n, StrataBasis::water);
  }
}

TEST_CASE("select_aperture_strata — edge counts")  // NOLINT
{
  const std::vector<double> e {50.0, 40.0, 30.0, 20.0, 10.0};

  SUBCASE("num = 0 and an empty list are empty")
  {
    CHECK(select_aperture_strata(e, {}, 0).ranks.empty());
    CHECK(select_aperture_strata({}, {}, 3).ranks.empty());
  }
  SUBCASE("num >= total keeps every rank with its probability")
  {
    const std::vector<double> p {1.0, 1.0, 2.0, 0.0, 4.0};
    const auto s = select_aperture_strata(e, p, 5);
    CHECK(s.ranks == std::vector<std::size_t> {0, 1, 2, 3, 4});
    CHECK(s.weights[2] == doctest::Approx(0.25));
    CHECK(s.weights[3] == doctest::Approx(0.0));
    const auto t = select_aperture_strata(e, p, 9);
    CHECK(t.ranks == s.ranks);
  }
  SUBCASE("num = 1 is the wettest rank with the whole probability")
  {
    const auto s = select_aperture_strata(e, {}, 1);
    CHECK(s.ranks == std::vector<std::size_t> {0});
    CHECK(s.weights == std::vector<double> {1.0});
    // A wettest rank without probability is skipped.
    const std::vector<double> p {0.0, 1.0, 1.0, 1.0, 1.0};
    const auto q = select_aperture_strata(e, p, 1, StrataBasis::probability);
    CHECK(q.ranks == std::vector<std::size_t> {1});
    CHECK(q.weights == std::vector<double> {1.0});
  }
  SUBCASE("unusable probabilities count as equal")
  {
    const std::vector<double> bad {1.0, -1.0, 1.0, 1.0, 1.0};
    const auto s = select_aperture_strata(e, bad, 3, StrataBasis::probability);
    CHECK(s.ranks == std::vector<std::size_t> {0, 2, 4});
    CHECK(s.weights[1] == doctest::Approx(0.4));
  }
}

// The subsets of a cascade (1 = the one-scenario Benders level, 5, 9, 17
// and the whole list of 18) each carry the whole probability: the ranges
// cover [0, 1] and their weights are never moved.  Equal, uneven
// unnormalised and probability_factor (1/18) inputs alike.
TEST_CASE(  // NOLINT
    "select_aperture_strata — 1, 5, 9, 17 and all points carry the whole "
    "probability")
{
  const auto convex = energies([](double r) { return 100.0 / (1.0 + r); });
  const auto concave = energies([](double r) { return 400.0 - (r * r); });
  const auto linear = energies([](double r) { return 100.0 - (3.0 * r); });

  const auto uneven = [&]
  {
    std::vector<double> u(convex.size());
    for (std::size_t r = 0; r < u.size(); ++r) {
      u[r] = 1.0 + static_cast<double>(r % 4);  // Σ = 45, not 1
    }
    return u;
  }();
  const std::vector<double> factor(convex.size(), 1.0 / 18.0);
  const std::vector<double> equal {};

  for (const auto* e : {&convex, &concave, &linear}) {
    for (const auto* p : {&equal, &uneven, &factor}) {
      for (const std::size_t n : {1U, 5U, 9U, 17U, 18U}) {
        CAPTURE(n);
        const auto s = select_aperture_strata(*e, *p, n);
        check_well_formed(s);
        CHECK(s.ranks.size() <= n);
        // Never drier than the whole list; exactly it for N = 18.
        const double target = expectation(*e, *p);
        CHECK(expectation(s, *e) >= doctest::Approx(target).epsilon(1e-12));
        if (n == 1) {
          CHECK(s.ranks == std::vector<std::size_t> {0});
        } else if (n < 18) {
          check_against_reference(*e, *p, n, StrataBasis::water);
        } else {
          CHECK(expectation(s, *e) == doctest::Approx(target).epsilon(1e-12));
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "ordered_phase_aperture_list — strata subsets carry the whole "
    "probability")
{
  // 18 apertures with probability_factor 1/18, listed driest first;
  // energies parallel to the list.
  std::vector<Uid> list;
  std::vector<double> energy;
  std::vector<Aperture> defs;
  for (int k = 1; k <= 18; ++k) {
    list.emplace_back(k);
    energy.push_back(10.0 * static_cast<double>(k));
    defs.push_back(Aperture {
        .uid = Uid {k},
        .source_scenario = k,
        .probability_factor = 1.0 / 18.0,
    });
  }
  for (const int n : {1, 5, 9, 17}) {
    CAPTURE(n);
    const auto out = ordered_phase_aperture_list(list,
                                                 {},
                                                 std::optional<int> {n},
                                                 ApertureSelectionMode::strata,
                                                 ApertureSolveOrder::given,
                                                 defs,
                                                 std::nullopt,
                                                 {},
                                                 energy);
    REQUIRE(out.probabilities.size() == out.uids.size());
    CHECK(out.uids.size() <= static_cast<std::size_t>(n));
    CHECK(
        std::accumulate(out.probabilities.begin(), out.probabilities.end(), 0.0)
        == doctest::Approx(1.0));
  }
}

TEST_CASE("ordered_phase_aperture_list — strata mode")  // NOLINT
{
  // Five apertures listed in no wetness order; energies parallel to the
  // list.  Wetness order: uid 4 (50), 2 (40), 5 (30), 1 (20), 3 (10).
  const std::vector<Uid> list {Uid {1}, Uid {2}, Uid {3}, Uid {4}, Uid {5}};
  const std::vector<double> energy {20.0, 40.0, 10.0, 50.0, 30.0};
  std::vector<Aperture> defs;
  for (int k = 1; k <= 5; ++k) {
    defs.push_back(Aperture {
        .uid = Uid {k},
        .source_scenario = k,
        .probability_factor = 0.2,
    });
  }

  SUBCASE("strata: three water ranges, wettest first")
  {
    // Water ranges [0, 0.2), [0.2, 0.6), [0.6, 1): medians at ranks 0,
    // 2, 4 (26, drier than 30); the dry one moves to rank 3: uids 4, 5, 1.
    const auto out = ordered_phase_aperture_list(list,
                                                 {},
                                                 std::optional<int> {3},
                                                 ApertureSelectionMode::strata,
                                                 ApertureSolveOrder::given,
                                                 defs,
                                                 std::nullopt,
                                                 {},
                                                 energy);
    CHECK(out.uids == std::vector<Uid> {Uid {4}, Uid {5}, Uid {1}});
    REQUIRE(out.probabilities.size() == 3);
    CHECK(out.probabilities[0] == doctest::Approx(0.2));
    CHECK(out.probabilities[1] == doctest::Approx(0.4));
    CHECK(out.probabilities[2] == doctest::Approx(0.4));
  }
  SUBCASE("strata_probability: three points with their range weights")
  {
    const auto out =
        ordered_phase_aperture_list(list,
                                    {},
                                    std::optional<int> {3},
                                    ApertureSelectionMode::strata_probability,
                                    ApertureSolveOrder::given,
                                    defs,
                                    std::nullopt,
                                    {},
                                    energy);
    CHECK(out.uids == std::vector<Uid> {Uid {4}, Uid {5}, Uid {3}});
    REQUIRE(out.probabilities.size() == 3);
    CHECK(out.probabilities[0] == doctest::Approx(0.3));
    CHECK(out.probabilities[1] == doctest::Approx(0.4));
    CHECK(out.probabilities[2] == doctest::Approx(0.3));
  }
  SUBCASE("reverse walks driest first, weights along")
  {
    const auto out =
        ordered_phase_aperture_list(list,
                                    {},
                                    std::optional<int> {3},
                                    ApertureSelectionMode::strata_probability,
                                    ApertureSolveOrder::reverse,
                                    defs,
                                    std::nullopt,
                                    {},
                                    energy);
    CHECK(out.uids == std::vector<Uid> {Uid {3}, Uid {5}, Uid {4}});
    REQUIRE(out.probabilities.size() == 3);
    CHECK(out.probabilities[1] == doctest::Approx(0.4));
  }
  SUBCASE("phase probabilities weigh the ranges")
  {
    const std::vector<double> w {0.1, 0.1, 0.1, 0.6, 0.1};
    const auto out = ordered_phase_aperture_list(list,
                                                 w,
                                                 std::optional<int> {3},
                                                 ApertureSelectionMode::strata,
                                                 ApertureSolveOrder::given,
                                                 defs,
                                                 std::nullopt,
                                                 {},
                                                 energy);
    REQUIRE(out.probabilities.size() == out.uids.size());
    double mean = 0.0;
    for (std::size_t j = 0; j < out.uids.size(); ++j) {
      const auto i = static_cast<std::size_t>(out.uids[j] - Uid {1});
      mean += out.probabilities[j] * energy[i];
    }
    double target = 0.0;
    for (std::size_t i = 0; i < list.size(); ++i) {
      target += w[i] * energy[i];
    }
    CHECK(mean >= doctest::Approx(target).epsilon(1e-12));
  }
  SUBCASE("without energies it selects like stride")
  {
    const auto strata =
        ordered_phase_aperture_list(list,
                                    {},
                                    std::optional<int> {3},
                                    ApertureSelectionMode::strata,
                                    ApertureSolveOrder::given,
                                    defs);
    const auto stride =
        ordered_phase_aperture_list(list,
                                    {},
                                    std::optional<int> {3},
                                    ApertureSelectionMode::stride,
                                    ApertureSolveOrder::given,
                                    defs);
    CHECK(strata.uids == stride.uids);
    CHECK(strata.probabilities.empty());
  }
  SUBCASE("num_apertures >= the list keeps every entry")
  {
    const auto out = ordered_phase_aperture_list(list,
                                                 {},
                                                 std::optional<int> {5},
                                                 ApertureSelectionMode::strata,
                                                 ApertureSolveOrder::given,
                                                 defs,
                                                 std::nullopt,
                                                 {},
                                                 energy);
    CHECK(out.uids == list);
  }
}
