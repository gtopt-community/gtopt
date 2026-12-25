# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the TSO-DSO flexibility-region sweep (no gtopt binary)."""

from __future__ import annotations

import json
import math
import stat
import sys
from pathlib import Path
from typing import Any

import numpy as np
import pytest
import scipy.io

from mpdist2gtopt.matpower import MpBranch, MpBus, MpCase
from opendss2gtopt import bench_flex as bf


def _case() -> MpCase:
    buses = [MpBus(1, 3, 0.0, 0.0, 12.66, 1.0, 1.0)]
    buses += [MpBus(i, 1, 100.0, 60.0, 12.66, 1.1, 0.9) for i in (2, 3, 4)]
    branches = [
        MpBranch(1, 1, 2, 0.1, 0.05, True),
        MpBranch(2, 2, 3, 0.2, 0.1, True),
        MpBranch(3, 2, 4, 0.2, 0.1, True),
        MpBranch(4, 3, 4, 1.0, 1.0, False),  # a tie
    ]
    return MpCase("t4", 10.0, buses, branches)


def _mat(path: Path, layout: str) -> Path:
    hours = 24
    pload = np.zeros((hours, 4))
    pload[:, 1:] = 100e3 * (1.0 + np.arange(hours)[:, None] / 24.0)
    qload = 0.5 * pload
    sun = np.clip(np.sin(np.pi * (np.arange(hours) - 6) / 12.0), 0.0, None)
    if layout == "hashmap":
        data = {
            "Pload": pload,
            "Qload": qload,
            "Pgen_rated": np.array([[300000, 200000]], dtype=np.int32),
            "hashmap_pv": np.array([[3, 4]], dtype=np.uint8),
            "Pgen": np.column_stack([300e3 * sun, 200e3 * sun]),
        }
    else:
        pgen = np.zeros((hours, 4))
        pgen[:, 2] = 250e3 * sun
        data = {
            "Pload": pload,
            "Qload": qload,
            "Pmax": np.array([[0, 0, 250000, 0]], dtype=np.int32),
            "Pgen": pgen,
        }
    scipy.io.savemat(path, data)
    return path


@pytest.mark.parametrize("layout", ["hashmap", "per-bus"])
def test_read_mat(tmp_path: Path, layout: str) -> None:
    prof = bf.read_mat(_mat(tmp_path / "in.mat", layout))
    assert prof.nbus == 4 and prof.hours == 24
    assert prof.pload[0][1] == pytest.approx(0.1)
    if layout == "hashmap":
        assert [(b, s) for b, s, _ in prof.pv] == [(3, 0.3), (4, 0.2)]
    else:
        assert [(b, s) for b, s, _ in prof.pv] == [(3, 0.25)]
    assert max(prof.pv[0][2]) == pytest.approx(prof.pv[0][1])


def test_build_planning_direction_costs(tmp_path: Path) -> None:
    prof = bf.read_mat(_mat(tmp_path / "in.mat", "hashmap"))
    pl = bf.build_flex_planning(_case(), prof, theta=math.pi / 3)
    sysj = pl["system"]
    assert len(sysj["line_array"]) == 3  # tie dropped
    assert all("loss_envelope" in ln for ln in sysj["line_array"])
    gens = {g["name"]: g for g in sysj["generator_array"]}
    c, s = 0.5, math.sqrt(3.0) / 2.0
    ratio = math.tan(math.acos(bf.PF_Q))
    assert gens["tso_import"]["gcost"] == pytest.approx(-c * bf.K_USD + bf.EPS_USD)
    assert gens["tso_import"]["qmin"] == gens["tso_import"]["qmax"] == 0.0
    assert gens["tso_q_inj"]["gcost"] == pytest.approx(
        (-s * bf.K_USD + bf.EPS_USD) * ratio, rel=1e-6
    )
    assert gens["tso_q_abs"]["power_factor"] == -bf.PF_Q
    assert gens["pv1"]["s_rating_pu"] == 1.0 and gens["pv1"]["capacity"] == 0.3
    dem = {d["name"]: d for d in sysj["demand_array"]}
    assert dem["tso_export"]["sink_price"] == pytest.approx(-c * bf.K_USD - bf.EPS_USD)
    assert dem["d2"]["power_factor"] == pytest.approx(1.0 / math.sqrt(1.25))
    assert len(dem["d2"]["lmax"][0]) == 24
    prof_arr = sysj["generator_profile_array"]
    assert max(prof_arr[0]["profile"][0][0]) == pytest.approx(1.0)
    buses = {b["name"]: b for b in sysj["bus_array"]}
    assert buses["b1"]["reference_voltage"] == bf.SLACK_PU
    assert buses["b2"]["vmin_pu"] == bf.VBAND[0]
    mo = pl["options"]["model_options"]
    assert mo["scale_objective"] == 1000 and mo["network_model"] == "lindistflow"


def test_build_planning_options(tmp_path: Path) -> None:
    prof = bf.read_mat(_mat(tmp_path / "in.mat", "per-bus"))
    pl = bf.build_flex_planning(
        _case(), prof, theta=0.0, rating_mva=5.0, pv_q=False, vband=(0.9, 1.1)
    )
    ln = pl["system"]["line_array"][0]
    assert ln["tmax_ab"] == 5.0 and "loss_envelope" not in ln
    pv = next(g for g in pl["system"]["generator_array"] if g["name"] == "pv1")
    assert "s_rating_pu" not in pv
    prof.qload = [[0.0] * 4 for _ in range(24)]
    pl2 = bf.build_flex_planning(_case(), prof, theta=0.0)
    assert "power_factor" not in next(
        d for d in pl2["system"]["demand_array"] if d["name"] == "d2"
    )
    prof.nbus = 5
    with pytest.raises(ValueError, match="profiles have 5 buses"):
        bf.build_flex_planning(_case(), prof, theta=0.0)


def test_directions_hull_area() -> None:
    d = bf.directions(4)
    assert d == pytest.approx([0.0, math.pi / 2, math.pi, 3 * math.pi / 2])
    with pytest.raises(ValueError):
        bf.directions(2)
    sq = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0), (0.5, 0.5)]
    h = bf.hull(sq)
    assert len(h) == 4 and bf.area(h) == pytest.approx(1.0)
    assert bf.hull([(0.0, 0.0), (0.0, 0.0)]) == [(0.0, 0.0)]


_FAKE_GTOPT = r"""
import csv, json, math, sys
from pathlib import Path
case, out = Path(sys.argv[1]), Path(sys.argv[3])
pl = json.loads(case.read_text())
gens = {g["name"]: g for g in pl["system"]["generator_array"]}
nb = len(pl["simulation"]["block_array"])
exp_uid = max(d["uid"] for d in pl["system"]["demand_array"])
c = -(gens["tso_import"]["gcost"] - 0.01) / 10.0
ratio = math.tan(math.acos(0.001))
s = -(gens["tso_q_inj"]["gcost"] / ratio - 0.01) / 10.0
p = 2.0 * c  # a disc of radius 2 centred at 0
q = 2.0 * s
def write(cls, fld, rows):
    d = out / cls
    d.mkdir(parents=True, exist_ok=True)
    with (d / (fld + "_s0_p0.csv")).open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["scenario", "stage", "block", "uid", "value"])
        w.writerows(rows)
grows, drows = [], []
for b in range(1, nb + 1):
    grows.append([1, 1, b, 1, max(p, 0.0)])
    drows.append([1, 1, b, exp_uid, max(-p, 0.0)])
    grows.append([1, 1, b, 2, max(q, 0.0) / ratio])
    grows.append([1, 1, b, 3, max(-q, 0.0) / ratio])
write("Generator", "generation_sol", grows)
write("Demand", "load_sol", drows)
"""


def _fake_gtopt(tmp_path: Path, fail: bool = False) -> str:
    exe = tmp_path / "gtopt"
    body = "import sys\nsys.exit(3)\n" if fail else _FAKE_GTOPT
    exe.write_text(f"#!{sys.executable}\n{body}", encoding="utf-8")
    exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
    return str(exe)


def test_sweep_with_fake_gtopt(tmp_path: Path) -> None:
    prof = bf.read_mat(_mat(tmp_path / "in.mat", "hashmap"))
    rows = bf.sweep(
        _case(), prof, tmp_path / "work", gtopt=_fake_gtopt(tmp_path), n_dirs=8
    )
    assert len(rows) == 24
    r = rows[0]
    ratio = math.tan(math.acos(bf.PF_Q))
    assert r["p_max_mw"] == pytest.approx(2.0 + 0.0, abs=1e-6)
    assert r["p_min_mw"] == pytest.approx(-2.0, abs=1e-6)
    assert r["q_max_mvar"] == pytest.approx(2.0, abs=1e-6)
    assert r["q_min_mvar"] == pytest.approx(-2.0, abs=1e-6)
    # the reactive devices' active power (Q / R) is real exchange
    assert r["p_max_mw"] - 2.0 < 4.0 / ratio + 1e-9
    assert r["area_mw_mvar"] == pytest.approx(
        8.0 * math.sqrt(2.0), rel=1e-3
    )  # octagon, r = 2
    with pytest.raises(RuntimeError, match="gtopt failed"):
        bf.sweep(
            _case(),
            prof,
            tmp_path / "w2",
            gtopt=_fake_gtopt(tmp_path, fail=True),
            n_dirs=3,
        )


def test_interface_points_empty(tmp_path: Path) -> None:
    assert bf.interface_points(tmp_path, 2, 9) == [(0.0, 0.0), (0.0, 0.0)]


def test_main(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    mat = _mat(tmp_path / "in.mat", "hashmap")
    info = tmp_path / "info.json"
    assert bf.main(["info", "--mat", str(mat), "--buses", "33", "-o", str(info)]) == 0
    data: dict[str, Any] = json.loads(info.read_text(encoding="utf-8"))
    assert data["pv_units"] == 2 and data["pv_rated_mw"] == pytest.approx(0.5)
    monkeypatch.setattr(bf, "_load_case", lambda n, cache: _case())
    out = tmp_path / "one.json"
    assert (
        bf.main(
            [
                "build",
                "--mat",
                str(mat),
                "--buses",
                "33",
                "-o",
                str(out),
                "--theta-deg",
                "90",
            ]
        )
        == 0
    )
    pl = json.loads(out.read_text(encoding="utf-8"))
    assert pl["system"]["generator_array"][0]["gcost"] == pytest.approx(
        bf.EPS_USD, abs=1e-9
    )
    work = tmp_path / "sweep"
    args = [
        "sweep",
        "--mat",
        str(mat),
        "--buses",
        "33",
        "-o",
        str(work),
        "--directions",
        "4",
    ]
    assert bf.main([*args, "--gtopt", _fake_gtopt(tmp_path)]) == 0
    assert (
        len(json.loads((work / "flex_region.json").read_text(encoding="utf-8"))) == 24
    )
    assert (
        bf.main(
            [
                "build",
                "--mat",
                str(tmp_path / "missing.mat"),
                "--buses",
                "33",
                "-o",
                str(out),
            ]
        )
        == 1
    )


def test_load_case_no_network(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="no public network"):
        bf._load_case(44, tmp_path)  # pylint: disable=protected-access
