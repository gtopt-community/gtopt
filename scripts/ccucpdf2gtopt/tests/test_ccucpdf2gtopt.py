# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of ccucpdf2gtopt on synthetic pdftotext -layout output."""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

import pytest

from gtopt_shared.system_builder import committed_pmin_violations

from ccucpdf2gtopt import (
    CaseOptions,
    DatasetError,
    build_case,
    parse_pdf_text,
    read_pdf,
    write_case,
)
from ccucpdf2gtopt.__main__ import main
from ccucpdf2gtopt.tests._synthetic import synthetic_text


def test_parse_ieee118() -> None:
    data = parse_pdf_text(synthetic_text("ieee118"))
    assert data.system == "ieee118" and data.n_buses == 118
    assert len(data.units_econ) == 3 and len(data.lines) == 3
    assert data.load_buses == [1, 2, 3]
    assert len(data.hourly_factors) == 24 and data.hourly_factors[0] == 51.0
    assert data.load_profile(1)[0] == pytest.approx(51.0)
    assert data.load_profile(3)[23] == pytest.approx(20.0 * 0.74)


def test_parse_rts24() -> None:
    data = parse_pdf_text(synthetic_text("rts24"))
    assert data.system == "rts24" and data.n_buses == 24
    assert data.system_demand_mw[0] == pytest.approx(2010.0)
    assert data.load_shares_pct == {1: 50.0, 2: 30.0, 3: 20.0}
    assert data.load_profile(2)[0] == pytest.approx(603.0)


def test_build_case_options() -> None:
    data = parse_pdf_text(synthetic_text("rts24"))
    case = build_case(
        data, CaseOptions(name="r", hours=6, losses="piecewise", loss_segments=2)
    )
    sys = case["system"]
    assert (
        committed_pmin_violations(sys["generator_array"], sys["commitment_array"]) == []
    )
    assert len(case["simulation"]["block_array"]) == 6
    assert len(sys["bus_array"]) == 24 and len(sys["line_array"]) == 3
    assert case["options"]["model_options"]["line_losses_mode"] == "piecewise"
    assert case["options"]["model_options"]["loss_segments"] == 2

    ucs = {c["generator"]: c for c in sys["commitment_array"]}
    assert ucs["u1"]["fixed_status"] == [[1.0, -1.0, -1.0, -1.0, -1.0, -1.0]]
    assert ucs["u2"]["fixed_status"] == [[0.0, -1.0, -1.0, -1.0, -1.0, -1.0]]
    assert ucs["u3"]["fixed_status"] == [[0.0, 0.0, 0.0, 0.0, -1.0, -1.0]]
    assert ucs["u2"]["initial_status"] == 0 and ucs["u2"]["initial_hours"] == 3

    zone = sys["reserve_zone_array"][0]
    assert zone["contingency_generators"] == ["u1", "u2", "u3"]
    assert zone["urreq_planes"] == [{"alpha": 0.0, "contingency_coef": 1.0}]
    assert "urreq" not in zone

    c2 = build_case(
        data,
        CaseOptions(
            hours=4,
            losses="tangent",
            reserve_pct=5.0,
            contingency_mode="report",
            relax_uc=True,
        ),
    )
    assert c2["options"]["model_options"]["line_losses_mode"] == "tangent_signed_flow"
    assert len(c2["system"]["contingency_array"]) == 3
    assert all(uc.get("relax") is True for uc in c2["system"]["commitment_array"])
    z2 = c2["system"]["reserve_zone_array"][0]
    assert len(z2["urreq"][0]) == 4 and len(z2["drreq"][0]) == 4

    c3 = build_case(data, CaseOptions(hours=2, losses="none", reserve=False))
    assert c3["options"]["model_options"]["line_losses_mode"] == "none"
    assert "reserve_zone_array" not in c3["system"]

    with pytest.raises(ValueError, match="losses"):
        build_case(data, CaseOptions(losses="bad"))
    with pytest.raises(ValueError, match="contingency_mode"):
        build_case(data, CaseOptions(contingency_mode="bad"))
    with pytest.raises(ValueError, match="hours"):
        build_case(data, CaseOptions(hours=25))


def test_reader_validation_errors() -> None:
    with pytest.raises(DatasetError, match="unrecognised PDF"):
        parse_pdf_text("no tables here")
    with pytest.raises(DatasetError, match="Table 1 header not found"):
        parse_pdf_text("118-bus system: Economic data\nnothing else")
    with pytest.raises(DatasetError, match="bus mismatch"):
        parse_pdf_text(synthetic_text("ieee118", bad_bus=True))
    bad_line = synthetic_text("ieee118").replace("0.0999", "-0.0999")
    with pytest.raises(DatasetError, match="non-positive reactance"):
        parse_pdf_text(bad_line)
    bad_factor = "\n".join(
        line
        for line in synthetic_text("ieee118").splitlines()
        if "24     74" not in line
    )
    with pytest.raises(DatasetError, match="incomplete 24-hour"):
        parse_pdf_text(bad_factor)
    bad_shares = synthetic_text("rts24").replace("50.0", "40.0")
    with pytest.raises(DatasetError, match="shares sum"):
        parse_pdf_text(bad_shares)
    short_row = synthetic_text("rts24").replace(
        "       3    3    25  100    50   50   50   50   47.5  47.5",
        "       3    3    25  100",
    )
    with pytest.raises(DatasetError, match="short data row"):
        parse_pdf_text(short_row)
    bad_num = synthetic_text("rts24").replace(
        "       3    3    25  100    50   50   50   50   47.5  47.5",
        "       3    3    xx  100    50   50   50   50   47.5  47.5",
    )
    with pytest.raises(DatasetError, match="bad numeric row"):
        parse_pdf_text(bad_num)
    import re

    bad_hour = re.sub(r"\b1(\s+)51\b", r"25\g<1>51", synthetic_text("ieee118"))
    with pytest.raises(DatasetError, match="outside 1..24"):
        parse_pdf_text(bad_hour)
    from ccucpdf2gtopt._reader import _section

    with pytest.raises(DatasetError, match="Table 2 header not found"):
        _section("Table 1: foo\n1 2 3\n", 1, 2)
    bad_bus_line = synthetic_text("rts24").replace(
        "       1      1        2 ", "       1      1       25 "
    )
    with pytest.raises(DatasetError, match="bus outside"):
        parse_pdf_text(bad_bus_line)
    bad_period = re.sub(
        r"\b1(\s+)2010\.000\b", r"25\g<1>2010.000", synthetic_text("rts24")
    )
    with pytest.raises(DatasetError, match="period 25 outside 1..24"):
        parse_pdf_text(bad_period)
    short_dem = "\n".join(
        line
        for line in synthetic_text("rts24").splitlines()
        if "24    2240.000" not in line
    )
    with pytest.raises(DatasetError, match="incomplete 24-period"):
        parse_pdf_text(short_dem)


def test_read_pdf_and_cli(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    import ccucpdf2gtopt._reader as rdr

    with pytest.raises(DatasetError, match="PDF not found"):
        read_pdf(tmp_path / "none.pdf")

    pdf = tmp_path / "rts.pdf"
    pdf.write_bytes(b"%PDF-1.4 synthetic")
    monkeypatch.setattr(rdr.shutil, "which", lambda _: None)
    with pytest.raises(DatasetError, match="pdftotext"):
        read_pdf(pdf)

    class _Proc:
        returncode = 0
        stdout = synthetic_text("rts24").encode("utf-8")
        stderr = b""

    real_which = shutil.which
    monkeypatch.setattr(
        rdr.shutil,
        "which",
        lambda cmd: "/usr/bin/pdftotext" if cmd == "pdftotext" else real_which(cmd),
    )
    monkeypatch.setattr(rdr.subprocess, "run", lambda *a, **k: _Proc())
    data = read_pdf(pdf)
    assert data.system == "rts24" and len(data.source_sha256) == 64

    class _Fail:
        returncode = 1
        stdout = b""
        stderr = b"boom"

    monkeypatch.setattr(rdr.subprocess, "run", lambda *a, **k: _Fail())
    with pytest.raises(DatasetError, match="pdftotext failed"):
        read_pdf(pdf)

    monkeypatch.setattr(rdr.subprocess, "run", lambda *a, **k: _Proc())
    out = tmp_path / "out"
    assert main([str(pdf), "--hours", "3", "--no-case-credential", "-o", str(out)]) == 0
    payload = json.loads((out / "ccuc_losses_rts24.json").read_text(encoding="utf-8"))
    assert len(payload["simulation"]["block_array"]) == 3
    for bad in (["--loss-segments", "0"], ["--reserve-pct", "-1"]):
        with pytest.raises(SystemExit) as exc:  # an argparse error now
            main([str(pdf), *bad, "-o", str(out)])
        assert exc.value.code == 2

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
        (["--hours", "0"], "--hours"),
        (["--hours", "25"], "--hours"),
        (["--loss-segments", "0"], "--loss-segments"),
        (["--reserve-pct", "nan"], "--reserve-pct"),
        (["--demand-fail-cost", "nan"], "--demand-fail-cost"),
    ],
)
def test_check_options_rejects_out_of_range(
    argv: list[str], flag: str, capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] --check-options returned 0 for values the conversion
    rejects, or wrote as NaN: now rc 2 naming the option, without reading
    the input."""
    with pytest.raises(SystemExit) as exc:
        main(["no.pdf", *argv, "--check-options"])
    assert exc.value.code == 2
    assert flag in capsys.readouterr().err


def test_check_options_accepts_valid(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        main(["no.pdf", "--hours", "24", "--check-options"])
    assert exc.value.code == 0, capsys.readouterr().err
