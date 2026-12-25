# -*- coding: utf-8 -*-
"""``rules_mode`` (hard_first | legacy) of the Laja / Maule expansions.

Owner decisions 2026-12-06 (docs/irrigation-agreements.md, "Hard-first
rules (--rules-mode)"):

1. Laja district deficits: HARD (``fmin``) where the screen proves them
   deliverable at the lowest lake state, adjust / split otherwise.
2. Laja CQVar(IQDE) 1150: dropped under hard_first.
3. Maule deficits (QDRAH, Res. 105, ValorRiego): unchanged.
4. Maule 2025 savings / DOH-Enel: hard what the text makes binding.
5. La Invernada CostoEmbalsar / CostoNoEmbalsar: dropped under hard_first.

Every item is checked in both modes; ``legacy`` is today's output.
"""

from __future__ import annotations

import json
import math
import re
from pathlib import Path
from typing import Any

import pytest

from gtopt_expand import irrigation_model
from gtopt_expand.laja_agreement import (
    LajaAgreement,
    _lake_requirement,
    _screen_season,
)
from gtopt_expand.maule_agreement import MauleAgreement
from gtopt_expand.tests import test_maule_plp_fidelity as mfid
from gtopt_expand.tests import test_maule_savings as msav
from gtopt_expand.tests.test_laja_plp_fidelity import _PLPLAJAM, _Stages
from plp2gtopt.laja_parser import LajaParser

# --------------------------------------------------------------- helpers


@pytest.fixture(name="laja_cfg", scope="module")
def _laja_cfg() -> dict[str, Any]:
    parser = LajaParser(_PLPLAJAM)
    parser.parse()
    return dict(parser.config)


def _scaled(cfg: dict[str, Any], scale: float, **extra: Any) -> dict[str, Any]:
    """The fixture with every district demand scaled by *scale*."""
    out = {**cfg, **extra}
    for key in cfg:
        if key.startswith("demand_"):
            out[key] = float(cfg[key]) * scale
    return out


def _laja(cfg: dict[str, Any]) -> LajaAgreement:
    return LajaAgreement(cfg, stage_parser=_Stages())


def _frs(agreement: Any) -> dict[str, dict[str, Any]]:
    return {fr["name"]: fr for fr in agreement.flow_rights}


def _col(value: Any) -> list[float]:
    if isinstance(value, (int, float)):
        return [float(value)] * 12
    return [float(row[0]) for row in value]


def _seasons(agreement: LajaAgreement) -> list[dict[str, Any]]:
    return [r for r in agreement.rules_report if r["kind"] == "laja_district_season"]


# -------------------------------------------------------- resolve_rules


class TestResolveRules:
    def test_defaults(self):
        pol = irrigation_model.resolve_rules({})
        assert pol.mode == "hard_first" and pol.hard_first
        assert pol.infeasible_rules == "adjust" and not pol.split
        assert pol.split_cost == pytest.approx(0.1)

    def test_explicit_values_are_normalised(self):
        pol = irrigation_model.resolve_rules(
            {
                "rules_mode": " LEGACY ",
                "infeasible_rules": "Split",
                "rule_split_cost": 2,
            }
        )
        assert pol.mode == "legacy" and not pol.hard_first
        assert pol.split and pol.split_cost == pytest.approx(2.0)

    @pytest.mark.parametrize(
        ("cfg", "match"),
        [
            ({"rules_mode": "soft"}, "unknown rules_mode"),
            ({"infeasible_rules": "drop"}, "unknown infeasible_rules"),
            ({"rule_split_cost": -1.0}, "rule_split_cost"),
            ({"rule_split_cost": math.inf}, "rule_split_cost"),
        ],
    )
    def test_invalid(self, cfg, match):
        with pytest.raises(ValueError, match=match):
            irrigation_model.resolve_rules(cfg)

    def test_agreement_rejects_an_unknown_mode(self, laja_cfg):
        with pytest.raises(ValueError, match="unknown rules_mode"):
            _laja({**laja_cfg, "rules_mode": "nope"})


# ---------------------------------------------------- screen primitives


def _period(**kw: float) -> dict[str, float]:
    base = {
        "1o_reg": 0.0,
        "2o_reg": 0.0,
        "emergencia": 0.0,
        "saltos": 0.0,
        "hoya": 0.0,
        "filt": 0.0,
        "hours": 1000.0 / 3.6,  # 1 m3/s over the period = 1 hm3
        "netted": 1.0,
        "usable": 1.0,
    }
    base.update(kw)
    return base


class TestScreenPrimitives:
    def test_netted_primary_credits_tributaries(self):
        # 1o 10 < hoya 15 -> the excess 5 serves the lake categories
        p = _period(**{"1o_reg": 10.0, "2o_reg": 8.0, "hoya": 15.0})
        assert _lake_requirement([p], {}) == pytest.approx(3.0)

    def test_gross_primary_without_hoya_data(self):
        # the LP's fallback cap charges the gross deliveries
        p = _period(**{"1o_reg": 10.0, "2o_reg": 8.0, "netted": 0.0})
        assert _lake_requirement([p], {}) == pytest.approx(18.0)

    def test_unusable_months_charge_nothing(self):
        p = _period(**{"2o_reg": 8.0, "usable": 0.0})
        assert _lake_requirement([p], {}) == 0.0

    def test_never_negative(self):
        p = _period(**{"1o_reg": 0.0, "hoya": 50.0})
        assert _lake_requirement([p], {}) == 0.0

    def test_season_fits(self):
        p = _period(**{"2o_reg": 5.0, "saltos": 2.0})
        assert _screen_season([p], 10.0) == {
            "emergencia": 1.0,
            "2o_reg": 1.0,
            "saltos": 1.0,
        }

    def test_season_priority_shares(self):
        # emergencia 2 fits, 2o_reg gets (6 - 2) / 8 = 0.5, saltos 0
        p = _period(**{"emergencia": 2.0, "2o_reg": 8.0, "saltos": 3.0})
        shares = _screen_season([p], 6.0)
        assert shares["emergencia"] == pytest.approx(1.0)
        assert shares["2o_reg"] == pytest.approx(0.5, abs=1e-9)
        assert shares["saltos"] == 0.0


# ------------------------------------------------- items 1 + 2 (Laja)


class TestLajaElectricUseCost:
    """Item 2: CQVar(IQDE) 1150 is PLP steering, not an agreement term."""

    def test_hard_first_drops_it(self, laja_cfg):
        laja = _laja(laja_cfg)
        assert "uvalue" not in _frs(laja)["laja_der_electrico"]
        entry = next(
            r for r in laja.rules_report if r["kind"] == "laja_electric_use_cost"
        )
        assert entry["action"] == "dropped"
        assert entry["legacy_value"] == pytest.approx(1150.0)

    def test_legacy_plp_keeps_it(self, laja_cfg):
        laja = _laja({**laja_cfg, "rules_mode": "legacy", "irrigation_model": "plp"})
        assert min(_col(_frs(laja)["laja_der_electrico"]["uvalue"])) < 0.0
        assert not laja.rules_report

    def test_agreement_drops_it_under_legacy_rules(self, laja_cfg):
        # laja_electric_cost = none (agreement default): 2017 Acuerdo
        # Art. 3 c, whatever the rules mode (no rules-screen report).
        laja = _laja({**laja_cfg, "rules_mode": "legacy"})
        assert "uvalue" not in _frs(laja)["laja_der_electrico"]
        assert not laja.rules_report

    def test_plp_item_keeps_it_under_legacy(self, laja_cfg):
        laja = _laja(
            {
                **laja_cfg,
                "rules_mode": "legacy",
                "irrigation_options": {"laja_electric_cost": "plp"},
            }
        )
        assert min(_col(_frs(laja)["laja_der_electrico"]["uvalue"])) < 0.0

    @pytest.mark.parametrize("rules_mode", ["legacy", "hard_first"])
    def test_explicit_uniform_cost(self, laja_cfg, rules_mode):
        laja = _laja(
            {
                **laja_cfg,
                "rules_mode": rules_mode,
                "irrigation_options": {"laja_electric_cost_usd_hm3": "100"},
            }
        )
        values = _col(_frs(laja)["laja_der_electrico"]["uvalue"])
        # 100 USD/hm3 = 0.36 USD/(m3/s*h), every month, no PLP factor.
        assert values == pytest.approx([-0.36] * len(values))

    def test_mixed_and_anticipado_untouched(self, laja_cfg):
        hard, legacy = (
            _frs(_laja({**laja_cfg, "rules_mode": m})) for m in ("hard_first", "legacy")
        )
        for name in ("laja_der_mixto", "laja_gasto_anticipado"):
            assert hard[name] == legacy[name]


class TestLajaDistricts:
    """Item 1: district deficits hard where deliverable."""

    def test_deliverable_seasons_are_hard(self, laja_cfg):
        laja = _laja(_scaled(laja_cfg, 0.1))
        assert [s["action"] for s in _seasons(laja)] == ["hard", "hard"]
        frs = _frs(laja)
        fr = frs["RieTucapel_2o_reg"]
        fmin, target = _col(fr["fmin"]), _col(fr["target"])
        usage = laja_cfg["monthly_usage_irr"]
        for k in range(12):
            # riego usage months: fmin = target; outside them (Sep, Oct
            # before the December provision) nothing is provable
            assert fmin[k] == pytest.approx(target[k] if usage[k] else 0.0)
        # the deficit accounting (target + CRiegoNS fcost) stays
        assert fr["fcost"] == frs["RieTucapel_2o_reg"]["fcost"]
        assert max(_col(fr["fcost"])) > 1.0

    def test_primary_category_keeps_accounting_only(self, laja_cfg):
        laja = _laja(_scaled(laja_cfg, 0.1))
        assert "fmin" not in _frs(laja)["RieTucapel_1o_reg"] or (
            max(_col(_frs(laja)["RieTucapel_1o_reg"]["fmin"])) == 0.0
        )
        entry = next(
            r for r in laja.rules_report if r["kind"] == "laja_district_category"
        )
        assert entry["element"] == "1o_reg"
        assert entry["action"] == "kept_accounting"

    def test_partial_season_adjusts_to_the_deliverable_share(self, laja_cfg):
        legacy = _frs(_laja(_scaled(laja_cfg, 0.45, rules_mode="legacy")))
        laja = _laja(_scaled(laja_cfg, 0.45))
        seasons = _seasons(laja)
        assert [s["action"] for s in seasons] == ["adjusted", "adjusted"]
        share = seasons[1]["shares"]["2o_reg"]
        assert 0.0 < share < 1.0
        assert seasons[1]["requirement_hm3"] > seasons[1]["right_floor_hm3"]
        fr = _frs(laja)["RieTucapel_2o_reg"]
        fmin, target = _col(fr["fmin"]), _col(fr["target"])
        # December (stage 9): hard at the share every lake state delivers
        assert fmin[8] == pytest.approx(target[8] * share, rel=1e-6)
        # adjust: full target and the CRiegoNS deficit cost stay
        assert fr["target"] == legacy["RieTucapel_2o_reg"]["target"]
        assert fr["fcost"] == legacy["RieTucapel_2o_reg"]["fcost"]
        # the lowest-priority category gets share 0: no fmin at all
        assert seasons[1]["shares"]["saltos"] == 0.0
        assert "fmin" not in _frs(laja)["RieSaltos_saltos"]

    def test_split_prices_the_remainder_at_the_tie_breaker(self, laja_cfg):
        laja = _laja(
            _scaled(laja_cfg, 0.45, infeasible_rules="split", rule_split_cost=0.25)
        )
        assert {s["action"] for s in _seasons(laja)} == {"split"}
        frs = _frs(laja)
        assert frs["RieTucapel_2o_reg"]["fcost"] == pytest.approx(0.25)
        assert frs["RieSaltos_saltos"]["fcost"] == pytest.approx(0.25)
        assert "fmin" not in frs["RieSaltos_saltos"]

    def test_first_season_uses_the_ledger_balance(self, laja_cfg):
        """The case starts in April: season 1 runs on ini_irr + ini_mixed."""
        laja = _laja(_scaled(laja_cfg, 0.1))
        first, second = _seasons(laja)
        assert first["right_floor_hm3"] == pytest.approx(
            laja_cfg["ini_irr"] + laja_cfg["ini_mixed"]
        )
        assert second["right_floor_hm3"] == pytest.approx(600.0)

    def test_full_demands_without_hoya_data_harden_nothing(self, laja_cfg):
        laja = _laja(laja_cfg)
        assert all(v == 0.0 for s in _seasons(laja) for v in s["shares"].values()), (
            _seasons(laja)
        )
        for name, fr in _frs(laja).items():
            if name.endswith(("_2o_reg", "_saltos", "_emergencia")):
                assert "fmin" not in fr or max(_col(fr["fmin"])) == 0.0, name

    def test_legacy_is_unchanged(self, laja_cfg):
        laja = _laja(_scaled(laja_cfg, 0.1, rules_mode="legacy"))
        for name, fr in _frs(laja).items():
            if name.endswith(("_2o_reg", "_saltos", "_emergencia", "_1o_reg")):
                assert "fmin" not in fr or max(_col(fr["fmin"])) == 0.0, name
        assert not laja.rules_report


# --------------------------------------------- item 3 (Maule deficits)

_CHANGED = {
    "invernada_embalsar",
    "invernada_no_embalsar",
    "maule_ahorro_devolucion",
    "maule_ahorro_deposito",
}


def _rule_cfg(**extra: Any) -> dict[str, Any]:
    return mfid._cfg(  # pylint: disable=protected-access
        flag_embalsa_1=False,
        inflow_ref_invernada="CIPRESES",
        seepage_ref_invernada="CIPRESES_seepage_1",
        q_hoya_inter_maule=[0.0, 0.0],
        **extra,
    )


class TestMauleDeficitsUnchanged:
    """Item 3: QDRAH 1000, Res. 105 1000, ValorRiego identical."""

    @pytest.mark.parametrize("agreements", [False, True])
    def test_every_other_flow_right_identical(self, tmp_path, agreements):
        agr = msav._agreements() if agreements else None  # pylint: disable=protected-access
        hard, *_ = msav._expand(tmp_path / "h", agr, rules_mode="hard_first")  # pylint: disable=protected-access
        legacy, *_ = msav._expand(tmp_path / "l", agr, rules_mode="legacy")  # pylint: disable=protected-access
        h, lg = _frs(hard), _frs(legacy)
        assert set(h) == set(lg)
        deficits = [n for n in h if n.startswith("deficit_")]
        assert deficits
        for name in h:
            if name not in _CHANGED:
                assert h[name] == lg[name], name
        for name in deficits:
            assert h[name]["uvalue"] == pytest.approx(lg[name]["uvalue"])

    def test_deficit_rows_identical(self, tmp_path):
        _, _, p_hard = msav._expand(tmp_path / "h", None, rules_mode="hard_first")  # pylint: disable=protected-access
        _, _, p_legacy = msav._expand(tmp_path / "l", None, rules_mode="legacy")  # pylint: disable=protected-access
        rows = [ln for ln in p_legacy.splitlines() if "deficit" in ln.lower()]
        assert rows
        for line in rows:
            assert line in p_hard


# ------------------------------------------ item 4 (Maule 2025 savings)


class TestMauleSavingsHardFirst:
    def _run(self, tmp_path: Path, mode: str, **savings: Any):
        return msav._expand(  # pylint: disable=protected-access
            tmp_path / mode,
            msav._agreements(**savings),  # pylint: disable=protected-access
            rules_mode=mode,
        )

    def _kinds(self, agr) -> dict[str, list[dict[str, Any]]]:
        out: dict[str, list[dict[str, Any]]] = {}
        for r in agr.rules_report:
            out.setdefault(r["kind"], []).append(r)
        return out

    def test_trajectories_hard_without_shortfall_step(self, tmp_path):
        agr, _, pampl = self._run(tmp_path, "hard_first")
        frs = _frs(agr)
        for name in ("maule_ahorro_devolucion", "maule_ahorro_deposito"):
            fr = frs[name]
            assert "target" not in fr and "fcost" not in fr, name
            assert _col(fr["fmin"]) == pytest.approx(_col(fr["fmax"]))
        assert max(_col(frs["maule_ahorro_deposito"]["fmin"])) > 0.0
        actions = {
            r["element"]: r["action"]
            for r in self._kinds(agr)["maule_savings_trajectory"]
        }
        assert actions == {
            "maule_ahorro_devolucion": "hard",
            "maule_ahorro_deposito": "hard",
        }
        assert "maule_ahorro_plan" not in pampl

    def test_legacy_keeps_the_shortfall_step(self, tmp_path):
        agr, _, _ = self._run(tmp_path, "legacy")
        frs = _frs(agr)
        dep = frs["maule_ahorro_deposito"]
        assert "target" in dep and max(_col(dep["fcost"])) > 1e4
        assert not agr.rules_report

    def test_deposits_above_the_deficit_caps_are_not_provable(self, tmp_path):
        # October deposits above the §4.b deficit cap (Laguna del Maule
        # 400 hm3 < 800 on 1 Sep): not deliverable in the deficit state
        caps = {"enabled": True, "stages": "always", "caps": {"oct": 10.0}}
        agr, _, _ = self._run(tmp_path, "hard_first", deficit_caps=caps)
        actions = {
            r["element"]: r["action"]
            for r in self._kinds(agr)["maule_savings_trajectory"]
        }
        assert actions == {
            "maule_ahorro_devolucion": "adjusted",
            "maule_ahorro_deposito": "adjusted",
        }
        frs = _frs(agr)
        for name in ("maule_ahorro_devolucion", "maule_ahorro_deposito"):
            fr = frs[name]
            assert fr["fcost"] == pytest.approx(0.1), name
            assert "target" in fr, name

    @staticmethod
    def _colbun_row(pampl: str) -> str:
        return msav._row(  # pylint: disable=protected-access
            pampl, "maule_ahorro_cota_colbun_1oct"
        )

    def test_colbun_level_is_hard(self, tmp_path):
        # owner decision 2026-12-10: A25 §6 is HARD under hard_first
        # (the SDDP feasibility cuts carry it in dry states)
        _, _, p_hard = self._run(tmp_path, "hard_first")
        row = self._colbun_row(p_hard)
        assert "penalty" not in row
        assert (
            "reservoir('COLBUN').efin - volume_right('maule_vol_ahorro').efin"
            " >= 950.0, for(stage in {6})"
        ) in row

    def test_colbun_level_explicit_penalty_ignored_under_hard_first(self, tmp_path):
        level = {"enabled": True, "volume_422_3": 950.0, "penalty": 1234.0}
        _, _, p_hard = self._run(tmp_path, "hard_first", colbun_level=level)
        assert "penalty" not in self._colbun_row(p_hard)
        _, _, p_legacy = self._run(tmp_path, "legacy", colbun_level=level)
        assert "penalty 1234.0 " in self._colbun_row(p_legacy)

    def test_colbun_level_priced_under_legacy(self, tmp_path):
        _, _, p_legacy = self._run(tmp_path, "legacy")
        row = self._colbun_row(p_legacy)
        ns = float(msav._maule_cfg({})["costo_riego_ns_maule"])  # pylint: disable=protected-access
        match = re.search(r"penalty (\S+) scope stage", row)
        assert match, row
        # costo_riego_ns_maule [$/(m3/s·h)] / 0.0036 -> [$/hm3]
        assert float(match.group(1)) == pytest.approx(ns / 0.0036, rel=1e-6)

    def test_colbun_level_report_entry(self, tmp_path):
        agr, _, _ = self._run(tmp_path, "hard_first")
        entries = self._kinds(agr)["maule_colbun_422_3"]
        assert len(entries) == 1
        entry = entries[0]
        assert entry["element"] == "maule_ahorro_cota_colbun_1oct"
        assert entry["action"] == "hard"
        assert entry["volume"] == pytest.approx(950.0)
        assert "owner decision" in entry["note"]
        assert "kept_accounting" not in json.dumps(agr.rules_report)
        legacy, _, _ = self._run(tmp_path, "legacy")
        assert not legacy.rules_report

    def test_doh_mixed_use_is_hard(self, tmp_path):
        agr, _, p_hard = self._run(tmp_path, "hard_first")
        _, _, p_legacy = self._run(tmp_path, "legacy")
        for stage in (11, 12):
            name = f"maule_doh_enel_uso_mixto_s{stage}"
            hard = next(ln for ln in p_hard.splitlines() if name in ln)
            legacy = next(ln for ln in p_legacy.splitlines() if name in ln)
            assert "penalty" not in hard
            assert "penalty" in legacy
        actions = {r["action"] for r in self._kinds(agr)["maule_doh_mixed_use"]}
        assert actions == {"hard"}

    def test_doh_mixed_use_clipped_at_the_release_capacity(self, tmp_path):
        agreements = msav._agreements()  # pylint: disable=protected-access
        agreements["doh_enel_upper_portion"]["seasons"][0]["mixed_use"] = {
            "2026-02": 15,
            "2026-03": 900,
        }
        agr, _, pampl = msav._expand(  # pylint: disable=protected-access
            tmp_path, agreements, rules_mode="hard_first"
        )
        entry = next(
            r
            for r in agr.rules_report
            if r["element"] == "maule_doh_enel_uso_mixto_s12"
        )
        assert entry["action"] == "adjusted"
        cap = 200.0 * 744 * 0.0036
        assert f"{cap:g}" in entry["note"]
        row = next(
            ln for ln in pampl.splitlines() if "maule_doh_enel_uso_mixto_s12" in ln
        )
        assert "900" not in row.split(":", 1)[0] or "penalty" not in row


# ----------------------------------------- item 5 (La Invernada costs)


class TestInvernadaHardFirst:
    def test_steering_costs_dropped_and_art8_hard(self):
        agr = MauleAgreement(
            _rule_cfg(q_afl_invernada=[5.0, 5.0]),
            stage_parser=mfid._stages([6, 1]),  # pylint: disable=protected-access
        )
        frs = _frs(agr)
        assert "uvalue" not in frs["invernada_embalsar"]
        assert "uvalue" not in frs["invernada_no_embalsar"]
        assert frs["invernada_embalsar"]["fmax"] == pytest.approx(0.0)
        art8 = next(r for r in agr.rules_report if r["kind"] == "invernada_art8")
        assert art8["action"] == "hard"
        dropped = {
            r["element"]
            for r in agr.rules_report
            if r["kind"] == "invernada_steering_cost"
        }
        assert dropped == {"costo_embalsar", "costo_no_embalsar"}

    def test_inflow_above_the_release_capacity_stays_storable(self):
        agr = MauleAgreement(
            _rule_cfg(q_afl_invernada=[5.0, 350.0]),
            stage_parser=mfid._stages([6, 1]),  # pylint: disable=protected-access
        )
        art8 = next(r for r in agr.rules_report if r["kind"] == "invernada_art8")
        assert art8["action"] == "adjusted"
        fmax = _frs(agr)["invernada_embalsar"]["fmax"]
        assert fmax == pytest.approx(art8["embalsar_fmax"])
        assert 0.0 < fmax < 350.0

    def test_legacy_keeps_costs_and_capacity(self):
        agr = MauleAgreement(
            _rule_cfg(q_afl_invernada=[5.0, 5.0], rules_mode="legacy"),
            stage_parser=mfid._stages([6, 1]),  # pylint: disable=protected-access
        )
        frs = _frs(agr)
        assert frs["invernada_embalsar"]["uvalue"] == pytest.approx(-1500.0)
        assert frs["invernada_no_embalsar"]["uvalue"] == pytest.approx(-1000.0)
        assert frs["invernada_embalsar"]["fmax"] == pytest.approx(200.0)
        assert not agr.rules_report

    def test_plp_flags_drops_costs_only(self):
        agr = MauleAgreement(
            _rule_cfg(q_afl_invernada=[5.0, 5.0], irrigation_model="plp"),
            stage_parser=mfid._stages([6, 1]),  # pylint: disable=protected-access
        )
        frs = _frs(agr)
        assert "uvalue" not in frs["invernada_embalsar"]
        assert frs["invernada_embalsar"]["fmax"] == pytest.approx(200.0)
        assert not [r for r in agr.rules_report if r["kind"] == "invernada_art8"]


class _StubResolver:
    """Water-value resolver stand-in for the priced Invernada slack."""

    def __init__(self, *, factor: float = 2.0, cut: float | None = None):
        self.voll = 500.0
        self._factor = factor
        self._cut = cut

    def cut_water_value(self, name: str) -> float | None:
        return self._cut if name == "CIPRESES" else None

    def energy_factor(self, name: str) -> float:
        return self._factor if name == "CIPRESES" else 0.0

    def voll_flow_cost(self, name: str) -> float:
        return round(self.voll * self.energy_factor(name), 2)


class TestInvernadaEmbalsarPriced:
    """``--invernada-embalsar priced`` (hard_first default): PLP's qhinv."""

    @staticmethod
    def _agr(resolver: Any = None, **extra: Any) -> MauleAgreement:
        return MauleAgreement(
            _rule_cfg(
                q_afl_invernada=[5.0, 5.0], central_invernada="CIPRESES", **extra
            ),
            stage_parser=mfid._stages([6, 1]),  # pylint: disable=protected-access
            water_value_resolver=resolver,
        )

    def test_voll_times_energy_factor(self):
        agr = self._agr(_StubResolver())
        frs = _frs(agr)
        assert frs["invernada_embalsar"]["uvalue"] == pytest.approx(-1000.0)
        assert frs["invernada_embalsar"]["fmax"] == pytest.approx(200.0)
        # The release side keeps its dropped steering cost.
        assert "uvalue" not in frs["invernada_no_embalsar"]
        art8 = next(r for r in agr.rules_report if r["kind"] == "invernada_art8")
        assert art8["action"] == "priced"
        assert art8["embalsar_cost"] == pytest.approx(1000.0)
        assert "VOLL 500" in art8["price_source"]

    def test_boundary_cut_water_value_wins(self):
        agr = self._agr(_StubResolver(cut=10000.0))
        frs = _frs(agr)
        # 10000 USD/hm3 x 0.0036 hm3/(m3/s*h) = 36 USD/(m3/s*h).
        assert frs["invernada_embalsar"]["uvalue"] == pytest.approx(-36.0)
        art8 = next(r for r in agr.rules_report if r["kind"] == "invernada_art8")
        assert "boundary-cut" in art8["price_source"]

    def test_hard_mode_closes_the_slack(self):
        agr = self._agr(_StubResolver(), invernada_embalsar="hard")
        frs = _frs(agr)
        assert "uvalue" not in frs["invernada_embalsar"]
        assert frs["invernada_embalsar"]["fmax"] == pytest.approx(0.0)

    @pytest.mark.parametrize(
        "resolver", [None, _StubResolver(factor=0.0)], ids=["none", "zero"]
    )
    def test_no_price_falls_back_to_hard(self, resolver, caplog):
        agr = self._agr(resolver)
        assert _frs(agr)["invernada_embalsar"]["fmax"] == pytest.approx(0.0)
        art8 = next(r for r in agr.rules_report if r["kind"] == "invernada_art8")
        assert art8["action"] == "hard"
        assert "kept hard" in caplog.text

    def test_legacy_ignores_the_option(self):
        agr = self._agr(_StubResolver(), rules_mode="legacy")
        frs = _frs(agr)
        assert frs["invernada_embalsar"]["uvalue"] == pytest.approx(-1500.0)


class TestInvernadaElastic:
    """``invernada_relaxation = elastic`` (agreement default): gtopt's own
    feasible form of 1947 art. 8 under rules_mode legacy (cen profile)."""

    @staticmethod
    def _agr(resolver: Any = None, **extra: Any) -> MauleAgreement:
        options = extra.pop("irrigation_options", {"invernada_relaxation": "elastic"})
        cfg = _rule_cfg(
            q_afl_invernada=[5.0, 5.0],
            central_invernada="CIPRESES",
            anchor_gen_ref_invernada="turbine('CIPRESES').flow",
            invernada_spill_ref="reservoir('CIPRESES').drain",
            rules_mode="legacy",
            irrigation_options=options,
        )
        cfg.update(extra)
        return MauleAgreement(
            cfg,
            stage_parser=mfid._stages([6, 1]),  # pylint: disable=protected-access
            water_value_resolver=resolver,
        )

    def test_is_the_agreement_default(self):
        spec = irrigation_model.ITEMS["invernada_relaxation"]
        assert (spec.agreement, spec.plp) == ("elastic", "plp")

    def test_storing_priced_voll_times_energy_factor(self):
        agr = self._agr(_StubResolver())
        frs = _frs(agr)
        # VOLL 500 USD/MWh x 2 MWh/(m3/s*h) = 1000 USD/(m3/s*h)
        assert frs["invernada_embalsar"]["uvalue"] == pytest.approx(-1000.0)
        # Releasing more than the inflow is allowed by art. 8: free.
        assert "uvalue" not in frs["invernada_no_embalsar"]
        art8 = next(r for r in agr.rules_report if r["kind"] == "invernada_art8")
        assert art8["action"] == "elastic"

    def test_water_value_is_not_used(self):
        # the boundary-cut water value would make storing break-even
        agr = self._agr(_StubResolver(cut=10000.0))
        assert _frs(agr)["invernada_embalsar"]["uvalue"] == pytest.approx(-1000.0)

    def test_spill_counts_as_release(self, tmp_path):
        text = mfid._pampl(self._agr(_StubResolver()), tmp_path)  # pylint: disable=protected-access
        row = text.split("constraint invernada_nivel", 1)[1].split(";")[0]
        lhs = row.split(":\n", 1)[1].split("=")[0]
        assert "reservoir('CIPRESES').drain" in lhs

    def test_bottom_outlet_serves_the_rights(self, tmp_path):
        """--cipreses-outlet river: the outlet to the river is a release
        that serves the Invernada rights (partition anchor) and reaches
        the Res. 105 delivery like the turbine; the drain stays only the
        overflow term of invernada_nivel (never counted twice)."""
        outlet = "waterway('CIPRESES_outlet').flow"
        text = mfid._pampl(  # pylint: disable=protected-access
            self._agr(_StubResolver(), outlet_ref_invernada=outlet), tmp_path
        )
        anchor = next(
            line
            for line in text.splitlines()
            if line.lstrip().startswith("flow_right('invernada_deficit').flow")
            and "turbine('CIPRESES').flow" in line
        )
        assert outlet in anchor.split("=", 1)[1]
        nivel = text.split("constraint invernada_nivel", 1)[1].split(";")[0]
        assert outlet not in nivel
        assert "reservoir('CIPRESES').drain" in nivel

    def test_excess_over_the_tunnel_is_stored_free(self, tmp_path):
        """invernada_excess = physical (agreement default): what the tunnel
        (turbine + valve) and the filtration cannot pass is stored for free
        through invernada_exceso, bounded per scenario / aperture by an
        inflow fmax_rule max(0, Q - cap); no fixed filtration is taken off."""
        agr = self._agr(
            _StubResolver(),
            invernada_tunnel_cap=37.77,
            filtracion_invernada=14.2,  # never taken off the bound
            irrigation_options={
                "invernada_relaxation": "elastic",
                "invernada_excess": "physical",
            },
        )
        exc = _frs(agr)["invernada_exceso"]
        assert "uvalue" not in exc
        rule = exc["fmax_rule"]
        assert rule["axis"] == "inflow"
        assert rule["flows"] == [agr._cfg["inflow_ref_invernada"]]  # pylint: disable=protected-access
        assert rule["floor"] == pytest.approx(0.0)
        (seg,) = rule["segments"]
        assert seg["slope"] == pytest.approx(1.0)
        assert seg["constant"] == pytest.approx(-37.77)
        nivel = mfid._pampl(agr, tmp_path).split("constraint invernada_nivel", 1)[1]  # pylint: disable=protected-access
        lhs = nivel.split(";")[0].split(":\n", 1)[1].split("=")[0]
        assert "flow_right('invernada_exceso').flow" in lhs
        assert any(
            r["element"] == "invernada_exceso" and r["action"] == "physical"
            for r in agr.rules_report
        )

    def test_excess_off_or_without_tunnel_emits_nothing(self, tmp_path):
        for extra in (
            {
                "invernada_tunnel_cap": 37.77,
                "irrigation_options": {
                    "invernada_relaxation": "elastic",
                    "invernada_excess": "off",
                },
            },
            {},
        ):
            agr = self._agr(_StubResolver(), **extra)
            assert "invernada_exceso" not in _frs(agr)
            assert "invernada_exceso" not in mfid._pampl(agr, tmp_path)  # pylint: disable=protected-access

    def test_excess_is_off_under_the_plp_model(self):
        spec = irrigation_model.ITEMS["invernada_excess"]
        assert (spec.agreement, spec.plp) == ("physical", "off")

    def test_no_outlet_no_term(self, tmp_path):
        text = mfid._pampl(self._agr(_StubResolver()), tmp_path)  # pylint: disable=protected-access
        assert "CIPRESES_outlet" not in text

    def test_ignores_relax_invern_under_plp_flags(self, tmp_path):
        agr = self._agr(
            _StubResolver(),
            flag_embalsa_1=True,
            irrigation_options={
                "invernada_rule": "plp_flags",
                "invernada_relaxation": "elastic",
            },
        )
        assert "constraint invernada_nivel" in mfid._pampl(agr, tmp_path)  # pylint: disable=protected-access

    def test_no_resolver_keeps_plp_cost(self, caplog):
        agr = self._agr(None)
        assert _frs(agr)["invernada_embalsar"]["uvalue"] == pytest.approx(-1500.0)
        assert "keeps PLP CostoEmbalsar" in caplog.text

    def test_plp_relaxation_keeps_the_costs(self, tmp_path):
        agr = self._agr(
            _StubResolver(), irrigation_options={"invernada_relaxation": "plp"}
        )
        frs = _frs(agr)
        assert frs["invernada_embalsar"]["uvalue"] == pytest.approx(-1500.0)
        assert frs["invernada_no_embalsar"]["uvalue"] == pytest.approx(-1000.0)
        row = mfid._pampl(agr, tmp_path).split("constraint invernada_nivel", 1)[1]  # pylint: disable=protected-access
        assert "reservoir('CIPRESES').drain" not in row.split(";")[0]


# ------------------------------------------------- report + CLI wiring


class TestReportAndCli:
    def test_report_written_next_to_the_pampl(self, tmp_path, laja_cfg):
        laja = _laja(laja_cfg)
        laja.to_json_dict(output_dir=tmp_path)
        data = json.loads((tmp_path / "laja_rules_screen.json").read_text("utf-8"))
        assert data["rules_mode"] == "hard_first"
        assert data["infeasible_rules"] == "adjust"
        assert data["rule_split_cost"] == pytest.approx(0.1)
        assert data["rules"] == laja.rules_report

    def test_legacy_writes_no_report(self, tmp_path, laja_cfg):
        _laja({**laja_cfg, "rules_mode": "legacy"}).to_json_dict(output_dir=tmp_path)
        assert not (tmp_path / "laja_rules_screen.json").exists()

    def test_from_json_overrides(self, tmp_path, laja_cfg):
        src = tmp_path / "laja.json"
        src.write_text(json.dumps(laja_cfg), encoding="utf-8")
        laja = LajaAgreement.from_json(
            src,
            rules_mode="hard_first",
            infeasible_rules="split",
            rule_split_cost=0.5,
        )
        assert laja._rules.split  # pylint: disable=protected-access
        assert laja._rules.split_cost == pytest.approx(0.5)  # pylint: disable=protected-access
        legacy = LajaAgreement.from_json(src, rules_mode="legacy")
        assert not legacy._rules.hard_first  # pylint: disable=protected-access

    @pytest.mark.parametrize(
        ("extra", "screened"),
        [((), True), (("--rules-mode", "legacy"), False)],
    )
    def test_cli_flags(self, tmp_path, laja_cfg, extra, screened):
        from gtopt_expand.cli import main  # pylint: disable=import-outside-toplevel

        src = tmp_path / "laja.json"
        src.write_text(json.dumps(laja_cfg), encoding="utf-8")
        out = tmp_path / "out"
        rc = main(
            [
                "laja",
                "--input",
                str(src),
                "--output",
                str(out),
                "--infeasible-rules",
                "split",
                "--rule-split-cost",
                "0.3",
                *extra,
            ]
        )
        assert rc == 0
        report = out / "laja_rules_screen.json"
        assert report.exists() is screened
        if screened:
            data = json.loads(report.read_text("utf-8"))
            assert data["infeasible_rules"] == "split"
            assert data["rule_split_cost"] == pytest.approx(0.3)
