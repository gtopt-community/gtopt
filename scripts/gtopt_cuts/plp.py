# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Certified cut files for converted PLP planes (origin ``plp``).

Called by plp2gtopt after it wrote ``boundary_cuts.csv``.  Where each
manifest value comes from:

* source hashes: every PLP ``.dat`` the planes depend on (planes files,
  stages, reservoirs, configuration) found in the PLP input directory;
* horizon / stages / phases / scenes: the generated gtopt planning
  (``simulation``), i.e. the PLP stages as converted by plp2gtopt;
* representative point: the END of the PLP horizon (PLP planes are the
  future-cost function after the last stage);
* discount: ``simulation.annual_discount_rate`` of the generated case
  (plp2gtopt ``--discount-rate``) and the per-phase table
  ``horizon.phases[].discount_factor_end``: PLP's discount lives in the
  stage ``discount_factor = 1/FactTasa``, and PLP discounts its planes with
  the last stage's factor, so the table records the factor the cuts carry
  (``stage_discount_overrides`` is set when a stage factor is not 1) and a
  PV-offset splice uses it instead of the annual rate;
* units: the planes gradients are ``$/dam3`` in ``plpplem2.dat`` and are
  converted to ``$/hm3`` (x``grad_scale``) by the CSV writer, so the file
  holds ``USD/hm3`` (scale 1) and the conversion is recorded per state.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from .converter import (
    CutValidationError,
    certify_converted_cuts,
    element_uids,
    hash_source_files,
    load_sign_key,
)
from .manifest import state_entry
from .signing import SecretKey

__all__ = ["CutValidationError", "certify_plp_boundary_cuts", "load_sign_key"]

#: PLP inputs the planes and their interpretation depend on.
PLP_SOURCE_FILES = (
    "plpplaem1.dat",
    "plpplaem2.dat",
    "plpplem1.dat",
    "plpplem2.dat",
    "plpeta.dat",
    "plpemb.dat",
    "plpcnfce.dat",
    "plpmat.dat",
    "plpblo.dat",
)


def _plp_file(input_dir: Path, fname: str) -> Path:
    for cand in (input_dir / fname, *sorted(input_dir.glob(fname + ".*"))):
        if cand.is_file():
            return cand
    return input_dir / fname


# pylint: disable-next=too-many-arguments
def certify_plp_boundary_cuts(
    csv_path: Path,
    *,
    planning: dict[str, Any],
    input_dir: Path,
    reservoir_names: list[str],
    name_alias: dict[str, str] | None,
    grad_scale: float,
    mode: str | None,
    version: str = "",
    sign_key: SecretKey | None = None,
    validate: tuple[Path, str] | None = None,
    cut_format: str = "text",
    rewrites: list[dict[str, Any]] | None = None,
) -> Path:
    """Write ``<csv>.manifest.json`` (+ signature) for a plp2gtopt CSV.

    ``rewrites``: the state columns rewritten by plp2gtopt (balance_cost
    complements, :func:`plp2gtopt.planos_writer.complement_cut_states`),
    recorded under ``source.state_rewrites``; omitted when empty, so the
    manifest is unchanged otherwise.

    Returns the file the case must reference (``--cut-format``).
    """
    rsv_uid = element_uids(planning, "reservoir_array")
    states = []
    flipped = {r["plp_column"]: r for r in rewrites or []}
    for plp_name in reservoir_names:
        name = (name_alias or {}).get(plp_name, plp_name)
        if plp_name in flipped:
            rec = flipped[plp_name]
            states.append(
                state_entry(
                    name,
                    "VolumeRight",
                    rec["state"],
                    uid=-1,
                    source_variable=(
                        f"PLP plane gradient of '{plp_name}' x{grad_scale:g},"
                        f" rewritten for the complement r = {rec['A_hm3']:g}"
                        " - g (coefficient negated, rhs += c*A)"
                    ),
                )
            )
            continue
        states.append(
            state_entry(
                name,
                "Reservoir",
                name,
                uid=rsv_uid.get(name, -1),
                source_variable=(
                    f"PLP plane gradient of embalse '{plp_name}' (plpplem2.dat, "
                    f"$/dam3) x{grad_scale:g} -> USD/hm3"
                ),
            )
        )
    files = hash_source_files(_plp_file(input_dir, f) for f in PLP_SOURCE_FILES)
    return certify_converted_cuts(
        csv_path,
        origin="plp",
        tool="plp2gtopt",
        version=version,
        method="plp-planes",
        planning=planning,
        states=states,
        # PLP cuts are keyed by the PLANE hydrology (ISimul), not by a
        # gtopt scene, and carry no per-scene probability: never re-weight.
        probability_folded=False,
        layout=f"plp_plane_hydrology ({mode or 'phi_expectation'})",
        source={
            "converter": "plp2gtopt",
            "plp_input_dir": str(input_dir),
            "files": files,
            "variables": "plane RHS LDPhiPrv ($) and gradients GradX "
            "($/dam3) per embalse, plpplem1/2.dat",
            "unit_conversion": {"gradient": f"$/dam3 x{grad_scale:g} -> USD/hm3"},
            "discount_source": "plp2gtopt --discount-rate (simulation."
            "annual_discount_rate); PLP planes carry no discount metadata",
            "representative": "end of the PLP horizon (future cost after the "
            "last stage)",
            **({"state_rewrites": rewrites} if rewrites else {}),
        },
        sign_key=sign_key,
        validate=validate,
        cut_format=cut_format,
    )
