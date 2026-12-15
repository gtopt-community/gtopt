/**
 * @file      output_plan.cpp
 * @brief     Size accounting and compression of the per-cell output plan
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtopt/output_plan.hpp>
#include <gtopt/spill_store.hpp>

namespace gtopt
{

static_assert(std::is_trivially_copyable_v<OutputPlan::Stream>);

namespace
{

template<typename T>
[[nodiscard]] std::size_t output_plan_vec_bytes(
    const std::vector<T>& v) noexcept
{
  return v.capacity() * sizeof(T);
}

template<typename T>
void output_plan_append(std::vector<char>& raw, const std::vector<T>& v)
{
  const auto n = v.size() * sizeof(T);
  const auto at = raw.size();
  raw.resize(at + n);
  if (n > 0) {
    std::memcpy(raw.data() + at, v.data(), n);
  }
}

template<typename T>
void output_plan_take(std::span<const char> raw,
                      std::size_t& at,
                      std::uint64_t count,
                      std::vector<T>& v)
{
  const auto n = static_cast<std::size_t>(count) * sizeof(T);
  if (at + n > raw.size()) {
    throw std::runtime_error("output plan: truncated entry buffer");
  }
  v.resize(static_cast<std::size_t>(count));
  if (n > 0) {
    std::memcpy(v.data(), raw.data() + at, n);
  }
  at += n;
}

void output_plan_append_strings(std::vector<char>& raw,
                                const std::vector<std::string>& strings)
{
  std::vector<std::uint64_t> lens;
  lens.reserve(strings.size());
  std::size_t total = 0;
  for (const auto& str : strings) {
    lens.push_back(str.size());
    total += str.size();
  }
  output_plan_append(raw, lens);
  const auto at = raw.size();
  raw.resize(at + total);
  auto pos = at;
  for (const auto& str : strings) {
    if (!str.empty()) {
      std::memcpy(raw.data() + pos, str.data(), str.size());
    }
    pos += str.size();
  }
}

void output_plan_take_strings(std::span<const char> raw,
                              std::size_t& at,
                              std::uint64_t count,
                              std::vector<std::string>& strings)
{
  std::vector<std::uint64_t> lens;
  output_plan_take(raw, at, count, lens);
  strings.clear();
  strings.reserve(lens.size());
  for (const auto len : lens) {
    if (at + len > raw.size()) {
      throw std::runtime_error("output plan: truncated string buffer");
    }
    strings.emplace_back(raw.data() + at, static_cast<std::size_t>(len));
    at += static_cast<std::size_t>(len);
  }
}

}  // namespace

SpilledBlob::SpilledBlob(SpillStore& store, std::string key) noexcept
    : m_store_(&store)
    , m_key_(std::move(key))
{
}

SpilledBlob::~SpilledBlob()
{
  reset();
}

SpilledBlob::SpilledBlob(SpilledBlob&& other) noexcept
    : m_store_(std::exchange(other.m_store_, nullptr))
    , m_key_(std::move(other.m_key_))
{
}

SpilledBlob& SpilledBlob::operator=(SpilledBlob&& other) noexcept
{
  if (this != &other) {
    reset();
    m_store_ = std::exchange(other.m_store_, nullptr);
    m_key_ = std::move(other.m_key_);
  }
  return *this;
}

CompressedBuffer SpilledBlob::read() const
{
  if (m_store_ == nullptr) {
    throw std::runtime_error("spill: read of an empty blob reference");
  }
  return m_store_->get_blob(m_key_);
}

void SpilledBlob::reset() noexcept
{
  if (m_store_ == nullptr) {
    return;
  }
  try {
    m_store_->erase(m_key_);
  } catch (...) {  // NOLINT(bugprone-empty-catch): best-effort cleanup
  }
  m_store_ = nullptr;
  m_key_.clear();
}

std::size_t OutputPlan::entry_bytes() const noexcept
{
  if (compressed()) {
    return packed.data.capacity();
  }
  return output_plan_vec_bytes(slots) + output_plan_vec_bytes(refs)
      + output_plan_vec_bytes(values) + output_plan_vec_bytes(sum_cols);
}

std::size_t OutputPlan::bytes() const noexcept
{
  std::size_t n = sizeof(OutputPlan) + entry_bytes()
      + output_plan_vec_bytes(streams) + output_plan_vec_bytes(types)
      + output_plan_vec_bytes(names);
  for (const auto& k : keys) {
    n += sizeof(k) + k[0].capacity() + k[1].capacity() + k[2].capacity();
  }
  for (const auto& s : names) {
    n += s.capacity();
  }
  return n;
}

void OutputPlan::compress(CompressionCodec codec, bool checksum)
{
  if (compressed()) {
    return;
  }
  const std::array<std::uint64_t, 4> header {
      slots.size(),
      refs.size(),
      values.size(),
      sum_cols.size(),
  };
  std::vector<char> raw(sizeof(header));
  std::memcpy(raw.data(), header.data(), sizeof(header));
  output_plan_append(raw, slots);
  output_plan_append(raw, refs);
  output_plan_append(raw, values);
  output_plan_append(raw, sum_cols);
  packed = compress_buffer(raw, codec, checksum);
  slots = decltype(slots) {};
  refs = decltype(refs) {};
  values = decltype(values) {};
  sum_cols = decltype(sum_cols) {};
}

void OutputPlan::pack(CompressionCodec codec, bool checksum)
{
  if (compressed()) {
    return;
  }
  std::vector<std::string> key_strings;
  key_strings.reserve(keys.size() * 3);
  for (const auto& k : keys) {
    key_strings.insert(key_strings.end(), k.begin(), k.end());
  }
  const std::array<std::uint64_t, 7> header {
      slots.size(),
      refs.size(),
      values.size(),
      sum_cols.size(),
      streams.size(),
      keys.size(),
      names.size(),
  };
  std::vector<char> raw(sizeof(header));
  std::memcpy(raw.data(), header.data(), sizeof(header));
  output_plan_append(raw, slots);
  output_plan_append(raw, refs);
  output_plan_append(raw, values);
  output_plan_append(raw, sum_cols);
  output_plan_append(raw, streams);
  output_plan_append_strings(raw, key_strings);
  output_plan_append_strings(raw, names);
  packed = compress_buffer(raw, codec, checksum);
  fully_packed = true;
  slots = decltype(slots) {};
  refs = decltype(refs) {};
  values = decltype(values) {};
  sum_cols = decltype(sum_cols) {};
  streams = decltype(streams) {};
  keys = decltype(keys) {};
  names = decltype(names) {};
}

void OutputPlan::spill_to(SpillStore& store,
                          std::string key,
                          CompressionCodec codec,
                          bool checksum)
{
  if (!spilled.empty()) {
    return;
  }
  pack(codec, checksum);
  spilled_bytes = packed.data.size();
  store.put_blob(key, std::move(packed));
  packed = {};
  spilled = SpilledBlob {store, std::move(key)};
}

void OutputPlan::expand()
{
  if (!compressed()) {
    return;
  }
  if (!spilled.empty()) {
    packed = spilled.read();
    spilled.reset();
    spilled_bytes = 0;
  }
  if (fully_packed) {
    const auto raw = packed.decompress_data();
    std::array<std::uint64_t, 7> header {};
    if (raw.size() < sizeof(header)) {
      throw std::runtime_error("output plan: truncated plan buffer");
    }
    std::memcpy(header.data(), raw.data(), sizeof(header));
    std::size_t at = sizeof(header);
    output_plan_take(raw, at, header[0], slots);
    output_plan_take(raw, at, header[1], refs);
    output_plan_take(raw, at, header[2], values);
    output_plan_take(raw, at, header[3], sum_cols);
    output_plan_take(raw, at, header[4], streams);
    std::vector<std::string> key_strings;
    output_plan_take_strings(raw, at, header[5] * 3, key_strings);
    keys.clear();
    for (std::size_t i = 0; i + 2 < key_strings.size(); i += 3) {
      keys.push_back(std::array<std::string, 3> {
          std::move(key_strings[i]),
          std::move(key_strings[i + 1]),
          std::move(key_strings[i + 2]),
      });
    }
    output_plan_take_strings(raw, at, header[6], names);
    if (at != raw.size()) {
      throw std::runtime_error("output plan: trailing bytes in plan buffer");
    }
    packed = {};
    fully_packed = false;
    return;
  }
  const auto raw = packed.decompress_data();
  std::array<std::uint64_t, 4> header {};
  if (raw.size() < sizeof(header)) {
    throw std::runtime_error("output plan: truncated entry buffer");
  }
  std::memcpy(header.data(), raw.data(), sizeof(header));
  std::size_t at = sizeof(header);
  output_plan_take(raw, at, header[0], slots);
  output_plan_take(raw, at, header[1], refs);
  output_plan_take(raw, at, header[2], values);
  output_plan_take(raw, at, header[3], sum_cols);
  packed = {};
}

CompressionCodec resident_storage_codec(CompressionCodec memory_codec) noexcept
{
  const auto codec = select_codec(memory_codec);
  return codec == CompressionCodec::uncompressed
      ? select_codec(CompressionCodec::zstd)
      : codec;
}

void store_output_plan(OutputPlan& plan,
                       ResidentStorage storage,
                       bool low_memory_compress,
                       CompressionCodec codec,
                       bool checksum,
                       SpillStore* store,
                       std::string_view key)
{
  static std::atomic<std::uint64_t> spill_seq {0};
  switch (storage) {
    case ResidentStorage::memory:
      if (low_memory_compress) {
        // Same rule as the LP snapshots: compressed while the cell is idle.
        plan.compress(select_codec(codec), checksum);
      }
      return;
    case ResidentStorage::disk:
      if (store != nullptr) {
        // A unique key: a re-captured cell never collides with the blob
        // of its previous plan (erased when that plan is dropped).
        plan.spill_to(
            *store,
            std::format("{}-{}",
                        key,
                        spill_seq.fetch_add(1, std::memory_order_relaxed)),
            resident_storage_codec(codec),
            checksum);
        return;
      }
      [[fallthrough]];
    case ResidentStorage::compressed:
      plan.pack(resident_storage_codec(codec), checksum);
      return;
  }
}

std::vector<char> PackedState::bytes() const
{
  if (!spilled.empty()) {
    return spilled.read().decompress_data();
  }
  return packed.decompress_data();
}

PackedState pack_state(std::span<const char> raw,
                       ResidentStorage storage,
                       CompressionCodec codec,
                       bool checksum,
                       SpillStore* store,
                       std::string_view key)
{
  static std::atomic<std::uint64_t> state_seq {0};
  if (storage == ResidentStorage::memory) {
    throw std::invalid_argument("pack_state: `memory` is not packed");
  }
  PackedState out;
  auto buf = compress_buffer(raw, resident_storage_codec(codec), checksum);
  if (storage == ResidentStorage::disk && store != nullptr) {
    out.disk_bytes = buf.data.size();
    auto blob_key = std::format(
        "{}-{}", key, state_seq.fetch_add(1, std::memory_order_relaxed));
    store->put_blob(blob_key, std::move(buf));
    out.spilled = SpilledBlob {*store, std::move(blob_key)};
    return out;
  }
  out.ram_bytes = buf.data.capacity();
  out.packed = std::move(buf);
  return out;
}

}  // namespace gtopt
