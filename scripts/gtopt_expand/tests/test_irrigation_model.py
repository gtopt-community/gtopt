# -*- coding: utf-8 -*-

"""Agreement-text vs PLP variants of the irrigation agreements.

Every selectable item of :mod:`gtopt_expand.irrigation_model` is
exercised in both forms: the agreement default and the PLP (``legacy``)
form, plus the value that keeps the earlier gtopt behaviour reachable.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_expand import irrigation_model as im
from gtopt_expand.laja_agreement import LajaAgreement
from gtopt_expand.maule_agreement import PLP_UNBOUNDED_FLOW, MauleAgreement
from gtopt_expand.tests.test_maule_plp_fidelity import _cfg as _maule_cfg
from gtopt_expand.tests.test_maule_plp_fidelity import _stages
from plp2gtopt.laja_parser import LajaParser

_PLPLAJAM = (
    Path(__file__).resolve().parents[2]
    / "cases"
    / "plp_min_irrigation"
    / "plplajam.dat"
)
_CAL_MONTHS = [4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 3]


class _LajaStages:
    def get_all(self) -> list[dict[str, Any]]:
        return [
            {"number": i + 1, "month": m, "year": 1, "duration": 744.0}
            for i, m in enumerate(_CAL_MONTHS)
        ]


def _laja_cfg(**overrides: Any) -> dict[str, Any]:
    parser = LajaParser(_PLPLAJAM)
    parser.parse()
    cfg = dict(parser.config)
    cfg.update(overrides)
    return cfg


def _by_name(entities: list[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in entities}


def _pampl(agreement: Any, tmp_path: Path) -> str:
    name = agreement.generate_pampl(tmp_path)
    return (tmp_path / name).read_text(encoding="utf-8")


def _rule(segments: list[dict[str, float]], volume: float) -> float:
    active = [sg for sg in segments if sg["volume"] <= volume][-1]
    return active["constant"] + active["slope"] * volume


# ---------------------------------------------------------------------------
# Resolution
# ---------------------------------------------------------------------------


class TestResolve:
    def test_default_is_agreement(self):
        resolved = im.resolve({})
        assert resolved == {n: s.agreement for n, s in im.ITEMS.items()}

    @pytest.mark.parametrize("alias", ["plp", "legacy", "PLP", " Legacy "])
    def test_plp_and_legacy_alias(self, alias):
        resolved = im.resolve({"irrigation_model": alias})
        assert resolved == {n: s.plp for n, s in im.ITEMS.items()}

    def test_override_wins_over_model(self):
        resolved = im.resolve(
            {
                "irrigation_model": "plp",
                "irrigation_options": {"invernada_rule": "always"},
            }
        )
        assert resolved["invernada_rule"] == "always"
        assert resolved["anchor_spill"] == "generation_spill"

    def test_models_differ_on_the_differing_items(self):
        differing = {n for n, s in im.ITEMS.items() if s.agreement != s.plp}
        assert differing == {
            "laja_forced_flows",
            "invernada_rule",
            "invernada_economy",
            "res105_shortfall",
            "maule_flow_caps",
            "anchor_spill",
            "maule_savings",
        }

    def test_every_default_is_a_choice(self):
        for spec in im.ITEMS.values():
            assert spec.agreement in spec.choices
            assert spec.plp in spec.choices

    @pytest.mark.parametrize(
        "cfg",
        [
            {"irrigation_model": "pl"},
            {"irrigation_options": {"no_such_item": "x"}},
            {"irrigation_options": {"invernada_rule": "sometimes"}},
            {"irrigation_options": ["invernada_rule=always"]},
        ],
    )
    def test_invalid_values_raise(self, cfg):
        with pytest.raises(ValueError):
            im.resolve(cfg)

    def test_parse_option(self):
        assert im.parse_option("anchor_spill = generation_spill") == (
            "anchor_spill",
            "generation_spill",
        )
        with pytest.raises(ValueError):
            im.parse_option("anchor_spill")
        with pytest.raises(ValueError):
            im.parse_option("anchor_spill=bogus")

    def test_help_text_lists_every_item(self):
        text = im.help_text()
        for name in [*im.ITEMS, *im.NUMERIC_ITEMS]:
            assert name in text

    def test_variant_exposed_to_the_pampl(self):
        agreement = MauleAgreement(_maule_cfg(irrigation_model="legacy"))
        assert agreement._cfg["irrigation_variant"]["anchor_spill"] == (
            "generation_spill"
        )


# ---------------------------------------------------------------------------
# Maule
# ---------------------------------------------------------------------------


class TestMauleReserveLedger:
    """1947 art. 3b/5b vs the 2026-11 accrual (PLP FijaMaule)."""

    def test_reserve_start_holds_full_reserve_in_normal_regime(self):
        agreement = MauleAgreement(
            _maule_cfg(v_ini_maule=900.0), stage_parser=_stages([4])
        )
        vrs = _by_name(agreement.volume_rights)
        assert vrs["maule_vol_reserva_ord_riego"]["eini"] == pytest.approx(0.8 * 452)
        assert vrs["maule_vol_reserva_ord_elec"]["eini"] == pytest.approx(0.2 * 452)

    def test_reserve_start_rule_is_continuous_and_capped(self):
        agreement = MauleAgreement(
            _maule_cfg(v_ini_maule=400.0), stage_parser=_stages([1])
        )
        vrs = _by_name(agreement.volume_rights)
        for name, p in (
            ("maule_vol_reserva_ord_riego", 0.8),
            ("maule_vol_reserva_ord_elec", 0.2),
        ):
            segs = vrs[name]["bound_rule"]["segments"]
            assert _rule(segs, 100.0) == pytest.approx(0.0)
            assert _rule(segs, 400.0) == pytest.approx(p * (400.0 - 129.0))
            assert _rule(segs, 580.999) == pytest.approx(p * 452, abs=1e-3)
            assert _rule(segs, 581.0) == pytest.approx(p * 452)
            assert _rule(segs, 1450.0) == pytest.approx(vrs[name]["emax"])
            # fill rate refills emax within RESERVE_FILL_HOURS
            assert vrs[name]["saving_rate"] >= vrs[name]["emax"] / (0.0036 * 24.0)

    def test_reserve_start_rows(self, tmp_path):
        agreement = MauleAgreement(
            _maule_cfg(v_ini_maule=400.0, inflow_ref_maule="LMAULE"),
            stage_parser=_stages([1]),
        )
        frs = _by_name(agreement.flow_rights)
        gate = frs["maule_regimen_normal"]
        assert gate["fmin"] == gate["fmax"] == 1
        assert _rule(gate["bound_rule"]["segments"], 580.0) == 0
        assert _rule(gate["bound_rule"]["segments"], 581.0) == 1
        text = _pampl(agreement, tmp_path)
        fill_r = 0.8 * 452 / (0.0036 * 24.0)
        assert (
            "volume_right('maule_vol_reserva_ord_riego').saving <= 0.8 *"
            f" flow('LMAULE').flow + {fill_r} *"
            " flow_right('maule_regimen_normal').flow"
        ) in text

    def test_reserve_start_rows_without_inflow(self, tmp_path):
        agreement = MauleAgreement(_maule_cfg(v_ini_maule=400.0))
        text = _pampl(agreement, tmp_path)
        assert (
            "volume_right('maule_vol_reserva_ord_elec').saving <= "
            f"{0.2 * 452 / (0.0036 * 24.0)} * flow_right('maule_regimen_normal').flow"
        ) in text

    def test_accrue_keeps_2026_11_form(self, tmp_path):
        agreement = MauleAgreement(
            _maule_cfg(
                v_ini_maule=400.0,
                inflow_ref_maule="LMAULE",
                irrigation_options={"maule_reserve_ledger": "accrue"},
            ),
            stage_parser=_stages([1]),
        )
        assert "maule_regimen_normal" not in _by_name(agreement.flow_rights)
        vrs = _by_name(agreement.volume_rights)
        assert vrs["maule_vol_reserva_ord_riego"]["saving_rate"] == 200.0
        text = _pampl(agreement, tmp_path)
        assert "maule_regimen_normal" not in text
        assert (
            "volume_right('maule_vol_reserva_ord_riego').saving <= 0.8 *"
            " flow('LMAULE').flow;"
        ) in text

    def test_plp_model_uses_reserve_start(self):
        """PLP's zero + entry provision has no distinct gtopt form."""
        assert im.ITEMS["maule_reserve_ledger"].plp == "reserve_start"


class TestMauleZoneThresholds:
    """Laguna del Maule zone thresholds: data, 1947 design, 2026 curve."""

    @staticmethod
    def _zones(**options: str) -> im.MauleZoneThresholds:
        cfg = {"irrigation_options": options} if options else {}
        return im.maule_zone_thresholds(im.resolve(cfg), 170.0, 460.0)

    @pytest.mark.parametrize("model", ["agreement", "plp"])
    def test_both_models_keep_the_data(self, model):
        resolved = im.resolve({"irrigation_model": model})
        assert resolved["maule_zone_thresholds"] == "plp"
        zones = im.maule_zone_thresholds(resolved, 170.0, 460.0)
        assert (zones.extraordinary, zones.ordinary, zones.upper_min) == (
            170.0,
            460.0,
            630.0,
        )
        assert zones.source == "plp"

    def test_design1947(self):
        zones = im.maule_zone_thresholds(
            {"maule_zone_thresholds": "design1947"}, 129.0, 452.0
        )
        assert (zones.extraordinary, zones.ordinary, zones.upper_min) == (
            170.0,
            500.0,
            670.0,
        )

    def test_curve2025_keeps_data_extraordinary(self):
        zones = self._zones(maule_zone_thresholds="curve2025")
        assert (zones.extraordinary, zones.ordinary, zones.upper_min) == (
            170.0,
            500.0,
            670.0,
        )
        old = im.maule_zone_thresholds(
            {"maule_zone_thresholds": "curve2025"}, 129.0, 452.0
        )
        assert (old.extraordinary, old.upper_min) == (129.0, 670.0)

    def test_upper_override(self):
        zones = self._zones(maule_upper_min_hm3="670")
        assert (zones.extraordinary, zones.ordinary) == (170.0, 500.0)
        assert zones.source == "plp+overrides"

    def test_extraordinary_override_keeps_ordinary_size(self):
        zones = self._zones(maule_extraordinary_hm3="150")
        assert (zones.extraordinary, zones.ordinary, zones.upper_min) == (
            150.0,
            460.0,
            610.0,
        )

    def test_extraordinary_override_under_curve2025_keeps_upper(self):
        zones = self._zones(
            maule_zone_thresholds="curve2025", maule_extraordinary_hm3="150"
        )
        assert (zones.extraordinary, zones.upper_min) == (150.0, 670.0)

    def test_ordinary_override(self):
        zones = self._zones(maule_ordinary_hm3="480")
        assert zones.upper_min == pytest.approx(650.0)

    def test_consistent_upper_and_ordinary(self):
        zones = self._zones(maule_ordinary_hm3="500", maule_upper_min_hm3="670")
        assert zones.upper_min == 670.0

    def test_override_wins_over_plp_model(self):
        resolved = im.resolve(
            {
                "irrigation_model": "plp",
                "irrigation_options": {"maule_upper_min_hm3": 670},
            }
        )
        zones = im.maule_zone_thresholds(resolved, 170.0, 460.0)
        assert zones.upper_min == 670.0

    @pytest.mark.parametrize(
        "options",
        [
            {"maule_ordinary_hm3": "480", "maule_upper_min_hm3": "670"},
            {"maule_upper_min_hm3": "170"},
            {"maule_upper_min_hm3": "100"},
        ],
    )
    def test_inconsistent_thresholds_raise(self, options):
        with pytest.raises(ValueError):
            self._zones(**options)

    @pytest.mark.parametrize("value", ["abc", "-1", "nan", "inf", ""])
    def test_bad_numbers_raise(self, value):
        with pytest.raises(ValueError):
            im.parse_option(f"maule_upper_min_hm3={value}")

    def test_bad_mode_raises(self):
        with pytest.raises(ValueError):
            im.parse_option("maule_zone_thresholds=curve2026")

    def test_parse_numeric(self):
        assert im.parse_option("maule_upper_min_hm3 = 670") == (
            "maule_upper_min_hm3",
            "670",
        )

    def test_agreement_entities_follow_the_thresholds(self, tmp_path):
        cfg = _maule_cfg(
            v_ini_maule=650.0,
            v_reserva_extraord=170.0,
            v_reserva_ordinaria=460.0,
            irrigation_options={"maule_zone_thresholds": "curve2025"},
        )
        agreement = MauleAgreement(cfg, stage_parser=_stages([1]))
        assert (cfg["v_reserva_extraord"], cfg["v_reserva_ordinaria"]) == (
            170.0,
            500.0,
        )
        assert cfg["v_reserva_ordinaria_data"] == 460.0
        frs = _by_name(agreement.flow_rights)
        gate = frs["maule_regimen_normal"]["bound_rule"]["segments"]
        assert _rule(gate, 669.9) == 0
        assert _rule(gate, 670.0) == 1
        vrs = _by_name(agreement.volume_rights)
        # 650 hm3 is in the ordinary reserve under the new boundary
        riego = vrs["maule_vol_reserva_ord_riego"]
        assert riego["emax"] == pytest.approx(0.8 * 500.0)
        assert riego["eini"] == pytest.approx(0.8 * (650.0 - 170.0))
        text = _pampl(agreement, tmp_path)
        assert "param v_zone_normal = 670.0;" in text
        assert "reservoir('LMAULE').energy >= 170.0;" in text

    def test_plp_entities_keep_630(self, tmp_path):
        cfg = _maule_cfg(
            v_ini_maule=650.0,
            v_reserva_extraord=170.0,
            v_reserva_ordinaria=460.0,
            irrigation_model="plp",
        )
        agreement = MauleAgreement(cfg, stage_parser=_stages([1]))
        gate = _by_name(agreement.flow_rights)["maule_regimen_normal"]
        assert _rule(gate["bound_rule"]["segments"], 630.0) == 1
        vrs = _by_name(agreement.volume_rights)
        # 650 hm3 is in the upper portion: full-reserve provision
        assert vrs["maule_vol_reserva_ord_riego"]["eini"] == pytest.approx(0.8 * 460)
        assert "param v_zone_normal = 630.0;" in _pampl(agreement, tmp_path)

    def test_rebuild_from_same_config_is_stable(self):
        cfg = _maule_cfg(irrigation_options={"maule_ordinary_hm3": "400"})
        MauleAgreement(cfg)
        MauleAgreement(cfg)
        assert (cfg["v_reserva_extraord"], cfg["v_reserva_ordinaria"]) == (
            129.0,
            400.0,
        )
        cfg["irrigation_options"] = {}
        MauleAgreement(cfg)
        assert cfg["v_reserva_ordinaria"] == 452.0


class TestInvernadaRule:
    def test_always_ignores_relax_invern(self, tmp_path):
        agreement = MauleAgreement(
            _maule_cfg(flag_embalsa_1=True, inflow_ref_invernada="CIPRESES"),
            stage_parser=_stages([6, 1]),
        )
        names = _by_name(agreement.flow_rights)
        assert "invernada_embalsar" in names
        assert "constraint invernada_nivel" in _pampl(agreement, tmp_path)

    def test_plp_flags_honours_relax_invern(self, tmp_path):
        agreement = MauleAgreement(
            _maule_cfg(
                flag_embalsa_1=True,
                inflow_ref_invernada="CIPRESES",
                irrigation_options={"invernada_rule": "plp_flags"},
            ),
            stage_parser=_stages([6, 1]),
        )
        assert "invernada_embalsar" not in _by_name(agreement.flow_rights)
        assert "constraint invernada_nivel" not in _pampl(agreement, tmp_path)

    def test_no_desemb_only_under_plp_flags(self, tmp_path):
        base = {
            "flag_embalsa_1": False,
            "flag_embalsa_2": True,
            "inflow_ref_invernada": "CIPRESES",
        }
        plp = MauleAgreement(
            _maule_cfg(**base, irrigation_model="plp"),
            stage_parser=_stages([6, 1]),
        )
        text = _pampl(plp, tmp_path)
        assert "constraint invernada_no_desemb" in text
        assert "for(stage in {2})" in text
        assert "maule_regimen_normal" in _by_name(plp.flow_rights)
        agreement = MauleAgreement(_maule_cfg(**base), stage_parser=_stages([6, 1]))
        assert "invernada_no_desemb" not in _pampl(agreement, tmp_path / "a")

    def test_no_inflow_ref_no_rule(self, tmp_path):
        agreement = MauleAgreement(_maule_cfg(flag_embalsa_1=True))
        assert "constraint invernada_nivel" not in _pampl(agreement, tmp_path)


class TestInvernadaEconomy:
    def _agreement(self, **overrides: Any) -> MauleAgreement:
        base = {
            "flag_embalsa_1": False,
            "inflow_ref_invernada": "CIPRESES",
            "anchor_gen_ref_maule": "waterway('LMAULE_gen').flow",
            "v_econ_inver_ini": 12.5,
            "econ_inver_uso_reserva": True,
            "econ_inver_acumulables": False,
            "econ_inver_costo": 7.0,
        }
        base.update(overrides)
        return MauleAgreement(_maule_cfg(**base), stage_parser=_stages([6, 1]))

    def test_upper_portion(self, tmp_path):
        agreement = self._agreement()
        frs = _by_name(agreement.flow_rights)
        vrs = _by_name(agreement.volume_rights)
        qmei = frs["maule_econ_invernada"]
        assert qmei["fmax"] == 30.0
        segs = qmei["bound_rule"]["segments"]
        assert _rule(segs, 580.0) == 0 and _rule(segs, 581.0) == 30.0
        econ = vrs["invernada_vol_econ"]
        assert econ["eini"] == 12.5
        assert econ["forfeit"] is True
        assert "reset_month" not in econ and "ecost" not in econ
        # saving only in the deficit stage (January = stage 2)
        assert econ["saving_rate"] == [[0.0], [200.0]]
        text = _pampl(agreement, tmp_path)
        assert "+ flow_right('maule_econ_invernada').flow = waterway(" in text
        assert (
            "volume_right('invernada_vol_econ').extraction ="
            " flow_right('maule_econ_invernada').flow"
        ) in text
        assert (
            "volume_right('invernada_vol_econ').saving ="
            " flow_right('invernada_holgura_superior').flow, for(stage in {2})"
        ) in text

    def test_plp_flags(self):
        agreement = self._agreement(
            irrigation_options={"invernada_economy": "plp_flags"}
        )
        qmei = _by_name(agreement.flow_rights)["maule_econ_invernada"]
        assert qmei["fmax"] == PLP_UNBOUNDED_FLOW
        assert "bound_rule" not in qmei  # EconInvernUsoEnReserva = T
        econ = _by_name(agreement.volume_rights)["invernada_vol_econ"]
        assert econ["reset_month"] == "january"  # AcumAnual = F
        assert econ["reset_value"] == 0
        # EconInvernCosto 7 $/dam³ → 7000 $/hm³ (genpdmaule.f:529).
        assert econ["ecost"] == 7000.0

    def test_plp_flags_cen_econ_inver_costo_dam3_to_hm3(self):
        """CEN plpmaulen.dat EconInvernCosto 0.1 $/dam³ → 100 $/hm³."""
        agreement = self._agreement(
            econ_inver_costo=0.1,
            irrigation_options={"invernada_economy": "plp_flags"},
        )
        econ = _by_name(agreement.volume_rights)["invernada_vol_econ"]
        assert econ["ecost"] == pytest.approx(100.0)

    def test_plp_flags_inactive(self):
        agreement = self._agreement(
            econ_inver_activas=False,
            irrigation_options={"invernada_economy": "plp_flags"},
        )
        assert "invernada_vol_econ" not in _by_name(agreement.volume_rights)

    def test_none_is_2026_11(self, tmp_path):
        agreement = self._agreement(irrigation_options={"invernada_economy": "none"})
        assert "maule_econ_invernada" not in _by_name(agreement.flow_rights)
        assert "invernada_vol_econ" not in _by_name(agreement.volume_rights)
        assert "maule_econ_invernada" not in _pampl(agreement, tmp_path)

    def test_no_level_rule_no_saving(self):
        agreement = self._agreement(inflow_ref_invernada=None, irrigation_options={})
        econ = _by_name(agreement.volume_rights)["invernada_vol_econ"]
        assert econ["saving_rate"] == 0.0


class TestRes105Shortfall:
    def test_net_and_plp(self):
        net = _by_name(MauleAgreement(_maule_cfg()).flow_rights)
        assert net["deficit_Melado"]["uvalue"] == pytest.approx(-2100.0)
        plp = _by_name(
            MauleAgreement(
                _maule_cfg(irrigation_options={"res105_shortfall": "plp"})
            ).flow_rights
        )
        assert plp["deficit_Melado"]["uvalue"] == pytest.approx(-1000.0)


class TestMauleFlowCaps:
    def test_agreement_caps(self):
        frs = _by_name(
            MauleAgreement(_maule_cfg(), stage_parser=_stages([6, 1])).flow_rights
        )
        assert frs["maule_compensacion_elec"]["fmax"] == 30.0
        assert frs["maule_gasto_normal_riego"]["fmax"] == [[0.0], [200.0]]
        segs = frs["maule_gasto_ordinario_riego"]["bound_rule"]["segments"]
        assert _rule(segs, 300.0) == 200.0

    def test_plp_caps(self):
        frs = _by_name(
            MauleAgreement(
                _maule_cfg(irrigation_options={"maule_flow_caps": "plp"}),
                stage_parser=_stages([6, 1]),
            ).flow_rights
        )
        assert frs["maule_compensacion_elec"]["fmax"] == PLP_UNBOUNDED_FLOW
        assert frs["maule_gasto_normal_riego"]["fmax"] == [
            [0.0],
            [PLP_UNBOUNDED_FLOW],
        ]
        segs = frs["maule_gasto_ordinario_riego"]["bound_rule"]["segments"]
        assert _rule(segs, 300.0) == PLP_UNBOUNDED_FLOW

    def test_plp_caps_without_stages(self):
        frs = _by_name(
            MauleAgreement(
                _maule_cfg(irrigation_options={"maule_flow_caps": "plp"})
            ).flow_rights
        )
        fmax = frs["maule_gasto_ordinario_riego"]["fmax"]
        flat = [row[0] for row in fmax] if isinstance(fmax, list) else [fmax]
        assert set(flat) <= {0.0, PLP_UNBOUNDED_FLOW}


class TestAnchorSpill:
    def test_spill_only_in_plp_form(self, tmp_path):
        refs = {
            "anchor_gen_ref_maule": "waterway('LMAULE_gen_1_2').flow",
            "anchor_gen_ref_invernada": "turbine('CIPRESES').flow",
            "anchor_spill_ref_maule": "waterway('LMAULE_ver_1_3').flow",
            "anchor_spill_ref_invernada": "waterway('CIPRESES_ver_5_6').flow",
        }
        text = _pampl(MauleAgreement(_maule_cfg(**refs)), tmp_path)
        assert "_ver_" not in text
        plp = MauleAgreement(
            _maule_cfg(**refs, irrigation_options={"anchor_spill": "generation_spill"})
        )
        text = _pampl(plp, tmp_path / "plp")
        assert (
            "= waterway('LMAULE_gen_1_2').flow + waterway('LMAULE_ver_1_3').flow;"
        ) in text
        assert (
            "= turbine('CIPRESES').flow + waterway('CIPRESES_ver_5_6').flow;"
        ) in text


class TestMauleSavings:
    _AGREEMENTS = {"savings": {"enabled": True}}

    def test_none_drops_the_2025_block(self, tmp_path):
        agreement = MauleAgreement(
            _maule_cfg(agreements=self._AGREEMENTS, irrigation_model="plp"),
            stage_parser=_stages([9, 10, 11, 12, 1]),
        )
        assert "maule_savings" not in agreement._cfg
        assert "maule_vol_ahorro" not in _by_name(agreement.volume_rights)


# ---------------------------------------------------------------------------
# Laja
# ---------------------------------------------------------------------------


class TestLajaForcedFlows:
    _FORCED = [{"stage": 1, "flow": 40.0}, {"stage": 2, "flow": 0.0}]

    def test_ignore_by_default(self, tmp_path, caplog):
        laja = LajaAgreement(
            _laja_cfg(forced_flows=self._FORCED), stage_parser=_LajaStages()
        )
        turb = _by_name(laja.flow_rights)["laja_q_turbinado"]
        assert turb["fmax"] == laja._cfg["vol_max"]
        assert "laja_cap_stages" not in laja._cfg
        assert "NOT modelled" in caplog.text

    def test_apply(self, tmp_path):
        laja = LajaAgreement(
            _laja_cfg(forced_flows=self._FORCED, irrigation_model="plp"),
            stage_parser=_LajaStages(),
        )
        turb = _by_name(laja.flow_rights)["laja_q_turbinado"]
        flat = [row[0] for row in turb["fmax"]]
        assert flat[:2] == [40.0, 0.0]
        assert flat[2:] == [laja._cfg["vol_max"]] * 10
        text = _pampl(laja, tmp_path)
        assert "for(stage in {3, 4, 5, 6, 7, 8, 9, 10, 11, 12})" in text

    def test_apply_without_stages(self, caplog):
        laja = LajaAgreement(
            _laja_cfg(forced_flows=self._FORCED, irrigation_model="plp")
        )
        assert (
            _by_name(laja.flow_rights)["laja_q_turbinado"]["fmax"]
            == (laja._cfg["vol_max"])
        )
        assert "needs stage metadata" in caplog.text


class TestLajaReserveEconomy:
    def test_cancel_in_1958_mode(self, tmp_path):
        laja = LajaAgreement(
            _laja_cfg(convenio_mode="1958"), stage_parser=_LajaStages()
        )
        frs = _by_name(laja.flow_rights)
        gate = frs["laja_colchon_inferior"]
        top = laja._cfg["vol_muerto"] + laja._cfg["zone_widths"][0]
        assert _rule(gate["bound_rule"]["segments"], top - 1.0) == 1
        assert _rule(gate["bound_rule"]["segments"], top) == 0
        econ = _by_name(laja.volume_rights)["laja_vol_econ_reserva"]
        assert econ["forfeit"] is True
        text = _pampl(laja, tmp_path)
        assert "constraint laja_econ_reserva_cancelada" in text

    def test_carry(self, tmp_path):
        laja = LajaAgreement(
            _laja_cfg(
                convenio_mode="1958",
                irrigation_options={"laja_reserve_economy": "carry"},
            ),
            stage_parser=_LajaStages(),
        )
        assert "laja_colchon_inferior" not in _by_name(laja.flow_rights)
        econ = _by_name(laja.volume_rights)["laja_vol_econ_reserva"]
        assert "forfeit" not in econ
        assert "constraint laja_econ_reserva_cancelada" not in _pampl(laja, tmp_path)

    def test_2017_mode_has_no_economy(self, tmp_path):
        laja = LajaAgreement(_laja_cfg(), stage_parser=_LajaStages())
        assert "laja_colchon_inferior" not in _by_name(laja.flow_rights)
        assert "constraint laja_econ_reserva_cancelada" not in _pampl(laja, tmp_path)


@pytest.mark.parametrize("model", ["agreement", "plp"])
def test_both_models_render_valid_json(model, tmp_path):
    """Each model renders entity JSON that round-trips."""
    maule = MauleAgreement(
        _maule_cfg(
            irrigation_model=model,
            flag_embalsa_1=False,
            flag_embalsa_2=True,
            inflow_ref_invernada="CIPRESES",
            inflow_ref_maule="LMAULE",
        ),
        stage_parser=_stages([6, 1, 2]),
    )
    laja = LajaAgreement(
        _laja_cfg(irrigation_model=model, convenio_mode="1958"),
        stage_parser=_LajaStages(),
    )
    for agreement in (maule, laja):
        payload = agreement.to_json_dict(output_dir=tmp_path)
        assert json.loads(json.dumps(payload)) == payload


class TestExpandCli:
    """``gtopt_expand maule|laja --irrigation-model / --irrigation-option``."""

    def _run(self, tmp_path: Path, *extra: str) -> dict[str, Any]:
        from gtopt_expand.cli import main  # pylint: disable=import-outside-toplevel

        src = tmp_path / "maule.json"
        src.write_text(
            json.dumps(_maule_cfg(irrigation_options={"maule_savings": "none"})),
            encoding="utf-8",
        )
        out = tmp_path / "out"
        rc = main(["maule", "--input", str(src), "--output", str(out), *extra])
        assert rc == 0
        entities = json.loads(
            next(
                p for p in out.glob("*.json") if not p.name.endswith("_screen.json")
            ).read_text("utf-8")
        )
        return _by_name(entities["flow_right_array"])

    def test_default_agreement(self, tmp_path):
        frs = self._run(tmp_path)
        assert frs["maule_compensacion_elec"]["fmax"] == 30.0

    def test_legacy_model(self, tmp_path):
        frs = self._run(tmp_path, "--irrigation-model", "legacy")
        assert frs["maule_compensacion_elec"]["fmax"] == PLP_UNBOUNDED_FLOW
        assert frs["deficit_Melado"]["uvalue"] == pytest.approx(-1000.0)

    def test_option_override(self, tmp_path):
        frs = self._run(
            tmp_path,
            "--irrigation-model",
            "plp",
            "--irrigation-option",
            "maule_flow_caps=agreement",
        )
        assert frs["maule_compensacion_elec"]["fmax"] == 30.0

    def test_zone_threshold_options(self, tmp_path):
        from gtopt_expand.cli import main  # pylint: disable=import-outside-toplevel

        for extra, upper in (
            ((), 581.0),
            (("--irrigation-option", "maule_zone_thresholds=curve2025"), 670.0),
            (("--irrigation-option", "maule_upper_min_hm3=650"), 650.0),
        ):
            out_dir = tmp_path / f"o{int(upper)}"
            out_dir.mkdir()
            src = out_dir / "maule.json"
            src.write_text(
                json.dumps(_maule_cfg(irrigation_options={"maule_savings": "none"})),
                encoding="utf-8",
            )
            out = out_dir / "out"
            rc = main(["maule", "--input", str(src), "--output", str(out), *extra])
            assert rc == 0
            pampl = next(out.glob("*.pampl")).read_text("utf-8")
            assert f"param v_zone_normal = {upper};" in pampl

    def test_zone_thresholds_from_canonical_json(self, tmp_path):
        cfg = _maule_cfg(
            irrigation_options={
                "maule_savings": "none",
                "maule_zone_thresholds": "design1947",
            }
        )
        src = tmp_path / "maule.json"
        src.write_text(json.dumps(cfg), encoding="utf-8")
        agreement = MauleAgreement.from_json(src)
        assert agreement._cfg["v_reserva_extraord"] == 170.0
        assert agreement._cfg["v_reserva_ordinaria"] == 500.0

    def test_bad_option_exits(self, tmp_path):
        from gtopt_expand.cli import main  # pylint: disable=import-outside-toplevel

        with pytest.raises(SystemExit):
            main(["maule", "--input", "x", "--output", "y", "--irrigation-option", "z"])
