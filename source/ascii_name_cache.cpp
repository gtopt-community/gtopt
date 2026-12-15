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
#include <mutex>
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

}  // namespace gtopt
