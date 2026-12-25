/**
 * @file      cuopt_mip_start.hpp
 * @brief     When the cuOpt plugin applies a buffered MIP start
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `set_mip_start` buffers the start in the backend, and the buffer stays
 * set across later solves: the fixed-integer LP of a proven MIP start
 * (`polish_mip_at`: integers pinned, then relaxed to continuous) runs with
 * the start still buffered.  Applying it there handed `cuOptAddMIPStart` a
 * pure LP and forced presolve OFF with the warning "forcing presolve OFF
 * because a MIP start is set", which reads as if the MIP were being solved
 * (PCP week, cuOpt 26.10.1 dse1z, 2026-12-23).
 *
 * A MIP start belongs to a MIP solve only: the plugin applies it (and lets
 * it veto presolve) when the model still has an integer column and the
 * buffer is not empty.  The buffer itself is kept, so a later MIP solve of
 * the same model (unfix after a failed fixed LP) still gets it.
 *
 * Header-only and free of cuOpt headers, so the policy is unit-tested on
 * any host.
 */

#pragma once

#include <cstddef>

namespace gtopt
{

/// True when a buffered MIP start of `start_size` values applies to a solve
/// of a model with (`is_mip_model`) or without integer columns.
[[nodiscard]] constexpr bool cuopt_mip_start_applies(
    bool is_mip_model, std::size_t start_size) noexcept
{
  return is_mip_model && start_size > 0;
}

}  // namespace gtopt
