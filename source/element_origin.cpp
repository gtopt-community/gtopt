/**
 * @file      element_origin.cpp
 * @brief     The case file each loaded System element came from
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/element_origin.hpp>
#include <gtopt/system_arrays.hpp>

namespace gtopt
{

std::string ElementOrigins::basename(std::string_view file)
{
  return std::filesystem::path {file}.filename().string();
}

void ElementOrigins::add(std::string_view array,
                         Uid uid,
                         std::string_view name,
                         std::string_view file)
{
  auto& files = m_origins_[ElementOriginKey {
      .array = std::string {array},
      .uid = uid,
      .name = Name {name},
  }];
  auto base = basename(file);
  if (std::ranges::find(files, base) == files.end()) {
    files.push_back(std::move(base));
  }
}

void ElementOrigins::set(std::string_view array,
                         Uid uid,
                         std::string_view name,
                         const std::vector<std::string>& files)
{
  m_origins_.erase(ElementOriginKey {
      .array = std::string {array},
      .uid = uid,
      .name = Name {name},
  });
  for (const auto& file : files) {
    add(array, uid, name, file);
  }
}

const std::vector<std::string>* ElementOrigins::files_of(
    std::string_view array, Uid uid, std::string_view name) const
{
  const auto it = m_origins_.find(ElementOriginKey {
      .array = std::string {array},
      .uid = uid,
      .name = Name {name},
  });
  return it == m_origins_.end() ? nullptr : &it->second;
}

std::set<std::string> ElementOrigins::files() const
{
  std::set<std::string> out;
  for (const auto& [key, files] : m_origins_) {
    out.insert(files.begin(), files.end());
  }
  return out;
}

void ElementOrigins::merge(ElementOrigins other)
{
  if (m_origins_.empty()) {
    m_origins_ = std::move(other.m_origins_);
    return;
  }
  for (auto& [key, files] : other.m_origins_) {
    auto& mine = m_origins_[key];
    for (auto& f : files) {
      if (std::ranges::find(mine, f) == mine.end()) {
        mine.push_back(std::move(f));
      }
    }
  }
  other.m_origins_.clear();
}

void record_element_origins(System& sys, std::string_view file)
{
  const auto base = ElementOrigins::basename(file);
  for_each_system_array(sys,
                        [&](std::string_view key, const auto& array)
                        {
                          for (const auto& element : array) {
                            const auto [uid, name] = element_identity(element);
                            sys.element_origins.add(key, uid, name, base);
                          }
                        });
}

Array<ElementOriginRecord> element_origin_records(const System& sys)
{
  Array<ElementOriginRecord> records;
  for_each_system_array(
      sys,
      [&](std::string_view key, const auto& array)
      {
        for (const auto& element : array) {
          const auto [uid, name] = element_identity(element);
          const auto* files = sys.element_origins.files_of(key, uid, name);
          records.push_back(ElementOriginRecord {
              .array = Name {key},
              .uid = uid == unknown_uid ? OptUid {} : OptUid {uid},
              .name = name.empty() ? OptName {} : OptName {name},
              .files = files != nullptr ? *files : std::vector<Name> {},
          });
        }
      });
  return records;
}

void restore_element_origins(System& sys,
                             const Array<ElementOriginRecord>& records)
{
  for (const auto& r : records) {
    sys.element_origins.set(
        r.array,
        r.uid.value_or(unknown_uid),
        r.name.has_value() ? std::string_view {*r.name} : std::string_view {},
        r.files);
  }
}

}  // namespace gtopt
