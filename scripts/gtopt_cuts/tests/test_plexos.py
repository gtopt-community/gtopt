# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plexos2gtopt writes certified boundary cuts directly."""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from gtopt_cuts.canonical import read_cut_csv
from gtopt_cuts.manifest import load_manifest, sha256_file, signature_path_for
from gtopt_cuts.signing import generate_keypair, load_trusted_keys, write_keypair
from gtopt_cuts.splice import (
    SpliceOverrides,
    SpliceTarget,
    TargetElement,
    apply_splice,
    plan_splice,
)
from gtopt_cuts.units import unit_conversion
from gtopt_cuts.verify import verify_cut_file
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle
from plexos2gtopt.tests import horizon_fixture as fx


@pytest.fixture(autouse=True)
def _isolated_env(monkeypatch: pytest.MonkeyPatch) -> None:
    """plexos2gtopt mirrors its options into GTOPT_* env vars
    (``ConversionOptions.install_env``); restore them after each test."""
    import os  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    for key in [k for k in os.environ if k.startswith("GTOPT_") and k != "GTOPT_BIN"]:
        monkeypatch.delenv(key)
    monkeypatch.setenv("GTOPT_WATER_VALUE_FACTOR", "")


def _convert(tmp_path: Path, **opts: Any) -> tuple[dict[str, Any], Path]:
    bundle = tmp_path / "bundle"
    if not bundle.exists():
        fx.write_bundle(bundle)
    out = tmp_path / "out"
    options: dict[str, Any] = {
        "input_bundle": bundle,
        "output_dir": out,
        "output_file": out / "mini.json",
        "horizon_mode": "hourly",
        "horizon_days": 7,
        "lp_relax": True,
        "run_check": False,
    }
    options.update(opts)
    assert convert_plexos_bundle(options) == 0
    return json.loads((out / "mini.json").read_text(encoding="utf-8")), out


def test_signed_plexos_cut(tmp_path: Path) -> None:
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "k.key", trust / "k.pub")
    planning, out = _convert(
        tmp_path,
        cut_sign_key=str(tmp_path / "k.key"),
        water_value_factor="RES1:0.5",
    )
    csv = out / "boundary_cuts.csv"
    r = verify_cut_file(csv, load_trusted_keys(trust))
    assert r.payload_ok and r.trusted, r.problems
    loaded = load_manifest(csv)
    assert loaded is not None
    m = loaded[0]
    assert m["origin"] == "plexos"
    assert m["status"] == "imported"
    files = {f["name"]: f["sha256"] for f in m["source"]["files"]}
    bundle = tmp_path / "bundle"
    assert files["Hydro_StoWaterValues.csv"] == sha256_file(
        bundle / "Hydro_StoWaterValues.csv"
    )
    assert "DBSEN_PRGDIARIO.xml" in files
    (state,) = m["states"]
    assert state["name"] == "RES1"
    assert state["state"]["unit"] == "CMD"
    assert state["coefficient"]["unit"] == "USD/CMD"
    assert "x0.5" in state["source_variable"]
    assert m["source"]["water_value_factor"] == {"RES1": 0.5}
    # the cut is in the case's own units: loaded as written
    fc = planning["system"]["future_cost_array"][0]
    assert fc["cuts_file"] == "boundary_cuts.csv"
    assert fc["cut_splice"] == "off"
    # FCF intercept and -water value x factor
    table = read_cut_csv(csv)
    assert table.rows[0].rhs == pytest.approx(1.0e6)
    assert table.rows[0].coeffs == [pytest.approx(-15.0)]


def test_unsigned_plexos_cut_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.WARNING):
        _, out = _convert(tmp_path)
    csv = out / "boundary_cuts.csv"
    assert "UNSIGNED" in caplog.text
    loaded = load_manifest(csv)
    assert loaded is not None and loaded[0]["status"] == "uncertified"
    assert not signature_path_for(csv).exists()


def test_no_cut_manifest_plexos(tmp_path: Path) -> None:
    _, out = _convert(tmp_path, cut_manifest=False)
    assert (out / "boundary_cuts.csv").is_file()
    assert load_manifest(out / "boundary_cuts.csv") is None


def test_cmd_cut_spliced_into_hm3_case(tmp_path: Path) -> None:
    """Reusing the PLEXOS cut in an hm3 case converts $/CMD -> $/hm3."""
    _, out = _convert(tmp_path)
    csv = out / "boundary_cuts.csv"
    loaded = load_manifest(csv)
    assert loaded is not None
    table = read_cut_csv(csv)
    target = SpliceTarget(
        horizon_hours=loaded[0]["horizon"]["hours"],
        elements=[TargetElement("Reservoir", "RES1", 1)],
    )
    plan = plan_splice(table, loaded[0], target, SpliceOverrides(), automatic=True)
    spliced = apply_splice(table, plan)
    factor = unit_conversion("USD/CMD", "USD/hm3")
    assert factor == pytest.approx(1.0e6 / 86400.0)
    assert spliced.rows[0].coeffs[0] == pytest.approx(-30.0 * factor)
    assert spliced.rows[0].rhs == pytest.approx(1.0e6)


def test_plexos_cut_format_parquet(tmp_path: Path) -> None:
    """``--cut-format parquet``: the case loads the certified Parquet file."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.parquet_io import detect_format, load_cut_file

    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "k.key", trust / "k.pub")
    planning, out = _convert(
        tmp_path, cut_sign_key=str(tmp_path / "k.key"), cut_format="parquet"
    )
    pqf = out / "boundary_cuts.parquet"
    assert detect_format(pqf) == "parquet"
    fc = planning["system"]["future_cost_array"][0]
    assert fc["cuts_file"] == "boundary_cuts.parquet"
    keys = load_trusted_keys(trust)
    r_pq = verify_cut_file(pqf, keys)
    r_csv = verify_cut_file(out / "boundary_cuts.csv", keys)
    assert r_pq.trusted and r_csv.trusted, r_pq.problems
    assert r_pq.payload_sha256 == r_csv.payload_sha256
    assert r_pq.manifest_sha256 == r_csv.manifest_sha256
    assert load_cut_file(pqf).manifest_embedded
