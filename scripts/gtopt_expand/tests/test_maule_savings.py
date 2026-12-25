# -*- coding: utf-8 -*-

"""Maule 2025 agreements (savings/return, DOH–Enel) expansion tests.

Pins the entities and PAMPL rows that ``MauleAgreements2025`` /
``MauleAgreement`` emit for the Colbún–Pehuenche–JVRM 2025–2035
savings agreement and the DOH–Enel upper-portion seasonal agreement
(design: docs/irrigation/analysis/maule_savings_2025_design.md).
Synthetic configs; no external cases.
"""

from __future__ import annotations

import copy
import json
import re
from pathlib import Path
from typing import Any

import pytest

from gtopt_expand.maule_agreement import MauleAgreement
from gtopt_expand.maule_savings import (
    MauleAgreements2025,
    colbun_level_config,
    colbun_volume_at,
    domain,
    month_number,
)
from gtopt_expand.tests.test_maule_plp_fidelity import _cfg, _Stages

# Hydrological-year horizon Apr 2025 .. Mar 2026 (plpeta order).
_MONTHS = [4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 3]
_HOURS = {1: 744, 2: 672, 3: 744, 4: 720, 5: 744, 6: 720, 7: 744, 8: 744}
_HOURS.update({9: 720, 10: 744, 11: 720, 12: 744})


def _stages(months: list[int] | None = None) -> _Stages:
    months = months or _MONTHS
    return _Stages(
        [
            {"number": i + 1, "month": m, "year": 1, "duration": _HOURS[m]}
            for i, m in enumerate(months)
        ]
    )


def _agreements(**savings: Any) -> dict[str, Any]:
    sav: dict[str, Any] = {
        "enabled": True,
        "seasons": {"default": {"volume": 250, "return_pct": 0.10}},
        "colbun_level": {"enabled": True, "volume_422_3": 950.0},
    }
    sav.update(savings)
    return {
        "first_stage_year": 2025,
        "savings_2025": sav,
        "doh_enel_upper_portion": {
            "enabled": True,
            "seasons": [
                {
                    "name": "2024-2025",
                    "gen_ordinary_volume": 120,
                    "gen_from": "2025-04",
                    "gen_to": "2025-12",
                    "mixed_use": {"2026-02": 15, "2026-03": 30},
                }
            ],
        },
    }


def _maule_cfg(agreements: dict[str, Any] | None, **extra: Any) -> dict[str, Any]:
    cfg = _cfg(
        anchor_gen_ref_maule="waterway('LMAULE_gen').flow",
        anchor_gen_ref_invernada="turbine('CIPRESES').flow",
        hoya_flow_refs=["B_LaMina"],
        colbun_vmax=1550.0,
        v_ini_maule=400.0,
        **extra,
    )
    if agreements is not None:
        cfg["agreements"] = agreements
    return cfg


def _expand(tmp_path: Path, agreements: dict[str, Any] | None, **extra: Any):
    # These classes pin the agreement's penalty semantics (rules_mode
    # legacy); TestHardFirst covers the hard-first default.
    extra.setdefault("rules_mode", "legacy")
    agr = MauleAgreement(_maule_cfg(agreements, **extra), stage_parser=_stages())
    out = agr.to_json_dict(output_dir=tmp_path)
    pampl = (tmp_path / out["user_constraint_file"]).read_text("utf-8")
    return agr, out, pampl


def _by_name(items: list[dict[str, Any]], name: str) -> dict[str, Any]:
    found = [e for e in items if e["name"] == name]
    assert found, f"{name} not emitted"
    return found[0]


def _flat(sched: Any) -> list[float]:
    if isinstance(sched, (int, float)):
        return [float(sched)] * len(_MONTHS)
    return [float(row[0]) for row in sched]


def _row(pampl: str, name: str) -> str:
    match = re.search(rf"^constraint {name}\b.*\n(.*)$", pampl, flags=re.M)
    assert match, f"constraint {name} not in PAMPL"
    return match.group(0)


# ---------------------------------------------------------------- option off


class TestOptionOff:
    """No agreements block → output identical to the 1947/R105 model."""

    def test_byte_identical(self, tmp_path):
        base = tmp_path / "base"
        off = tmp_path / "off"
        _, out0, pampl0 = _expand(base, None)
        _, out1, pampl1 = _expand(
            off, {"savings_2025": {"enabled": False}, "first_stage_year": 2025}
        )
        assert pampl0 == pampl1
        assert out0 == out1
        assert "maule_ahorro" not in pampl0
        assert "maule_doh_enel" not in pampl0

    def test_context_none_when_disabled(self):
        ctx = MauleAgreements2025(
            {"agreements": {}}, [{"number": 1, "month": 9}], lambda v: v
        ).context()
        assert ctx is None


# ---------------------------------------------------------------- savings


class TestSavingsAccount:
    """§4.a savings and return."""

    def test_windows_and_caps(self, tmp_path):
        # optimised accumulation: fmax is the agreement cap, LP chooses
        agr, _, _ = _expand(tmp_path, _agreements(savings_accumulation="optimised"))
        dep = _flat(_by_name(agr.flow_rights, "maule_ahorro_deposito")["fmax"])
        ret = _flat(_by_name(agr.flow_rights, "maule_ahorro_devolucion")["fmax"])
        # Sep, Oct, Nov = stages 6, 7, 8 at the Res. 105 curve.
        assert dep == [0, 0, 0, 0, 0, 60, 140, 180, 0, 0, 0, 0]
        # Jan, Feb, Mar = stages 10..12 at 10 % of 200 / 180 / 120.
        assert ret == pytest.approx([0] * 9 + [20, 18, 12])
        acct = _by_name(agr.volume_rights, "maule_vol_ahorro")
        assert acct["emax"] == 250
        assert acct["reset_month"] == "may"
        assert acct["reset_value"] == 0.0
        assert acct["use_state_variable"] is True
        assert "reservoir" not in acct  # pure accounting

    def test_volume_clipped_to_max(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(seasons={"default": {"volume": 400, "return_pct": 0.1}}),
        )
        assert _by_name(agr.volume_rights, "maule_vol_ahorro")["emax"] == 250

    def test_loss_and_rain_factor(self, tmp_path):
        _, _, pampl = _expand(tmp_path, _agreements(rain_day_fraction={"oct": 0.5}))
        assert (
            "saving = 0.98 * flow_right('maule_ahorro_deposito').flow, "
            "for(stage in {6, 8})" in pampl
        )
        assert (
            "saving = 0.49 * flow_right('maule_ahorro_deposito').flow, "
            "for(stage in {7})" in pampl
        )

    @pytest.mark.parametrize("release", ["physical", "accounting"])
    def test_armerillo_row_hooks(self, tmp_path, release):
        _, _, pampl = _expand(tmp_path, _agreements(return_release=release))
        body = _row(pampl, "maule_armerillo_105").splitlines()[1]
        lhs, rhs = body.split("<=")
        assert "flow_right('maule_ahorro_deposito').flow" in lhs
        # physical: r leaves Colbún directly, not via the Armerillo row
        assert ("flow_right('maule_ahorro_devolucion').flow" in rhs) == (
            release == "accounting"
        )
        assert (
            "- sum{b in stage} dur[b] * flow_right("
            "'maule_ahorro_peh_complemento_lmaule').flow" in rhs
        )

    def test_curve_rows(self, tmp_path):
        _, _, pampl = _expand(tmp_path / "p", _agreements())
        assert (
            "flow_right('maule_resolucion_105').flow + flow_right("
            "'maule_ahorro_deposito').flow <= 140.0, for(stage in {7})"
        ) in pampl
        assert (
            "flow_right('maule_resolucion_105').flow + flow_right("
            "'maule_ahorro_devolucion').flow <= 120.0, for(stage in {12})"
        ) in pampl
        _, _, pampl = _expand(tmp_path / "a", _agreements(return_release="accounting"))
        assert (
            "flow_right('maule_resolucion_105').flow <= 120.0, for(stage in {12})"
        ) in pampl

    def test_physical_release_right(self, tmp_path):
        agr, _, _ = _expand(tmp_path / "p", _agreements())
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        assert right["junction_a"] == "COLBUN"
        assert right["flow_mode"] == "stage_uniform"
        agr, _, _ = _expand(tmp_path / "a", _agreements(return_release="accounting"))
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        assert "junction_a" not in right and "flow_mode" not in right

    def test_bad_release(self, tmp_path):
        with pytest.raises(ValueError, match="return_release"):
            _expand(tmp_path, _agreements(return_release="pipe"))

    def test_room_guarantee(self, tmp_path):
        _, _, pampl = _expand(
            tmp_path,
            _agreements(seasons={"default": {"volume": 30, "return_pct": 0.1}}),
        )
        # min(50, volume 30) of room: V_colbun - V_ahorro <= 1550 - 30.
        assert "energy <= 1520.0, for(stage in {6, 7, 8})" in pampl

    def test_spill_deduction(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements())
        slack = _by_name(agr.flow_rights, "maule_ahorro_vertimiento_no_descontado")
        assert slack["uvalue"] == -1100.0
        assert "reservoir('COLBUN').drain, for(stage in {6, 7, 8})" in pampl
        assert "flow_right('maule_ahorro_descuento_vertimiento').flow;" in pampl

    def test_spill_deduction_off(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements(spill_deduction=False))
        names = {f["name"] for f in agr.flow_rights}
        assert "maule_ahorro_descuento_vertimiento" not in names
        assert ".drain" not in pampl

    def test_no_spill_column(self, tmp_path, caplog):
        _, _, pampl = _expand(tmp_path, _agreements(), colbun_has_spill=False)
        assert ".drain" not in pampl
        assert "no spill column" in caplog.text

    def test_plan_target(self, tmp_path):
        _, _, pampl = _expand(
            tmp_path,
            _agreements(
                savings_accumulation="optimised",
                seasons={
                    "default": {"volume": 250, "return_pct": 0.1, "target_volume": 60}
                },
                plan_penalty=5.0e6,
            ),
        )
        row = _row(pampl, "maule_ahorro_plan_s8")
        assert "penalty 5000000.0 scope stage" in row
        assert "volume_right('maule_vol_ahorro').efin >= 60.0" in row

    def test_overlap_rejected(self, tmp_path):
        bad = _agreements(
            seasons={
                "default": {
                    "volume": 250,
                    "return_pct": 0.1,
                    "saving_months": ["sep", "oct", "nov", "dec"],
                    "return_months": ["dec", "jan"],
                }
            }
        )
        with pytest.raises(ValueError, match="both a saving and a return"):
            _expand(tmp_path, bad)

    def test_missing_return_pct(self, tmp_path):
        with pytest.raises(ValueError, match="return_pct"):
            _expand(tmp_path, _agreements(seasons={"default": {"volume": 10}}))

    def test_expiry_month_checked(self, tmp_path):
        with pytest.raises(ValueError, match="expiry_month"):
            _expand(tmp_path, _agreements(expiry_month="september"))

    def test_year_keyed_seasons(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                seasons={
                    "default": {"volume": 250, "return_pct": 0.1},
                    "2025": {"volume": 100, "return_pct": 0.05},
                }
            ),
        )
        emax = _by_name(agr.volume_rights, "maule_vol_ahorro")["emax"]
        # Apr–Aug 2025 belong to season 2024 (default 250); Sep 2025 on
        # to season 2025 (100 hm3).
        assert _flat(emax) == [250] * 5 + [100] * 7
        ret = _flat(_by_name(agr.flow_rights, "maule_ahorro_devolucion")["fmax"])
        assert ret[-3:] == pytest.approx([10.0, 9.0, 6.0])

    def test_year_keys_need_first_year(self, tmp_path):
        agr = _agreements(seasons={"2025": {"volume": 100, "return_pct": 0.05}})
        agr.pop("first_stage_year")
        agr.pop("doh_enel_upper_portion")
        with pytest.raises(ValueError, match="first_stage_year"):
            _expand(tmp_path, agr)

    def test_needs_stage_metadata(self):
        with pytest.raises(ValueError, match="stage metadata"):
            MauleAgreement(_maule_cfg(_agreements()))


class TestDeficitCaps:
    """§4.b caps under 800 hm3 on 1 September."""

    def test_snapshot_right(self, tmp_path):
        agr, _, _ = _expand(tmp_path, _agreements())
        snap = _by_name(agr.volume_rights, "maule_vol_lmaule_1sep")
        assert snap["reset_month"] == "september"
        assert snap["fmax"] == 0.0
        segs = snap["bound_rule"]["segments"]
        assert segs[1] == {"volume": 800.0, "slope": 0, "constant": 100.0}
        assert snap["eini"] == 0.0  # v_ini_maule 400 < 800

    def test_snapshot_initial_above(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(deficit_caps={"lmaule_volume_1sep": 900.0}),
        )
        snap = _by_name(agr.volume_rights, "maule_vol_lmaule_1sep")
        assert snap["eini"] == 100.0

    def test_always_rows(self, tmp_path):
        _, _, pampl = _expand(tmp_path, _agreements(deficit_caps={"stages": "always"}))
        # October (a saving month): the cap bounds the immediate right,
        # delivery + saving: qa105 + s <= 100 + (140 - 100)/100 * flag.
        assert (
            "flow_right('maule_resolucion_105').flow"
            " + flow_right('maule_ahorro_deposito').flow <= 100.0 + 0.4 * "
            "volume_right('maule_vol_lmaule_1sep').energy, for(stage in {7})"
        ) in pampl
        # April (stage 1): 60 + (80 - 60)/100 * flag.
        assert "<= 60.0 + 0.2 * volume_right" in pampl

    def test_auto_skips_wet_stages(self, tmp_path):
        wet = [500.0] * 12
        dry = [10.0] * 12
        _, _, pampl_wet = _expand(
            tmp_path / "w", _agreements(), q_hoya_inter_maule=wet, q_afl_invernada=wet
        )
        _, _, pampl_dry = _expand(
            tmp_path / "d", _agreements(), q_hoya_inter_maule=dry, q_afl_invernada=dry
        )
        assert "maule_ahorro_tope_deficit" not in pampl_wet
        assert "maule_ahorro_tope_deficit_1" in pampl_dry

    def test_auto_without_series_warns(self, tmp_path, caplog):
        _, _, pampl = _expand(tmp_path, _agreements())
        assert "maule_ahorro_tope_deficit_1" in pampl
        assert "deficit_caps.stages=always" in caplog.text

    def test_disabled(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements(deficit_caps={"enabled": False}))
        assert "maule_vol_lmaule_1sep" not in {v["name"] for v in agr.volume_rights}
        assert "tope_deficit" not in pampl

    def test_bad_mode(self, tmp_path):
        with pytest.raises(ValueError, match="auto|always"):
            _expand(tmp_path, _agreements(deficit_caps={"stages": "never"}))


class TestColbunLevel:
    """§6 Colbún >= 422.3 m on 1 Oct, net of the savings."""

    def test_row(self, tmp_path):
        _, _, pampl = _expand(tmp_path, _agreements())
        row = _row(pampl, "maule_ahorro_cota_colbun_1oct")
        assert "scope stage" in row
        assert (
            "reservoir('COLBUN').efin - volume_right('maule_vol_ahorro').efin"
            " >= 950.0, for(stage in {6})"
        ) in row

    def test_requires_volume(self, tmp_path):
        with pytest.raises(ValueError, match="volume_422_3"):
            _expand(tmp_path, _agreements(colbun_level={"enabled": True}))

    def test_absent_when_no_volume(self, tmp_path, caplog):
        _, _, pampl = _expand(tmp_path, _agreements(colbun_level={}))
        assert "cota_colbun" not in pampl
        assert "cota_baja" not in pampl  # no 1.6 switch without the level
        assert "1.6 factor is never applied" in caplog.text


class TestPehuenche:
    """§4.c Volumen Pehuenche."""

    def test_deposit_and_factors(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements())
        share = 0.1265 + 0.1097
        coef = round(0.7 * share * 0.98, 10)
        assert (
            f"saving = {coef} * flow_right('maule_ahorro_deposito').flow, "
            "for(stage in {6, 7, 8})" in pampl
        )
        alta = _by_name(agr.flow_rights, "maule_ahorro_peh_compensacion_cota_alta")
        assert alta["bound_rule"]["reservoir"] == "COLBUN"
        assert alta["bound_rule"]["segments"][1]["volume"] == 950.0
        # March (stage 12) and April (stage 1) are the low-level return
        # months; the cap of stage 1 is 0 here (no balance before Sep).
        assert _flat(alta["fmax"])[-1] == pytest.approx(share * 12.0)
        assert _flat(alta["fmax"])[-3:-1] == [0.0, 0.0]
        assert (
            "1.0 * flow_right('maule_ahorro_peh_compensacion_cota_alta').flow"
            " + 1.6 * flow_right('maule_ahorro_peh_compensacion_cota_baja').flow"
            ", for(stage in {1, 12})"
        ) in pampl
        assert "extraction = 0, for(stage in {2, 3, 4, 5, 6, 7, 8, 9})" in pampl

    def test_spill_fraction(self, tmp_path):
        _, _, pampl = _expand(
            tmp_path,
            _agreements(pehuenche={"spill_fraction": {"jan": 1.0}}),
        )
        # Factor 0 while Pehuenche spills: January draws nothing.
        assert (
            "extraction = 0.0 * flow_right('maule_ahorro_peh_compensacion')"
            ".flow, for(stage in {10})"
        ) in pampl

    def test_no_complement(self, tmp_path):
        agr, _, pampl = _expand(
            tmp_path, _agreements(pehuenche={"complement_from_lmaule": False})
        )
        assert "maule_ahorro_peh_complemento_lmaule" not in {
            f["name"] for f in agr.flow_rights
        }
        assert "complemento_lmaule" not in pampl

    def test_disabled(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements(pehuenche={"enabled": False}))
        assert "maule_vol_ahorro_pehuenche" not in {
            v["name"] for v in agr.volume_rights
        }
        assert "Volumen Pehuenche" not in pampl


class TestDohEnel:
    """DOH–Enel upper-portion seasonal agreement."""

    def test_ledger(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements())
        led = _by_name(agr.volume_rights, "maule_doh_enel_gen_ordinaria")
        assert _flat(led["emax"]) == [120.0] * 9 + [0.0] * 3
        assert led["eini"] == 120.0
        assert led["reset_month"] == "april"
        assert led["forfeit"] is True
        assert (
            "extraction = flow_right('maule_gasto_normal_elec').flow + "
            "flow_right('maule_gasto_ordinario_elec').flow, "
            "for(stage in {1, 2, 3, 4, 5, 6, 7, 8, 9})"
        ) in pampl

    def test_mixed_use_rows(self, tmp_path):
        _, _, pampl = _expand(tmp_path, _agreements())
        feb = _row(pampl, "maule_doh_enel_uso_mixto_s11")
        mar = _row(pampl, "maule_doh_enel_uso_mixto_s12")
        assert "0.0036 * turbine('CIPRESES').flow >= 15.0" in feb
        assert "0.0036 * turbine('CIPRESES').flow >= 30.0" in mar
        # Never an economía: no row ties the Invernada release to any
        # Laguna del Maule ledger or to the savings account.
        for line in pampl.splitlines():
            if "turbine('CIPRESES')" in line:
                assert "volume_right(" not in line

    def test_mixed_use_split_by_hours(self, tmp_path):
        stages = _Stages(
            [
                {"number": 1, "month": 2, "duration": 336},
                {"number": 2, "month": 2, "duration": 336},
                {"number": 3, "month": 3, "duration": 744},
            ]
        )
        cfg = _maule_cfg(
            {
                "first_stage_year": 2026,
                "doh_enel_upper_portion": {
                    "enabled": True,
                    "seasons": [{"mixed_use": {"2026-02": 15, "2026-03": 30}}],
                },
            }
        )
        agr = MauleAgreement(cfg, stage_parser=stages)
        out = agr.to_json_dict(output_dir=tmp_path)
        pampl = (tmp_path / out["user_constraint_file"]).read_text("utf-8")
        assert ">= 7.5, for(stage in {1})" in pampl
        assert ">= 7.5, for(stage in {2})" in pampl
        assert ">= 30.0, for(stage in {3})" in pampl
        assert "maule_doh_enel_gen_ordinaria" not in pampl

    def test_needs_first_year(self, tmp_path):
        agr = _agreements()
        agr.pop("first_stage_year")
        agr.pop("savings_2025")
        with pytest.raises(ValueError, match="first_stage_year"):
            _expand(tmp_path, agr)

    def test_mismatched_start_months(self, tmp_path):
        agr = _agreements()
        seasons = agr["doh_enel_upper_portion"]["seasons"]
        extra = copy.deepcopy(seasons[0])
        extra.update(gen_from="2026-05", gen_to="2026-12")
        seasons.append(extra)
        with pytest.raises(ValueError, match="same month"):
            _expand(tmp_path, agr)

    def test_mismatched_charged_rights(self, tmp_path):
        agr = _agreements()
        seasons = agr["doh_enel_upper_portion"]["seasons"]
        extra = copy.deepcopy(seasons[0])
        extra.update(gen_from="2026-04", gen_to="2026-12", charged_rights=["x"])
        seasons.append(extra)
        with pytest.raises(ValueError, match="charged_rights"):
            _expand(tmp_path, agr)

    def test_mixed_needs_flow(self, tmp_path):
        cfg = _maule_cfg(_agreements())
        cfg.pop("anchor_gen_ref_invernada")
        with pytest.raises(ValueError, match="Invernada release"):
            MauleAgreement(cfg, stage_parser=_stages())

    def test_bad_year_month(self, tmp_path):
        agr = _agreements()
        agr["doh_enel_upper_portion"]["seasons"][0]["gen_from"] = "2025/04"
        with pytest.raises(ValueError, match="YYYY-MM"):
            _expand(tmp_path, agr)
        agr["doh_enel_upper_portion"]["seasons"][0]["gen_from"] = "2025-13"
        with pytest.raises(ValueError, match="YYYY-MM"):
            _expand(tmp_path, agr)


class TestHelpers:
    """Small helpers."""

    @pytest.mark.parametrize(
        ("token", "expected"),
        [("sep", 9), ("September", 9), (3, 3), ("12", 12)],
    )
    def test_month_number(self, token, expected):
        assert month_number(token) == expected

    def test_month_number_bad(self):
        with pytest.raises(ValueError, match="unknown month"):
            month_number("smarch")

    def test_domain(self):
        assert domain([1, 3]) == "for(stage in {1, 3})"

    def test_armerillo_terms_off(self):
        assert MauleAgreements2025.armerillo_terms(None) == ("", "")
        assert MauleAgreements2025.armerillo_terms({"savings": None}) == ("", "")

    def test_warns_without_armerillo_row(self, tmp_path, caplog):
        cfg = _maule_cfg(_agreements())
        cfg.pop("anchor_gen_ref_maule")
        MauleAgreement(cfg, stage_parser=_stages()).to_json_dict(output_dir=tmp_path)
        assert "maule_armerillo_105" in caplog.text

    def test_no_vmax_warns(self, tmp_path, caplog):
        cfg = _maule_cfg(_agreements())
        cfg.pop("colbun_vmax")
        agr = MauleAgreement(cfg, stage_parser=_stages())
        agr.to_json_dict(output_dir=tmp_path)
        assert "room guarantee is NOT applied" in caplog.text


# ------------------------------------------------- exogenous usage + actuals


def _ret(agr: MauleAgreement, field: str = "fmax") -> list[float]:
    right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
    return _flat(right.get(field, 0.0))


def _vol(rates: list[float], stages: list[int]) -> float:
    return sum(rates[s - 1] * _HOURS[_MONTHS[s - 1]] * 0.0036 for s in stages)


class TestExogenousUsage:
    """Design decision: the irrigators, not the LP, time the withdrawals."""

    def test_default_follows_agreement_schedule(self, tmp_path):
        agr, _, _ = _expand(tmp_path, _agreements())
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        # soft-fixed: target = fmax = 10 % of the curve, priced shortfall
        assert _flat(right["target"])[-3:] == pytest.approx([20.0, 18.0, 12.0])
        assert _flat(right["fmax"]) == _flat(right["target"])
        cost = _flat(right["fcost"])[-3:]
        assert cost[0] > cost[1] > cost[2] > 0.0  # shortfall falls last

    def test_optimised_mode_keeps_old_behaviour(self, tmp_path):
        agr, _, _ = _expand(tmp_path, _agreements(return_mode="optimised"))
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        assert "target" not in right and "fcost" not in right
        assert _flat(right["fmax"])[-3:] == pytest.approx([20.0, 18.0, 12.0])

    @pytest.mark.parametrize(
        ("profile", "expected"),
        [("uniform", None), ("front_loaded", [3.0, 2.0, 1.0])],
    )
    def test_profiles(self, tmp_path, profile, expected):
        seasons = {"default": {"volume": 250, "return_pct": 1.0, "target_volume": 60}}
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                seasons=seasons,
                return_profile=profile,
                savings_accumulation="optimised",
            ),
        )
        ret = _ret(agr)
        vols = [_vol(ret, [s]) for s in (10, 11, 12)]
        assert sum(vols) == pytest.approx(60.0)
        if expected is None:  # same rate every stage
            assert ret[9] == pytest.approx(ret[10]) == pytest.approx(ret[11])
        else:
            assert [v / vols[-1] for v in vols] == pytest.approx(expected)

    def test_user_schedule_hm3_and_m3s(self, tmp_path):
        sched = {"jan": 10.0, "feb": 5.0}
        agr, _, _ = _expand(
            tmp_path / "a",
            _agreements(return_profile="schedule", return_schedule=sched),
        )
        assert _vol(_ret(agr), [10]) == pytest.approx(10.0)
        assert _vol(_ret(agr), [11]) == pytest.approx(5.0)
        assert _ret(agr)[11] == 0.0
        agr, _, _ = _expand(
            tmp_path / "b",
            _agreements(
                return_profile="schedule", return_schedule=sched, schedule_unit="m3s"
            ),
        )
        assert _ret(agr)[9:11] == pytest.approx([10.0, 5.0])

    def test_schedule_clipped_to_cap(self, tmp_path, caplog):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                return_profile="schedule",
                return_schedule={"jan": 30.0},
                schedule_unit="m3s",
            ),
        )
        assert _ret(agr)[9] == pytest.approx(20.0)  # 10 % of 200
        assert "clipped" in caplog.text

    def test_exogenous_accumulation(self, tmp_path):
        seasons = {"default": {"volume": 250, "return_pct": 0.1, "target_volume": 49}}
        agr, _, pampl = _expand(
            tmp_path, _agreements(seasons=seasons, accumulation_mode="exogenous")
        )
        dep = _by_name(agr.flow_rights, "maule_ahorro_deposito")
        rates = _flat(dep["target"])
        # 49 hm3 credited = 50 hm3 of gross cut over Sep..Nov (uniform)
        assert _vol(rates, [6, 7, 8]) == pytest.approx(50.0)
        assert "maule_ahorro_plan_s" not in pampl

    @pytest.mark.parametrize(
        ("key", "value", "match"),
        [
            ("return_mode", "auto", "return_mode"),
            ("accumulation_mode", "x", "accumulation_mode"),
            ("savings_accumulation", "most", "savings_accumulation"),
            ("return_profile", "zigzag", "unknown profile"),
            ("return_profile", "schedule", "needs a schedule"),
            ("plan_adjust", "shrink", "plan_adjust"),
        ],
    )
    def test_bad_options(self, tmp_path, key, value, match):
        extra: dict[str, Any] = {key: value}
        if key == "plan_adjust":
            extra["actual_withdrawals"] = {"2026-01": 1.0}
        with pytest.raises(ValueError, match=match):
            _expand(tmp_path, _agreements(**extra))

    def test_bad_schedule_unit(self, tmp_path):
        with pytest.raises(ValueError, match="schedule_unit"):
            _expand(
                tmp_path,
                _agreements(
                    return_profile="schedule",
                    return_schedule={"jan": 1},
                    schedule_unit="l/s",
                ),
            )


class TestActuals:
    """Reported actuals fix past stages; the plan follows the balance."""

    def test_actuals_override_plan(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits={"2025-10": 49.0},
                actual_withdrawals={"2026-01": 25.0},
            ),
        )
        dep = _by_name(agr.flow_rights, "maule_ahorro_deposito")
        dmin, dmax = _flat(dep["fmin"]), _flat(dep["fmax"])
        assert dmin[6] == dmax[6]  # October fixed
        assert dmin[6] * 744 * 0.0036 * 0.98 == pytest.approx(49.0)
        ret_min, ret_max = _ret(agr, "fmin"), _ret(agr)
        assert ret_min[9] == ret_max[9]
        assert _vol(ret_max, [10]) == pytest.approx(25.0)
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        assert _flat(right["fcost"])[9] == 0.0  # an actual has no shortfall

    @pytest.mark.parametrize("mode", ["rescale", "truncate"])
    def test_plan_adjusted_to_balance(self, tmp_path, caplog, mode):
        # 49 saved, 25 withdrawn in Jan -> 24 hm3 left for the plan of
        # Feb 18 m3/s (43.5 hm3) + Mar 12 m3/s (32.1 hm3).
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits={"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0},
                actual_withdrawals={"2026-01": 25.0},
                plan_adjust=mode,
                return_profile="res105_pct",
            ),
        )
        ret = _ret(agr)
        feb, mar = _vol(ret, [11]), _vol(ret, [12])
        assert feb + mar == pytest.approx(24.0)
        if mode == "rescale":
            assert feb / mar == pytest.approx((18.0 * 672) / (12.0 * 744))
        else:
            assert feb == pytest.approx(24.0)
            assert mar == pytest.approx(0.0)
        assert "exceed" in caplog.text and mode[:5] in caplog.text

    def test_no_adjust_when_balance_unknown(self, tmp_path):
        # The October deposit is the LP's (optimised): no balance known.
        agr, _, _ = _expand(tmp_path, _agreements(actual_withdrawals={"2026-01": 25.0}))
        assert _ret(agr)[10:] == pytest.approx([18.0, 12.0])

    def test_balance_recomputed_before_stage1(self, tmp_path):
        # Balance 40 at the start of Dec 2024, 5 withdrawn in Jan and Feb
        # 2025, then the May forfeit -> 0 at stage 1 (Apr 2025)?  April
        # comes before May: 30 left at the start of April 2025.
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                initial_balance=40.0,
                initial_balance_date="2024-12",
                actual_withdrawals={"2025-01": 5.0, "2025-02": 5.0},
            ),
        )
        acct = _by_name(agr.volume_rights, "maule_vol_ahorro")
        assert acct["eini"] == pytest.approx(30.0)

    def test_forfeit_before_stage1(self, tmp_path):
        stages = _Stages(
            [
                {"number": i + 1, "month": m, "duration": _HOURS[m]}
                for i, m in enumerate([6, 7, 8, 9])
            ]
        )
        agreements = _agreements(initial_balance=40.0, initial_balance_date="2025-03")
        agreements.pop("doh_enel_upper_portion")
        agr = MauleAgreement(_maule_cfg(agreements), stage_parser=stages)
        agr.to_json_dict(output_dir=tmp_path)
        assert _by_name(agr.volume_rights, "maule_vol_ahorro")["eini"] == 0.0

    def test_date_after_stage1(self, tmp_path):
        with pytest.raises(ValueError, match="after the first stage"):
            _expand(
                tmp_path,
                _agreements(initial_balance=1.0, initial_balance_date="2026-01"),
            )

    def test_actuals_need_first_year(self, tmp_path):
        agreements = _agreements(actual_withdrawals={"2026-01": 1.0})
        agreements.pop("first_stage_year")
        agreements.pop("doh_enel_upper_portion")
        agreements["savings_2025"]["seasons"] = {
            "default": {"volume": 250, "return_pct": 0.1}
        }
        with pytest.raises(ValueError, match="first_stage_year"):
            _expand(tmp_path, agreements)

    def test_truncate_keeps_one_rate_per_month(self, tmp_path):
        # February split into two stages: the month the balance runs out
        # in gets ONE reduced rate in both of its stages.
        months = [9, 10, 11, 12, 1, 2, 2, 3]
        hours = {**_HOURS, 2: 336}
        stages = _Stages(
            [
                {"number": i + 1, "month": m, "duration": hours[m]}
                for i, m in enumerate(months)
            ]
        )
        agreements = _agreements(
            actual_deposits={"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0},
            actual_withdrawals={"2026-01": 25.0},
            plan_adjust="truncate",
            return_profile="res105_pct",
        )
        agreements["first_stage_year"] = 2025
        agreements.pop("doh_enel_upper_portion")
        agr = MauleAgreement(_maule_cfg(agreements), stage_parser=stages)
        agr.to_json_dict(output_dir=tmp_path)
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        rates = [float(r[0]) for r in right["fmax"]]
        assert rates[5] == pytest.approx(rates[6])  # both Feb stages
        feb = (rates[5] + rates[6]) * 336 * 0.0036
        assert feb == pytest.approx(24.0)  # 49 - 25, Feb asks 43.5
        assert rates[7] == pytest.approx(0.0)


# Window hours: Jan 744 + Feb 672 + Mar 744 in the horizon, Apr 720 after.
_WINDOW_H = 744 + 672 + 744 + 720


class TestLevelDefault:
    """Default: one constant q = balance / window (1 Jan .. 30 Apr)."""

    def test_same_q_whole_window(self, tmp_path):
        seasons = {"default": {"volume": 60, "return_pct": 0.1}}
        agr, _, _ = _expand(tmp_path, _agreements(seasons=seasons))
        ret = _ret(agr)
        q = 60.0 / (_WINDOW_H * 0.0036)
        assert ret[9:12] == pytest.approx([q, q, q])
        # the volume over the whole window (April after the horizon
        # included) equals the balance
        assert _vol(ret, [10, 11, 12]) + q * 720 * 0.0036 == pytest.approx(60.0)
        # April 2025 (stage 1) belongs to the previous season: balance 0
        assert ret[0] == 0.0

    def test_cap_binds_and_relevels(self, tmp_path, caplog):
        # caps 5 % of the curve: Jan 10, Feb 9, Mar 6, Apr 4 m3/s; a flat
        # 60 hm3 would be 5.79 m3/s > Apr 4 -> Apr at its cap, then 6.38
        # > Mar 6 -> Mar at its cap, the rest levelled over Jan + Feb.
        seasons = {"default": {"volume": 60, "return_pct": 0.05}}
        agr, _, _ = _expand(tmp_path, _agreements(seasons=seasons))
        ret = _ret(agr)
        left = 60.0 - 4.0 * 720 * 0.0036 - 6.0 * 744 * 0.0036
        q = left / ((744 + 672) * 0.0036)
        assert ret[9:12] == pytest.approx([q, q, 6.0])
        assert "cap binds in stages [12]" in caplog.text

    def test_relevel_after_actuals(self, tmp_path):
        # 49 credited, 25 withdrawn in January: 24 hm3 levelled over
        # Feb + Mar + Apr (Apr after the horizon).
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits={"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0},
                actual_withdrawals={"2026-01": 25.0},
            ),
        )
        ret = _ret(agr)
        q = 24.0 / ((672 + 744 + 720) * 0.0036)
        assert _vol(ret, [10]) == pytest.approx(25.0)  # the actual
        assert ret[10:12] == pytest.approx([q, q])

    def test_window_open_at_stage1_uses_known_balance(self, tmp_path):
        # Horizon starts in February with 30 hm3 in the account: q levels
        # those 30 hm3 over Feb, Mar and Apr.
        stages = _Stages(
            [
                {"number": i + 1, "month": m, "duration": _HOURS[m]}
                for i, m in enumerate([2, 3, 4, 5])
            ]
        )
        agreements = _agreements(initial_balance=30.0)
        agreements["first_stage_year"] = 2026
        agreements.pop("doh_enel_upper_portion")
        agr = MauleAgreement(_maule_cfg(agreements), stage_parser=stages)
        agr.to_json_dict(output_dir=tmp_path)
        right = _by_name(agr.flow_rights, "maule_ahorro_devolucion")
        rates = [float(r[0]) for r in right["fmax"]]
        q = 30.0 / ((672 + 744 + 720) * 0.0036)
        assert rates[:3] == pytest.approx([q, q, q])
        assert rates[3] == 0.0  # May: expired


class TestProjections:
    """Precedence: actuals > projections > level fill of the rest."""

    _DEPS = {"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0}

    def test_no_data_constant_full_window(self, tmp_path):
        # 49 hm3 credited (actual deposits only), no withdrawals and no
        # projections yet: one rate Jan..Apr.
        agr, _, _ = _expand(tmp_path, _agreements(actual_deposits=self._DEPS))
        q = 49.0 / (_WINDOW_H * 0.0036)
        assert _ret(agr)[9:12] == pytest.approx([q, q, q])

    def test_actuals_only(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits=self._DEPS, actual_withdrawals={"2026-01": 10.0}
            ),
        )
        ret = _ret(agr)
        q = 39.0 / ((672 + 744 + 720) * 0.0036)
        assert _vol(ret, [10]) == pytest.approx(10.0)
        assert ret[10:12] == pytest.approx([q, q])

    def test_actuals_plus_partial_projection(self, tmp_path):
        # Jan actual 10, Feb projected 20: the remaining 19 hm3 are
        # levelled over Mar + Apr.
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits=self._DEPS,
                actual_withdrawals={"2026-01": 10.0},
                return_projections={"2026-02": 15.0},
            ),
        )
        ret = _ret(agr)
        assert _vol(ret, [10]) == pytest.approx(10.0)
        assert _vol(ret, [11]) == pytest.approx(15.0)
        q = 24.0 / ((744 + 720) * 0.0036)
        assert ret[11] == pytest.approx(q)

    def test_projection_only_january(self, tmp_path):
        # A projection of January alone; the level rule fills Feb..Apr.
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits=self._DEPS,
                return_projections={"2026-01": 9.0},
                projection_unit="hm3",
            ),
        )
        ret = _ret(agr)
        assert _vol(ret, [10]) == pytest.approx(9.0)
        q = 40.0 / ((672 + 744 + 720) * 0.0036)
        assert ret[10:12] == pytest.approx([q, q])

    def test_projection_in_m3s(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits=self._DEPS,
                return_projections={"2026-01": 5.0},
                projection_unit="m3s",
            ),
        )
        assert _ret(agr)[9] == pytest.approx(5.0)

    def test_projection_exceeds_balance_truncated(self, tmp_path, caplog):
        # 49 hm3 available; projections 30 (Jan) + 30 (Feb) -> Feb cut to
        # 19, nothing left for Mar / Apr; reported.
        agr, _, _ = _expand(
            tmp_path,
            _agreements(
                actual_deposits=self._DEPS,
                return_projections={"2026-01": 30.0, "2026-02": 30.0},
                seasons={"default": {"volume": 250, "return_pct": 1.0}},
            ),
        )
        ret = _ret(agr)
        assert _vol(ret, [10]) == pytest.approx(30.0)
        assert _vol(ret, [11]) == pytest.approx(19.0)
        assert ret[11] == pytest.approx(0.0)
        assert "projections exceed the remaining balance" in caplog.text
        assert "2026-02" in caplog.text

    def test_projection_errors(self, tmp_path):
        with pytest.raises(ValueError, match="projection_unit"):
            _expand(
                tmp_path,
                _agreements(return_projections={"2026-01": 1.0}, projection_unit="l/s"),
            )
        agreements = _agreements(return_projections={"2026-01": 1.0})
        agreements.pop("first_stage_year")
        agreements.pop("doh_enel_upper_portion")
        agreements["savings_2025"]["seasons"] = {
            "default": {"volume": 250, "return_pct": 0.1}
        }
        with pytest.raises(ValueError, match="first_stage_year"):
            _expand(tmp_path / "b", agreements)


# ----------------------------------------------------------- savings seepage

_SEEP = {
    "colbun_seepage_ref": "COLBUN_seep",
    # q = 0.004 V: 4 m3/s at the 1000 hm3 reference volume
    "colbun_seepage_segments": [{"volume": 0.0, "slope": 0.004, "constant": 0.0}],
    "colbun_eini": 1000.0,
}
_K = 4.0 / 1000.0  # (m3/s) per hm3 stored


def _frac(hours: float) -> float:
    return _K * hours * 0.0036


def _feb_horizon(tmp_path: Path, **savings: Any) -> tuple[MauleAgreement, str]:
    """Feb..May 2026 horizon with 30 hm3 in the account at stage 1."""
    stages = _Stages(
        [
            {"number": i + 1, "month": m, "duration": _HOURS[m]}
            for i, m in enumerate([2, 3, 4, 5])
        ]
    )
    agreements = _agreements(initial_balance=30.0, **savings)
    agreements["first_stage_year"] = 2026
    agreements.pop("doh_enel_upper_portion")
    agr = MauleAgreement(_maule_cfg(agreements, **_SEEP), stage_parser=stages)
    out = agr.to_json_dict(output_dir=tmp_path)
    return agr, (tmp_path / out["user_constraint_file"]).read_text("utf-8")


class TestSavingsSeepage:
    """``savings_seepage``: none (default, per A25 §4.2) | proportional."""

    def test_default_none_debits_nothing(self, tmp_path):
        agr, _, pampl = _expand(tmp_path / "a", _agreements(), **_SEEP)
        names = {f["name"] for f in agr.flow_rights}
        assert "maule_ahorro_filtracion" not in names
        assert "maule_ahorro_filtracion" not in pampl
        assert "seepage(" not in _row(pampl, "maule_ahorro_saldo_retiro")
        explicit, _, _ = _expand(
            tmp_path / "b", _agreements(savings_seepage="none"), **_SEEP
        )
        # same withdrawals: the balance is not touched by seepage
        assert _ret(explicit) == _ret(agr)

    def test_bad_mode_and_missing_data(self, tmp_path):
        with pytest.raises(ValueError, match="savings_seepage must be"):
            _expand(tmp_path / "a", _agreements(savings_seepage="all"), **_SEEP)
        with pytest.raises(ValueError, match="ReservoirSeepage"):
            _expand(tmp_path / "b", _agreements(savings_seepage="proportional"))

    def test_rows_use_the_lp_seepage_and_stage_start_share(self, tmp_path):
        agr, pampl = _feb_horizon(tmp_path, savings_seepage="proportional")
        retiro = _row(pampl, "maule_ahorro_saldo_retiro")
        assert "flow_right('maule_ahorro_filtracion').flow" in retiro
        row = _row(pampl, "maule_ahorro_filtracion_1")
        # stage 1: the reported 30 hm3 over the Colbún eini 1000 hm3
        assert "0.03 * seepage('COLBUN_seep').flow" in row
        assert "flow_right('maule_ahorro_filtracion_no_debitada').flow" in row
        names = {f["name"] for f in agr.flow_rights}
        assert {"maule_ahorro_filtracion", "maule_ahorro_filtracion_no_debitada"} <= (
            names
        )
        # May (expired, balance 0): no share, no row, no debit column
        assert not re.search(r"maule_ahorro_filtracion_\d.*\n.*\b4\b\}", pampl)
        fmax = _by_name(agr.flow_rights, "maule_ahorro_filtracion")["fmax"]
        assert float(fmax[3][0]) == 0.0
        slack = _by_name(agr.flow_rights, "maule_ahorro_filtracion_no_debitada")
        assert slack["uvalue"] < 0.0  # priced: reported, never free

    def test_level_rate_is_net_of_the_debit(self, tmp_path):
        agr, _ = _feb_horizon(tmp_path / "p", savings_seepage="proportional")
        plain, _ = _feb_horizon(tmp_path / "n")
        q = float(_by_name(agr.flow_rights, "maule_ahorro_devolucion")["fmax"][0][0])
        q0 = float(_by_name(plain.flow_rights, "maule_ahorro_devolucion")["fmax"][0][0])
        assert q0 == pytest.approx(30.0 / ((672 + 744 + 720) * 0.0036))
        assert q < q0
        # Feb, Mar, then April (after the horizon) at the same q: the
        # balance net of its seepage share is exactly empty at 30 Apr.
        bal = 30.0
        for hours in (672, 744, 720):
            bal -= bal * _frac(hours) + q * hours * 0.0036
            assert bal >= -1e-9  # never negative
        assert bal == pytest.approx(0.0, abs=1e-6)

    def test_relevel_after_actuals_counts_the_debit(self, tmp_path):
        actuals = {
            "actual_deposits": {"2025-09": 0.0, "2025-10": 49.0, "2025-11": 0.0},
            "actual_withdrawals": {"2026-01": 25.0},
        }
        agr, _, _ = _expand(
            tmp_path / "p",
            _agreements(savings_seepage="proportional", **actuals),
            **_SEEP,
        )
        plain, _, _ = _expand(tmp_path / "n", _agreements(**actuals), **_SEEP)
        ret, ret0 = _ret(agr), _ret(plain)
        assert _vol(ret, [10]) == pytest.approx(25.0)  # the actual
        assert ret[10] == pytest.approx(ret[11])  # one level q
        assert ret[10] < ret0[10]  # the remaining balance paid seepage
        # Walk the account (credit Oct 49, the January actual, the
        # stage-start seepage share) to 30 Apr: empty, never negative.
        bal = 0.0
        for i, month in enumerate(_MONTHS):
            start = bal
            bal += 49.0 if month == 10 else 0.0
            bal -= ret[i] * _HOURS[month] * 0.0036 + start * _frac(_HOURS[month])
            assert bal >= -1e-9
        bal -= bal * _frac(720) + ret[11] * 720 * 0.0036  # April
        assert bal == pytest.approx(0.0, abs=1e-6)

    def test_seepage_flow_curve(self):
        from gtopt_expand.maule_savings import seepage_flow  # noqa: PLC0415

        segs = [
            {"volume": 660.6, "slope": 0.004061368, "constant": -1.868229129},
            {"volume": 0.0, "slope": 0.0, "constant": 0.0},
            {"volume": 750.0, "slope": 0.011517246, "constant": -7.605085852},
        ]
        assert seepage_flow(segs, 500.0) == 0.0
        assert seepage_flow(segs, 700.0) == pytest.approx(
            0.004061368 * 700 - 1.868229129
        )
        assert seepage_flow(segs, 900.0) == pytest.approx(
            0.011517246 * 900 - 7.605085852
        )
        assert seepage_flow([{"slope": 0.0, "constant": -1.0}], 10.0) == 0.0


# ------------------------------------------- worst-case accumulation (default)

_C = 0.0036
_SEP_FULL = 60.0 * 720 * _C * 0.98  # credited by a full September


def _dep(agr: MauleAgreement, field: str = "target") -> list[float]:
    return _flat(_by_name(agr.flow_rights, "maule_ahorro_deposito").get(field, 0.0))


class TestMaxAllowedAccumulation:
    """savings_accumulation: max_allowed (default, electrical worst case)."""

    _SEASON = {"default": {"volume": 250, "return_pct": 1.0}}

    def test_fills_at_the_caps_until_250(self, tmp_path):
        agr, _, pampl = _expand(tmp_path, _agreements(seasons=self._SEASON))
        dep = _dep(agr)
        # September at its monthly cap (60 m3/s), October until the
        # credited (x0.98) volume reaches 250 hm3, nothing in November.
        assert dep[5] == pytest.approx(60.0)
        oct_rate = (250.0 - _SEP_FULL) / (0.98 * 744 * _C)
        assert dep[6] == pytest.approx(oct_rate)
        assert oct_rate < 140.0
        assert dep[7] == pytest.approx(0.0)
        credit = sum(0.98 * dep[i] * _HOURS[_MONTHS[i]] * _C for i in (5, 6, 7))
        assert credit == pytest.approx(250.0)
        # soft-fixed with a priced shortfall (immediate right too small)
        assert _dep(agr, "fcost")[5] > 0.0
        assert "maule_ahorro_plan" not in pampl  # no LP-chosen plan row

    def test_monthly_cap_binds_below_250(self, tmp_path):
        seasons = {"default": {"volume": 250, "return_pct": 1.0}}
        curve = {"sep": 10, "oct": 10, "nov": 10, "dec": 200, "jan": 200,
                 "feb": 180, "mar": 120, "apr": 80}  # fmt: skip
        agr, _, _ = _expand(tmp_path, _agreements(seasons=seasons, res105_curve=curve))
        assert _dep(agr)[5:8] == pytest.approx([10.0, 10.0, 10.0])

    def test_balance_returned_at_one_constant_flow(self, tmp_path):
        agr, _, _ = _expand(tmp_path, _agreements(seasons=self._SEASON))
        ret = _ret(agr)
        q = 250.0 / (_WINDOW_H * _C)  # Jan..30 Apr
        assert ret[9:12] == pytest.approx([q, q, q])

    def test_actual_deposits_override_and_refill(self, tmp_path):
        agr, _, _ = _expand(
            tmp_path,
            _agreements(seasons=self._SEASON, actual_deposits={"2025-09": 10.0}),
        )
        dep = _dep(agr, "fmax")
        assert 0.98 * dep[5] * 720 * _C == pytest.approx(10.0)  # the actual
        assert _dep(agr, "fmin")[5] == pytest.approx(dep[5])  # fixed
        # re-filled: the 240 hm3 left under the cap fit in October
        assert dep[6] == pytest.approx(240.0 / (0.98 * 744 * _C))
        assert dep[6] > (250.0 - _SEP_FULL) / (0.98 * 744 * _C)
        assert dep[7] == pytest.approx(0.0)

    def test_alternatives(self, tmp_path):
        none, _, _ = _expand(tmp_path / "n", _agreements(savings_accumulation="none"))
        assert max(_dep(none, "fmax")) == 0.0
        assert max(_ret(none)) == 0.0  # nothing saved, nothing to return
        sched, _, _ = _expand(
            tmp_path / "s",
            _agreements(
                savings_accumulation="user_schedule",
                deposit_schedule={"oct": 30.0},
            ),
        )
        assert _vol(_dep(sched), [7]) == pytest.approx(30.0)
        assert _dep(sched)[5] == 0.0


# ------------------------------------------------------- near-term state


def _near(tmp_path: Path, **savings: Any) -> MauleAgreement:
    """Feb 2026 .. Jan 2027: rest of the current season + the next one."""
    months = [2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 1]
    stages = _Stages(
        [
            {"number": i + 1, "month": m, "duration": _HOURS[m]}
            for i, m in enumerate(months)
        ]
    )
    agreements = _agreements(
        seasons={"default": {"volume": 250, "return_pct": 1.0}}, **savings
    )
    agreements["first_stage_year"] = 2026
    agreements.pop("doh_enel_upper_portion")
    agr = MauleAgreement(
        _maule_cfg(agreements, rules_mode="legacy"), stage_parser=stages
    )
    agr.to_json_dict(output_dir=tmp_path)
    return agr


_STATE = {
    "as_of": "2026-02-01",
    "accumulated": 80.0,
    "remaining": 30.0,
    "expected_use": {"2026-02": 12.0},
}


def _rates(agr: MauleAgreement, name: str, field: str = "fmax") -> list[float]:
    return [float(r[0]) for r in _by_name(agr.flow_rights, name)[field]]


class TestNearTerm:
    """savings_near_term: assumed (default) | reported (savings_state)."""

    def test_reported_uses_state_plan_then_worst_case(self, tmp_path):
        agr = _near(tmp_path, savings_near_term="reported", savings_state=_STATE)
        ret = _rates(agr, "maule_ahorro_devolucion")
        assert ret[0] * 672 * _C == pytest.approx(12.0)  # the JVRM plan
        q = 18.0 / ((744 + 720) * _C)  # 30 - 12 over Mar + Apr
        assert ret[1:3] == pytest.approx([q, q])
        vr = _by_name(agr.volume_rights, "maule_vol_ahorro")
        assert float(vr["eini"]) == pytest.approx(30.0)  # the bucket's eini
        # next season (Sep 2026): worst case, September at its cap
        dep = _rates(agr, "maule_ahorro_deposito", "target")
        assert dep[7] == pytest.approx(60.0)

    def test_assumed_ignores_the_table(self, tmp_path):
        agr = _near(tmp_path, savings_state=_STATE)
        assert max(_rates(agr, "maule_ahorro_devolucion")[:3]) == 0.0
        vr = _by_name(agr.volume_rights, "maule_vol_ahorro")
        assert float(vr["eini"]) == 0.0

    def test_weekly_m3s_plan_is_summed_into_its_month(self, tmp_path):
        state = dict(_STATE, unit="m3s", expected_use={"2026-03-02": 5.0,
                                                       "2026-03-09": 5.0})  # fmt: skip
        agr = _near(tmp_path, savings_near_term="reported", savings_state=state)
        ret = _rates(agr, "maule_ahorro_devolucion")
        assert ret[1] * 744 * _C == pytest.approx(2 * 5.0 * 168 * _C)

    def test_validation(self, tmp_path, caplog):
        with pytest.raises(ValueError, match="savings_near_term must be"):
            _near(tmp_path / "a", savings_near_term="live")
        with pytest.raises(ValueError, match="savings_state block"):
            _near(tmp_path / "b", savings_near_term="reported")
        with pytest.raises(ValueError, match="remaining must be >= 0"):
            _near(tmp_path / "c", savings_near_term="reported",
                  savings_state=dict(_STATE, remaining=-1.0))  # fmt: skip
        with pytest.raises(ValueError, match="exceeds accumulated"):
            _near(tmp_path / "d", savings_near_term="reported",
                  savings_state=dict(_STATE, remaining=90.0))  # fmt: skip
        with pytest.raises(ValueError, match="unit must be"):
            _near(tmp_path / "e", savings_near_term="reported",
                  savings_state=dict(_STATE, unit="l/s"))  # fmt: skip
        agr = _near(
            tmp_path / "f",
            savings_near_term="reported",
            savings_state=dict(
                _STATE,
                accumulated=300.0,
                remaining=260.0,
                expected_use={"2026-02": 200.0, "2026-03": 100.0, "2026-10": 5.0},
            ),
        )
        assert "accumulated 300 hm3 exceeds" in caplog.text
        assert "remaining 260 hm3 exceeds" in caplog.text
        assert "expected_use 300 hm3 exceeds the remaining 250" in caplog.text
        assert "outside the current season" in caplog.text
        ret = _rates(agr, "maule_ahorro_devolucion")
        assert ret[0] * 672 * _C == pytest.approx(200.0)
        assert ret[1] * 744 * _C == pytest.approx(50.0)  # truncated


class TestAboveTriggerCurve:
    """A25 §4.b: deficit above 800 hm3 -> Convenio Riego-Endesa maxima."""

    class _Obj:
        def __init__(self, cfg: dict[str, Any]):
            self._cfg = cfg

    _CURVE = {
        9: 60.0,
        10: 140.0,
        11: 180.0,
        12: 200.0,
        1: 200.0,
        2: 180.0,
        3: 120.0,
        4: 80.0,
    }

    def _call(self, cfg: dict[str, Any], **dcfg: Any) -> dict[int, float]:
        # pylint: disable-next=protected-access
        return MauleAgreements2025._above_trigger_curve(
            self._Obj(cfg),  # type: ignore[arg-type]
            dcfg,
            self._CURVE,
        )

    def test_convenio_curve_capped_by_res105(self):
        cfg = {
            # hydro months Apr..Mar
            "pct_riego_mensual": [40, 20, 0, 0, 0, 30, 70, 90, 100, 100, 80, 40],
            "gasto_riego_max": 200.0,
        }
        out = self._call(cfg)
        assert out[2] == pytest.approx(160.0)  # 80 % x 200 < Res. 105 180
        assert out[3] == pytest.approx(80.0)  # 40 % x 200 < 120
        assert out[10] == pytest.approx(140.0)
        assert out[12] == pytest.approx(200.0)

    def test_res105_mode_and_missing_data(self):
        assert self._call({}, above_trigger="convenio") == self._CURVE
        assert (
            self._call(
                {"pct_riego_mensual": [100] * 12, "gasto_riego_max": 50.0},
                above_trigger="res105",
            )
            == self._CURVE
        )

    def test_bad_mode_raises(self):
        with pytest.raises(ValueError):
            self._call({}, above_trigger="c47")


_BUILTIN = (
    Path(__file__).resolve().parents[1] / "templates" / "maule_agreements_2025.json"
)


class TestColbunCurve:
    """A25 §6 target: Colbún V(422.3 m) from the IPLP cubic (956.44 hm3)."""

    @staticmethod
    def _curve() -> dict[str, Any]:
        data = json.loads(_BUILTIN.read_text("utf-8"))
        return data["savings_2025"]["colbun_level"]["elevation_volume_curve"]

    @pytest.mark.parametrize(
        ("h", "v"),
        [
            (397.0, 381.6243),
            (423.0, 979.46),
            (423.628115, 1000.5295),
            (424.0, 1013.1914),
            (436.0, 1504.382),
            (437.0, 1553.246),
        ],
    )
    def test_reproduces_iplp_points(self, h, v):
        assert colbun_volume_at(self._curve(), h) == pytest.approx(v, abs=5e-3)

    def test_volume_at_422_3(self):
        cfg = colbun_level_config(
            {"colbun_level": {"elevation_volume_curve": self._curve()}}
        )
        assert cfg["volume_422_3"] == pytest.approx(956.44, abs=1e-2)

    def test_explicit_volume_wins(self):
        cfg = colbun_level_config(
            {
                "colbun_level": {
                    "volume_422_3": 900.0,
                    "elevation_volume_curve": self._curve(),
                }
            }
        )
        assert cfg["volume_422_3"] == 900.0

    @pytest.mark.parametrize(
        "curve",
        [{"coefficients": [1.0, 2.0]}, {"coefficients": [0, 0, 1, 0], "h_max": 400}],
    )
    def test_bad_curve_raises(self, curve):
        with pytest.raises(ValueError):
            colbun_volume_at(curve, 422.3)

    def test_builtin_data_emit_the_level_row(self, tmp_path):
        data = json.loads(_BUILTIN.read_text("utf-8"))
        data["first_stage_year"] = 2025
        _, _, pampl = _expand(tmp_path, data)
        row = _row(pampl, "maule_ahorro_cota_colbun_1oct")
        assert (
            "reservoir('COLBUN').efin - volume_right('maule_vol_ahorro').efin >= 956.44"
        ) in row
        assert "cota_baja" in pampl  # the Pehuenche 1.6 gate is live

    def test_builtin_level_hard_under_hard_first(self, tmp_path):
        data = json.loads(_BUILTIN.read_text("utf-8"))
        _, _, pampl = _expand(tmp_path, data, rules_mode="hard_first")
        row = _row(pampl, "maule_ahorro_cota_colbun_1oct")
        assert "penalty" not in row.split(";")[0]
