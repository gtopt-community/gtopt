# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Certified cut files for the PLEXOS end-of-horizon cut (origin ``plexos``).

plexos2gtopt turns ``Hydro_StoWaterValues.csv`` (the FCF row = intercept,
one water value per Storage) into a one-row ``boundary_cuts.csv``; this
module adds the manifest.  Where each value comes from:

* source hashes: the MasterDataSet XML, ``Hydro_StoWaterValues.csv``, the
  solution ``.accdb`` / ``RES*.zip`` when one was used, and the input
  archive itself;
* run identity: the materialised PLEXOS Model (``--plexos-model``, else
  the CEN PCP bundle default) and the input bundle name;
* horizon / representative point: the generated gtopt planning; the
  water values value storage at the END of the PLEXOS horizon;
* discount: ``simulation.annual_discount_rate`` of the generated case
  (else ``options.annual_discount_rate``, as gtopt resolves it; the
  water-value file carries no discount metadata) plus the per-phase table
  ``horizon.phases`` (start / end hours, stages, discount factor at the
  end) of the generated case;
* units: PLEXOS Storage volumes are in CMD (cumec-day, t_unit 24) and the
  Water Value in $/CMD (t_unit 46) — plexos2gtopt keeps both natively, so
  the file holds ``USD/CMD`` (scale 1) and the state unit is ``CMD``;
  ``--water-value-factor`` multipliers are recorded per state.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from .canonical import read_cut_csv
from .converter import certify_converted_cuts, element_uids, hash_source_files
from .manifest import state_entry
from .signing import SecretKey


# pylint: disable-next=too-many-arguments
def certify_plexos_boundary_cuts(
    csv_path: Path,
    *,
    planning: dict[str, Any],
    source_files: list[Path],
    bundle_source: str = "",
    plexos_model: str | None = None,
    water_value_factor: dict[str, float] | None = None,
    version: str = "",
    sign_key: SecretKey | None = None,
    validate: tuple[Path, str] | None = None,
    cut_format: str = "text",
) -> Path:
    """Write ``<csv>.manifest.json`` (+ signature) for a plexos2gtopt CSV.

    Returns the file the case must reference (``--cut-format``).
    """
    rsv_uid = element_uids(planning, "reservoir_array")
    factors = water_value_factor or {}
    states = []
    for name in read_cut_csv(csv_path).states:
        factor = factors.get(name, 1.0)
        states.append(
            state_entry(
                name,
                "Reservoir",
                name,
                uid=rsv_uid.get(name, -1),
                unit="CMD",
                source_variable=(
                    f"-(PLEXOS Storage '{name}' Water Value, "
                    "Hydro_StoWaterValues.csv, $/CMD)"
                    + ("" if factor == 1.0 else f" x{factor:g} (--water-value-factor)")
                ),
            )
        )
    return certify_converted_cuts(
        csv_path,
        origin="plexos",
        tool="plexos2gtopt",
        version=version,
        method="plexos-water-values",
        planning=planning,
        states=states,
        # one cut valid for every scene (scene 0): no probability folding
        probability_folded=False,
        layout="single_cut_all_scenes",
        source={
            "converter": "plexos2gtopt",
            "bundle": bundle_source,
            "plexos_model": plexos_model or "",
            "files": hash_source_files(source_files),
            "variables": "FCF row of Hydro_StoWaterValues.csv -> rhs ($); "
            "Storage Water Value ($/CMD) -> -coefficient",
            "unit_conversion": {
                "state": "PLEXOS Storage volume CMD (cumec-day = 86400 m3), "
                "kept native",
                "coefficient": "$/CMD kept native",
            },
            "water_value_factor": factors,
            "discount_source": "simulation.annual_discount_rate of the "
            "generated case; Hydro_StoWaterValues.csv carries no discount",
            "representative": "end of the PLEXOS horizon (water values of "
            "the storage left at the end)",
        },
        sign_key=sign_key,
        validate=validate,
        cut_format=cut_format,
    )
