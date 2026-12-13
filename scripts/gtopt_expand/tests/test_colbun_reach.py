# -*- coding: utf-8 -*-

"""Colbún 422.3 m reachability (A25 §6 safety net under hard_first).

``maule_ahorro_cota_colbun_1oct`` is hard under ``rules_mode =
hard_first``; where a hydrology cannot reach V(422.3 m) for ANY
decision, its (scenario, end-of-September) row is relaxed to the
hydrological upper bound — never priced.  Synthetic data only.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

import pytest

from gtopt_expand import colbun_reach as cr
from gtopt_expand.maule_agreement import MauleAgreement
from gtopt_expand.tests import test_maule_savings as msav

LAM = 0.0036
V4223 = 950.0  # synthetic V(422.3 m) of the msav fixtures [hm3]
# Sep deposit credit of the fixture: 0.98 x 60 m3/s x 720 h x 0.0036
SEP_CREDIT = 0.98 * 60.0 * 720.0 * LAM


# ------------------------------------------------------------ recursion


class TestRecursion:
    """:func:`colbun_volume_ub` respects emax, seepage and releases."""

    def test_plain_accumulation(self):
        ub = cr.colbun_volume_ub(eini=100.0, inflow=[10.0, 20.0], hours=[100.0, 200.0])
        assert ub == pytest.approx([100.0 + 3.6, 100.0 + 3.6 + 14.4])

    def test_emax_clamps_each_stage(self):
        ub = cr.colbun_volume_ub(
            eini=100.0,
            inflow=[100.0, 0.0, 100.0],
            hours=[1000.0] * 3,
            emax=[300.0, 250.0, None],
        )
        # 100 + 360 -> 300; 300 -> 250 (lower emax); 250 + 360 unbounded
        assert ub == pytest.approx([300.0, 250.0, 610.0])

    def test_short_emax_leaves_later_stages_unbounded(self):
        ub = cr.colbun_volume_ub(
            eini=0.0, inflow=[100.0, 100.0], hours=[1000.0] * 2, emax=[200.0]
        )
        assert ub == pytest.approx([200.0, 560.0])

    def test_constant_seepage(self):
        segs = [{"volume": 0.0, "slope": 0.0, "constant": 5.0}]
        ub = cr.colbun_volume_ub(eini=500.0, inflow=[0.0], hours=[1000.0], seepage=segs)
        assert ub == pytest.approx([500.0 - 5.0 * 1000.0 * LAM])

    def test_seepage_curve_follows_the_segments(self):
        # zero below 600 hm3, 0.01 * V above: one sub-step evaluates the
        # curve at the start volume
        segs = [
            {"volume": 0.0, "slope": 0.0, "constant": 0.0},
            {"volume": 600.0, "slope": 0.01, "constant": 0.0},
        ]
        low = cr.colbun_volume_ub(
            eini=500.0, inflow=[0.0], hours=[720.0], seepage=segs, substeps=1
        )
        assert low == pytest.approx([500.0])  # below the breakpoint
        high = cr.colbun_volume_ub(
            eini=1000.0, inflow=[0.0], hours=[720.0], seepage=segs, substeps=1
        )
        assert high == pytest.approx([1000.0 - 10.0 * 720.0 * LAM])
        # more sub-steps: the seepage falls with the volume (higher bound)
        fine = cr.colbun_volume_ub(
            eini=1000.0, inflow=[0.0], hours=[720.0], seepage=segs, substeps=8
        )
        assert high[0] < fine[0] < 1000.0

    def test_seepage_at_the_lowest_volume_of_the_substep(self):
        # falling volume: the curve is read at the end of the sub-step
        # (never over-counted, so the bound stays a bound)
        segs = [{"volume": 0.0, "slope": 0.01, "constant": 0.0}]
        ub = cr.colbun_volume_ub(
            eini=1000.0,
            inflow=[0.0],
            hours=[720.0],
            seepage=segs,
            mandatory=[100.0],
            substeps=1,
        )
        out = 100.0 * 720.0 * LAM
        assert ub == pytest.approx([1000.0 - out - 0.01 * (1000.0 - out) * 720 * LAM])

    def test_mandatory_release(self):
        ub = cr.colbun_volume_ub(
            eini=500.0,
            inflow=[50.0, 50.0],
            hours=[1000.0, 1000.0],
            mandatory=[20.0],
        )
        assert ub == pytest.approx([500.0 + 30 * 3.6, 500.0 + 30 * 3.6 + 50 * 3.6])

    def test_never_negative(self):
        ub = cr.colbun_volume_ub(
            eini=10.0, inflow=[0.0], hours=[1000.0], mandatory=[100.0]
        )
        assert ub == [0.0]

    def test_upstream_storage(self):
        # upstream holds 200 of 300 hm3 of room: Colbún may receive it
        ub = cr.colbun_volume_ub(
            eini=100.0,
            inflow=[0.0, 100.0],
            hours=[1000.0, 1000.0],
            emax=[1000.0, 1000.0],
            upstream_capacity=300.0,
            upstream_initial=200.0,
        )
        assert ub[0] == pytest.approx(300.0)
        # 300 + 360 = 660 < 1000 + 300
        assert ub[1] == pytest.approx(660.0)
        # the upstream room keeps what Colbún's emax would spill
        spill = cr.colbun_volume_ub(
            eini=900.0,
            inflow=[100.0, 0.0],
            hours=[1000.0, 1000.0],
            emax=[1000.0, 1000.0],
            mandatory=[0.0, 50.0],
            upstream_capacity=300.0,
        )
        # W: 900 + 360 = 1260 (<= 1300); then 1260 - 180 = 1080
        assert spill == pytest.approx([1000.0, 1000.0])
        plain = cr.colbun_volume_ub(
            eini=900.0,
            inflow=[100.0, 0.0],
            hours=[1000.0, 1000.0],
            emax=[1000.0, 1000.0],
            mandatory=[0.0, 50.0],
        )
        assert plain == pytest.approx([1000.0, 820.0])

    def test_upstream_initial_capped_by_its_room(self):
        ub = cr.colbun_volume_ub(
            eini=0.0,
            inflow=[0.0],
            hours=[1.0],
            upstream_capacity=50.0,
            upstream_initial=80.0,
        )
        assert ub == pytest.approx([50.0])

    def test_durations_required(self):
        with pytest.raises(ValueError, match="duration"):
            cr.colbun_volume_ub(eini=0.0, inflow=[1.0, 1.0], hours=[1.0])

    def test_helpers(self):
        assert cr.seepage_flow([], 100.0) == 0.0
        assert cr.floor_resolution(1.23456) == pytest.approx(1.234)
        assert cr.floor_resolution(2.0) == pytest.approx(2.0)
        assert cr.reachable_rhs(915.0, 1000.0, 50.0) == (915.0, pytest.approx(950.0))
        rhs, net = cr.reachable_rhs(915.0, 800.0005, 0.0)
        assert rhs == net == pytest.approx(800.0)


# ------------------------------------------------------------ emission


_DRY = 1.0  # m3/s: the dry synthetic hydrology
_WET = 100.0


def _reach(*rows: list[float], **extra: Any) -> dict[str, Any]:
    out: dict[str, Any] = {
        "scenarios": [k + 1 for k in range(len(rows))],
        "hydrologies": [10 + k for k in range(len(rows))],
        "inflow": [list(r) for r in rows],
    }
    out.update(extra)
    return out


def _run(
    tmp_path: Path,
    months: list[int] | None = None,
    mode: str = "hard_first",
    savings: dict[str, Any] | None = None,
    **extra: Any,
):
    agr = MauleAgreement(
        msav._maule_cfg(  # pylint: disable=protected-access
            msav._agreements(**(savings or {})),  # pylint: disable=protected-access
            rules_mode=mode,
            **extra,
        ),
        stage_parser=msav._stages(months),  # pylint: disable=protected-access
    )
    out = agr.to_json_dict(output_dir=tmp_path)
    pampl = (tmp_path / out["user_constraint_file"]).read_text("utf-8")
    return agr, out, pampl


def _rows(pampl: str) -> list[str]:
    lines = pampl.splitlines()
    return [
        ln + "\n" + lines[k + 1]
        for k, ln in enumerate(lines)
        if ln.startswith("constraint maule_ahorro_cota_colbun_1oct")
    ]


def _level(agr: MauleAgreement, action: str) -> list[dict[str, Any]]:
    return [
        r
        for r in agr.rules_report
        if r["kind"] == "maule_colbun_422_3" and r["action"] == action
    ]


class TestEmission:
    def test_reachable_everywhere_is_byte_identical(self, tmp_path):
        base_agr, base_out, base = _run(tmp_path / "base", colbun_eini=900.0)
        agr, out, pampl = _run(
            tmp_path / "reach",
            colbun_eini=900.0,
            colbun_reach=_reach([_WET] * 12, [_WET] * 12),
        )
        assert pampl == base
        assert out == base_out
        assert agr.rules_report == base_agr.rules_report
        assert len(_rows(pampl)) == 1
        assert "for(stage in {6})" in _rows(pampl)[0]

    def test_dry_hydrology_relaxed(self, tmp_path):
        agr, _, pampl = _run(
            tmp_path,
            colbun_eini=600.0,
            colbun_reach=_reach([_WET] * 12, [_DRY] * 12, [_WET] * 12),
        )
        rows = _rows(pampl)
        assert len(rows) == 2
        assert "penalty" not in "".join(rows)
        keep, relaxed = rows
        assert keep.startswith("constraint maule_ahorro_cota_colbun_1oct_1 ")
        assert f">= {V4223}, for(scenario in {{1, 3}}, stage in {{6}});" in keep
        assert relaxed.startswith("constraint maule_ahorro_cota_colbun_1oct_2 ")
        assert "for(scenario in {2}, stage in {6});" in relaxed
        # Apr..Sep at 1 m3/s, no seepage, no emax issue
        hours = sum(msav._HOURS[m] for m in (4, 5, 6, 7, 8, 9))  # pylint: disable=protected-access
        ub = 600.0 + _DRY * hours * LAM
        rhs = cr.floor_resolution(ub - SEP_CREDIT)
        assert f">= {round(rhs, 10)}, " in relaxed
        assert rhs < V4223
        # the report: the hard entry plus one relaxed entry
        (hard,) = _level(agr, "hard")
        assert hard["element"] == "maule_ahorro_cota_colbun_1oct"
        (entry,) = _level(agr, "relaxed")
        assert entry["element"] == "maule_ahorro_cota_colbun_1oct_2"
        assert entry["scenario"] == 2
        assert entry["hydrology"] == 11
        assert entry["stage"] == 6
        assert entry["year"] == 2025
        assert entry["volume"] == pytest.approx(V4223)
        assert entry["ub"] == pytest.approx(ub)
        assert entry["deduction"] == pytest.approx(SEP_CREDIT)
        assert entry["rhs"] == pytest.approx(rhs)
        assert "siempre que la condición hidrológica" in entry["note"]
        json.dumps(agr.rules_report)  # serialisable report

    def test_seepage_and_emax_enter_the_bound(self, tmp_path):
        segs = [{"volume": 0.0, "slope": 0.0, "constant": 2.0}]
        agr, _, _ = _run(
            tmp_path,
            colbun_eini=600.0,
            colbun_seepage_segments=segs,
            colbun_reach=_reach([_DRY] * 12, emax=[610.0] * 12),
        )
        (entry,) = _level(agr, "relaxed")
        # inflow 1 m3/s < seepage 2 m3/s: the volume falls every month
        hours = sum(msav._HOURS[m] for m in (4, 5, 6, 7, 8, 9))  # pylint: disable=protected-access
        assert entry["ub"] == pytest.approx(600.0 - 1.0 * hours * LAM)

    def test_upstream_storage_keeps_it_hard(self, tmp_path):
        _, _, base = _run(tmp_path / "base", colbun_eini=600.0)
        agr, _, pampl = _run(
            tmp_path / "up",
            colbun_eini=600.0,
            colbun_reach=_reach(
                [_DRY] * 12, upstream_capacity=800.0, upstream_initial=700.0
            ),
        )
        assert pampl == base
        assert not _level(agr, "relaxed")

    def test_grouping_over_two_years(self, tmp_path):
        months = [4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 3] * 2
        wet = [_WET] * 24
        dry_y2 = [_WET] * 9 + [0.0] * 15  # dry from Jan of the first season
        segs = [{"volume": 0.0, "slope": 0.0, "constant": 30.0}]
        emax = [1200.0] * 24
        agr, _, pampl = _run(
            tmp_path,
            months=months,
            colbun_eini=900.0,
            colbun_seepage_segments=segs,
            colbun_reach=_reach(wet, dry_y2, emax=emax),
            savings={"seasons": {"default": {"volume": 250, "return_pct": 0.0}}},
        )
        rows = _rows(pampl)
        assert len(rows) == 3
        # year 1 reachable in both scenarios: the single all-scenario row
        assert rows[0].startswith("constraint maule_ahorro_cota_colbun_1oct ")
        assert "for(stage in {6});" in rows[0]
        assert "for(scenario in {1}, stage in {18});" in rows[1]
        assert f">= {V4223}," in rows[1]
        assert "for(scenario in {2}, stage in {18});" in rows[2]
        (entry,) = _level(agr, "relaxed")
        assert entry["stage"] == 18
        assert entry["year"] == 2026
        hours = [msav._HOURS[m] for m in months]  # pylint: disable=protected-access
        ub = cr.colbun_volume_ub(
            eini=900.0, inflow=dry_y2, hours=hours, emax=emax, seepage=segs
        )
        assert entry["ub"] == pytest.approx(ub[17])
        assert entry["rhs"] == pytest.approx(cr.floor_resolution(ub[17] - SEP_CREDIT))
        assert f">= {entry['rhs']}," in rows[2]

    def test_fixed_return_is_mandatory(self, tmp_path):
        # Jan..Sep: the hard-fixed physical return (Jan-Apr) leaves Colbún
        months = [1, 2, 3, 4, 5, 6, 7, 8, 9]
        kw: dict[str, Any] = {
            "colbun_eini": 600.0,
            "colbun_reach": _reach([_DRY] * 9),
        }
        phys, _, _ = _run(
            tmp_path / "p", months=months, savings={"initial_balance": 100.0}, **kw
        )
        acct, _, _ = _run(
            tmp_path / "a",
            months=months,
            savings={"initial_balance": 100.0, "return_release": "accounting"},
            **kw,
        )
        (e_phys,) = _level(phys, "relaxed")
        (e_acct,) = _level(acct, "relaxed")
        ret = next(
            fr for fr in phys.flow_rights if fr["name"] == "maule_ahorro_devolucion"
        )
        rates = [float(r[0]) for r in ret["fmin"]]
        hours = [msav._HOURS[m] for m in months]  # pylint: disable=protected-access
        released = sum(r * h * LAM for r, h in zip(rates, hours))
        assert released > 0.0
        assert e_acct["ub"] - e_phys["ub"] == pytest.approx(released)

    def test_optimised_deposits_are_not_deducted(self, tmp_path):
        agr, _, _ = _run(
            tmp_path,
            colbun_eini=600.0,
            colbun_reach=_reach([_DRY] * 12),
            savings={"savings_accumulation": "optimised"},
        )
        (entry,) = _level(agr, "relaxed")
        assert entry["deduction"] == 0.0
        assert entry["rhs"] == pytest.approx(cr.floor_resolution(entry["ub"]))

    def test_no_september_saving_no_deduction(self, tmp_path):
        season = {"volume": 250, "return_pct": 0.1, "saving_months": ["oct", "nov"]}
        agr, _, _ = _run(
            tmp_path,
            colbun_eini=600.0,
            colbun_reach=_reach([_DRY] * 12),
            savings={"seasons": {"default": season}},
        )
        (entry,) = _level(agr, "relaxed")
        assert entry["deduction"] == 0.0

    def test_legacy_unchanged(self, tmp_path):
        _, _, base = _run(tmp_path / "base", mode="legacy", colbun_eini=600.0)
        agr, _, pampl = _run(
            tmp_path / "l",
            mode="legacy",
            colbun_eini=600.0,
            colbun_reach=_reach([_DRY] * 12),
        )
        assert pampl == base
        assert "penalty" in _rows(pampl)[0]
        assert not agr.rules_report

    def test_reachability_off(self, tmp_path):
        _, _, base = _run(tmp_path / "base", colbun_eini=600.0)
        level = {"enabled": True, "volume_422_3": V4223, "reachability": "off"}
        _, _, pampl = _run(
            tmp_path / "off",
            colbun_eini=600.0,
            colbun_reach=_reach([_DRY] * 12),
            savings={"colbun_level": level},
        )
        assert pampl == base

    def test_bad_mode(self, tmp_path):
        level = {"enabled": True, "volume_422_3": V4223, "reachability": "x"}
        with pytest.raises(ValueError, match="reachability"):
            _run(
                tmp_path,
                colbun_eini=600.0,
                colbun_reach=_reach([_DRY] * 12),
                savings={"colbun_level": level},
            )

    @pytest.mark.parametrize(
        ("extra", "why"),
        [
            ({"colbun_reach": _reach([_DRY] * 12)}, "colbun_eini"),
            (
                {
                    "colbun_eini": 600.0,
                    "colbun_reach": {"scenarios": [1, 2], "inflow": [[_DRY] * 12]},
                },
                "scenario list",
            ),
            (
                {"colbun_eini": 600.0, "colbun_reach": _reach([_DRY] * 5)},
                "fewer than 12 stages",
            ),
        ],
    )
    def test_incomplete_data_keeps_it_hard(self, tmp_path, caplog, extra, why):
        _, _, base = _run(tmp_path / "base", colbun_eini=600.0)
        with caplog.at_level(logging.WARNING):
            agr, _, pampl = _run(tmp_path / "x", **extra)
        assert pampl == base
        assert not _level(agr, "relaxed")
        assert why in caplog.text

    def test_stage_without_duration_keeps_it_hard(self, tmp_path, caplog):
        stages = msav._stages()  # pylint: disable=protected-access
        del stages.get_all()[0]["duration"]
        cfg = msav._maule_cfg(  # pylint: disable=protected-access
            msav._agreements(),  # pylint: disable=protected-access
            rules_mode="hard_first",
            colbun_eini=600.0,
            colbun_reach=_reach([_DRY] * 12),
        )
        with caplog.at_level(logging.WARNING):
            agr = MauleAgreement(cfg, stage_parser=stages)
            agr.to_json_dict(output_dir=tmp_path)
        assert not _level(agr, "relaxed")
        assert "no duration" in caplog.text
