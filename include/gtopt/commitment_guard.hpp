// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      commitment_guard.hpp
 * @brief     No synthesized Commitment in a decomposition (SDDP / cascade) LP
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The System expansion (`expand_batteries`, legacy folds, ...) may add
 * Commitments to `commitment_array`.  Under a decomposition method every
 * such commitment the input did not ask for is a bug: it adds u columns
 * and gen_upper / gen_lower rows to every phase LP (dead weight even
 * LP-relaxed, a MIP otherwise).  The known case was expand_batteries'
 * relaxed `uc_<bat>_gen` (fixed by); this guard makes any
 * future one a hard error instead of a silent LP change.
 */

#pragma once

#include <string>
#include <unordered_set>

#include <gtopt/planning_enums.hpp>

namespace gtopt
{

struct System;

/// Names of the Commitments the input declares, taken BEFORE the System
/// expansion: `commitment_array`, the legacy `simple_commitment_array`,
/// and `uc_<bat>_gen` / `uc_<bat>_dem` of every battery that asks for
/// unit commitment (`Battery.commitment = true` or an explicit
/// battery-mode Commitment).
[[nodiscard]] std::unordered_set<std::string> declared_commitment_names(
    const System& system);

/// Throw `std::runtime_error` when @p method is a decomposition method
/// (not monolithic) and the expanded @p system carries a Commitment whose
/// name is not in @p declared.
void check_no_synthesized_commitment(
    const System& system,
    const std::unordered_set<std::string>& declared,
    MethodType method);

}  // namespace gtopt
