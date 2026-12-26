// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_basis_slot.cpp
 * @brief     `BasisSlot`: saved SDDP bases, plain or packed
 * @date      2026-12-22
 *
 * Invariants:
 *  - the 2-bit encoding round-trips every status at every position, for
 *    every length (byte boundaries included); a wrong length throws;
 *  - a packed slot unpacks bit for bit, for every codec, with and
 *    without the checksum; a corrupted buffer raises MemoryChecksumError;
 *  - `memory` keeps the very object (no copy, `view()` shares it);
 *  - packing shrinks a large basis at least 4x (2 bits vs 1 byte);
 *  - dedup: an equal basis shares the payload (both forms), a different
 *    one does not; replacing one slot never changes the other; the
 *    amortised `resident_bytes` sum equals one copy;
 *  - `select_backward_seed` over slots picks what the `Basis` overload
 *    picks, for every plan / emptiness / guard combination;
 *  - `SDDPOptions::basis_pack_options` and the `basis_storage` option:
 *    default follows low_memory, explicit values win, JSON round trip.
 * Helpers are prefixed `bsl_` for unity builds.
 */

#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basis_slot.hpp>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/process_util.hpp>
#include <gtopt/sddp_backward_seed.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] Basis bsl_random(std::size_t ncols,
                               std::size_t nrows,
                               std::uint32_t seed)
{
  std::mt19937 rng(seed);
  std::uniform_int_distribution<int> pick(0, 3);
  Basis b;
  b.col_status.resize(ncols);
  b.row_status.resize(nrows);
  for (auto& s : b.col_status) {
    s = static_cast<BasisStatus>(pick(rng));
  }
  for (auto& s : b.row_status) {
    s = static_cast<BasisStatus>(pick(rng));
  }
  return b;
}

/// A realistic basis: mostly at_lower columns, mostly basic rows.
[[nodiscard]] Basis bsl_typical(std::size_t ncols, std::size_t nrows)
{
  Basis b;
  b.col_status.assign(ncols, BasisStatus::at_lower);
  b.row_status.assign(nrows, BasisStatus::basic);
  for (std::size_t i = 0; i < ncols; i += 7) {
    b.col_status[i] = BasisStatus::basic;
  }
  for (std::size_t i = 0; i < nrows; i += 11) {
    b.row_status[i] = BasisStatus::at_upper;
  }
  return b;
}

[[nodiscard]] bool bsl_equal(const Basis& a, const Basis& b)
{
  return a.col_status == b.col_status && a.row_status == b.row_status;
}

const BasisPackOptions bsl_raw {.pack = false};
const BasisPackOptions bsl_packed {
    .pack = true,
    .codec = CompressionCodec::zstd,
    .checksum = true,
};

}  // namespace

TEST_CASE("basis slot - 2-bit encoding round trip")  // NOLINT
{
  static_assert(basis_2bit_bytes(0) == 0);
  static_assert(basis_2bit_bytes(1) == 1);
  static_assert(basis_2bit_bytes(4) == 1);
  static_assert(basis_2bit_bytes(5) == 2);
  static_assert(basis_2bit_bytes(8) == 2);

  for (std::size_t ncols = 0; ncols <= 9; ++ncols) {
    for (std::size_t nrows = 0; nrows <= 9; ++nrows) {
      CAPTURE(ncols);
      CAPTURE(nrows);
      const auto b = bsl_random(
          ncols, nrows, static_cast<std::uint32_t>((ncols * 17) + nrows));
      const auto bytes = encode_basis_2bit(b);
      CHECK(bytes.size() == basis_2bit_bytes(ncols + nrows));
      const auto back = decode_basis_2bit(bytes, ncols, nrows);
      CHECK(bsl_equal(back, b));
    }
  }

  SUBCASE("every status at every position of a byte")
  {
    for (int pos = 0; pos < 4; ++pos) {
      for (int st = 0; st < 4; ++st) {
        Basis b;
        b.col_status.assign(4, BasisStatus::at_lower);
        b.col_status[static_cast<std::size_t>(pos)] =
            static_cast<BasisStatus>(st);
        const auto back = decode_basis_2bit(encode_basis_2bit(b), 4, 0);
        CHECK(bsl_equal(back, b));
      }
    }
  }

  SUBCASE("wrong length throws")
  {
    const auto b = bsl_random(10, 3, 1);
    const auto bytes = encode_basis_2bit(b);
    // 13 statuses = 4 bytes; 14..16 fit the same 4 bytes (no length
    // error to see), 17 need 5.
    REQUIRE(bytes.size() == 4);
    CHECK_THROWS(std::ignore = decode_basis_2bit(bytes, 10, 7));
    CHECK_THROWS(std::ignore = decode_basis_2bit(bytes, 30, 3));
    CHECK_NOTHROW(std::ignore = decode_basis_2bit(bytes, 10, 3));
  }
}

TEST_CASE("basis slot - empty and clear")  // NOLINT
{
  BasisSlot slot;
  CHECK(slot.empty());
  CHECK_FALSE(slot.packed());
  CHECK(slot.view() == nullptr);
  CHECK(slot.resident_bytes() == 0);
  CHECK(slot.num_cols() == 0);
  CHECK(slot.num_rows() == 0);

  for (const auto& opts : {bsl_raw, bsl_packed}) {
    slot.store(bsl_random(5, 3, 2), opts);
    CHECK_FALSE(slot.empty());
    CHECK(slot.packed() == opts.pack);
    // Storing an empty basis clears the slot (the cold-start sentinel).
    slot.store(Basis {}, opts);
    CHECK(slot.empty());
    slot.store(bsl_random(5, 3, 2), opts);
    slot.clear();
    CHECK(slot.empty());
    CHECK(slot.view() == nullptr);
  }
}

TEST_CASE("basis slot - memory keeps the object, no copy")  // NOLINT
{
  BasisSlot slot;
  const auto b = bsl_random(1000, 700, 3);
  slot.store(b, bsl_raw);
  CHECK_FALSE(slot.packed());
  const auto v1 = slot.view();
  const auto v2 = slot.view();
  REQUIRE(v1 != nullptr);
  CHECK(v1.get() == v2.get());  // shared, not copied
  CHECK(bsl_equal(*v1, b));
  CHECK(slot.num_cols() == 1000);
  CHECK(slot.num_rows() == 700);
  CHECK(slot.raw_bytes() == 1700);
}

TEST_CASE("basis slot - packed round trip, every codec")  // NOLINT
{
  const auto b = bsl_random(4099, 2501, 4);
  for (const auto codec : {CompressionCodec::zstd,
                           CompressionCodec::lz4,
                           CompressionCodec::auto_select,
                           CompressionCodec::uncompressed})
  {
    for (const bool checksum : {true, false}) {
      CAPTURE(static_cast<int>(codec));
      CAPTURE(checksum);
      BasisSlot slot;
      slot.store(b,
                 BasisPackOptions {
                     .pack = true,
                     .codec = codec,
                     .checksum = checksum,
                 });
      CHECK(slot.packed());
      CHECK(slot.num_cols() == b.num_cols());
      CHECK(slot.num_rows() == b.num_rows());
      const auto v = slot.view();
      REQUIRE(v != nullptr);
      CHECK(bsl_equal(*v, b));
      // Two views are independent unpacks of the same bytes.
      const auto w = slot.view();
      CHECK(v.get() != w.get());
      CHECK(bsl_equal(*w, b));
    }
  }
}

TEST_CASE("basis slot - packing shrinks a basis at least 4x")  // NOLINT
{
  // Random statuses: the 2-bit stream is incompressible, 4x exactly.
  BasisSlot rnd;
  const auto r = bsl_random(40000, 30000, 5);
  rnd.store(r, bsl_packed);
  CHECK(rnd.resident_bytes() * 4 <= r.num_cols() + r.num_rows() + 4096);
  // Typical statuses compress far below that.
  BasisSlot typ;
  const auto t = bsl_typical(40000, 30000);
  typ.store(t, bsl_packed);
  CHECK(typ.resident_bytes() * 20 < t.num_cols() + t.num_rows());
  CHECK(bsl_equal(*typ.view(), t));
}

TEST_CASE("basis slot - corruption raises MemoryChecksumError")  // NOLINT
{
  BasisSlot slot;
  const auto b = bsl_random(400, 300, 6);
  slot.store(b, bsl_packed);
  if (test_hooks_enabled()) {
    set_test_corrupt_decompressed(/*enable=*/true);
    CHECK_THROWS_AS(std::ignore = slot.view(), MemoryChecksumError);
    set_test_corrupt_decompressed(/*enable=*/false);
  } else {
    MESSAGE("GTOPT_TEST_HOOKS compiled out (Release): hook skipped");
  }
  CHECK(bsl_equal(*slot.view(), b));
}

TEST_CASE("basis slot - dedup shares an equal basis only")  // NOLINT
{
  for (const auto& opts : {bsl_raw, bsl_packed}) {
    CAPTURE(opts.pack);
    const auto b = bsl_typical(3000, 2000);
    BasisSlot fwd;
    fwd.store(b, opts);
    const auto one_copy = fwd.resident_bytes();

    BasisSlot warm;
    warm.store(b, opts, &fwd);
    CHECK(warm.shares_payload_with(fwd));
    CHECK(fwd.shares_payload_with(warm));
    // Amortised: two slots, one copy.
    CHECK(warm.resident_bytes() + fwd.resident_bytes() <= one_copy);
    CHECK(bsl_equal(*warm.view(), b));

    // A different basis (one status flipped) is not shared.
    auto other = b;
    other.row_status[17] = BasisStatus::at_lower;
    BasisSlot bwd;
    bwd.store(other, opts, &fwd);
    CHECK_FALSE(bwd.shares_payload_with(fwd));
    CHECK(bsl_equal(*bwd.view(), other));

    // Different dimensions are not shared either.
    auto longer = b;
    longer.row_status.push_back(BasisStatus::basic);
    BasisSlot l;
    l.store(longer, opts, &fwd);
    CHECK_FALSE(l.shares_payload_with(fwd));

    // Replacing the forward basis leaves the shared copy untouched.
    fwd.store(other, opts);
    CHECK_FALSE(warm.shares_payload_with(fwd));
    CHECK(bsl_equal(*warm.view(), b));
    CHECK(bsl_equal(*fwd.view(), other));
    fwd.clear();
    CHECK(bsl_equal(*warm.view(), b));

    // An empty dedup source is ignored.
    BasisSlot none;
    BasisSlot x;
    x.store(b, opts, &none);
    CHECK_FALSE(x.empty());
    CHECK_FALSE(x.shares_payload_with(none));
  }

  SUBCASE("a raw and a packed slot never share")
  {
    const auto b = bsl_typical(100, 50);
    BasisSlot raw;
    raw.store(b, bsl_raw);
    BasisSlot packed;
    packed.store(b, bsl_packed, &raw);
    CHECK(packed.packed());
    CHECK_FALSE(packed.shares_payload_with(raw));
    CHECK(bsl_equal(*packed.view(), b));
  }
}

TEST_CASE(  // NOLINT
    "basis slot - select_backward_seed matches the Basis overload")
{
  const auto fb = bsl_random(30, 20, 7);
  const auto pb = bsl_random(30, 20, 8);
  for (const auto& opts : {bsl_raw, bsl_packed}) {
    for (unsigned mask = 0; mask < 32U; ++mask) {
      CAPTURE(mask);
      CAPTURE(opts.pack);
      const BackwardSeedPlan plan {
          .seed_from_forward = (mask & 1U) != 0,
          .seed_from_previous = (mask & 2U) != 0,
      };
      const bool fwd_empty = (mask & 4U) != 0;
      const bool prev_empty = (mask & 8U) != 0;
      const bool guard = (mask & 16U) != 0;
      const Basis fwd_b = fwd_empty ? Basis {} : fb;
      const Basis prev_b = prev_empty ? Basis {} : pb;
      BasisSlot fwd_s;
      BasisSlot prev_s;
      fwd_s.store(fwd_b, opts);
      prev_s.store(prev_b, opts);
      const Basis* want = select_backward_seed(plan, fwd_b, prev_b, guard);
      const auto got = select_backward_seed(plan, fwd_s, prev_s, guard);
      CHECK((want == nullptr) == (got == nullptr));
      if (want != nullptr && got != nullptr) {
        CHECK(bsl_equal(*got, *want));
      }
    }
  }
}

TEST_CASE("basis slot - SDDPOptions::basis_pack_options")  // NOLINT
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  // Defaults: low_memory off, basis_storage unset -> memory.
  CHECK_FALSE(o.basis_pack_options().pack);
  o.low_memory_mode = LowMemoryMode::compress;
  CHECK(o.basis_pack_options().pack);
  // `off` + release_backends: compress with an uncompressed snapshot,
  // still `off` for the user -> plain bases.
  o.memory_codec = CompressionCodec::uncompressed;
  CHECK_FALSE(o.basis_pack_options().pack);
  o.memory_codec = CompressionCodec::auto_select;
  CHECK(o.basis_pack_options().pack);
  // An explicit memory wins under compress.
  o.basis_storage = ResidentStorage::memory;
  CHECK_FALSE(o.basis_pack_options().pack);
  // compressed / disk pack under either mode.
  for (const auto s : {ResidentStorage::compressed, ResidentStorage::disk}) {
    for (const auto lm : {LowMemoryMode::off, LowMemoryMode::compress}) {
      o.basis_storage = s;
      o.low_memory_mode = lm;
      CHECK(o.basis_pack_options().pack);
    }
  }
  o.memory_codec = CompressionCodec::lz4;
  o.memory_checksum = false;
  const auto p = o.basis_pack_options();
  CHECK(p.codec == CompressionCodec::lz4);
  CHECK_FALSE(p.checksum);
}

TEST_CASE("basis slot - basis_storage option")  // NOLINT
{
  PlanningOptions popts;
  CHECK(PlanningOptionsLP(popts).basis_storage(LowMemoryMode::compress)
        == ResidentStorage::compressed);
  CHECK(PlanningOptionsLP(popts).basis_storage(LowMemoryMode::off)
        == ResidentStorage::memory);
  popts.lp_matrix_options.basis_storage = ResidentStorage::memory;
  CHECK(PlanningOptionsLP(popts).basis_storage(LowMemoryMode::compress)
        == ResidentStorage::memory);
  popts.lp_matrix_options.basis_storage = ResidentStorage::compressed;
  CHECK(PlanningOptionsLP(popts).basis_storage(LowMemoryMode::off)
        == ResidentStorage::compressed);

  const auto opts =
      daw::json::from_json<LpMatrixOptions>(R"({"basis_storage": "memory"})");
  CHECK(opts.basis_storage == ResidentStorage::memory);
  const auto back =
      daw::json::from_json<LpMatrixOptions>(daw::json::to_json(opts));
  CHECK(back.basis_storage == ResidentStorage::memory);
  LpMatrixOptions merged;
  merged.merge(opts);
  CHECK(merged.basis_storage == ResidentStorage::memory);
  CHECK_THROWS(std::ignore = daw::json::from_json<LpMatrixOptions>(
                   R"({"basis_storage": "tape"})"));
  CHECK_FALSE(
      daw::json::from_json<LpMatrixOptions>("{}").basis_storage.has_value());
}

TEST_CASE(  // NOLINT
    "basis slot - resident bytes are monotone in the basis size")
{
  std::size_t prev_raw = 0;
  std::size_t prev_packed = 0;
  for (std::size_t n = 1024; n <= 131072; n *= 2) {
    CAPTURE(n);
    const auto b = bsl_random(n, n / 2, static_cast<std::uint32_t>(n));
    BasisSlot raw;
    raw.store(b, bsl_raw);
    BasisSlot packed;
    packed.store(b, bsl_packed);
    CHECK(raw.resident_bytes() >= prev_raw);
    CHECK(packed.resident_bytes() >= prev_packed);
    CHECK(raw.resident_bytes() >= raw.raw_bytes());
    CHECK(packed.raw_bytes() == raw.raw_bytes());
    prev_raw = raw.resident_bytes();
    prev_packed = packed.resident_bytes();
  }
}
