// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      fake_oracle_plugin.cpp
 * @brief     A fake stability oracle plugin (oracle_plugin.h), for the
 *            oracle loader tests (test_oracle_plugin.cpp)
 *
 * Built three times by test/CMakeLists.txt:
 *  - `libgtopt_oracle_fake.so` — the ABI-2 table (struct_size + abi of
 *    GTOPT_ORACLE_ABI);
 *  - `libgtopt_oracle_fakebadabi.so` — FAKE_ORACLE_ABI = GTOPT_ORACLE_ABI
 *    + 1, refused by the abi gate;
 *  - `libgtopt_oracle_faketrunc.so` — the right abi but
 *    FAKE_ORACLE_STRUCT_SIZE smaller than the table (an old / handcrafted
 *    table), refused by the struct_size gate before any op is read.
 *  No gtopt code: every entry point but `version` is absent.
 */

#include <gtopt/oracle_plugin.h>

#ifndef FAKE_ORACLE_ABI
#  define FAKE_ORACLE_ABI GTOPT_ORACLE_ABI
#endif

#ifndef FAKE_ORACLE_STRUCT_SIZE
#  define FAKE_ORACLE_STRUCT_SIZE sizeof(gtopt_oracle_ops)
#endif

extern "C"
{
namespace
{
const char* fake_version()
{
  return "fake-1";
}

const gtopt_oracle_ops k_ops {
    .struct_size = FAKE_ORACLE_STRUCT_SIZE,
    .abi = FAKE_ORACLE_ABI,
    .name = "fake",
    .version = &fake_version,
    .create = nullptr,
    .destroy = nullptr,
    .workspace_bytes = nullptr,
    .lookup = nullptr,
    .set_generators = nullptr,
    .set_demands = nullptr,
    .set_bus_voltages = nullptr,
    .set_branch_status = nullptr,
    .set_gradient_generators = nullptr,
    .initialize = nullptr,
    .snapshot = nullptr,
    .restore = nullptr,
    .solve = nullptr,
};
}  // namespace

__attribute__((visibility("default"))) const gtopt_oracle_ops*
gtopt_oracle_stability_v1()
{
  return &k_ops;
}
}
