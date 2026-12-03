# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end sensitivity LME: solve with the compiled gtopt, attribute.

* the 3-bus triangle of the literature note (LMP_3 = −10, LME_3 = +1.6
  coal/gas or −1.0 biomass/coal);
* ``cases/ieee_14b`` (meshed congestion, binding KVL duals) with
  emission rates added for the attribution: Σ α c* = bus LMP on every
  row the sensitivity LME was used for.

Skipped without ``GTOPT_BIN`` (the conftest points it at the in-tree
build; never the installed gtopt).
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_marginal_units.constants import EXIT_OK, EXIT_UNATTRIBUTED
from gtopt_marginal_units.main import cli

_REPO = Path(__file__).resolve().parents[4]
_IEEE_14B = _REPO / "cases" / "ieee_14b" / "ieee_14b.json"
_GTOPT = os.environ.get("GTOPT_BIN", "")

pytestmark = [
    pytest.mark.integration,
    pytest.mark.skipif(
        not (_GTOPT and Path(_GTOPT).is_file() and os.access(_GTOPT, os.X_OK)),
        reason="GTOPT_BIN (compiled gtopt) not available",
    ),
]


def _solve(case_json: Path, out_dir: Path) -> None:
    subprocess.run(
        [_GTOPT, str(case_json), "--write-out", "sol,dual,rc", "-d", str(out_dir)],
        check=True,
        cwd=case_json.parent,
        capture_output=True,
        timeout=None,
    )


def _attribute(planning: Path, out_dir: Path, dest: Path, *flags: str) -> int:
    return cli(
        [
            "--input-kind",
            "gtopt-dir",
            "--mode",
            "simulated",
            "--planning",
            str(planning),
            "--output",
            str(out_dir),
            "--out",
            str(dest),
            "--loss-factor-error",
            "100.0",
            *flags,
        ]
    )


def _triangle(rate_a: float, rate_b: float) -> dict:
    def gen(uid, name, bus, cost, rate):
        return {
            "uid": uid,
            "name": name,
            "bus": bus,
            "pmin": 0,
            "pmax": 200,
            "capacity": 200,
            "gcost": cost,
            "emission_rate": rate,
            "type": "thermal",
        }

    lines = [(1, "b1", "b2", 500), (2, "b1", "b3", 500), (3, "b3", "b2", 30)]
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "demand_fail_cost": 1000,
                "scale_objective": 1,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": "tri",
            "bus_array": [{"uid": u, "name": f"b{u}"} for u in (1, 2, 3)],
            "generator_array": [
                gen(1, "A", "b1", 20, rate_a),
                gen(2, "B", "b2", 50, rate_b),
            ],
            "demand_array": [{"uid": 1, "name": "d2", "bus": "b2", "lmax": 120}],
            "line_array": [
                {
                    "uid": u,
                    "name": f"l{u}",
                    "bus_a": a,
                    "bus_b": b,
                    "reactance": 0.1,
                    "tmax_ab": t,
                    "tmax_ba": t,
                }
                for u, a, b, t in lines
            ],
        },
    }


@pytest.mark.parametrize(
    ("rate_a", "rate_b", "lme3"),
    [(1.0, 0.4, 1.6), (0.0, 1.0, -1.0)],
    ids=["coal_gas", "biomass_coal"],
)
def test_triangle_e2e(tmp_path, rate_a, rate_b, lme3):
    case = tmp_path / "tri.json"
    case.write_text(json.dumps(_triangle(rate_a, rate_b)))
    out = tmp_path / "out"
    _solve(case, out)
    dest = tmp_path / "mu"
    assert _attribute(case, out, dest, "--neg-lmp-emissions", "sensitivity") == (
        EXIT_OK
    )
    price = pd.read_parquet(dest / "bus_price_recipe.parquet").set_index("bus_uid")
    em = pd.read_parquet(dest / "bus_emission_intensity_recipe.parquet").set_index(
        "bus_uid"
    )
    assert price.loc[3, "recomputed_lmp"] == pytest.approx(-10.0)
    assert em.loc[3, "lme_status"] == "exact"
    assert em.loc[3, "lme_t_per_mwh"] == pytest.approx(lme3)
    assert em.loc[3, "effective_emission_intensity_t_per_mwh"] == pytest.approx(lme3)
    assert list(em.loc[3, "marginal_weights"]) == pytest.approx([2.0, -1.0])


def test_ieee_14b_sensitivity_e2e(tmp_path):
    case_dir = tmp_path / "ieee_14b"
    shutil.copytree(_IEEE_14B.parent, case_dir)
    case = case_dir / _IEEE_14B.name
    out = case_dir / "out"
    _solve(case, out)

    planning = json.loads(case.read_text())
    rates = {1: 1.0, 2: 0.4, 3: 0.0, 4: 0.5, 5: 0.8}
    for g in planning["system"]["generator_array"]:
        g["emission_rate"] = rates[int(g["uid"])]
        g["type"] = "solar" if int(g["uid"]) == 3 else "thermal"
    plan_em = case_dir / "planning_em.json"
    plan_em.write_text(json.dumps(planning))

    dest = tmp_path / "mu"
    code = _attribute(plan_em, out, dest, "--lme-method", "sensitivity")
    assert code in (EXIT_OK, EXIT_UNATTRIBUTED)
    em = pd.read_parquet(dest / "bus_emission_intensity_recipe.parquet")
    price = pd.read_parquet(dest / "bus_price_recipe.parquet")
    tried = em[em["lme_method"] == "sensitivity"]
    used = tried[tried["lme_status"].isin(["exact", "degenerate_unique"])]
    assert len(tried) > 0
    # Most bus-cells get a sensitivity LME (the rest fall back, flagged).
    assert len(used) / len(tried) >= 0.8
    fb = tried[tried["lme_status"] == "fallback"]
    assert (fb["lme_fallback_reason"] != "").all()

    # Shared α: Σ α c* reproduces the bus LMP on every used row.
    keys = ["scenario", "stage", "block", "bus_uid"]
    merged = used.merge(price, on=keys, suffixes=("", "_p"))
    for _, row in merged.iterrows():
        w = np.asarray(row["marginal_weights"], dtype=float)
        c = np.asarray(row["marginal_costs"], dtype=float)
        assert float(w @ c) == pytest.approx(row["recomputed_lmp"], rel=1e-3, abs=1e-3)
        assert w.sum() == pytest.approx(1.0)
    # Meshed congestion yields signed weights and LMEs outside the unit
    # rates' convex hull (negative here), never clipped.
    assert (used["lme_t_per_mwh"] < 0.0).any()
    assert used["lme_t_per_mwh"].max() <= 1.0 + 1e-9
