# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Expected deployment energy of the battery reserves of the PCP case.

A PCP case converted before ``plexos2gtopt --bess-energy-usage off`` was the
default carries PLEXOS' ``CF_*_COMP`` coefficients: every MW of held
reserve moves state of charge and bus balance.  A deterministic programme
has no deviation to correct, so the daily build drops them; the reserve
still needs its energy (``Battery.reserve_sustain_hours``).
"""

from __future__ import annotations

from typing import Any

#: ``--bess-energy-usage`` modes, the default first.
BESS_ENERGY_USAGE_MODES: tuple[str, ...] = ("off", "pcp")

_FIELDS = {
    "battery_array": ("reserve_energy_usage_up", "reserve_energy_usage_down"),
    "reserve_provision_array": ("ur_energy_usage", "dr_energy_usage"),
}


def drop_energy_usage(
    system: dict[str, Any], mode: str = BESS_ENERGY_USAGE_MODES[0]
) -> dict[str, Any]:
    """Remove the deployment coefficients of *system*, in place.

    Returns ``{"mode", "coefficients", "elements"}``: the coefficients
    found and the elements that carry them (kept with ``pcp``).
    """
    if mode not in BESS_ENERGY_USAGE_MODES:
        raise ValueError(f"bess energy usage {mode!r} not in {BESS_ENERGY_USAGE_MODES}")
    n, names = 0, []
    for arr, fields in _FIELDS.items():
        for elem in system.get(arr, []):
            found = [f for f in fields if f in elem]
            if not found:
                continue
            n += len(found)
            names.append(str(elem["name"]))
            if mode == "off":
                for f in found:
                    del elem[f]
    return {"mode": mode, "coefficients": n, "elements": names}
