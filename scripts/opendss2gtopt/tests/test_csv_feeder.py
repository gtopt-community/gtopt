# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the CSV/xlsx feeder adapter (IEEE European LV layout)."""

from __future__ import annotations

import math
from pathlib import Path

import pytest

from opendss2gtopt.csv_feeder import (
    is_csv_feeder,
    load_kw,
    read_csv_feeder,
    to_dss,
)
from opendss2gtopt.dss_parser import DssParser
from opendss2gtopt.dss_values import DssValueError
from opendss2gtopt.network import build_network
from opendss2gtopt.tests.eulv_fixture import shape_values, write_feeder


@pytest.mark.parametrize("xlsx", [False, True])
def test_read_feeder_tables(tmp_path: Path, xlsx: bool) -> None:
    folder = write_feeder(tmp_path, xlsx=xlsx)
    assert is_csv_feeder(folder)
    f = read_csv_feeder(folder)
    assert f.name == "feeder"
    assert f.source_kv == pytest.approx(11.0)
    assert f.source_pu == pytest.approx(1.05)
    assert (f.isc3_a, f.isc1_a) == (3000.0, 5.0)
    assert [c.name for c in f.linecodes] == ["4c_70", "2c_16"]
    assert [ln.name for ln in f.lines] == ["LINE1", "LINE2", "LINE3"]
    assert f.lines[0].length == pytest.approx(100.0)
    assert f.transformers[0].mva == pytest.approx(0.4)
    assert f.transformers[0].r_pct == pytest.approx(0.4)
    assert f.secondary_kv == pytest.approx(0.416)
    by = {ld.name: ld for ld in f.loads}
    assert (by["LOAD1"].bus, by["LOAD1"].node) == ("3", 1)
    assert (by["LOAD2"].bus, by["LOAD2"].node) == ("4", 2)  # "4.2" + phase B
    assert by["LOAD3"].node == 3
    assert f.shape_actual == {"shape_1": True, "shape_2": True, "shape_3": False}
    assert len(f.shapes["shape_1"]) == 1440
    assert f.buscoords["2"] == (10.0, 0.0)


def test_profile_dir_variants(tmp_path: Path) -> None:
    folder = write_feeder(tmp_path, profile_dir="Load_Profiles")
    assert len(read_csv_feeder(folder).shapes["shape_2"]) == 1440


def test_load_kw_useactual_and_pu(tmp_path: Path) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    by = {ld.name: ld for ld in f.loads}
    kw, mult = load_kw(f, by["LOAD1"])
    peak = max(shape_values(1))
    assert kw == pytest.approx(peak)
    assert mult is not None and max(mult) == pytest.approx(1.0)
    assert kw * mult[0] == pytest.approx(shape_values(1)[0])
    kw3, mult3 = load_kw(f, by["LOAD3"])  # per-unit shape: kW kept
    assert kw3 == pytest.approx(5.0)
    assert mult3 == shape_values(3)
    by["LOAD3"].shape = ""
    assert load_kw(f, by["LOAD3"]) == (5.0, None)
    f.shapes["shape_1"] = [0.0] * 4
    assert load_kw(f, by["LOAD1"]) == (0.0, [0.0] * 4)


def test_to_dss_round_trip(tmp_path: Path) -> None:
    f = read_csv_feeder(write_feeder(tmp_path), name="fx")
    text = to_dss(f)
    assert "MVAsc3=" in text and "%LoadLoss=0.4" in text
    assert "bus1=4.2" in text
    net = build_network(DssParser().parse_text(text))
    assert net.source_kv == pytest.approx(11.0)
    assert net.source_pu == pytest.approx(1.05)
    # MVAsc3 = sqrt(3) 11 kV 3 kA = 57.16 MVA -> |Z| = 11^2 / 57.16 ohm
    z = math.hypot(net.source_r, net.source_x)
    assert z == pytest.approx(11.0**2 / (math.sqrt(3) * 11.0 * 3.0), rel=1e-6)
    assert set(net.buses) == {"sourcebus", "1", "2", "3", "4"}
    assert net.buses["3"].kv == pytest.approx(0.416)
    line1 = next(b for b in net.branches if b.name == "LINE1")
    assert line1.r == pytest.approx(0.446 * 0.1, rel=1e-6)  # Z1 x 100 m
    xf = next(b for b in net.branches if b.kind == "transformer")
    zb = 0.416**2 / 0.4
    assert xf.r == pytest.approx(0.004 * zb, rel=1e-6)
    assert xf.x == pytest.approx(0.04 * zb, rel=1e-6)
    loads = {ld.name.upper(): ld for ld in net.loads}
    assert loads["LOAD1"].p_mw == pytest.approx(max(shape_values(1)) / 1000.0)
    assert loads["LOAD3"].q_mvar == pytest.approx(0.0, abs=1e-12)
    assert len(net.loadshapes) == 3
    snap = to_dss(f, shapes=False)
    assert "LoadShape" not in snap and "yearly" not in snap


def test_errors(tmp_path: Path) -> None:
    assert not is_csv_feeder(tmp_path)
    with pytest.raises(FileNotFoundError):
        read_csv_feeder(tmp_path)
    folder = write_feeder(tmp_path)
    loads = (folder / "Loads.csv").read_text(encoding="utf-8")
    (folder / "Loads.csv").write_text(loads.replace("4.2,B", "4.3,B"), encoding="utf-8")
    with pytest.raises(DssValueError, match="contradicts"):
        read_csv_feeder(folder)
    (folder / "Loads.csv").write_text(loads.replace("4.2,B", "4.x,B"), encoding="utf-8")
    with pytest.raises(DssValueError, match="bad load bus"):
        read_csv_feeder(folder)
    (folder / "Loads.csv").write_text(
        loads.replace("Shape_3", "Shape_9"), encoding="utf-8"
    )
    with pytest.raises(DssValueError, match="unknown load shape"):
        read_csv_feeder(folder)
    (folder / "Loads.csv").write_text(
        loads.replace(",0.95,", ",x,", 1), encoding="utf-8"
    )
    with pytest.raises(DssValueError, match="bad number"):
        read_csv_feeder(folder)
    (folder / "Loads.csv").write_text(loads, encoding="utf-8")
    lines = (folder / "Lines.csv").read_text(encoding="utf-8")
    (folder / "Lines.csv").write_text(lines.replace("2C_16", "zz"), encoding="utf-8")
    with pytest.raises(DssValueError, match="unknown linecode"):
        read_csv_feeder(folder)
    (folder / "Lines.csv").write_text(lines.replace(",50.0,", ",,"), encoding="utf-8")
    with pytest.raises(DssValueError, match="missing value"):
        read_csv_feeder(folder)
    (folder / "Lines.csv").write_text(lines, encoding="utf-8")
    (folder / "Load Profiles" / "Load_profile_2.csv").unlink()
    with pytest.raises(FileNotFoundError, match="Load_profile_2"):
        read_csv_feeder(folder)


def test_headerless_profile_and_minimal_tables(tmp_path: Path) -> None:
    """A profile without a ``mult`` header; no source/transformer/shapes."""
    folder = write_feeder(tmp_path)
    prof = folder / "Load Profiles" / "Load_profile_3.csv"
    prof.write_text("\n".join(["0.5"] * 10) + "\n", encoding="utf-8")
    f = read_csv_feeder(folder)
    assert f.shapes["shape_3"] == [0.5] * 10
    for name in ("Source.csv", "Transformer.csv", "LoadShapes.csv", "Buscoords.csv"):
        (folder / name).unlink()
    loads = (folder / "Loads.csv").read_text(encoding="utf-8")
    (folder / "Loads.csv").write_text(
        loads.replace("Shape_1", "").replace("Shape_2", "").replace("Shape_3", ""),
        encoding="utf-8",
    )
    f = read_csv_feeder(folder)
    assert f.source_kv == pytest.approx(11.0) and f.source_pu == pytest.approx(1.0)
    assert f.secondary_kv == pytest.approx(11.0)
    assert not f.shapes and not f.transformers and not f.buscoords
    assert "LoadShape" not in to_dss(f)
    (folder / "Loads.csv").write_text("# nothing\n", encoding="utf-8")
    assert not read_csv_feeder(folder).loads


def test_source_file_without_values(tmp_path: Path) -> None:
    folder = write_feeder(tmp_path)
    (folder / "Source.csv").write_text("[Source]\nVoltage=\npu=abc\n", encoding="utf-8")
    f = read_csv_feeder(folder)
    assert f.source_kv == pytest.approx(11.0) and f.source_pu == pytest.approx(1.0)


def test_main_reads_csv_feeder_dir(tmp_path: Path) -> None:
    import json  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    from opendss2gtopt.main import main  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    folder = write_feeder(tmp_path)
    out = tmp_path / "out"
    with pytest.raises(SystemExit) as ex:
        main(
            [
                str(folder),
                "-o",
                str(out),
                "--name",
                "fx",
                "--network-model",
                "lindistflow",
                "--phase-model",
                "per-phase",
            ]
        )
    assert ex.value.code == 0
    pl = json.loads((out / "fx.json").read_text(encoding="utf-8"))
    names = {b["name"] for b in pl["system"]["bus_array"]}
    assert {"3_a", "4_b", "sourcebus"} <= names
    with pytest.raises(SystemExit):
        main([str(folder), "-o", str(out), "--name", "fb"])
    pl = json.loads((out / "fb.json").read_text(encoding="utf-8"))
    assert "3" in {b["name"] for b in pl["system"]["bus_array"]}


def test_main_coupled_phase_model(tmp_path: Path) -> None:
    import json  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    from opendss2gtopt.main import main  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    folder = write_feeder(tmp_path)
    out = tmp_path / "out"
    base = [str(folder), "-o", str(out), "--network-model", "lindistflow"]
    with pytest.raises(SystemExit) as ex:
        main([*base, "--name", "fc", "--phase-model", "coupled"])
    assert ex.value.code == 0
    pl = json.loads((out / "fc.json").read_text(encoding="utf-8"))
    assert pl["options"]["model_options"]["ldf_phase_model"] == "coupled"
    assert any("ldf_mutual_lines" in ln for ln in pl["system"]["line_array"])
    with pytest.raises(SystemExit) as ex:
        main([*base, "--name", "fr", "--phase-model", "coupled", "--reduce-series"])
    assert ex.value.code == 2
