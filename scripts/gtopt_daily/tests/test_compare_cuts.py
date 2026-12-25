# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cut reading, FCF evaluation and water values from cut gradients."""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_daily.compare import (
    Cut,
    fcf_value,
    find_cut_files,
    linear_boundary,
    read_cuts,
)

R1 = ("Reservoir", "efin", 1)
R2 = ("Reservoir", "efin", 2)
A = ("Sddp", "alpha", 0)


def _write_cuts(path: Path, rows: list[dict[str, object]]) -> None:
    coeff_t = pa.list_(
        pa.struct(
            [
                ("cls", pa.string()),
                ("var", pa.string()),
                ("uid", pa.int32()),
                ("val", pa.float64()),
            ]
        )
    )
    table = pa.table(
        {
            "type": pa.array([r["type"] for r in rows], pa.int8()),
            "phase": pa.array([r["phase"] for r in rows], pa.int32()),
            "scene": pa.array([r["scene"] for r in rows], pa.int32()),
            "iteration": pa.array([1] * len(rows), pa.int32()),
            "extra": pa.array([0] * len(rows), pa.int32()),
            "rhs": pa.array([r["rhs"] for r in rows], pa.float64()),
            "coeffs": pa.array([r["coeffs"] for r in rows], coeff_t),
        }
    )
    pq.write_table(table, path)


def _c(cls: str, var: str, uid: int, val: float) -> dict[str, object]:
    return {"cls": cls, "var": var, "uid": uid, "val": val}


def test_read_cuts_and_fcf(tmp_path: Path) -> None:
    p = tmp_path / "cuts" / "sddp_cuts_0.parquet"
    p.parent.mkdir()
    _write_cuts(
        p,
        [
            {
                "type": 0,
                "phase": 0,
                "scene": 0,
                "rhs": 1000.0,
                "coeffs": [
                    _c("Reservoir", "efin", 1, 2.0),
                    _c("Sddp", "alpha", 0, 1.0),
                ],
            },
            {
                "type": 0,
                "phase": 0,
                "scene": 0,
                "rhs": 400.0,
                "coeffs": [
                    _c("Reservoir", "efin", 1, 0.5),
                    _c("Sddp", "alpha", 0, 1.0),
                ],
            },
            {
                "type": 1,
                "phase": 0,
                "scene": 0,
                "rhs": 9.0,
                "coeffs": [_c("Reservoir", "efin", 1, 1.0)],
            },
        ],
    )
    assert find_cut_files(tmp_path) == [p]
    cuts = read_cuts([p])
    assert len(cuts) == 2 and cuts[0].alpha == {A: 1.0}
    # v = 100: cut1 = 800, cut2 = 350 -> steep cut active, water value 2
    val, grad, n = fcf_value(cuts, {R1: 100.0})
    assert (val, grad, n) == (pytest.approx(800.0), {R1: 2.0}, 1)
    # v = 500: cut1 = 0, cut2 = 150 -> flat cut, water value 0.5
    val, grad, _ = fcf_value(cuts, {R1: 500.0})
    assert val == pytest.approx(150.0) and grad == {R1: 0.5}


def test_multicut_groups_add_up() -> None:
    a1, a2 = ("Sddp", "alpha", 1), ("Sddp", "alpha", 2)
    cuts = [
        Cut(0, 0, 100.0, {R1: 1.0}, {a1: 1.0}),
        Cut(0, 0, 50.0, {R2: 1.0}, {a2: 2.0}),
    ]
    val, grad, n = fcf_value(cuts, {R1: 10.0, R2: 10.0})
    assert n == 2
    assert val == pytest.approx(90.0 + 20.0)
    assert grad == {R1: 1.0, R2: 0.5}
    with pytest.raises(ValueError, match="alpha columns"):
        fcf_value([Cut(0, 0, 1.0, {}, {a1: 1.0, a2: 1.0})], {})


def test_linear_boundary(tmp_path: Path) -> None:
    p = tmp_path / "b.csv"
    p.write_text('"scene","rhs","L_Maule","ELTORO"\n0,341.5,-8.5,-5.25\n')
    rhs, rho = linear_boundary(p)
    assert rhs == 341.5 and rho == {"L_Maule": -8.5, "ELTORO": -5.25}
    p.write_text("scene,rhs\n")
    with pytest.raises(ValueError):
        linear_boundary(p)


def test_linear_boundary_committed_zst(tmp_path: Path) -> None:
    """``boundary_cuts.csv`` named, ``boundary_cuts.csv.zst`` committed
    ."""
    from gtopt_shared.committed_csv import (  # pylint: disable=import-outside-toplevel
        zstd_compress,
    )

    (tmp_path / "boundary_cuts.csv.zst").write_bytes(
        zstd_compress(b"scene,rhs,L_Maule\n0,10.0,-2.0\n")
    )
    rhs, rho = linear_boundary(tmp_path / "boundary_cuts.csv")
    assert rhs == 10.0 and rho == {"L_Maule": -2.0}


def _write_long(path: Path, rows: dict[str, list[object]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(pa.table(rows), path)


@pytest.mark.parametrize(("phase0_stages", "last"), [("week", 1), ("day", 7)])
def test_compare_end_to_end_on_fake_runs(
    tmp_path: Path, phase0_stages: str, last: int
) -> None:
    import json  # pylint: disable=import-outside-toplevel
    from datetime import date  # pylint: disable=import-outside-toplevel

    from gtopt_daily.builder import (  # pylint: disable=import-outside-toplevel
        BuildOptions,
        build_case,
    )
    from gtopt_daily.calendar import (  # pylint: disable=import-outside-toplevel
        LayoutOptions,
    )
    from gtopt_daily.compare import compare  # pylint: disable=import-outside-toplevel
    from gtopt_daily.tests.synth import (  # pylint: disable=import-outside-toplevel
        write_base,
        write_pcp,
    )

    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", date(2026, 1, 5))
    daily = tmp_path / "daily"
    build_case(
        tmp_path / "base",
        daily,
        date(2026, 1, 5),
        tmp_path / "pcp",
        BuildOptions(layout=LayoutOptions(phase0_stages=phase0_stages)),
    )
    # consistent run: end of phase 0 (stage *last*) volume 500 hm3 in both
    # scenes; the next stage (phase 1) is a decoy
    res = tmp_path / "res"
    _write_long(
        res / "Reservoir" / "efin_sol.parquet",
        {
            "scene": [1, 2, 1],
            "stage": [last, last, last + 1],
            "uid": [1, 1, 1],
            "value": [500.0, 500.0, 9.0],
        },
    )
    _write_long(
        res / "FutureCost" / "alpha_sol.parquet",
        {
            "scene": [1, 2],
            "phase": [1, 1],
            "stage": [last, last],
            "uid": [1, 1],
            "value": [750.0, 750.0],
        },
    )
    (res / "solution.csv").write_text(
        "scene,phase,obj_value\n1,1,1750.0\n2,1,1750.0\n1,2,5.0\n"
    )
    (res / "cuts").mkdir()
    rows = []
    for scene in (1, 2):
        rows.append(
            {
                "type": 0,
                "phase": 1,
                "scene": scene,
                "rhs": 1000.0,
                "coeffs": [
                    _c("Reservoir", "efin", 1, 0.5),
                    _c("Sddp", "alpha", 0, 1.0),
                ],
            }
        )
        rows.append(
            {
                "type": 0,
                "phase": 2,
                "scene": scene,
                "rhs": 1.0,
                "coeffs": [
                    _c("Reservoir", "efin", 1, 9.0),
                    _c("Sddp", "alpha", 0, 1.0),
                ],
            }
        )
    _write_cuts(res / "cuts" / "sddp_cuts.parquet", rows)
    # operator run: PCP model, reservoir RSV in m3/s-day units, linear boundary
    op_case = tmp_path / "op"
    op_case.mkdir()
    pcp = json.loads((tmp_path / "pcp" / "pcp.json").read_text())
    (op_case / "op.json").write_text(json.dumps(pcp))
    (op_case / "boundary_cuts.csv").write_text("scene,rhs,RSV\n0,100.0,-0.01\n")
    op_res = tmp_path / "op_res"
    # 6000 m3/s-day = 518.4 hm3
    _write_long(
        op_res / "Reservoir" / "efin_sol.parquet",
        {"scene": [1], "stage": [1], "uid": [1], "value": [6000.0]},
    )
    (op_res / "solution.csv").write_text("scene,phase,obj_value\n1,1,1200.0\n")
    rep = compare(daily, res, op_case, op_res)
    row = rep["reservoirs"][0]
    assert len(rep["reservoirs"]) == 1
    assert row["reservoir"] == "rsv"
    assert row["v_end_consistent_hm3"] == pytest.approx(500.0)
    assert row["v_end_operator_hm3"] == pytest.approx(518.4)
    assert row["water_value_consistent_usd_hm3"] == pytest.approx(0.5)
    assert row["water_value_operator_usd_hm3"] == pytest.approx(0.01 / 0.0864)
    c = rep["costs_usd"]
    assert c["consistent_week_cost"] == pytest.approx(1000.0)
    assert c["consistent_fcf_at_own_end"] == pytest.approx(750.0)
    assert c["operator_terminal_value_scalar"] == pytest.approx(100.0 - 60.0)
    assert c["operator_week_cost"] == pytest.approx(1160.0)
    assert c["operator_fcf_at_end"] == pytest.approx(1000.0 - 0.5 * 518.4)
    assert rep["phase0_cuts"] == 2
    assert row["v_end_published_pcp_hm3"] is None
    rep_pub = compare(daily, res, op_case, op_res, {"RSV": 6100.0})
    assert rep_pub["reservoirs"][0]["v_end_published_pcp_hm3"] == pytest.approx(527.04)
    # CLI with a stubbed RES reader
    import gtopt_daily.compare as cmp  # pylint: disable=import-outside-toplevel
    from gtopt_daily.main import main  # pylint: disable=import-outside-toplevel

    orig = cmp.published_end_volumes
    cmp.published_end_volumes = lambda _p: {"RSV": 6100.0}  # type: ignore[assignment]
    try:
        out_json = tmp_path / "cmp.json"
        argv = ["compare", "--daily-case", str(daily), "--daily-results", str(res)]
        argv += ["--pcp-case", str(op_case), "--pcp-results", str(op_res)]
        argv += ["--pcp-solution", str(tmp_path / "x.accdb"), "-o", str(out_json)]
        assert main(argv) == 0
    finally:
        cmp.published_end_volumes = orig  # type: ignore[assignment]
    assert json.loads(out_json.read_text())["reservoirs"][0]["v_end_published_pcp_hm3"]
    # no cuts on the end of phase 0 -> error
    _write_cuts(res / "cuts" / "sddp_cuts.parquet", rows[1:2])
    with pytest.raises(ValueError, match="phase 0"):
        compare(daily, res, op_case, op_res)
    (res / "Reservoir" / "efin_sol.parquet").unlink()
    with pytest.raises(FileNotFoundError):
        compare(daily, res, op_case, op_res)


def test_find_cut_files_snapshots(tmp_path: Path) -> None:
    d = tmp_path / "cuts"
    d.mkdir()
    for k in (2, 10, 9):
        (d / f"sddp_cuts_{k}.parquet").write_bytes(b"")
    (d / "sddp_cuts_x.parquet").write_bytes(b"")
    assert find_cut_files(tmp_path) == [d / "sddp_cuts_10.parquet"]


def test_published_end_volumes_reads_last_period(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    import pandas as pd  # pylint: disable=import-outside-toplevel
    from cen2gtopt import pcp_solution  # pylint: disable=import-outside-toplevel

    from gtopt_daily.compare import published_end_volumes  # pylint: disable=import-outside-toplevel

    df = pd.DataFrame(
        {
            "object_name": ["A", "A", "B"],
            "datetime": pd.to_datetime(
                ["2026-11-09 22:00", "2026-11-09 23:00", "2026-11-09 23:00"]
            ),
            "value": [1.0, 2.0, 3.0],
        }
    )
    monkeypatch.setattr(pcp_solution, "extract_property", lambda *a, **k: df)
    assert published_end_volumes(Path("x.accdb")) == {"A": 2.0, "B": 3.0}
