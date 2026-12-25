# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the IEEE European LV validation builder (no gtopt, no OpenDSS)."""

from __future__ import annotations

import csv
import json
import math
import sys
import types
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import bench_eulv as be
from opendss2gtopt.csv_feeder import read_csv_feeder
from opendss2gtopt.tests.eulv_fixture import shape_values, write_feeder


def test_windows() -> None:
    assert be.windows(None, None) == [be.Window(m, 1) for m in be.REFERENCE_MINUTES]
    assert be.windows([5, 10], None) == [be.Window(5, 1), be.Window(10, 1)]
    hourly = be.windows(None, 60)
    assert len(hourly) == 24 and hourly[1] == be.Window(61, 60)
    with pytest.raises(ValueError, match="divide"):
        be.windows(None, 7)
    with pytest.raises(ValueError, match="outside"):
        be.windows([0], None)


@pytest.mark.parametrize("model", ["per-phase", "balanced", "coupled"])
def test_build_case(tmp_path: Path, model: str) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    blocks = be.windows([1, 721], None)
    pl = be.build_case(f, name="fx", phase_model=model, blocks=blocks)
    sim = pl["simulation"]
    assert len(sim["block_array"]) == 2
    assert sim["block_array"][0]["duration"] == pytest.approx(1.0 / 60.0)
    assert sim["stage_array"][0]["count_block"] == 2
    mo = pl["options"]["model_options"]
    assert mo["network_model"] == "lindistflow"
    assert mo["scale_objective"] == 1000
    assert mo["ldf_ac_check"] == "report"
    dem = {d["name"].upper(): d for d in pl["system"]["demand_array"]}
    # LOAD1: useactual kW shape -> lmax = shape kW / 1000 at the minute
    assert dem["LOAD1"]["lmax"][0][0] == pytest.approx(shape_values(1)[0] / 1000.0)
    assert dem["LOAD1"]["lmax"][0][1] == pytest.approx(shape_values(1)[720] / 1000.0)
    # LOAD3: 5 kW x per-unit shape
    assert dem["LOAD3"]["lmax"][0] == pytest.approx([0.0025, 0.005])
    names = {b["name"] for b in pl["system"]["bus_array"]}
    split = model != "balanced"
    assert ("3_a" in names) == split
    assert dem["LOAD1"]["bus"] == ("3_a" if split else "3")
    assert (mo.get("ldf_phase_model") == "coupled") == (model == "coupled")
    coupled = [ln for ln in pl["system"]["line_array"] if "ldf_mutual_lines" in ln]
    assert bool(coupled) == (model == "coupled")


def test_build_case_hourly_means_and_options(tmp_path: Path) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    pl = be.build_case(f, name="fx", blocks=be.windows(None, 720), ac_check=False)
    dem = {d["name"].upper(): d for d in pl["system"]["demand_array"]}
    vals = shape_values(1)
    assert dem["LOAD1"]["lmax"][0][1] == pytest.approx(sum(vals[720:]) / 720 / 1000.0)
    assert "ldf_ac_check" not in pl["options"]["model_options"]
    assert pl["simulation"]["block_array"][0]["duration"] == pytest.approx(12.0)
    with pytest.raises(ValueError, match="unknown phase model"):
        be.feeder_network(f, phase_model="bogus")


def test_build_case_constant_load_and_export_sink(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    for ld in f.loads:
        ld.shape = ""
    real = be.build_planning

    def with_sink(net: Any, **kw: Any) -> dict[str, Any]:
        return real(net, export_sink=True, **kw)

    monkeypatch.setattr(be, "build_planning", with_sink)
    pl = be.build_case(f, name="fx", blocks=be.windows([1, 2, 3], None))
    dem = {d["name"].upper(): d for d in pl["system"]["demand_array"]}
    assert dem["LOAD3"]["lmax"][0] == pytest.approx([0.005] * 3)
    assert len(dem["SOURCE_EXPORT"]["lmax"][0]) == 3


class _FakeDss:
    """Minimal ``opendssdirect`` stand-in: V = 1.05 - 0.01 kW at the node."""

    def __init__(self, converged: bool = True) -> None:
        self.kw: dict[str, float] = {}
        self.bus = ""
        self.cmds: list[str] = []
        self.loads: dict[str, tuple[str, int]] = {}
        self.Text = types.SimpleNamespace(Command=self._cmd)
        self.Solution = types.SimpleNamespace(Converged=lambda: converged)
        self.Circuit = types.SimpleNamespace(SetActiveBus=self._set_bus)
        self.Bus = types.SimpleNamespace(Nodes=lambda: [1, 2, 3], puVmagAngle=self._v)

    def _cmd(self, cmd: str) -> None:
        self.cmds.append(cmd)
        if cmd.startswith("Load.") and ".kW=" in cmd:
            name, val = cmd[5:].split(".kW=")
            self.kw[name.upper()] = float(val)

    def _set_bus(self, bus: str) -> None:
        self.bus = bus

    def _v(self) -> list[float]:
        out = []
        for node in (1, 2, 3):
            kw = sum(
                v for n, v in self.kw.items() if self.loads.get(n) == (self.bus, node)
            )
            out += [1.05 - 0.01 * kw, 0.0]
        return out


def _fake(monkeypatch: pytest.MonkeyPatch, f: Any, converged: bool = True) -> _FakeDss:
    fake = _FakeDss(converged)
    fake.loads = {ld.name.upper(): (ld.bus, ld.node or 1) for ld in f.loads}
    monkeypatch.setitem(sys.modules, "opendssdirect", fake)  # type: ignore[arg-type]
    return fake


def test_reference_with_fake_engine(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    fake = _fake(monkeypatch, f)
    rows = be.reference(f, be.windows([1], None))
    assert len(rows) == 3
    r1 = next(r for r in rows if r["load"] == "LOAD1")
    assert r1["v_pu"] == pytest.approx(1.05 - 0.01 * shape_values(1)[0], abs=1e-6)
    assert any(c.startswith("New Circuit") for c in fake.cmds)
    assert "Solve" in fake.cmds
    f.loads[0].shape = ""
    assert len(be.reference(f, be.windows([1], None))) == 3
    _fake(monkeypatch, f, converged=False)
    with pytest.raises(RuntimeError, match="did not converge"):
        be.reference(f, be.windows([1], None))


def test_reference_without_opendss(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    monkeypatch.setitem(sys.modules, "opendssdirect", None)  # type: ignore[arg-type]
    with pytest.raises(RuntimeError, match="opendssdirect"):
        be.reference(f, be.windows([1], None))
    assert (
        be.main(
            [
                "reference",
                "-i",
                str(f.name and tmp_path / "feeder"),
                "-o",
                str(tmp_path / "r.csv"),
            ]
        )
        == 1
    )


def _write_stream(
    out: Path, cls: str, fld: str, rows: list[tuple[int, int, float]]
) -> None:
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    with (d / f"{fld}_s0_p0.csv").open("w", encoding="utf-8", newline="") as fh:
        wr = csv.writer(fh)
        wr.writerow(["scenario", "stage", "block", "uid", "value"])
        for b, u, v in rows:
            wr.writerow([1, 1, b, u, v])


def _fake_solution(pl: dict[str, Any], out: Path, v: float, vac: float | None) -> None:
    nb = len(pl["simulation"]["block_array"])
    uids = [int(b["uid"]) for b in pl["system"]["bus_array"]]
    _write_stream(
        out, "Bus", "vsq_sol", [(b, u, v * v) for b in range(1, nb + 1) for u in uids]
    )
    if vac is not None:
        _write_stream(
            out, "Bus", "vac_sol", [(b, u, vac) for b in range(1, nb + 1) for u in uids]
        )


@pytest.mark.parametrize("model", ["per-phase", "balanced"])
def test_compare_against_reference(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, model: str
) -> None:
    f = read_csv_feeder(write_feeder(tmp_path))
    blocks = be.windows([1, 600], None)
    _fake(monkeypatch, f)
    ref_rows = be.reference(f, blocks)
    ref_csv = tmp_path / "ref.csv"
    be.write_rows(ref_csv, ref_rows, be.REF_FIELDS)
    ref = be.read_rows(ref_csv)
    pl = be.build_case(f, name="fx", phase_model=model, blocks=blocks)
    out = tmp_path / "out"
    _fake_solution(pl, out, 1.04, 1.03)
    s = be.compare(pl, out, ref)
    assert s["per_phase"] == (model == "per-phase")
    assert len(s["blocks"]) == 2
    worst = max(abs(1.04 - float(r["v_pu"])) for r in ref if r["block"] == "1")
    assert s["blocks"][0]["ldf_max_abs"] == pytest.approx(worst, abs=1e-6)
    assert s["blocks"][0]["ref_vmin"] <= s["blocks"][0]["ref_vmax"]
    # no AC check written -> NaN statistics, still a summary
    out2 = tmp_path / "out2"
    _fake_solution(pl, out2, 1.04, None)
    s2 = be.compare(pl, out2, ref)
    assert math.isnan(s2["blocks"][0]["ac_max_abs"])
    # a missing load in the gtopt case is skipped
    s3 = be.compare(pl, out, [*ref, {**ref[0], "load": "NOPE"}])
    assert len(s3["blocks"]) == 2
    assert be.gtopt_voltages(pl, tmp_path / "empty")[0]["v_ldf"] != 1.0
    if model == "per-phase":
        bad = [{**r, "node": "2"} if r["load"] == "LOAD1" else r for r in ref]
        with pytest.raises(ValueError, match="reference node"):
            be.compare(pl, out, bad)


def test_compare_references() -> None:
    a = [
        {"block": "1", "load": "L1", "v_pu": "1.0"},
        {"block": "1", "load": "L2", "v_pu": "0.98"},
    ]
    b = [
        {"block": "1", "load": "L1", "v_pu": "1.001"},
        {"block": "1", "load": "L2", "v_pu": "0.975"},
    ]
    s = be.compare_references(a, b + [{"block": "2", "load": "L9", "v_pu": "1"}])
    assert s["max_abs_dv"]["1"] == pytest.approx(0.005)
    assert be.compare_references(a + [{"block": "3", "load": "L7", "v_pu": "1"}], b)[
        "max_abs_dv"
    ].keys() == {"1"}


def test_main_cli(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    folder = write_feeder(tmp_path)
    out_dir = tmp_path / "case"
    assert (
        be.main(
            [
                "build",
                "-i",
                str(folder),
                "-o",
                str(out_dir),
                "--name",
                "fx",
                "--minutes",
                "1,566",
            ]
        )
        == 0
    )
    pl = json.loads((out_dir / "fx.json").read_text(encoding="utf-8"))
    assert len(pl["simulation"]["block_array"]) == 2
    assert be.main(["build", "-i", str(tmp_path / "nope"), "-o", str(out_dir)]) == 1
    f = read_csv_feeder(folder)
    _fake(monkeypatch, f)
    ref = tmp_path / "ref.csv"
    assert (
        be.main(["reference", "-i", str(folder), "--minutes", "1,566", "-o", str(ref)])
        == 0
    )
    assert be.main(["compare", "--reference", str(ref)]) == 2
    assert (
        be.main(
            [
                "compare",
                "--reference",
                str(ref),
                "--other",
                str(ref),
                "--json",
                str(tmp_path / "s.json"),
            ]
        )
        == 0
    )
    assert (
        json.loads((tmp_path / "s.json").read_text(encoding="utf-8"))["max_abs_dv"]["1"]
        == 0.0
    )
    out = tmp_path / "out"
    _fake_solution(pl, out, 1.0, 1.0)
    assert (
        be.main(
            [
                "compare",
                "--reference",
                str(ref),
                "--case",
                str(out_dir / "fx.json"),
                "--out",
                str(out),
            ]
        )
        == 0
    )
