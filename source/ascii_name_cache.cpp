/**
 * @file      ascii_name_cache.cpp
 * @brief     Lazy ASCII-name cache of the extended LP labels (issue #508)
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/as_label.hpp>
#include <gtopt/ascii_name_cache.hpp>

namespace gtopt
{

std::string_view AsciiNameCache::lookup(std::string_view class_snake,
                                        Uid uid) const
{
  std::call_once(m_once_, [this] { populate(); });

  const std::pair<std::string_view, Uid> key {class_snake, uid};
  const auto it = std::ranges::lower_bound(
      m_entries_,
      key,
      {},
      [](const Entry& e)
      { return std::pair<std::string_view, Uid> {e.class_snake, e.uid}; });
  if (it == m_entries_.end() || it->class_snake != class_snake
      || it->uid != uid)
  {
    return {};
  }
  return it->ascii_name;
}

void AsciiNameCache::populate() const
{
  // ASCII-fication maps one byte to one byte: the name lengths are the
  // exact arena size, so the arena never reallocates and the views below
  // stay valid.
  std::size_t total = 0;
  std::size_t count = 0;
  for (const auto& [key, element_uid] : m_names_) {
    if (!key.second.empty()) {
      total += key.second.size();
      ++count;
    }
  }
  m_arena_.reserve(total);
  m_entries_.reserve(count);

  for (const auto& [key, element_uid] : m_names_) {
    const auto& [class_snake, element_name] = key;
    if (element_name.empty()) {
      continue;
    }
    const auto offset = m_arena_.size();
    asciify_into(m_arena_, element_name);
    m_entries_.push_back(Entry {
        .class_snake = class_snake,
        .uid = element_uid,
        .ascii_name = std::string_view {m_arena_}.substr(offset),
    });
  }

  make_unique();

  // The registry is sorted by (class, name); probes are by (class, uid).
  // Stable, so among two names of one (class, uid) the first registered
  // (by name order) wins, deterministically.
  std::ranges::stable_sort(
      m_entries_,
      {},
      [](const Entry& e)
      { return std::pair<std::string_view, Uid> {e.class_snake, e.uid}; });
  m_populated_.store(true, std::memory_order_release);
}

void AsciiNameCache::make_unique() const
{
  // ASCII-fication is not injective ("CC 1" and "CC-1" both give "CC_1"):
  // two elements of one class would share every LP label.  Only the
  // colliding names get the element uid appended.
  using Key = std::pair<std::string_view, std::string_view>;
  const auto key = [](const Entry& e)
  { return Key {e.class_snake, e.ascii_name}; };

  std::map<Key, std::pair<Uid, bool>> owners;  // first uid, shared?
  for (const auto& e : m_entries_) {
    const auto [it, inserted] =
        owners.try_emplace(key(e), std::pair {e.uid, false});
    if (!inserted && it->second.first != e.uid) {
      it->second.second = true;
    }
  }
  for (auto& e : m_entries_) {
    const auto it = owners.find(key(e));
    if (it == owners.end() || !it->second.second) {
      continue;
    }
    auto name = std::format("{}_{}", e.ascii_name, e.uid);
    // Another element may already carry the suffixed name.
    while (owners.contains(Key {e.class_snake, std::string_view {name}})) {
      name += '_';
    }
    // `deque`: the strings, and the views on them, never move.
    e.ascii_name = m_unique_names_.emplace_back(std::move(name));
    owners.try_emplace(key(e), std::pair {e.uid, false});
  }
}

}  // namespace gtopt
