# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of sc3002gtopt on synthetic workbook + MATPOWER files."""

from __future__ import annotations

import csv
import hashlib
import json
import shutil
import subprocess
from pathlib import Path

import pytest

from sc3002gtopt import (
    CaseOptions,
    DatasetError,
    build_case,
    read_workbook,
    reference_rows,
    write_case,
    write_reference,
)
from sc3002gtopt.__main__ import main
from sc3002gtopt._source import DataUnavailableError, fetch_case300
from sc3002gtopt.tests._synthetic import make_matpower, make_workbook


@pytest.fixture
def book(tmp_path: Path) -> Path:
    return make_workbook(tmp_path / "300_case_results.xlsx")


@pytest.fixture
def mpc(tmp_path: Path) -> Path:
    return make_matpower(tmp_path / "case300.m")


def test_read_workbook(book: Path) -> None:
    data = read_workbook(book)
    assert data.buses == [1, 2, 3]
    assert len(data.gens) == 2 and len(data.demands) == 3 and len(data.arcs) == 6
    assert data.n_contingencies == 2
    assert data.gens[0].energy_cost == 20.0 and data.gens[1].up_cost == 12.0
    assert data.demands[2].dmax == 20.0 and data.demands[0].utility == 500.0
    assert data.arcs[3].arc_id == 4 and data.arcs[3].f0 == 50.0
    assert data.prices[1].p_energy == 40.0
    assert data.summary["Arroyo"]["RT_G"] == 800.0


def test_build_case_and_reference(book: Path, mpc: Path, tmp_path: Path) -> None:
    data = read_workbook(book)
    case = build_case(data, mpc, CaseOptions(name="t", contingency_mode="report"))
    sys = case["system"]
    assert len(sys["bus_array"]) == 3 and sys["bus_array"][0]["reference_theta"] == 0.0
    assert len(sys["line_array"]) == 6
    assert sys["line_array"][1]["tap_ratio"] == 1.02
    assert sys["line_array"][3]["reactance"] == pytest.approx(0.10)
    zone = sys["reserve_zone_array"][0]
    assert zone["contingency_generators"] == ["g1", "g2"]
    assert zone["urreq_planes"] == [{"alpha": 0.0, "contingency_coef": 1.0}]
    provs = sys["reserve_provision_array"]
    assert len(provs) == 5  # 2 generators + 3 demand reserve offers
    assert [p["demand"] for p in provs if "demand" in p] == ["d1", "d2", "d3"]
    assert provs[2]["urmax"] == 80 and provs[2]["urcost"] == 50
    assert len(sys["contingency_array"]) == 6
    assert case["options"]["model_options"]["contingency_mode"] == "report"

    rows = reference_rows(data)
    q = {(r[0], r[1], r[2]): r[3] for r in rows}
    assert q[("gen_g0", "g1", "mw")] == 80.0
    assert q[("price_energy", "b2", "usd_per_mwh")] == 40.0
    assert q[("settlement", "Proposed", "CP")] == 990.0
    ref = write_reference(data, tmp_path, name="t")
    parsed = list(csv.DictReader(ref.open(encoding="utf-8")))
    assert len(parsed) == len(rows)

    c2 = build_case(data, mpc, CaseOptions(reserve=False))
    assert "reserve_zone_array" not in c2["system"]
    assert "contingency_array" not in c2["system"]
    with pytest.raises(ValueError, match="contingency_mode"):
        build_case(data, mpc, CaseOptions(contingency_mode="bad"))

    # Arc not present in MATPOWER case fails clearly.
    bad_mpc = tmp_path / "bad.m"
    bad_mpc.write_text(mpc.read_text(encoding="utf-8").replace("2 3 0.02", "2 9 0.02"))
    with pytest.raises(ValueError, match="not found"):
        build_case(data, bad_mpc, CaseOptions())


def test_series_comp_excluded_from_lodf(tmp_path: Path) -> None:
    data = read_workbook(make_workbook(tmp_path / "b.xlsx", include_series_comp=True))
    mpc = make_matpower(tmp_path / "m.m", include_series_comp=True)
    case = build_case(data, mpc, CaseOptions(contingency_mode="report"))
    assert len(case["system"]["contingency_array"]) == 6  # 7th arc X < 0 skipped
    assert len(case["system"]["line_array"]) == 7

    corr = build_case(data, mpc, CaseOptions(contingency_mode="corrective"))
    assert len(corr["system"]["contingency_array"]) == 7  # angle copy allows X < 0
    ntsycs = build_case(
        data,
        mpc,
        CaseOptions(contingency_mode="corrective", contingency_minutes=15.0),
    )
    assert len(ntsycs["system"]["contingency_array"]) == 6
    mo = ntsycs["options"]["model_options"]
    assert mo["contingency_corrective_minutes"] == 15.0


def test_corrective_mode_solve(book: Path, mpc: Path, tmp_path: Path) -> None:
    gtopt = shutil.which("gtopt")
    if gtopt is None:
        pytest.skip("gtopt binary not on PATH")
    data = read_workbook(book)
    case = build_case(
        data,
        mpc,
        CaseOptions(contingency_mode="corrective", contingency_auto="all"),
    )
    assert "reserve_zone_array" not in case["system"]
    path = write_case(case, tmp_path / "corr", credential=False)
    res = tmp_path / "corr_res"
    run = subprocess.run(
        [
            gtopt,
            str(path),
            "--output-directory",
            str(res),
            "--solver",
            "highs",
            "--quiet",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 0, run.stderr
    assert "optimal" in (res / "solution.csv").read_text(encoding="utf-8")
    for prefix in ("redispatch_", "security_prices_", "contingency_flows_"):
        matches = list(res.glob(f"{prefix}*.csv"))
        assert len(matches) == 1, (prefix, run.stderr)
        assert len(matches[0].read_text(encoding="utf-8").splitlines()) > 1


def test_source_cache(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    import sc3002gtopt._source as src

    raw = b"function mpc = case300\n% synthetic\n"
    digest = hashlib.sha256(raw).hexdigest()
    monkeypatch.setattr(src, "CASE300_SHA256", digest)
    cached = tmp_path / "case300.m"
    cached.write_bytes(raw)
    assert fetch_case300(tmp_path) == cached

    monkeypatch.setattr(src, "CASE300_SHA256", "0" * 64)
    with pytest.raises(ValueError, match="SHA-256 mismatch"):
        fetch_case300(tmp_path)

    cached.unlink()
    monkeypatch.setenv("GTOPT_OFFLINE", "1")
    with pytest.raises(DataUnavailableError, match="GTOPT_OFFLINE"):
        fetch_case300(tmp_path)

    monkeypatch.delenv("GTOPT_OFFLINE")
    monkeypatch.setattr(src, "fetch_bytes", lambda url, timeout: raw)
    monkeypatch.setattr(src, "CASE300_SHA256", digest)
    assert fetch_case300(tmp_path).read_bytes() == raw

    monkeypatch.setenv("GTOPT_SC300_DIR", str(tmp_path / "envcache"))
    assert src.cache_dir() == tmp_path / "envcache"

    def _boom(url: str, timeout: float) -> bytes:
        raise OSError("network down")

    monkeypatch.setattr(src, "fetch_bytes", _boom)
    with pytest.raises(DataUnavailableError, match="cannot download"):
        fetch_case300(tmp_path / "other", force=True)


def test_reader_errors(tmp_path: Path, book: Path) -> None:
    with pytest.raises(DatasetError, match="not found"):
        read_workbook(tmp_path / "missing.xlsx")

    import openpyxl

    wb = openpyxl.load_workbook(book)
    wb.remove(wb["precos"])
    p1 = tmp_path / "noprecos.xlsx"
    wb.save(p1)
    with pytest.raises(DatasetError, match="missing sheets"):
        read_workbook(p1)

    wb = openpyxl.load_workbook(book)
    wb["gen_dispatch"]["C1"] = "WrongCol"
    p2 = tmp_path / "nocol.xlsx"
    wb.save(p2)
    with pytest.raises(DatasetError, match="missing column"):
        read_workbook(p2)

    wb = openpyxl.load_workbook(book)
    wb["gen_dispatch"]["C2"] = "oops"
    p3 = tmp_path / "badnum.xlsx"
    wb.save(p3)
    with pytest.raises(DatasetError, match="non-numeric"):
        read_workbook(p3)

    wb = openpyxl.load_workbook(book)
    wb["gen_dispatch"]["C2"] = None
    p4 = tmp_path / "nonum.xlsx"
    wb.save(p4)
    with pytest.raises(DatasetError, match="missing or non-numeric"):
        read_workbook(p4)


def test_cli_and_gtopt_solve(book: Path, mpc: Path, tmp_path: Path) -> None:
    out = tmp_path / "out"
    rc = main(
        [
            str(book),
            "--matpower",
            str(mpc),
            "--reference",
            "--no-case-credential",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    payload = json.loads((out / "fcqy300_reserve.json").read_text(encoding="utf-8"))
    assert payload["system"]["name"] == "fcqy300_reserve"
    assert (out / "fcqy300_reserve_reference.csv").is_file()

    assert (
        main([str(tmp_path / "none.xlsx"), "--matpower", str(mpc), "-o", str(out)]) == 2
    )
    assert (
        main([str(book), "--matpower", str(tmp_path / "none.m"), "-o", str(out)]) == 2
    )

    path = write_case(payload, tmp_path / "w", credential=False)
    gtopt = shutil.which("gtopt")
    if gtopt is None:
        pytest.skip("gtopt binary not on PATH")
    run = subprocess.run(
        [
            gtopt,
            str(path),
            "--output-directory",
            str(tmp_path / "res"),
            "--solver",
            "highs",
            "--quiet",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert run.returncode == 0, run.stderr
    assert "optimal" in (tmp_path / "res" / "solution.csv").read_text(encoding="utf-8")


@pytest.mark.parametrize(
    ("argv", "flag"),
    [
        (["--contingency-minutes", "-5"], "--contingency-minutes"),
        (["--contingency-minutes", "nan"], "--contingency-minutes"),
        (["--scale-objective", "-1"], "--scale-objective"),
    ],
)
def test_check_options_rejects_out_of_range(
    argv: list[str], flag: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options returned 0 for values the conversion
    rejects, or wrote as NaN: now rc 2 naming the option, without reading
    the input."""
    with pytest.raises(SystemExit) as exc:
        main(["no.xlsx", *argv, "--check-options"])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_accepts_valid(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        main(
            [
                "no.xlsx",
                "--contingency-mode",
                "corrective",
                "--contingency-minutes",
                "15",
                "--check-options",
            ]
        )
    assert exc.value.code == 0, capsys.readouterr().err


def test_differing_parallels_are_flagged(
    book: Path, mpc: Path, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """The workbook arcs have no circuit id, so MATPOWER parallels of one
    bus pair are paired in file order: harmless when identical (case300's
    two pairs), flagged when they differ."""
    import logging  # pylint: disable=import-outside-toplevel

    data = read_workbook(book)
    text = mpc.read_text(encoding="utf-8")
    first = "  1 2 0.01 0.10 0 0 0 80 0 0 1 -360 360;\n"
    same = tmp_path / "same.m"
    same.write_text(text.replace(first, first + first), encoding="utf-8")
    with caplog.at_level(logging.WARNING):
        build_case(data, same, CaseOptions())
    assert "MATPOWER parallels" not in caplog.text
    diff = tmp_path / "diff.m"
    diff.write_text(
        text.replace(first, first + first.replace("0.10", "0.30")), encoding="utf-8"
    )
    caplog.clear()
    with caplog.at_level(logging.WARNING):
        case = build_case(data, diff, CaseOptions())
    assert "buses 1-2: 2 MATPOWER parallels with different X / tap" in caplog.text
    assert case["system"]["line_array"][0]["reactance"] == 0.10  # file order
