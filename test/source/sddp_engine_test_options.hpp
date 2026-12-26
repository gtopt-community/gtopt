// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      sddp_engine_test_options.hpp
 * @brief     SDDPOptions of the engine tests
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `SDDPOptions {}` holds the built-in defaults of the defaults file, the
 * same as a planning without `sddp_options`.  The engine tests were
 * written for a plainer engine (no aperture timeout, no compression, the
 * single-cut elastic filter with a high penalty, no rollback, no cut
 * coefficient filter); this helper gives them those settings.
 */

#pragma once

#include <gtopt/sddp_types.hpp>

namespace gtopt::test
{

[[nodiscard]] inline SDDPOptions engine_sddp_options()
{
  SDDPOptions opts;
  opts.elastic_penalty = 1e3;
  opts.elastic_filter_mode = ElasticFilterMode::single_cut;
  opts.cut_coeff_eps = 0.0;
  opts.forward_infeas_rollback = false;
  opts.aperture_timeout = 0.0;
  opts.aperture_use_manual_clone = false;
  opts.low_memory_mode = LowMemoryMode::off;
  return opts;
}

}  // namespace gtopt::test
