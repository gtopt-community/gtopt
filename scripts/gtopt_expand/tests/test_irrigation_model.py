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
from gtopt_expand._base import PLP_UNBOUNDED_FLOW
from gtopt_expand.laja_agreement import LajaAgreement
from gtopt_expand.maule_agreement import MauleAgreement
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


class _FirstYearManual:
    """Two hydro years: the first half of ``months`` in year 1, then 2."""

    def __init__(self, months: list[int]):
        half = len(months) // 2
        self._data = [
            {
                "number": i + 1,
                "month": m,
                "year": 1 if i < half else 2,
                "duration": 744.0,
            }
            for i, m in enumerate(months)
        ]

    def get_all(self) -> list[dict[str, Any]]:
        return self._data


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
            "offtake_requirement",
            "maule_shortage_price",
            "maule_undelivered",
            "maule_canelon_cost",
            "laja_forced_flows",
            "laja_districts",
            "laja_mixed_generation",
            "maule_irrigation_cap_inflow",
            "unused_rights",
            "invernada_rule",
            "invernada_economy",
            "res105_shortfall",
            "maule_flow_caps",
            "maule_irrigation_cap",
            "maule_monthly_electric",
            "maule_reserve_rows",
            "maule_reward_mode",
            "res105_shape",
            "anchor_spill",
            "maule_savings",
            "maule_zone_thresholds",
            "invernada_excess",
            "invernada_relaxation",
            "laja_electric_cost",
            "grant_volume_slope",
            "maule_offtake_slack",
            "maule_reserve_electric",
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

    def test_agreement_default_is_curve2025(self):
        # r3 (owner 2026-12-22): the 2025-26 boundary 670 hm3 is the
        # agreement default; the extraordinary reserve stays the data's.
        resolved = im.resolve({"irrigation_model": "agreement"})
        assert resolved["maule_zone_thresholds"] == "curve2025"
        zones = im.maule_zone_thresholds(resolved, 129.0, 452.0)
        assert (zones.extraordinary, zones.ordinary, zones.upper_min) == (
            129.0,
            541.0,
            670.0,
        )
        assert zones.source == "curve2025"

    def test_plp_model_keeps_the_data(self):
        resolved = im.resolve({"irrigation_model": "plp"})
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
        zones = self._zones(maule_zone_thresholds="plp", maule_upper_min_hm3="670")
        assert (zones.extraordinary, zones.ordinary) == (170.0, 500.0)
        assert zones.source == "plp+overrides"

    def test_extraordinary_override_keeps_ordinary_size(self):
        zones = self._zones(maule_zone_thresholds="plp", maule_extraordinary_hm3="150")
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
        cfg["irrigation_options"] = {"maule_zone_thresholds": "plp"}
        MauleAgreement(cfg)
        assert cfg["v_reserva_ordinaria"] == 452.0
        cfg["irrigation_options"] = {}
        MauleAgreement(cfg)
        assert cfg["v_reserva_ordinaria"] == 670.0 - 129.0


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

    @staticmethod
    def _gated(**overrides: Any) -> MauleAgreement:
        """Jan (deficit: 200 - 50 > filtration) then Jun (no demand)."""
        cfg = {
            "flag_embalsa_1": True,
            "inflow_ref_invernada": "CIPRESES",
            "q_hoya_inter_maule": [50.0, 300.0],
            "q_afl_invernada": [10.0, 10.0],
            "filtracion_invernada": 2.0,
            "irrigation_options": {"invernada_rule": "plp_flags"},
        }
        cfg.update(overrides)
        return MauleAgreement(_maule_cfg(**cfg), stage_parser=_stages([1, 6]))

    def test_relax_invern_keeps_the_deficit_gate(self, tmp_path):
        """RelaxInvern only relaxes IQNINV: FInvernDesemb still gates
        qidn / qisd per stage (genpdmaule.f:896-911)."""
        agreement = self._gated()
        names = _by_name(agreement.flow_rights)
        assert names["invernada_deficit"]["fmax"] == [[200.0], [0.0]]
        assert names["invernada_sin_deficit"]["fmax"] == [[0.0], [200.0]]
        # The level rule itself stays off under RelaxInvern.
        assert "invernada_embalsar" not in names
        assert "constraint invernada_nivel" not in _pampl(agreement, tmp_path)

    def test_gate_without_inflow_ref(self):
        """No natural-inflow Flow: no level rule, the gate still applies."""
        agreement = self._gated(inflow_ref_invernada=None, irrigation_options={})
        names = _by_name(agreement.flow_rights)
        assert names["invernada_deficit"]["fmax"] == [[200.0], [0.0]]
        assert names["invernada_sin_deficit"]["fmax"] == [[0.0], [200.0]]

    def test_low_inflow_is_a_deficit_stage(self):
        """QHoyaInter + QAflInvern < friego * GastoMauleMin -> deficit."""
        agreement = self._gated(
            q_hoya_inter_maule=[250.0, 300.0], q_afl_invernada=[0.0, 0.0]
        )
        names = _by_name(agreement.flow_rights)
        # Jan: QDef = 0, but 250 < 1.0 * 250 is false -> no deficit
        assert names["invernada_deficit"]["fmax"] == 0.0
        low = self._gated(q_hoya_inter_maule=[240.0, 300.0], q_afl_invernada=[0.0, 0.0])
        assert _by_name(low.flow_rights)["invernada_deficit"]["fmax"] == [
            [200.0],
            [0.0],
        ]

    def test_no_inflow_series_leaves_the_split_open(self, caplog):
        with caplog.at_level("WARNING"):
            agreement = self._gated(q_hoya_inter_maule=None)
        names = _by_name(agreement.flow_rights)
        assert names["invernada_deficit"]["fmax"] == 200.0
        assert names["invernada_sin_deficit"]["fmax"] == 200.0
        assert "FInvernDesemb" in caplog.text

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
        # deficit_capped (default) caps ValorRiego105 at CostoRiegoNS105.
        net = _by_name(MauleAgreement(_maule_cfg()).flow_rights)
        assert net["deficit_Melado"]["uvalue"] == pytest.approx(-2000.0)
        uncapped = _by_name(
            MauleAgreement(
                _maule_cfg(irrigation_options={"maule_reward_mode": "plp"})
            ).flow_rights
        )
        assert uncapped["deficit_Melado"]["uvalue"] == pytest.approx(-2100.0)
        plp = _by_name(
            MauleAgreement(
                _maule_cfg(irrigation_options={"res105_shortfall": "plp"})
            ).flow_rights
        )
        assert plp["deficit_Melado"]["uvalue"] == pytest.approx(-1000.0)


class TestMauleRewardMode:
    """ValorRiegoMaule 1100 > CostoRiegoNSMaule 1000: every release, needed
    or not, earns 100 under PLP pricing (genpdmaule.f:404-416, 523-525)."""

    _RIGHTS = ("maule_gasto_normal_riego", "maule_gasto_ordinario_riego")

    def _rewards(self, **overrides: Any) -> dict[str, Any]:
        frs = _by_name(MauleAgreement(_maule_cfg(**overrides)).flow_rights)
        return {
            name: frs[name].get("uvalue")
            for name in (*self._RIGHTS, "maule_resolucion_105")
        } | {"qdrah": frs["maule_deficit_riego"]["uvalue"]}

    def test_default_caps_at_the_account_cost(self, caplog):
        with caplog.at_level("INFO"):
            rewards = self._rewards()
        assert rewards["qdrah"] == pytest.approx(-1000.0)
        for name in self._RIGHTS:
            # reward + account cost <= 0: a release above the deficit
            # (each unit also raises qdrah) earns nothing.
            assert rewards[name] == pytest.approx(1000.0)
            assert rewards[name] + rewards["qdrah"] <= 0.0
        assert rewards["maule_resolucion_105"] == pytest.approx(1000.0)
        assert "deficit_capped" in caplog.text

    def test_plp_keeps_the_arbitrage(self):
        for overrides in (
            {"irrigation_options": {"maule_reward_mode": "plp"}},
            {"irrigation_model": "plp"},
        ):
            rewards = self._rewards(**overrides)
            for name in self._RIGHTS:
                assert rewards[name] == pytest.approx(1100.0)
            assert rewards["maule_resolucion_105"] == pytest.approx(1100.0)

    def test_reward_below_the_cost_is_kept(self):
        rewards = self._rewards(valor_riego_maule=800.0, valor_riego_res105=900.0)
        for name in self._RIGHTS:
            assert rewards[name] == pytest.approx(800.0)
        assert rewards["maule_resolucion_105"] == pytest.approx(900.0)

    def test_cap_follows_the_account_cost(self):
        rewards = self._rewards(costo_riego_ns_maule=1050.0)
        for name in self._RIGHTS:
            assert rewards[name] == pytest.approx(1050.0)
        assert rewards["qdrah"] == pytest.approx(-1050.0)

    def test_pampl_ties_the_reward_to_the_account(self, tmp_path):
        """Every rewarded unit is charged to qdrah (IQDRAH row)."""
        text = _pampl(MauleAgreement(_maule_cfg()), tmp_path)
        row = text.split("constraint maule_riego_cargado", 1)[1].split(";", 1)[0]
        header, row = row.split(":\n", 1)
        assert header.endswith("scope stage")
        lhs, rhs = row.split("<=")
        assert "maule_gasto_normal_riego" in lhs
        assert "maule_gasto_ordinario_riego" in lhs
        assert "maule_deficit_riego" in rhs


class TestMauleOfftakeSlack:
    """Every offtake in the agreement model; HolgRiego only in PLP's."""

    @staticmethod
    def _cfg(**opts):
        cfg = _maule_cfg(**opts)
        cfg["districts"] = [
            {"name": "RieSur123SCDZ", "percentage": 50.0, "has_slack": False},
            {"name": "RieMelado", "percentage": 50.0, "has_slack": True},
        ]
        return cfg

    def _rows(self, agreement):
        return {uc["name"]: uc["expression"] for uc in agreement.user_constraints}

    def test_agreement_default_is_hard(self):
        """No priced deficit, also with COLBUN out."""
        cfg = self._cfg(irrigation_model="agreement")
        cfg["districts"][1].update(river_flow_refs=["Rio_Melado"], canal_fmax=19.0)
        frs = _by_name(MauleAgreement(cfg).flow_rights)
        assert not [n for n in frs if n.startswith("deficit_")]

    def test_plp_model_keeps_the_holgriego_flag(self):
        agreement = MauleAgreement(self._cfg(irrigation_model="plp"))
        frs = _by_name(agreement.flow_rights)
        assert "deficit_Sur123SCDZ" not in frs
        assert "deficit_Melado" in frs
        assert (
            "deficit_Sur123SCDZ" not in self._rows(agreement)["dist_retiro_Sur123SCDZ"]
        )

    def test_sur123scdz_gets_the_priced_slack(self):
        agreement = MauleAgreement(
            self._cfg(irrigation_options={"maule_offtake_slack": "sur123scdz"})
        )
        frs = _by_name(agreement.flow_rights)
        assert frs["deficit_Sur123SCDZ"]["uvalue"] == pytest.approx(
            frs["deficit_Melado"]["uvalue"]
        )
        row = self._rows(agreement)["dist_retiro_Sur123SCDZ"]
        assert "flow_right('deficit_Sur123SCDZ').flow" in row

    def test_all_leaves_no_offtake_without_slack(self):
        """COLBUN out: Sur123SCDZ and MolinosOtros (behind it) get no water."""
        cfg = self._cfg(irrigation_options={"maule_offtake_slack": "all"})
        cfg["districts"].append(
            {"name": "RieMolinosOtros", "percentage": 3.26, "has_slack": False}
        )
        agreement = MauleAgreement(cfg)
        for name in ("Sur123SCDZ", "Melado", "MolinosOtros"):
            assert f"deficit_{name}" in _by_name(agreement.flow_rights)
            assert (
                f"flow_right('deficit_{name}').flow"
                in self._rows(agreement)[f"dist_retiro_{name}"]
            )

    @pytest.mark.parametrize(
        ("slack", "expected"),
        [
            ("plp", {"Melado"}),
            ("sur123scdz", {"Melado", "Sur123SCDZ"}),
            ("all", {"Melado", "Sur123SCDZ", "MolinosOtros"}),
        ],
    )
    def test_written_rows_carry_every_slack(self, tmp_path, slack, expected):
        """The .pampl gtopt reads has the same slacks as the flow rights."""
        cfg = self._cfg(irrigation_options={"maule_offtake_slack": slack})
        cfg["districts"].append(
            {"name": "RieMolinosOtros", "percentage": 3.26, "has_slack": False}
        )
        agreement = MauleAgreement(cfg)
        text = _pampl(agreement, tmp_path)
        rights = _by_name(agreement.flow_rights)
        for name in ("Sur123SCDZ", "Melado", "MolinosOtros"):
            row = text.split(f"constraint dist_retiro_{name} ")[1].split(";")[0]
            term = f"flow_right('deficit_{name}').flow"
            assert (term in row) == (name in expected)
            assert (f"deficit_{name}" in rights) == (name in expected)

    def test_none_is_hard_and_melado_follows_its_river(self, tmp_path):
        cfg = self._cfg(irrigation_options={"maule_offtake_slack": "none"})
        cfg["districts"][1].update(river_flow_refs=["Rio_Melado"], canal_fmax=19.0)
        agreement = MauleAgreement(cfg, stage_parser=_stages([6, 1]))
        text = _pampl(agreement, tmp_path)
        rights = _by_name(agreement.flow_rights)
        assert not [n for n in rights if n.startswith("deficit_")]
        row = text.split("constraint dist_retiro_Sur123SCDZ ")[1].split(";")[0]
        assert "deficit_" not in row
        assert "constraint dist_retiro_Melado " not in text
        assert "dist_retiro_Melado" not in self._rows(agreement)
        melado = rights["retiro_Melado"]
        assert melado["fmax"] == 19.0  # the canal, below its share
        cfg["districts"][1]["canal_fmax"] = 1e4
        wide = _by_name(MauleAgreement(cfg, stage_parser=_stages([6, 1])).flow_rights)
        target = wide["maule_resolucion_105"]["fmax"]
        share = [[0.5 * q[0]] for q in target] if isinstance(target, list) else None
        assert wide["retiro_Melado"]["fmax"] == (share or 0.5 * target)
        assert melado["fmin_rule"]["flows"] == ["Rio_Melado"]
        assert melado["fmin_rule"]["segments"][0]["slope"] == 1.0

    @pytest.mark.parametrize(
        ("slack", "flow", "warnings"),
        [("none", 200.0, 1), ("plp", 200.0, 1), ("all", 200.0, 0), ("none", 0.0, 0)],
    )
    def test_colbun_out_warns_and_changes_nothing(self, caplog, slack, flow, warnings):
        """The maintenance has to move; the offtakes are the same."""
        cfg = self._cfg(irrigation_options={"maule_offtake_slack": slack})
        cfg["districts"][1].update(river_flow_refs=["Rio_Melado"], canal_fmax=19.0)
        cfg["caudal_res105"] = [flow] * 12
        stages = _stages([6, 1])
        normal = MauleAgreement(cfg, stage_parser=stages).flow_rights
        assert "COLBUN is out" not in caplog.text
        out = MauleAgreement({**cfg, "colbun_out_stages": [2, 99]}, stage_parser=stages)
        assert out.flow_rights == normal
        assert caplog.text.count("move it from March to April") == warnings

    def test_unmet_requirement_can_stop_the_conversion(self):
        """agreement_requirements = error: critical, no agreement is built."""
        cfg = self._cfg(irrigation_options={"agreement_requirements": "error"})
        with pytest.raises(ValueError, match="RieMelado keeps its priced deficit"):
            MauleAgreement(cfg)
        cfg["districts"][1].update(river_flow_refs=["Rio_Melado"], canal_fmax=19.0)
        assert MauleAgreement(cfg, stage_parser=_stages([6, 1])).flow_rights
        cfg["colbun_out_stages"] = [2]
        with pytest.raises(ValueError, match="irrigation: 2.*split it by unit"):
            MauleAgreement(cfg, stage_parser=_stages([6, 1]))

    def test_none_keeps_a_slack_it_cannot_replace(self, caplog):
        """A flagged offtake without river data could not be served."""
        cfg = self._cfg(irrigation_options={"maule_offtake_slack": "none"})
        rights = _by_name(MauleAgreement(cfg).flow_rights)
        assert "deficit_Melado" in rights
        assert "deficit_Sur123SCDZ" not in rights
        assert "RieMelado keeps its priced deficit" in caplog.text


class TestRes105Shape:
    """PLP qa105 / qri are one column per stage (genpdmaule.f:476-487)."""

    @pytest.mark.parametrize("model", ["agreement", "plp"])
    def test_delivery_shape(self, model):
        frs = _by_name(MauleAgreement(_maule_cfg(irrigation_model=model)).flow_rights)
        expected = "stage_uniform" if model == "plp" else None
        assert frs["maule_resolucion_105"].get("flow_mode") == expected
        assert frs["deficit_Melado"].get("flow_mode") == expected
        # The dist_* rows make the withdrawal follow; no duplicate rows.
        assert "flow_mode" not in frs["retiro_Melado"]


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

    def test_plp_electric_cap_is_a_stage_average(self, tmp_path):
        """genpdmaule.f:816/825 cap qmneh / qmoeh; the blocks are free (:203)."""
        cfg = _maule_cfg(
            irrigation_options={"maule_flow_caps": "plp"},
            mod_elec_reserva=[100, 50] + [100] * 10,
        )
        agreement = MauleAgreement(cfg, stage_parser=_stages([4, 5]))
        frs = _by_name(agreement.flow_rights)
        for right in ("maule_gasto_normal_elec", "maule_gasto_ordinario_elec"):
            assert frs[right]["fmax"] == PLP_UNBOUNDED_FLOW
            segs = frs[right]["bound_rule"]["segments"]
            assert max(s["constant"] for s in segs) == PLP_UNBOUNDED_FLOW
        normal = frs["maule_tope_elec_normal"]
        assert normal["fmin"] == normal["fmax"] == 30.0
        ordinary = frs["maule_tope_elec_ordinario"]
        assert ordinary["fmin"] == ordinary["fmax"] == [[30.0], [15.0]]
        text = (tmp_path / agreement.generate_pampl(tmp_path)).read_text("utf-8")
        for kind in ("normal", "ordinario"):
            row = text.split(f"constraint maule_tope_elec_{kind}_prom")[1].split(";")[0]
            assert (
                f"sum{{b in stage}} dur[b] * flow_right('maule_gasto_{kind}_elec').flow"
                f" <= sum{{b in stage}} dur[b] *"
                f" flow_right('maule_tope_elec_{kind}').flow"
            ) in " ".join(row.split())

    def test_agreement_electric_cap_stays_per_block(self, tmp_path):
        agreement = MauleAgreement(_maule_cfg(), stage_parser=_stages([4, 5]))
        frs = _by_name(agreement.flow_rights)
        assert frs["maule_gasto_normal_elec"]["fmax"] == 30.0
        assert "maule_tope_elec_normal" not in frs
        text = (tmp_path / agreement.generate_pampl(tmp_path)).read_text("utf-8")
        assert "maule_tope_elec" not in text

    @pytest.mark.parametrize(
        "right", ["maule_gasto_ordinario_elec", "maule_gasto_ordinario_riego"]
    )
    def test_plp_ordinary_rights_open_down_to_the_floor(self, right):
        """FijaMaule :760-767: one binary regime test, no 129 hm3 gate."""

        def rule(option, volume):
            frs = _by_name(
                MauleAgreement(
                    _maule_cfg(irrigation_options={"maule_flow_caps": option}),
                    stage_parser=_stages([6, 1]),
                ).flow_rights
            )
            return _rule(frs[right]["bound_rule"]["segments"], volume)

        assert rule("plp", 128.9999999) == PLP_UNBOUNDED_FLOW
        assert rule("agreement", 128.9999999) == 0.0
        upper = _maule_cfg()
        normal = upper["v_reserva_extraord"] + upper["v_reserva_ordinaria"]
        assert rule("plp", normal) == rule("agreement", normal) == 0.0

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
        assert "= waterway('LMAULE_gen_1_2').flow;" in text
        assert "= turbine('CIPRESES').flow;" in text
        # the spill arcs reach only the Armerillo water (PLP qarmr holds
        # both lakes' whole outflow), never the rights anchors
        for line in text.splitlines():
            if "_ver_" in line:
                assert "maule_resolucion_105" in line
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
        frs = _by_name(laja.flow_rights)
        # genpdlajam.f:761-780: the stage AVERAGE is fixed, blocks free.
        assert frs["laja_q_turbinado"]["fmax"] == laja._cfg["vol_max"]
        forced = frs["laja_toro_forzado"]
        assert forced["fmin"] == forced["fmax"]
        assert [row[0] for row in forced["fmax"]] == [40.0] + [0.0] * 11
        text = _pampl(laja, tmp_path)
        row = text.split("constraint laja_toro_forzado_prom")[1].split(";")[0]
        assert "flow_right('laja_q_turbinado').flow - " in row
        assert "= 0, for(stage in {1, 2})" in row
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
        assert "laja_toro_forzado" not in _by_name(laja.flow_rights)


class TestMauleDeficitInflow:
    """QDefRiego from the inflow of each hydrology (GetQsMaule)."""

    @staticmethod
    def _agreement(stages, **overrides):
        cfg = _maule_cfg(
            irrigation_model="plp",
            hoya_flow_refs=["B_Maule", "Rio_Melado"],
            q_hoya_inter_maule=[50.0] * len(stages.get_all()),
            anchor_gen_ref_invernada="turbine('CIPRESES').flow",
            **overrides,
        )
        return MauleAgreement(cfg, stage_parser=stages)

    def test_floor_is_an_inflow_rule_by_month(self, tmp_path):
        maule = self._agreement(_stages([4, 5, 6, 4]))
        carrier = _by_name(maule.flow_rights)["maule_qdef_riego"]
        rule = carrier["fmin_rule"]
        assert "fmin" not in carrier
        assert (rule["axis"], rule["aggregate"]) == ("inflow", "stage_mean")
        assert rule["flows"] == ["B_Maule", "Rio_Melado"]
        # 200 m3/s x 40 / 20 / 0 %; no demand -> flat zero.
        assert [(s["months"], s["slope"], s["constant"]) for s in rule["segments"]] == [
            (["april"], -1.0, 80.0),
            (["may"], -1.0, 40.0),
            (["june"], 0.0, 0.0),
        ]
        text = _pampl(maule, tmp_path)
        row = text.split("constraint maule_deficit_cubierto ")[1].split(";")[0]
        assert "for(stage in {1, 2, 3, 4})" in row
        assert "maule_deficit_cubierto_2" not in text

    def test_manual_year_gets_its_own_carrier(self, tmp_path):
        manual = [70, 20, 0, 0, 0, 30, 70, 90, 100, 100, 80, 40]
        maule = self._agreement(
            _FirstYearManual([4, 5, 4, 5]),
            n_agnos_pct_manual=1,
            pct_riego_manual=[manual],
        )
        frs = _by_name(maule.flow_rights)
        assert frs["maule_qdef_riego"]["fmin_rule"]["segments"][0]["constant"] == 80.0
        first = frs["maule_qdef_riego_2"]["fmin_rule"]["segments"]
        assert [s["constant"] for s in first] == [140.0]
        text = _pampl(maule, tmp_path)
        auto = text.split("constraint maule_deficit_cubierto ")[1].split(";")[0]
        year1 = text.split("constraint maule_deficit_cubierto_2 ")[1].split(";")[0]
        assert "for(stage in {2, 3, 4})" in auto
        assert "for(stage in {1})" in year1

    def test_agreement_keeps_the_mean_series(self):
        maule = self._agreement(
            _stages([4, 5]), irrigation_options={"maule_deficit_inflow": "mean"}
        )
        carrier = _by_name(maule.flow_rights)["maule_qdef_riego"]
        assert "fmin_rule" not in carrier
        assert [row[0] for row in carrier["fmin"]] == [30.0, 0.0]


class TestUnusedRights:
    """PLP ledger rows are equalities: a right is lost only at its reset."""

    @pytest.mark.parametrize("model, forfeit", [("agreement", True), ("plp", False)])
    def test_laja(self, model, forfeit):
        vrs = _by_name(
            LajaAgreement(
                _laja_cfg(irrigation_model=model), stage_parser=_LajaStages()
            ).volume_rights
        )
        for name in ("riego", "electrico", "mixto"):
            assert vrs[f"laja_vol_der_{name}"]["forfeit"] is forfeit

    @pytest.mark.parametrize("model, forfeit", [("agreement", True), ("plp", False)])
    def test_maule(self, model, forfeit):
        vrs = _by_name(
            MauleAgreement(
                _maule_cfg(irrigation_model=model), stage_parser=_stages([4, 5])
            ).volume_rights
        )
        for name in (
            "gasto_elec_mensual",
            "gasto_elec_anual",
            "gasto_riego_temp",
            "compensacion_elec",
        ):
            assert vrs[f"maule_vol_{name}"]["forfeit"] is forfeit


class TestLajaDistrictDeficit:
    """One deficit per retiro on the stage average (genpdlajam.f:302-303)."""

    def test_stage_average_frees_the_blocks_only_where_there_is_demand(self):
        def district(model, deficit="stage_average"):
            frs = _by_name(
                LajaAgreement(
                    _laja_cfg(
                        irrigation_model=model,
                        irrigation_options={
                            "laja_districts": "all",
                            "laja_district_deficit": deficit,
                        },
                    ),
                    stage_parser=_LajaStages(),
                ).flow_rights
            )
            return frs["RIEGZACO_1o_reg"]

        assert LajaAgreement(_laja_cfg(irrigation_model="agreement"))._variant[
            "laja_district_deficit"
        ] == ("stage_average")
        plp, text = district("plp"), district("agreement", "per_block")
        assert district("agreement") == plp
        assert plp["target"] == text["target"]
        assert plp["fcost"] == text["fcost"]
        assert plp["use_average"] is True
        assert "use_average" not in text
        assert [row[0] for row in plp["fmax"]] == [
            PLP_UNBOUNDED_FLOW if row[0] > 0.0 else 0.0 for row in plp["target"]
        ]


class TestLajaDeliveryShape:
    """Deliveries free over the blocks, or one flow per stage."""

    @pytest.mark.parametrize("model", ["agreement", "plp"])
    @pytest.mark.parametrize("deficit", ["per_block", "stage_average"])
    def test_one_flow_per_stage(self, model, deficit):
        def districts(**options):
            frs = LajaAgreement(
                _laja_cfg(
                    irrigation_model=model,
                    irrigation_options={"laja_districts": "all", **options},
                ),
                stage_parser=_LajaStages(),
            ).flow_rights
            return [
                fr for fr in frs if fr["name"].startswith(("RIEGZACO_", "RieTucapel_"))
            ]

        free = districts()
        assert free and all("flow_mode" not in fr for fr in free)
        fixed = districts(
            laja_delivery_shape="stage_uniform", laja_district_deficit=deficit
        )
        deliveries = [fr for fr in fixed if not fr["name"].endswith("_deficit")]
        assert deliveries
        for fr in deliveries:
            assert fr["flow_mode"] == "stage_uniform"
            assert "use_average" not in fr
        assert [fr["name"] for fr in fixed] == [fr["name"] for fr in free]
        assert [fr.get("target") for fr in fixed] == [fr.get("target") for fr in free]


class TestLajaDistricts:
    """PLP drops the retiros with a blank injection (leelajam.f:290)."""

    _DISTRICTS = ("RIEGZACO", "RieTucapel", "RieSaltos")

    @classmethod
    def _emitted(cls, agreement: LajaAgreement) -> set[str]:
        return {
            d
            for fr in agreement.flow_rights
            for d in cls._DISTRICTS
            if fr["name"].startswith(f"{d}_")
        }

    def test_default_keeps_all_and_warns(self, caplog, tmp_path):
        with caplog.at_level("WARNING"):
            laja = LajaAgreement(_laja_cfg(), stage_parser=_LajaStages())
        assert self._emitted(laja) == set(self._DISTRICTS)
        assert "leelajam.f:290" in caplog.text
        assert "RIEGZACO, RieTucapel" in caplog.text
        assert "RieTucapel" in _pampl(laja, tmp_path)

    def test_plp_keeps_only_injected_districts(self, caplog, tmp_path):
        with caplog.at_level("WARNING"):
            laja = LajaAgreement(
                _laja_cfg(irrigation_options={"laja_districts": "plp"}),
                stage_parser=_LajaStages(),
            )
        assert self._emitted(laja) == {"RieSaltos"}
        assert "leelajam.f:290" not in caplog.text
        assert laja._cfg["district_categories"].keys() == {"RieSaltos"}
        text = _pampl(laja, tmp_path)
        assert "RIEGZACO" not in text
        assert "RieTucapel" not in text

    def test_plp_model_selects_plp(self):
        assert im.resolve({"irrigation_model": "plp"})["laja_districts"] == "plp"
        assert im.resolve({})["laja_districts"] == "all"

    def test_rebuild_from_same_config_restores_the_data(self):
        cfg = _laja_cfg(irrigation_options={"laja_districts": "plp"})
        LajaAgreement(cfg, stage_parser=_LajaStages())
        assert [d["name"] for d in cfg["districts"]] == ["RieSaltos"]
        cfg["irrigation_options"] = {}
        laja = LajaAgreement(cfg, stage_parser=_LajaStages())
        assert self._emitted(laja) == set(self._DISTRICTS)

    def test_no_blank_injection_no_warning(self, caplog):
        cfg = _laja_cfg()
        cfg["districts"] = [d for d in cfg["districts"] if d["injection"]]
        with caplog.at_level("INFO"):
            for opts in ({}, {"laja_districts": "plp"}):
                LajaAgreement(
                    {**cfg, "irrigation_options": opts}, stage_parser=_LajaStages()
                )
        assert "leelajam.f:290" not in caplog.text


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


def _cap_rows(text: str) -> dict[str, str]:
    """``laja_retiro_maximo*`` rows of a rendered Laja PAMPL, by name."""
    rows: dict[str, str] = {}
    for chunk in text.split("constraint laja_retiro_maximo")[1:]:
        name = "laja_retiro_maximo" + chunk.split(" ", 1)[0]
        rows[name] = chunk.split(";", 1)[0]
    return rows


class TestLajaMixedGeneration:
    """2017 Acuerdo Art. 1 b: unused mixed volume to generation May-Nov."""

    @staticmethod
    def _laja(**overrides: Any) -> LajaAgreement:
        return LajaAgreement(
            _laja_cfg(max_mixed=30.0, qmax_mixed=100.0, **overrides),
            stage_parser=_LajaStages(),
        )

    def test_agreement_frees_the_mixed_right_may_to_november(self, tmp_path):
        laja = self._laja()
        # stages 2..8 = May..Nov (stage 1 = April)
        assert laja._cfg["laja_mixto_libre_stages"] == [2, 3, 4, 5, 6, 7, 8]
        rows = _cap_rows(_pampl(laja, tmp_path))
        free = [n for n in rows if n.endswith("_mixto_libre")]
        assert free
        for name in free:
            assert "laja_der_mixto" not in rows[name]
            assert "laja_der_riego" in rows[name]
            assert "for(stage in {2, 3, 4, 5, 6, 7, 8})" in rows[name]
        for name in set(rows) - set(free):
            assert "laja_der_mixto" in rows[name]
            assert "for(stage in {1, 9, 10, 11, 12})" in rows[name]

    def test_plp_keeps_the_mixed_right_in_every_cap(self, tmp_path):
        laja = self._laja(irrigation_options={"laja_mixed_generation": "riego_cap"})
        assert "laja_mixto_libre_stages" not in laja._cfg
        rows = _cap_rows(_pampl(laja, tmp_path))
        assert rows
        assert not [n for n in rows if n.endswith("_mixto_libre")]
        for row in rows.values():
            assert "laja_der_mixto" in row

    def test_legacy_model_is_plp(self):
        laja = self._laja(irrigation_model="plp")
        assert "laja_mixto_libre_stages" not in laja._cfg

    def test_no_mixed_right_no_change(self):
        laja = LajaAgreement(_laja_cfg(max_mixed=0.0), stage_parser=_LajaStages())
        assert "laja_mixto_libre_stages" not in laja._cfg

    def test_no_stages_no_change(self):
        laja = LajaAgreement(_laja_cfg(max_mixed=30.0))
        assert "laja_mixto_libre_stages" not in laja._cfg


class TestMauleMonthlyElectric:
    """1947 art. 4: every ENDESA extraction in the 25 m3/s monthly counter."""

    @staticmethod
    def _row(agreement: MauleAgreement, tmp_path: Path) -> str:
        text = _pampl(agreement, tmp_path)
        return text.split("constraint maule_ledger_elec_mensual", 1)[1].split(";")[0]

    def test_agreement_counts_the_compensation(self, tmp_path):
        row = self._row(MauleAgreement(_maule_cfg()), tmp_path)
        rhs = row.split("extraction =", 1)[1]
        assert "maule_gasto_normal_elec" in rhs
        assert "maule_gasto_ordinario_elec" in rhs
        assert "maule_compensacion_elec" in rhs

    def test_plp_counts_normal_and_ordinary_only(self, tmp_path):
        agreement = MauleAgreement(
            _maule_cfg(irrigation_options={"maule_monthly_electric": "plp"})
        )
        rhs = self._row(agreement, tmp_path).split("extraction =", 1)[1]
        assert "maule_compensacion_elec" not in rhs
        assert "maule_gasto_ordinario_elec" in rhs

    def test_annual_counter_unchanged(self, tmp_path):
        text = _pampl(MauleAgreement(_maule_cfg()), tmp_path)
        row = text.split("constraint maule_ledger_elec_anual", 1)[1].split(";")[0]
        assert "maule_compensacion_elec" not in row


class TestMauleStageRows:
    """Stage-sum rows are one row per stage (``scope stage``), not per block."""

    _REFS = {
        "anchor_gen_ref_maule": "waterway('LMAULE_gen_1_2').flow",
        "anchor_gen_ref_invernada": "turbine('CIPRESES').flow",
        "anchor_spill_ref_maule": "waterway('LMAULE_ver_1_3').flow",
        "anchor_spill_ref_invernada": "waterway('CIPRESES_ver_5_6').flow",
    }

    @pytest.mark.parametrize("model", ["agreement", "plp"])
    def test_every_stage_sum_row_has_stage_scope(self, model, tmp_path):
        agreement = MauleAgreement(_maule_cfg(irrigation_model=model, **self._REFS))
        text = _pampl(agreement, tmp_path)
        lines = text.splitlines()
        checked = 0
        for i, line in enumerate(lines):
            if line.startswith("constraint ") and i + 1 < len(lines):
                if "sum{b in stage}" in lines[i + 1]:
                    assert line.endswith("scope stage:"), line
                    checked += 1
        assert checked >= 2

    def test_armerillo_holds_both_lakes_whole_outflow(self, tmp_path):
        text = _pampl(MauleAgreement(_maule_cfg(**self._REFS)), tmp_path)
        row = text.split("constraint maule_armerillo_105", 1)[1].split(";")[0]
        rhs = row.split("<=", 1)[1]
        for ref in self._REFS.values():
            assert ref in rhs


class TestMauleIrrigationCap:
    """1947 art. 2/3: the lake only completes the irrigation deficit."""

    _REFS = {
        "anchor_gen_ref_maule": "waterway('LMAULE_gen_1_2').flow",
        "anchor_gen_ref_invernada": "turbine('CIPRESES').flow",
    }

    def _agreement(self, **overrides: Any) -> MauleAgreement:
        cfg = _maule_cfg(
            **self._REFS,
            hoya_flow_refs=["B_Maule", "Rio_Melado"],
            q_hoya_inter_maule=[50.0, 50.0],
            **overrides,
        )
        return MauleAgreement(cfg, stage_parser=_stages([4, 5]))

    def _text(self, tmp_path: Path, **overrides: Any) -> str:
        return _pampl(self._agreement(**overrides), tmp_path)

    def test_agreement_caps_qdrah_at_the_deficit(self, tmp_path):
        text = self._text(tmp_path)
        row = text.split("constraint maule_deficit_tope", 1)[1].split(";")[0]
        assert "scope stage" in row
        lhs, rhs = row.split(":\n", 1)[1].split("<=")
        assert "maule_deficit_riego" in lhs
        # the deficit of each hydrology, pinned by its inflow rule
        assert "maule_qdef_tope" in rhs

    def test_plp_has_no_cap(self, tmp_path):
        text = self._text(tmp_path, irrigation_model="plp")
        assert "maule_deficit_cubierto" in text
        assert "maule_deficit_tope" not in text

    def test_per_hydrology_deficit_keeps_a_mean_cap(self, tmp_path):
        # maule_deficit_inflow = hydrology, cap from the mean:
        # a pinned mean carrier holds the cap.
        agr = self._agreement(
            irrigation_options={"maule_irrigation_cap_inflow": "mean"}
        )
        text = _pampl(agr, tmp_path)
        assert "maule_deficit_cubierto" in text
        row = text.split("constraint maule_deficit_tope", 1)[1].split(";")[0]
        assert "maule_qdef_tope" in row.split(":\n", 1)[1].split("<=")[1]
        tope = _by_name(agr.flow_rights)["maule_qdef_tope"]
        assert tope["fmin"] == tope["fmax"]

    def test_cap_per_hydrology_uses_fmax_rule(self, tmp_path):
        agr = self._agreement(
            irrigation_options={"maule_irrigation_cap_inflow": "hydrology"}
        )
        text = _pampl(agr, tmp_path)
        frs = _by_name(agr.flow_rights)
        topes = [n for n in frs if n.startswith("maule_qdef_tope")]
        assert topes
        for name in topes:
            fr = frs[name]
            assert fr["fmin_rule"] == fr["fmax_rule"]
            assert fr["fmax_rule"]["axis"] == "inflow"
            assert fr["fmax_rule"]["flows"] == ["B_Maule", "Rio_Melado"]
            row = name.replace("maule_qdef_tope", "maule_deficit_tope")
            body = text.split(f"constraint {row} ", 1)[1].split(";")[0]
            assert "for(stage in {" in body
            assert f"'{name}'" in body.split(":\n", 1)[1].split("<=")[1]
        # the pinned mean carrier is not emitted in this mode
        assert all("fmax_rule" in frs[n] for n in topes)

    def test_cap_per_hydrology_without_flow_refs_falls_back(self, tmp_path, caplog):
        cfg = _maule_cfg(**self._REFS, q_hoya_inter_maule=[50.0, 50.0])
        agr = MauleAgreement(
            {**cfg, "irrigation_options": {"maule_irrigation_cap_inflow": "hydrology"}},
            stage_parser=_stages([4, 5]),
        )
        text = _pampl(agr, tmp_path)
        assert "maule_deficit_tope" in text
        assert "mean QDefRiego is used" in caplog.text

    def test_cap_inflow_item_values(self):
        # floor and cap must use the same inflow: a mean cap under a
        # per-hydrology floor leaves the dry years short of recourse
        assert im.ITEMS["maule_deficit_inflow"].agreement == "hydrology"
        spec = im.ITEMS["maule_irrigation_cap_inflow"]
        assert (spec.agreement, spec.plp) == ("hydrology", "mean")

    def test_item_values(self):
        spec = im.ITEMS["maule_irrigation_cap"]
        assert (spec.agreement, spec.plp) == ("deficit", "none")


class TestFirstStageReset:
    """``first_stage_reset``: PLP keeps the case balance at stage 1."""

    @staticmethod
    def _seasonal(agreement: Any) -> list[dict[str, Any]]:
        rights = [v for v in agreement.volume_rights if v.get("reset_month")]
        assert rights
        return rights

    @pytest.mark.parametrize("model", ["agreement", "plp"])
    def test_keep_is_the_default_of_both_models(self, model: str) -> None:
        laja = LajaAgreement(_laja_cfg(irrigation_model=model))
        assert all("reset_at_start" not in v for v in self._seasonal(laja))

    def test_provision_marks_every_seasonal_ledger(self) -> None:
        options = {"first_stage_reset": "provision"}
        laja = LajaAgreement(_laja_cfg(irrigation_options=options))
        assert all(v["reset_at_start"] is True for v in self._seasonal(laja))
        assert all(
            "reset_at_start" not in v
            for v in laja.volume_rights
            if not v.get("reset_month")
        )
        cfg = _maule_cfg()
        cfg["irrigation_options"] = options
        maule = MauleAgreement(cfg, stage_parser=_stages([4, 5, 6]))
        assert all(v["reset_at_start"] is True for v in self._seasonal(maule))
