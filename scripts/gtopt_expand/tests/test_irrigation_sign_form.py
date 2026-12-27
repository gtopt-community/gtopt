# -*- coding: utf-8 -*-

"""``irrigation_sign_form``: balance_cost versus legacy.

Under ``balance_cost`` every Laja / Maule agreement state is a remaining
balance (the sign of a reservoir in the SDDP cuts) and every objective
term is a cost: no positive ``uvalue``, no up-counter, every shortfall
cost >= 0 and no negative objective constant.  ``legacy`` keeps the
earlier output unchanged.
"""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

import pytest

from gtopt_expand import irrigation_model as im
from gtopt_expand.laja_agreement import LajaAgreement
from gtopt_expand.maule_agreement import MauleAgreement
from gtopt_expand.tests.test_irrigation_model import (
    _LajaStages,
    _laja_cfg,
)
from gtopt_expand.tests.test_maule_plp_fidelity import _cfg as _maule_cfg
from gtopt_expand.tests.test_maule_plp_fidelity import _stages

_BALANCE = {"irrigation_sign_form": "balance_cost"}


def _by_name(entities: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in entities}


def _pampl(agreement: Any, tmp_path: Path) -> str:
    name = agreement.generate_pampl(tmp_path)
    return (tmp_path / name).read_text(encoding="utf-8")


def _flat(value: Any) -> list[float]:
    if isinstance(value, (int, float)):
        return [float(value)]
    if isinstance(value, list):
        return [v for item in value for v in _flat(item)]
    return []


def _assert_balance_cost(agreement: Any) -> None:
    """The invariants of the test plan, checked independently."""
    for fr in agreement.flow_rights:
        assert all(v <= 0.0 for v in _flat(fr.get("uvalue"))), fr["name"]
        assert all(v >= 0.0 for v in _flat(fr.get("fcost"))), fr["name"]
        assert all(v >= 0.0 for v in _flat(fr.get("fmin", 0.0))), fr["name"]
    for vr in agreement.volume_rights:
        if vr.get("reset_debit_right") is not None:
            assert vr.get("reset_debit_mode") == "remaining"
        if any(v > 0.0 for v in _flat(vr.get("ecost"))):
            assert vr["forfeit"] is True
    for term in agreement.sign_form_constants:
        assert term["constant_usd"] >= 0.0
        assert term["value_usd_per_m3s_h"] >= 0.0


class TestResolve:
    @pytest.mark.parametrize(
        ("cfg", "expected"),
        [
            ({}, "legacy"),
            ({"method": "sddp"}, "legacy"),
            ({"method": "monolithic"}, "legacy"),
            ({"method": "cascade"}, "balance_cost"),
            ({"method": "cascade-reduced"}, "balance_cost"),
            ({"method": "cascade", "irrigation_sign_form": "legacy"}, "legacy"),
            (
                {"method": "sddp", "irrigation_sign_form": "balance_cost"},
                "balance_cost",
            ),
            ({"irrigation_sign_form": " Balance_Cost "}, "balance_cost"),
        ],
    )
    def test_default_and_explicit(self, cfg, expected):
        assert im.resolve_sign_form(cfg) == expected

    def test_unknown(self):
        with pytest.raises(ValueError, match="irrigation_sign_form"):
            im.resolve_sign_form({"irrigation_sign_form": "mixed"})


class TestChecks:
    def test_reward_rejected(self):
        with pytest.raises(ValueError, match="positive uvalue"):
            im.check_balance_cost_entities(
                "x", [{"name": "f", "uvalue": [[0.0], [5.0]]}], []
            )

    def test_negative_fcost_rejected(self):
        with pytest.raises(ValueError, match="negative fcost"):
            im.check_balance_cost_entities("x", [{"name": "f", "fcost": -1.0}], [])

    def test_holding_cost_needs_forfeit(self):
        with pytest.raises(ValueError, match="holding cost"):
            im.check_balance_cost_entities(
                "x", [], [{"name": "v", "purpose": "economy", "ecost": 100.0}]
            )
        im.check_balance_cost_entities(
            "x",
            [],
            [{"name": "v", "purpose": "economy", "ecost": 100.0, "forfeit": True}],
        )

    def test_negative_ecost_rejected(self):
        with pytest.raises(ValueError, match="negative ecost"):
            im.check_balance_cost_entities(
                "x", [], [{"name": "v", "ecost": -1.0, "forfeit": True}]
            )

    def test_up_counters_rejected(self):
        with pytest.raises(ValueError, match="up-counter"):
            im.check_balance_cost_entities(
                "x", [], [{"name": "v", "purpose": "anticipated", "reset_value": 0}]
            )
        with pytest.raises(ValueError, match="reset_debit_mode"):
            im.check_balance_cost_entities(
                "x", [], [{"name": "r", "reset_debit_right": "v"}]
            )
        # documented exception
        im.check_balance_cost_entities(
            "x",
            [],
            [{"name": "v", "purpose": "irrigation", "reset_value": 0.0}],
            exempt_volume_rights=("v",),
        )

    def test_file_backed_schedules_are_skipped(self):
        im.check_balance_cost_entities("x", [{"name": "f", "uvalue": "file"}], [])


class TestLaja:
    def _agreement(self, **overrides: Any) -> LajaAgreement:
        return LajaAgreement(_laja_cfg(**overrides), stage_parser=_LajaStages())

    def test_anticipado_is_the_remaining_allowance(self, tmp_path):
        cfg = _laja_cfg()
        agreement = self._agreement(ini_anticipated=12.0, **_BALANCE)
        vrs = _by_name(agreement.volume_rights)
        antic = vrs["laja_vol_gasto_anticipado"]
        cap = float(cfg["max_anticipated"])
        assert antic["eini"] == pytest.approx(cap - 12.0)
        assert antic["emax"] == pytest.approx(cap)
        assert antic["reset_value"] == pytest.approx(cap)
        assert antic["forfeit"] is True
        assert antic["fmax"] == pytest.approx(float(cfg.get("qmax_anticipated", 0)))
        assert "saving_rate" not in antic
        riego = vrs["laja_vol_der_riego"]
        assert riego["reset_debit_right"] == "laja_vol_gasto_anticipado"
        assert riego["reset_debit_mode"] == "remaining"
        # the debit source precedes the debited right
        names = [vr["name"] for vr in agreement.volume_rights]
        assert names.index("laja_vol_gasto_anticipado") < names.index(
            "laja_vol_der_riego"
        )
        text = _pampl(agreement, tmp_path)
        row = text.split("constraint laja_ledger_anticipado", 1)[1].split(";", 1)[0]
        assert "volume_right('laja_vol_gasto_anticipado').extraction" in row
        assert ".saving" not in row
        _assert_balance_cost(agreement)

    def test_legacy_keeps_the_up_counter(self, tmp_path):
        agreement = self._agreement()
        antic = _by_name(agreement.volume_rights)["laja_vol_gasto_anticipado"]
        assert antic["reset_value"] == 0
        assert antic["fmax"] == 0
        assert "saving_rate" in antic
        riego = _by_name(agreement.volume_rights)["laja_vol_der_riego"]
        assert "reset_debit_mode" not in riego
        assert ".saving = " in _pampl(agreement, tmp_path)

    def test_forfeit_unconditional(self):
        # The PLP profile keeps unused rights (no forfeit) under legacy.
        legacy = _by_name(self._agreement(irrigation_model="plp").volume_rights)
        assert legacy["laja_vol_der_riego"]["forfeit"] is False
        balance = _by_name(
            self._agreement(irrigation_model="plp", **_BALANCE).volume_rights
        )
        for name in (
            "laja_vol_der_riego",
            "laja_vol_der_electrico",
            "laja_vol_der_mixto",
            "laja_vol_gasto_anticipado",
        ):
            assert balance[name]["forfeit"] is True, name

    @pytest.mark.parametrize("model", ["agreement", "plp"])
    def test_invariants(self, model, tmp_path):
        agreement = self._agreement(irrigation_model=model, **_BALANCE)
        _assert_balance_cost(agreement)
        # Laja has no reward to invert: no constant.
        assert not agreement.sign_form_constants
        out = agreement.to_json_dict(output_dir=tmp_path)
        assert out["volume_right_array"]
        report = json.loads((tmp_path / "laja_sign_form.json").read_text())
        assert report["irrigation_sign_form"] == "balance_cost"
        assert report["objective_constant_usd"] == 0.0

    def test_cascade_method_selects_balance_cost(self):
        agreement = self._agreement(method="cascade")
        assert agreement.balance_cost
        riego = _by_name(agreement.volume_rights)["laja_vol_der_riego"]
        assert riego["reset_debit_mode"] == "remaining"


class TestMaule:
    _RIGHTS = ("maule_gasto_normal_riego", "maule_gasto_ordinario_riego")

    def _agreement(self, months=(10, 11), **overrides: Any) -> MauleAgreement:
        return MauleAgreement(
            _maule_cfg(**overrides), stage_parser=_stages(list(months))
        )

    def test_default_has_no_reward_and_no_constant_for_r1(self, tmp_path):
        agreement = self._agreement(
            irrigation_options={"maule_shortage_price": "twice"}, **_BALANCE
        )
        frs = _by_name(agreement.flow_rights)
        # deficit_capped: v = c = 1000 -> c*u + 0*qter, no constant.
        for name in self._RIGHTS:
            assert "uvalue" not in frs[name], name
        assert "uvalue" not in frs["maule_deficit_riego"]
        u = frs["maule_riego_no_cargado"]
        assert u["uvalue"] == pytest.approx(-1000.0)
        assert u["target"] == 0
        assert "maule_riego_entregado" not in frs
        text = _pampl(agreement, tmp_path)
        row = text.split("constraint maule_riego_cargado", 1)[1].split(";", 1)[0]
        lhs, rhs = row.split(":\n", 1)[1].split(" = ")
        assert "maule_riego_no_cargado" in lhs
        assert "maule_deficit_riego" in rhs
        assert "maule_riego_servido" not in text
        _assert_balance_cost(agreement)

    def test_res105_reward_is_a_shortfall_cost(self):
        agreement = self._agreement(**_BALANCE)
        qa = _by_name(agreement.flow_rights)["maule_resolucion_105"]
        assert "uvalue" not in qa
        assert qa["fcost"] == pytest.approx(1000.0)
        assert qa["target"] == qa["fmax"]
        # Melado deficit stays c105 + v105 (an exact constant shift).
        melado = _by_name(agreement.flow_rights)["deficit_Melado"]
        assert melado["uvalue"] == pytest.approx(-2000.0)
        terms = {t["term"]: t for t in agreement.sign_form_constants}
        res = terms["maule_resolucion_105"]
        assert res["stage_hours"] == [744.0, 744.0]
        assert res["target_m3s"] == pytest.approx(
            _flat(qa["target"])[:: len(_flat(qa["target"])) // 2]
        )
        assert res["constant_usd"] == pytest.approx(
            1000.0 * 744.0 * sum(res["target_m3s"])
        )
        assert res["constant_usd"] > 0.0

    def test_reward_above_cost_becomes_a_shortfall(self, tmp_path):
        """cen.rar data: ValorRiego 1100 > CostoRiegoNS 1000 (plp mode)."""
        agreement = self._agreement(
            irrigation_options={
                "maule_reward_mode": "plp",
                "maule_shortage_price": "twice",
            },
            **_BALANCE,
        )
        frs = _by_name(agreement.flow_rights)
        for name in self._RIGHTS:
            assert "uvalue" not in frs[name]
        carrier = frs["maule_riego_entregado"]
        assert carrier["fcost"] == pytest.approx(100.0)
        assert carrier["target"] == carrier["fmax"]
        # PLP leaves qmnr + qmor free (genpdmaule.f:203): the bound is
        # GastoRiegoMax 200 m3/s in the season, not the monthly curve.
        assert _flat(carrier["target"]) == pytest.approx([200.0])
        terms = {t["term"]: t for t in agreement.sign_form_constants}
        assert terms["maule_riego_entregado"]["constant_usd"] == pytest.approx(
            100.0 * 744.0 * (200.0 + 200.0)
        )
        assert terms["maule_resolucion_105"]["value_usd_per_m3s_h"] == 1100.0
        text = _pampl(agreement, tmp_path)
        row = text.split("constraint maule_riego_servido", 1)[1].split(";", 1)[0]
        assert "maule_riego_entregado" in row.split(" = ")[1]
        _assert_balance_cost(agreement)
        out = agreement.to_json_dict(output_dir=tmp_path)
        assert "flow_right_array" in out
        report = json.loads((tmp_path / "maule_sign_form.json").read_text())
        assert report["objective_constant_usd"] == pytest.approx(
            sum(t["constant_usd"] for t in agreement.sign_form_constants)
        )
        assert report["objective_constant_usd"] > 0.0

    def test_constants_follow_the_case_horizon(self, tmp_path):
        """The stage parser may list more stages than the case keeps."""
        agreement = MauleAgreement(
            _maule_cfg(**_BALANCE),
            stage_parser=_stages([10, 11, 12]),
            options={"stage_discount_factors": [1.0, 0.5]},
        )
        res = {t["term"]: t for t in agreement.sign_form_constants}[
            "maule_resolucion_105"
        ]
        assert len(res["target_m3s"]) == 2
        by_stage = res["constant_usd_by_stage"]
        assert res["constant_usd_discounted"] == pytest.approx(
            by_stage[0] + 0.5 * by_stage[1]
        )
        agreement.to_json_dict(output_dir=tmp_path)
        report = json.loads((tmp_path / "maule_sign_form.json").read_text())
        assert report["objective_constant_usd_discounted"] == pytest.approx(
            res["constant_usd_discounted"]
        )

    def test_reward_below_cost_is_a_cost(self):
        agreement = self._agreement(
            valor_riego_maule=800.0,
            irrigation_options={"maule_shortage_price": "twice"},
            **_BALANCE,
        )
        frs = _by_name(agreement.flow_rights)
        for name in self._RIGHTS:
            assert frs[name]["uvalue"] == pytest.approx(-200.0)
        assert "maule_riego_entregado" not in frs
        _assert_balance_cost(agreement)

    def test_plp_profile_invariants(self):
        agreement = self._agreement(irrigation_model="plp", **_BALANCE)
        _assert_balance_cost(agreement)
        vrs = _by_name(agreement.volume_rights)
        for name in (
            "maule_vol_gasto_elec_mensual",
            "maule_vol_gasto_elec_anual",
            "maule_vol_gasto_riego_temp",
            "maule_vol_compensacion_elec",
        ):
            assert vrs[name]["forfeit"] is True, name

    def test_machicura_variant(self, tmp_path):
        agreement = self._agreement(machicura_model="embalse", **_BALANCE)
        frs = _by_name(agreement.flow_rights)
        # no qdrah row in this variant: the whole reward is a shortfall.
        assert frs["maule_riego_entregado"]["fcost"] == pytest.approx(1000.0)
        assert "maule_riego_no_cargado" not in frs
        assert "constraint maule_riego_servido" in _pampl(agreement, tmp_path)
        _assert_balance_cost(agreement)

    def test_legacy_is_unchanged(self, tmp_path):
        legacy = self._agreement(irrigation_sign_form="legacy")
        default = self._agreement()
        assert legacy.flow_rights == default.flow_rights
        assert legacy.volume_rights == default.volume_rights
        assert _pampl(legacy, tmp_path / "a") == _pampl(default, tmp_path / "b")
        frs = _by_name(legacy.flow_rights)
        assert frs["maule_gasto_normal_riego"]["uvalue"] == pytest.approx(1000.0)
        assert "maule_riego_no_cargado" not in frs
        assert not legacy.sign_form_constants
        legacy.to_json_dict(output_dir=tmp_path / "c")
        assert not (tmp_path / "c" / "maule_sign_form.json").exists()

    def test_invernada_holding_cost_keeps_forfeit(self):
        agreement = self._agreement(
            months=(6, 1),
            irrigation_options={"invernada_economy": "plp_flags"},
            flag_embalsa_1=False,
            inflow_ref_invernada="CIPRESES",
            anchor_gen_ref_maule="waterway('LMAULE_gen').flow",
            v_econ_inver_ini=12.5,
            econ_inver_uso_reserva=True,
            econ_inver_acumulables=False,
            econ_inver_costo=7.0,
            **_BALANCE,
        )
        econ = _by_name(agreement.volume_rights)["invernada_vol_econ"]
        assert econ["ecost"] > 0.0
        assert econ["forfeit"] is True
        _assert_balance_cost(agreement)


class TestSavingsLevelRow:
    """A25 §6 1 Oct Colbún row without the savings state (balance_cost)."""

    @staticmethod
    def _pampl(
        tmp_path: Path,
        months: list[int] | None = None,
        initial_balance: float = 0.0,
        **extra: Any,
    ):
        # pylint: disable=import-outside-toplevel
        from gtopt_expand.tests.test_maule_savings import (
            _agreements,
            _maule_cfg,
            _row,
            _stages as _sav_stages,
        )

        agr = MauleAgreement(
            _maule_cfg(_agreements(initial_balance=initial_balance), **extra),
            stage_parser=_sav_stages(months),
        )
        out = agr.to_json_dict(output_dir=tmp_path)
        text = (tmp_path / out["user_constraint_file"]).read_text("utf-8")
        return agr, _row(text, "maule_ahorro_cota_colbun_1oct")

    def test_flow_form(self, tmp_path):
        agr, row = self._pampl(tmp_path, **_BALANCE)
        sv = "volume_right('maule_vol_ahorro')"
        assert f"{sv}.efin" not in row
        assert f"0.0036 * sum{{b in stage}} dur[b] * {sv}.saving" in row
        assert f"+ 0.0036 * sum{{b in stage}} dur[b] * {sv}.extraction" in row
        assert ">= 950.0, for(stage in {6})" in row
        _assert_balance_cost(agr)
        notes = [r for r in agr.rules_report if r["action"] == "balance_cost"]
        assert notes and notes[0]["kind"] == "maule_colbun_422_3"

    def test_legacy_keeps_the_state(self, tmp_path):
        _, row = self._pampl(tmp_path)
        assert "volume_right('maule_vol_ahorro').efin >= 950.0" in row

    @pytest.mark.parametrize(("initial", "flow_form"), [(0.0, True), (30.0, False)])
    def test_horizon_starting_in_september(self, tmp_path, caplog, initial, flow_form):
        # The September window opens the horizon: its entering balance
        # is the initial balance, provably 0 only when it is 0.
        months = [9, 10, 11, 12, 1, 2, 3, 4, 5, 6, 7, 8]
        _, row = self._pampl(
            tmp_path, months=months, initial_balance=initial, **_BALANCE
        )
        sv = "volume_right('maule_vol_ahorro')"
        assert (f"{sv}.efin" not in row) is flow_form
        assert ("keeps the savings state" in caplog.text) is not flow_form


class TestSavingsMonotone:
    """balance_cost: every savings row moves the balance one way (asset)."""

    @staticmethod
    def _expand(tmp_path: Path, **extra: Any):
        # pylint: disable=import-outside-toplevel
        from gtopt_expand.tests.test_maule_savings import (
            _agreements,
            _maule_cfg,
            _stages as _sav_stages,
        )

        agr = MauleAgreement(
            _maule_cfg(_agreements(), **extra), stage_parser=_sav_stages()
        )
        out = agr.to_json_dict(output_dir=tmp_path)
        text = (tmp_path / out["user_constraint_file"]).read_text("utf-8")
        return agr, text

    def test_no_room_row_and_forfeit_at_cap(self, tmp_path):
        agr, text = self._expand(tmp_path, **_BALANCE)
        assert "maule_ahorro_cupo_colbun" not in text
        sv = _by_name(agr.volume_rights)["maule_vol_ahorro"]
        assert sv["forfeit"] is True
        assert any(
            r["kind"] == "maule_savings_room" and r["action"] == "dropped"
            for r in agr.rules_report
        )
        _assert_balance_cost(agr)

    def test_hard_return_with_balance_guard(self, tmp_path):
        agr, text = self._expand(tmp_path, **_BALANCE)
        ret = _by_name(agr.flow_rights)["maule_ahorro_devolucion"]
        assert "fcost" not in ret and "target" not in ret
        assert ret["fmin"] == ret["fmax"] and any(_flat(ret["fmin"]))
        guard = text.split("constraint maule_ahorro_resguardo_devolucion_1", 1)[1]
        assert "volume_right('maule_vol_ahorro').efin >= " in guard.split(";")[0]
        assert "penalty" not in guard.split(":", 1)[0]

    def test_mandatory_savings_are_not_undelivered_water(self, tmp_path):
        agr, text = self._expand(tmp_path, **_BALANCE)
        rights = _by_name(agr.flow_rights)
        qa = rights["maule_resolucion_105"]
        rows: dict[int, float] = {}
        for kind in ("deposito", "devolucion"):
            for cap, uids in re.findall(
                rf"maule_ahorro_{kind}_curva_\d+ .*?<= ([0-9.e+-]+),"
                r" for\(stage in \{([0-9, ]+)\}\)",
                text,
                re.S,
            ):
                flow = _flat(rights[f"maule_ahorro_{kind}"]["fmin"])
                blocks = len(flow) // len(rights[f"maule_ahorro_{kind}"]["fmin"])
                for uid in map(int, uids.split(",")):
                    rows[uid] = float(cap) - flow[(uid - 1) * blocks]
        target = [row[0] for row in qa["target"]]
        curve = [row[0] for row in qa["fmax"]]
        assert any(left < curve[uid - 1] for uid, left in rows.items())
        for i, (want, right) in enumerate(zip(target, curve)):
            assert want == pytest.approx(min(right, rows.get(i + 1, right)))
        # the dropped constant follows the target
        term = {t["term"]: t for t in agr.sign_form_constants}["maule_resolucion_105"]
        assert term["target_m3s"] == pytest.approx(target)

    def test_unfixed_return_keeps_the_target(self, tmp_path):
        """soft return: what is not returned stays undelivered water."""
        agr, _ = self._expand(
            tmp_path,
            irrigation_options={"maule_savings_return": "soft"},
            **_BALANCE,
        )
        rights = _by_name(agr.flow_rights)
        qa, ret = rights["maule_resolucion_105"], rights["maule_ahorro_devolucion"]
        months = [i for i, row in enumerate(ret["fmax"]) if row[0] > 0]
        assert months
        for i in months:
            assert qa["target"][i][0] == qa["fmax"][i][0]

    def test_undeducted_spill_tie_breaker_under_hard(self, tmp_path):
        agr, _ = self._expand(tmp_path, **_BALANCE)
        e = _by_name(agr.flow_rights)["maule_ahorro_vertimiento_no_descontado"]
        assert 0 < -e["uvalue"] <= 1.0
        soft, _ = self._expand(
            tmp_path / "s",
            irrigation_options={"maule_savings_return": "soft"},
            **_BALANCE,
        )
        es = _by_name(soft.flow_rights)["maule_ahorro_vertimiento_no_descontado"]
        assert -es["uvalue"] > 100.0  # soft keeps the irrigation value

    def test_soft_return_option(self, tmp_path):
        agr, text = self._expand(
            tmp_path,
            irrigation_options={"maule_savings_return": "soft"},
            **_BALANCE,
        )
        ret = _by_name(agr.flow_rights)["maule_ahorro_devolucion"]
        assert ret["target"] == ret["fmax"]
        slack = _by_name(agr.flow_rights)["maule_ahorro_vertimiento_no_descontado"]
        assert ret["fcost"] == pytest.approx(-slack["uvalue"])  # irrigation value
        assert "fmin" not in ret
        assert "maule_ahorro_resguardo_devolucion" not in text
        _assert_balance_cost(agr)

    def test_return_option_is_inert_in_legacy(self, tmp_path):
        _, hard = self._expand(tmp_path / "h")
        _, soft = self._expand(
            tmp_path / "s", irrigation_options={"maule_savings_return": "soft"}
        )
        assert hard == soft

    def test_guard_is_the_remaining_return(self, tmp_path):
        agr, text = self._expand(tmp_path, **_BALANCE)
        ret = _by_name(agr.flow_rights)["maule_ahorro_devolucion"]["fmax"]
        rows = re.findall(
            r"maule_vol_ahorro'\)\.efin >= ([0-9.e+-]+), for\(stage in \{([0-9, ]+)\}\)",
            text.split("maule_ahorro_resguardo_devolucion_1", 1)[1],
        )
        floor = {int(u): float(v) for v, uids in rows for u in uids.split(",")}
        assert floor and all(0.0 < v <= 250.0 for v in floor.values())
        # no floor at or after the last return stage (nothing is due then)
        last_ret = max(i + 1 for i, r in enumerate(_flat(ret)) if r > 0)
        assert max(floor) < last_ret

    def test_legacy_keeps_room_and_hard_return(self, tmp_path):
        agr, text = self._expand(tmp_path)
        assert "maule_ahorro_cupo_colbun_1" in text
        assert "maule_ahorro_resguardo_devolucion" not in text
        assert "forfeit" not in _by_name(agr.volume_rights)["maule_vol_ahorro"]


@pytest.mark.parametrize("savings", [False, True])
@pytest.mark.parametrize("model", ["agreement", "plp"])
def test_no_up_counter_state(model, savings, tmp_path):
    """No balance_cost VolumeRight is an up-counter, savings included.

    A state reset to 0 must be a forfeitable balance (an asset whose
    expiry forfeits it), never a counter restarted at 0; a debit source
    must use ``remaining``.  The one documented exception is the
    Pehuenche savings volume (its compensation is forced by the return).
    """
    # pylint: disable=import-outside-toplevel
    from gtopt_expand.tests.test_maule_savings import (
        _agreements,
        _maule_cfg as _sav_cfg,
        _stages as _sav_stages,
    )

    laja = LajaAgreement(
        _laja_cfg(irrigation_model=model, **_BALANCE), stage_parser=_LajaStages()
    )
    maule = MauleAgreement(
        _sav_cfg(
            _agreements() if savings else None,
            irrigation_model=model,
            irrigation_options={"maule_savings": "model"},
            **_BALANCE,
        ),
        stage_parser=_sav_stages(),
    )
    for agr in (laja, maule):
        agr.to_json_dict(output_dir=tmp_path)
        for vr in agr.volume_rights:
            name = vr["name"]
            if name == "maule_vol_ahorro_pehuenche" or vr.get("purpose") == "economy":
                continue
            if vr.get("reset_value") == 0:
                assert vr.get("forfeit") is True, name
            if vr.get("reset_debit_right") is not None:
                assert vr["reset_debit_mode"] == "remaining", name
        _assert_balance_cost(agr)
    assert ("maule_vol_ahorro" in _by_name(maule.volume_rights)) is savings
