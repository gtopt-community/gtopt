/**
 * @file      integrity_options_defaults.hpp
 * @brief     Defaults-file schema of the `[integrity]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[integrity]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_integrity_default_specs {
    defaults_spec::boolean("integrity", "manifest", "Write the run manifest (hashes of every file read)"),
    defaults_spec::integer("integrity", "fingerprint-level", defaults_range::between(0.0, 3.0), "", "Depth of the LP fingerprint (options.lp_fingerprint = true raises it to 1)"),
    defaults_spec::boolean("integrity", "deterministic", "Deterministic re-run mode (serial dispatch, one solver thread)"),
    defaults_spec::choice("integrity", "cut-verify", "off, warn, strict", "Verification of the loaded boundary-cut files"),
    defaults_spec::boolean("integrity", "cut-text-output", "Also write the cuts as a text file with a manifest"),
    defaults_spec::boolean("integrity", "cascade-cut-seal", "Seal the cut files passed between cascade levels"),
    defaults_spec::choice("integrity", "cascade-cut-seal-digest", "file, rows", "What the seal of a cascade cut file covers"),
    defaults_spec::boolean("integrity", "cut-page-checksum", "CRC32 of the Parquet pages of the cut files"),
    defaults_spec::choice("integrity", "hot-start-cut-verify", "off, warn, strict", "Verification of the hot-start cut file"),
    defaults_spec::choice("integrity", "hot-start-cut-splice", "auto, off", "Adapt the hot-start cuts to this case from their manifest"),
    defaults_spec::choice("integrity", "hot-start-cut-target-discount", "stage, annual", "Present-value factor of the hot-start splice"),
    defaults_spec::choice("integrity", "security-checks", "auto, full, light", "Depth of the start-up integrity checks"),
    defaults_spec::choice("integrity", "input-verify", "off, warn, strict", "Verification of the case credential"),
    defaults_spec::boolean("integrity", "encrypt-outputs", "Confidential mode: seal every output file"),
    defaults_spec::choice("integrity", "confidential-audit", "sealed, omit", "Confidential mode: what happens to the per-offer audit"),
    defaults_spec::boolean("integrity", "require-bidder-signature", "Sealed inputs must carry a valid bidder signature"),
};
// clang-format on

}  // namespace gtopt
