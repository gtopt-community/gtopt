// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_nlp_registry.cpp
 * @brief     NLP plugin validation probe: plugin exceptions stay inside
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <new>
#include <stdexcept>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/nlp_registry.hpp>

using namespace gtopt;

namespace
{

NlpBackend* create_throws(const char* /*name*/)
{
  throw std::runtime_error("bad option 'tol'");
}

NlpBackend* create_throws_int(const char* /*name*/)
{
  throw 42;  // NOLINT(hicpp-exception-baseclass)
}

NlpBackend* create_bad_alloc(const char* /*name*/)
{
  throw std::bad_alloc {};
}

NlpBackend* create_null(const char* /*name*/)
{
  return nullptr;
}

}  // namespace

TEST_CASE("probe_nlp_backend contains plugin exceptions")  // NOLINT
{
  // A third-party plugin used to throw straight out of
  // NlpRegistry::available() / has(), leaving the plugin neither probed
  // nor failed.  Now any exception is a failed probe with a diagnostic.
  const auto r1 = probe_nlp_backend(&create_throws, "ipopt");
  CHECK_FALSE(r1.ok);
  CHECK(r1.why.contains("bad option 'tol'"));

  const auto r2 = probe_nlp_backend(&create_throws_int, "ipopt");
  CHECK_FALSE(r2.ok);
  CHECK(r2.why.contains("non-standard exception"));

  const auto r3 = probe_nlp_backend(&create_bad_alloc, "ipopt");
  CHECK_FALSE(r3.ok);
  CHECK(r3.why.contains("threw"));

  const auto r4 = probe_nlp_backend(&create_null, "ipopt");
  CHECK_FALSE(r4.ok);
  CHECK(r4.why == "no backend created");
}
