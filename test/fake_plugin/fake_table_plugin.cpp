// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fake_table_plugin.cpp
 * @brief     A fake plugin with a versioned C table, for the PluginLoader
 *            tests (test_plugin_loader.cpp)
 *
 * Built twice by test/CMakeLists.txt: `libgtopt_faketable_ok.so` (ABI 7)
 * and `libgtopt_faketable_badabi.so` (FAKE_TABLE_ABI=8).  No gtopt code:
 * the table is plain C data.
 */

#include <cstdint>

#ifndef FAKE_TABLE_ABI
#  define FAKE_TABLE_ABI 7
#endif

extern "C"
{
struct gtopt_fake_table
{
  std::uint32_t abi;
  const char* name;
  int (*answer)();
};

namespace
{
int answer()
{
  return 42;
}

const gtopt_fake_table k_table {
    .abi = FAKE_TABLE_ABI,
    .name = "fake",
    .answer = &answer,
};
}  // namespace

__attribute__((visibility("default"))) const gtopt_fake_table*
gtopt_fake_table_v1()
{
  return &k_table;
}
}
