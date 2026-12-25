# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end with the compiled gtopt.

* plp2gtopt writes signed planes; gtopt loads them under
  ``cut_verify = strict`` and refuses them once a coefficient is edited.

* the internal SDDP Parquet file carries the manifest
  (``cut_parquet_manifest``) and hashes like its text twin;
* offline ``gtopt-cuts transform --auto`` writes the same cuts (same
  canonical hash) as gtopt's load-time splice of 5-year cuts at 10 % into a
  2-year case at 7 %, from a text and from a Parquet cut file.

The arithmetic itself is also pinned by the shared fixtures
(``test/fixtures/cuts/expected.json``, checked by both
``test_cut_audit.cpp`` and ``test_splice.py`` / ``test_hot_start.py``).
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_cuts import _cli
from gtopt_cuts.canonical import payload_sha256, read_cut_csv
from gtopt_cuts.parquet_io import load_cut_file, read_cut_file
from gtopt_cuts.signing import generate_keypair, write_keypair
from gtopt_cuts.verify import verify_cut_file
from plp2gtopt.main import main as plp2gtopt_main

CASES = Path(__file__).resolve().parents[2] / "cases"


def _gtopt() -> str:
    env = os.environ.get("GTOPT_BIN")
    if env and Path(env).is_file():
        return env
    pytest.skip("needs the compiled gtopt (GTOPT_BIN)")
    return ""  # unreachable


def _run(binary: str, case: Path, *extra: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [binary, case.name, *extra],
        cwd=case.parent,
        capture_output=True,
        text=True,
        check=False,
        timeout=600,
    )


@pytest.fixture(name="signed_plp")
def signed_plp_case(tmp_path: Path) -> tuple[Path, Path]:
    """plp_min_reservoir + one plane on Reservoir1, converted and signed."""
    case = tmp_path / "plp"
    shutil.copytree(CASES / "plp_min_reservoir", case)
    (case / "plpplaem1.dat").write_text("1\n1 'Reservoir1'\n", encoding="ascii")
    (case / "plpplaem2.dat").write_text(
        "1\n1  1  1  5000.0  -0.002\n", encoding="ascii"
    )
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "k.key", trust / "k.pub")
    # gtopt refuses group/world-writable trust dirs and keys (umask 002)
    trust.chmod(0o755)
    (trust / "k.pub").chmod(0o644)
    out = tmp_path / "out"
    try:
        plp2gtopt_main(
            ["-i", str(case), "-o", str(out), "--cut-sign-key", str(tmp_path / "k.key")]
        )
    except SystemExit as exc:
        assert exc.code in (0, None)
    return out, trust


def _strict(out: Path) -> Path:
    planning = json.loads((out / f"{out.name}.json").read_text(encoding="utf-8"))
    integ = planning.setdefault("options", {}).setdefault("integrity_options", {})
    integ["cut_verify"] = "strict"
    path = out / "strict.json"
    path.write_text(json.dumps(planning), encoding="utf-8")
    return path


def test_plp_signed_cuts_load_strict(signed_plp: tuple[Path, Path]) -> None:
    binary = _gtopt()
    out, trust = signed_plp
    case = _strict(out)
    # the trust directory is the operator's: never read from the case JSON
    trusted = ("--set", f"integrity_options.cut_trust_dir={trust}")
    ok = _run(binary, case, *trusted)
    assert ok.returncode == 0, ok.stdout[-3000:] + ok.stderr[-3000:]
    # tamper with the gradient: strict refuses the run
    csv = out / "boundary_cuts.csv"
    csv.write_text(
        csv.read_text(encoding="utf-8").replace("-2", "-3", 1), encoding="utf-8"
    )
    bad = _run(binary, case, *trusted)
    assert bad.returncode != 0
    assert "payload hash mismatch" in (bad.stdout + bad.stderr)


# ── part 2: Parquet manifest parity and offline = load-time splice ──────


def _nphase_case(  # pylint: disable=too-many-arguments
    n: int,
    rate: float,
    out: Path,
    *,
    block_hours: float = 2190.0,
    integrity: dict[str, Any] | None = None,
    future_cost: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """The JSON twin of ``make_nphase_simple_hydro_planning`` (sddp_helpers):
    one-year phases (4 blocks of 2190 h), volumes kept as with 1 h blocks."""
    system: dict[str, Any] = {
        "name": "nphase",
        "bus_array": [{"uid": 1, "name": "b1"}],
        "generator_array": [
            {"uid": 1, "name": "hydro", "bus": 1, "gcost": 5.0, "capacity": 20.0},
            {"uid": 2, "name": "thermal", "bus": 1, "gcost": 50.0, "capacity": 100.0},
        ],
        "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 40.0}],
        "junction_array": [
            {"uid": 1, "name": "j_up"},
            {"uid": 2, "name": "j_down", "drain": True},
        ],
        "waterway_array": [
            {
                "uid": 1,
                "name": "ww1",
                "junction_a": 1,
                "junction_b": 2,
                "fmin": 0.0,
                "fmax": 50.0,
            }
        ],
        "reservoir_array": [
            {
                "uid": 1,
                "name": "rsv1",
                "junction": 1,
                "capacity": 100.0,
                "emin": 0.0,
                "emax": 100.0,
                "eini": 50.0,
                "fmin": -500.0,
                "fmax": 500.0,
                "flow_conversion_rate": 1.0 / block_hours,
            }
        ],
        "flow_array": [
            {
                "uid": 1,
                "name": "inflow",
                "direction": 1,
                "junction": 1,
                "discharge": 5.0,
            }
        ],
        "turbine_array": [
            {
                "uid": 1,
                "name": "tur1",
                "waterway": 1,
                "generator": 1,
                "production_factor": 1.0,
            }
        ],
    }
    if future_cost is not None:
        system["future_cost_array"] = [{"uid": 1, "name": "fcf", **future_cost}]
    options: dict[str, Any] = {
        "method": "sddp",
        "output_format": "csv",
        "output_compression": "uncompressed",
        "output_directory": str(out),
        "model_options": {
            "use_single_bus": True,
            "scale_objective": 1.0,
            "demand_fail_cost": 1000.0,
        },
        "sddp_options": {"max_iterations": 30, "convergence_tol": 1e-9},
    }
    if integrity:
        options["integrity_options"] = integrity
    return {
        "options": options,
        "simulation": {
            "annual_discount_rate": rate,
            "block_array": [
                {"uid": i + 1, "duration": block_hours} for i in range(4 * n)
            ],
            "stage_array": [
                {"uid": s + 1, "first_block": 4 * s, "count_block": 4} for s in range(n)
            ],
            "phase_array": [
                {"uid": s + 1, "first_stage": s, "count_stage": 1} for s in range(n)
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
        },
        "system": system,
    }


def _write_case(path: Path, doc: dict[str, Any]) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(doc, indent=1), encoding="utf-8")
    return path


@pytest.fixture(name="five_year_cuts")
def five_year_source(tmp_path: Path) -> Path:
    """5 one-year phases at 10 %: internal Parquet with manifest + text twin."""
    binary = _gtopt()
    out = tmp_path / "out5"
    case = _write_case(
        tmp_path / "src" / "src.json",
        _nphase_case(
            5,
            0.10,
            out,
            integrity={"cut_text_output": True, "cut_parquet_manifest": True},
        ),
    )
    r = _run(binary, case)
    assert r.returncode == 0, r.stdout[-3000:] + r.stderr[-3000:]
    return out / "cuts"


def test_internal_parquet_manifest_matches_text_twin(five_year_cuts: Path) -> None:
    internal = five_year_cuts / "sddp_cuts.parquet"
    text = five_year_cuts / "sddp_cuts.csv"
    loaded = load_cut_file(internal)
    assert loaded.fmt == "internal" and loaded.manifest_embedded
    r_int = verify_cut_file(internal, [])
    r_txt = verify_cut_file(text, [])
    assert r_int.payload_ok, r_int.problems
    assert r_txt.payload_ok, r_txt.problems
    assert r_int.payload_sha256 == r_txt.payload_sha256
    # convert both to the certified layout: one hash everywhere
    a = five_year_cuts.parent / "a.parquet"
    b = five_year_cuts.parent / "b.parquet"
    assert _cli.main(["convert", str(internal), str(a)]) == 0
    assert _cli.main(["convert", str(text), str(b)]) == 0
    assert payload_sha256(read_cut_file(a)) == payload_sha256(read_cut_file(b))
    assert payload_sha256(read_cut_file(a)) == r_txt.payload_sha256


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
def test_offline_transform_equals_load_time_splice(
    five_year_cuts: Path, tmp_path: Path, fmt: str
) -> None:
    """5-year cuts at 10 % reused as the boundary of a 2-year case at 7 %:
    ``gtopt-cuts transform --auto`` writes the same cuts as gtopt's own
    load-time splice (``cuts_audit/<stem>.spliced.csv``)."""
    binary = _gtopt()
    src = five_year_cuts / "sddp_cuts.csv"
    if fmt == "parquet":
        conv = tmp_path / "src_cuts.parquet"
        assert _cli.main(["convert", str(src), str(conv)]) == 0
        src = conv
    out2 = tmp_path / "out2"
    target = _write_case(
        tmp_path / "tgt" / "tgt.json",
        _nphase_case(2, 0.07, out2, future_cost={"cuts_file": str(src)}),
    )
    r = _run(binary, target)
    assert r.returncode == 0, r.stdout[-3000:] + r.stderr[-3000:]
    spliced = out2 / "cuts_audit" / f"{src.stem}.spliced.csv"
    assert spliced.is_file(), sorted(p.name for p in out2.rglob("*"))
    offline = tmp_path / f"offline.{fmt}"
    assert (
        _cli.main(
            [
                "transform",
                str(src),
                "-o",
                str(offline),
                "--auto",
                "--target",
                str(target),
            ]
        )
        == 0
    )
    assert payload_sha256(read_cut_file(offline)) == payload_sha256(
        read_cut_csv(spliced)
    )
