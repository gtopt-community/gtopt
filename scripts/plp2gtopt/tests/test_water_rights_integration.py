"""Integration tests for Laja/Maule water rights emission.

Tests that plp2gtopt with --expand-water-rights produces correct
rights entities and PAMPL files from the plp_2_years support case,
and that gtopt --lp-only can assemble the LP matrix successfully.
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)
from gtopt_shared.testing.planning_json import find_planning_json, load_case_system

from plp2gtopt._writer_hydro import HydroMixin
from plp2gtopt.compressed_open import find_compressed_path

# PLP 2-year case from the external case repository (GTOPT_CASES_DIR).
_PLP_2Y_REL = "chile/medium_long_term/plp_2y/source"
_PLP_2Y = external_case_path(_PLP_2Y_REL) or Path("/nonexistent/plp_2y")


def _has_plp_2_years() -> bool:
    """Check if the plp_2_years support directory has required files."""
    if not _PLP_2Y.is_dir():
        return False
    for fname in ("plplajam.dat", "plpmaulen.dat", "plpblo.dat"):
        if find_compressed_path(_PLP_2Y / fname) is None:
            return False
    return True


@pytest.mark.integration
@pytest.mark.skipif(
    not _has_plp_2_years(),
    reason=missing_case_reason(_PLP_2Y_REL),
)
class TestWaterRightsIntegration:
    """Integration tests using the plp_2_years PLP case."""

    @pytest.fixture(scope="class")
    def converted_case(self, tmp_path_factory):
        """Exercise the auto-expanded irrigation pipeline on plp_2_years.

        Runs ``plp2gtopt --expand-water-rights`` so ``gtopt_expand``
        is invoked in-process.  The resulting planning JSON contains
        all merged entities, the companion ``laja.pampl`` /
        ``maule.pampl`` files land in the output directory, and
        per-agreement system fragments (``laja_water_rights.json`` /
        ``maule_water_rights.json``) are emitted for the manifest
        path.  No ``*_dat.json`` parser intermediates are written —
        those are not shipped.
        """
        output_dir = tmp_path_factory.mktemp("plp2y_rights")

        result = subprocess.run(
            [
                sys.executable,
                "-m",
                "plp2gtopt.main",
                str(_PLP_2Y),
                "-o",
                str(output_dir),
                "--first-scenario",
                "-t",
                "1y",
                "-F",
                "csv",
                "--expand-water-rights",
                "--use-kirchhoff",
                "--demand-fail-cost",
                "1000",
                "--scale-objective",
                "1000",
                # Pin the legacy spillway-waterway shape — the LP build
                # checks below assume the historical ``_ver`` topology
                # and counts.
                "--no-drop-spillway-waterway",
            ],
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        )
        assert result.returncode == 0, (
            f"plp2gtopt failed:\nstdout: {result.stdout}\nstderr: {result.stderr}"
        )

        json_files = [find_planning_json(output_dir)]

        with open(json_files[0], encoding="utf-8") as f:
            planning = json.load(f)
        # The case's system as gtopt reads it: the agreements live in
        # their own ``<tag>_water_rights.json`` fragments.
        system = load_case_system(json_files[0])

        return {
            "output_dir": output_dir,
            "json_file": json_files[0],
            "planning": planning,
            "system": system,
        }

    # -- Laja entity checks --

    def test_laja_user_constraints_exist(self, converted_case):
        """Laja partition user constraint is created, inline or in one of
        the PAMPL files (other inline constraints, e.g. battery
        ``*_charge_source``, do not mean the agreement is inline)."""
        system = converted_case["system"]
        names = {uc["name"] for uc in system.get("user_constraint_array", [])}
        if "laja_particion_derechos" in names:
            return
        files = list(system.get("user_constraint_files", []))
        if system.get("user_constraint_file"):
            files.append(system["user_constraint_file"])
        pampl = "".join(
            (converted_case["output_dir"] / f).read_text(encoding="utf-8")
            for f in files
            if (converted_case["output_dir"] / f).is_file()
        )
        assert "constraint laja_particion_derechos" in pampl, (
            f"laja_particion_derechos neither inline nor in {files}"
        )

    def test_laja_flow_rights_count(self, converted_case):
        """Laja creates flow rights for irr, elec, mixed, anticipated + districts."""
        frs = converted_case["system"].get("flow_right_array", [])
        laja_frs = [fr for fr in frs if fr["name"].startswith("laja_")]
        assert len(laja_frs) >= 5, (
            f"Expected at least 5 Laja flow rights, got {len(laja_frs)}: "
            f"{[fr['name'] for fr in laja_frs]}"
        )

    def test_laja_volume_rights_count(self, converted_case):
        """Laja creates 4 rights ledgers (2017 convenio: no economies)."""
        vrs = converted_case["system"].get("volume_right_array", [])
        laja_vrs = [vr for vr in vrs if vr["name"].startswith("laja_")]
        assert len(laja_vrs) == 4, (
            f"Expected 4 Laja volume rights, got {len(laja_vrs)}: "
            f"{[vr['name'] for vr in laja_vrs]}"
        )

    def test_laja_volume_right_names(self, converted_case):
        """Verify all expected Laja volume rights exist."""
        vrs = converted_case["system"].get("volume_right_array", [])
        names = {vr["name"] for vr in vrs}
        expected = {
            "laja_vol_der_riego",
            "laja_vol_der_electrico",
            "laja_vol_der_mixto",
            "laja_vol_gasto_anticipado",
        }
        missing = expected - names
        assert not missing, f"Missing Laja volume rights: {missing}"

    def test_laja_flow_right_names(self, converted_case):
        """Verify key Laja flow rights exist."""
        frs = converted_case["system"].get("flow_right_array", [])
        names = {fr["name"] for fr in frs}
        expected = {
            "laja_der_riego",
            "laja_der_electrico",
            "laja_der_mixto",
            "laja_gasto_anticipado",
        }
        missing = expected - names
        assert not missing, f"Missing Laja flow rights: {missing}"

    # -- Maule entity checks --

    def test_maule_user_constraints_count(self, converted_case):
        """Maule creates user constraints for balances and districts."""
        ucs = converted_case["system"].get("user_constraint_array", [])
        if not ucs:
            # Constraints are in PAMPL file — check file exists with content
            pampl = converted_case["output_dir"] / "maule.pampl"
            assert pampl.exists(), "maule.pampl not found"
            assert "constraint" in pampl.read_text(encoding="utf-8")
            return
        maule_ucs = [uc for uc in ucs if not uc["name"].startswith("laja_")]
        assert len(maule_ucs) >= 1

    def test_maule_flow_rights_count(self, converted_case):
        """Maule creates flow rights for elec, irr, res105 + districts."""
        frs = converted_case["system"].get("flow_right_array", [])
        maule_frs = [fr for fr in frs if fr["name"].startswith("maule_")]
        assert len(maule_frs) >= 6, (
            f"Expected at least 6 Maule flow rights, got {len(maule_frs)}: "
            f"{[fr['name'] for fr in maule_frs]}"
        )

    def test_maule_volume_rights_count(self, converted_case):
        """Maule: 3 spending + compensation + 2 ordinary-reserve ledgers,
        and the 3 accounts of the savings agreement."""
        vrs = converted_case["system"].get("volume_right_array", [])
        maule_vrs = [vr for vr in vrs if vr["name"].startswith("maule_")]
        assert len(maule_vrs) == 9, (
            f"Expected 9 Maule volume rights, got {len(maule_vrs)}: "
            f"{[vr['name'] for vr in maule_vrs]}"
        )

    def test_maule_rext_volume_rights_exist(self, converted_case):
        """Verify extraordinary reserve volume rights are created."""
        vrs = converted_case["system"].get("volume_right_array", [])
        names = {vr["name"] for vr in vrs}
        assert "maule_vol_reserva_ord_elec" in names, (
            "Missing maule_vol_reserva_ord_elec"
        )
        assert "maule_vol_reserva_ord_riego" in names, (
            "Missing maule_vol_reserva_ord_riego"
        )

    def test_maule_volume_right_names(self, converted_case):
        """Verify all expected Maule volume rights exist."""
        vrs = converted_case["system"].get("volume_right_array", [])
        names = {vr["name"] for vr in vrs}
        expected = {
            "maule_vol_gasto_elec_mensual",
            "maule_vol_gasto_elec_anual",
            "maule_vol_gasto_riego_temp",
            "maule_vol_compensacion_elec",
            "maule_vol_reserva_ord_elec",
            "maule_vol_reserva_ord_riego",
        }
        missing = expected - names
        assert not missing, f"Missing Maule volume rights: {missing}"

    # -- PAMPL file checks --

    def test_maule_pampl_generated(self, converted_case):
        """Maule PAMPL file is generated in output directory."""
        pampl_file = converted_case["output_dir"] / "maule.pampl"
        assert pampl_file.exists(), "maule.pampl not found"
        content = pampl_file.read_text(encoding="utf-8")
        assert "constraint" in content, "PAMPL file has no constraints"
        assert "param" in content, "PAMPL file has no params"

    def test_anchor_constraints_emitted(self, converted_case):
        """The full conversion anchors both agreements to their physical
        generation waterways (gen arc only — spills are deliberately
        excluded from the rights accounting)."""
        out = converted_case["output_dir"]
        laja = (out / "laja.pampl").read_text(encoding="utf-8")
        assert "constraint laja_anclaje_turbinado" in laja
        # El Toro is a flow-mode turbine in the converted topology.
        assert "= turbine('ELTORO').flow;" in laja
        assert "_ver_" not in laja  # spills never enter the partition
        for name in (
            "laja_ledger_riego",
            "laja_ledger_electrico",
            "laja_ledger_mixto",
            "laja_ledger_anticipado",
        ):
            assert f"constraint {name}" in laja
        assert "constraint laja_retiro_maximo" in laja
        # District anchoring: the districts whose physical diversion
        # exists in the topology are tied to it (PLP +l_qriK).
        assert "constraint dist_anclaje_RIEGZACO" in laja
        assert "constraint dist_anclaje_RieSaltos" in laja
        # The cap is PLP's numeric `qdrh + qdmh + qgah <= qdefm`: the
        # ELTORO seepage flow must NOT enter the row (it would make
        # the ELTORO water value negative when the cap binds).  The
        # operation table of qdefm nets the filtration at the start volume.
        assert "scope stage:" in laja
        assert "flow_right('laja_qfilt').flow" not in laja
        assert "- sum{b in stage} dur[b] * flow_right('laja_qdefm').flow <= 0" in laja
        assert "seepage('ELTORO_seepage_2').flow" not in laja

        maule = (out / "maule.pampl").read_text(encoding="utf-8")
        assert "constraint maule_anclaje_particion" in maule
        # LMAULE's generation is a waterway; CIPRESES (La Invernada's
        # central) is a flow-mode turbine.
        assert "= waterway('LMAULE_gen_" in maule
        # The controlled release of La Invernada to the river counts too.
        assert "= turbine('CIPRESES').flow + waterway('CIPRESES_outlet').flow;" in maule
        # No spill arc may appear as an anchor term (charging spilled
        # water to a rights bucket would monetise spills).
        assert "_ver_" not in maule
        for name in (
            "maule_ledger_elec_mensual",
            "maule_ledger_elec_anual",
            "maule_ledger_riego_temp",
            "maule_ledger_reserva_elec",
            "maule_ledger_reserva_riego",
            "maule_ledger_compensacion",
        ):
            assert f"constraint {name}" in maule
        assert "constraint dist_anclaje_retiro_Sur123SCDZ" in maule

    def test_saltos_diversion_carry_mode(self, converted_case):
        """The RieSaltos diversion returns its withdrawal at LAJA_I
        (PLP ICenInyRiego -1 node term): carry mode, not consumptive."""
        frs = converted_case["system"].get("flow_right_array", [])
        saltos = next(fr for fr in frs if fr["name"] == "RieSaltos_irrigation_right")
        assert saltos.get("consumptive") is False
        assert saltos.get("junction_b") == "LAJA_I"
        # The agreement categories dropped their direct junction refs.
        for fr in frs:
            if (
                fr["name"].startswith("RieSaltos_")
                and fr["name"] != "RieSaltos_irrigation_right"
            ):
                assert "junction_a" not in fr, fr["name"]

    def test_fictitious_irrigation_topology_recovered(self, converted_case):
        """PLP's fictitious irrigation generators (Barra=0, Rendi=1.0)
        must survive conversion with their hydro roles intact:

        * pass-through diversions (SerHid=0, SerVer>0): junction +
          gen-exit as a `_irrigation_right` FlowRight (PLP PotMax as
          fmax) + a `_ver_` continuation arc to the SerVer target;
        * terminal sinks (SerHid=SerVer=0): junction with drain=true
          (PLP's free qg/qv exits) + the agreement's retiro categories
          attached (the accounted withdrawal riding on top, like l_qri).

        A silent drop of any of these would erase the irrigation reach
        of the hydro topology.
        """
        system = converted_case["system"]
        junctions = {j["name"]: j for j in system.get("junction_array", [])}
        frs = system.get("flow_right_array", [])
        wws = system.get("waterway_array", [])

        def inflows(node):
            arcs = [w for w in wws if w.get("junction_b") == node]
            arcs += [
                t
                for t in system.get("turbine_array", [])
                if t.get("junction_b") == node
            ]
            return arcs

        # Pass-through diversions (plpcnfce: SerVer > 0).
        for node, ver_prefix in (
            ("RIEGZACO", "RIEGZACO_ver_"),
            ("RieSaltos", "RieSaltos_ver_"),
            ("RieSur123SCDZ", "RieSur123SCDZ_ver_"),
        ):
            assert node in junctions, f"{node} junction dropped"
            assert inflows(node), f"{node} lost its upstream feed"
            assert any(fr["name"] == f"{node}_irrigation_right" for fr in frs), (
                f"{node} diversion offtake dropped"
            )
            assert any(w["name"].startswith(ver_prefix) for w in wws), (
                f"{node} spill continuation dropped"
            )
        # PLP PotMax 70 (the Zanartu-Collao canal capacity) survives.
        zaco = next(fr for fr in frs if fr["name"] == "RIEGZACO_irrigation_right")
        assert zaco.get("fmax") == pytest.approx(70.0)

        # Terminal sinks (SerHid = SerVer = 0): free drain + accounted
        # retiro categories.
        terminal = {
            "RieTucapel": "RieTucapel_",
            "RieMelado": "retiro_Melado",
            "RieCMNA": "retiro_CMNA",
            "RieCMNB": "retiro_CMNB",
            "RieMauleSur": "retiro_MauleSur",
            "RieMaitenes": "retiro_Maitenes",
            "RieMolinosOtros": "retiro_MolinosOtros",
        }
        for node, fr_prefix in terminal.items():
            assert node in junctions, f"{node} junction dropped"
            assert junctions[node].get("drain") is True, (
                f"{node} must free-drain (PLP SerHid=SerVer=0 exits)"
            )
            assert inflows(node), f"{node} lost its upstream feed"
            attached = [
                fr
                for fr in frs
                if fr.get("junction_a") == node and fr["name"].startswith(fr_prefix)
            ]
            assert attached, f"{node} has no accounted retiro categories"

    def test_tucapel_junction_withdrawal(self, converted_case):
        """RieTucapel is a pure irrigation withdrawal — no central, no
        diversion FlowRight; its categories withdraw consumptively at
        the RieTucapel junction."""
        frs = converted_case["system"].get("flow_right_array", [])
        cats = [fr for fr in frs if fr["name"].startswith("RieTucapel_")]
        assert cats, "no RieTucapel categories emitted"
        # ``*_exigible`` holds the required delivery: a value, not a withdrawal.
        withdrawals = [fr for fr in cats if fr["purpose"] != "carrier"]
        assert withdrawals
        for fr in withdrawals:
            assert fr.get("junction_a") == "RieTucapel", fr["name"]
        for fr in cats:
            if fr["purpose"] == "carrier":
                assert fr["name"].endswith("_exigible")
                assert "junction_a" not in fr, fr["name"]

    def test_no_economic_value_on_spills(self, converted_case):
        """Spilled water must never acquire economic value — directly or
        downstream.

        Guards three channels:

        1. The anchors reference turbined flow only (asserted in
           ``test_anchor_constraints_emitted``), so spill is never
           charged to a rights bucket.
        2. No FlowRight that touches a junction (where spilled water
           can arrive downstream) may carry a positive ``uvalue`` —
           otherwise the LP could collect a rights reward on spill.
           Positive rewards (valor_riego) are allowed only on
           junction-free partition variables bounded by the anchored
           turbined flow.
        3. Every ``_ver`` spill arc carries a non-negative cost
           (rebalse penalty) — spilling is never directly profitable.

        The residual channel — spill physically flowing downstream and
        serving deliveries, thereby avoiding a fail cost — is physical
        reality and matches PLP's own node balances (vertimiento terms
        in the retiro balances, CEN informe p.24); an avoided penalty
        is not an incentive to spill because turbining the same water
        serves the delivery too.
        """

        def any_positive(v):
            if isinstance(v, (int, float)):
                return v > 0
            if isinstance(v, list):
                return any(any_positive(x) for x in v)
            return False

        system = converted_case["system"]
        for fr in system.get("flow_right_array", []):
            touches_junction = any(
                fr.get(k) for k in ("junction_a", "junction_b", "junction")
            )
            if touches_junction:
                assert not any_positive(fr.get("uvalue")), (
                    f"FlowRight {fr.get('name')!r} touches a junction and"
                    " carries a positive uvalue — spilled water arriving"
                    " there would be rewarded"
                )

        for ww in system.get("waterway_array", []):
            if "_ver_" in str(ww.get("name", "")):
                fcost = ww.get("fcost", 0)
                if isinstance(fcost, (int, float)):
                    assert fcost >= 0, (
                        f"spill arc {ww.get('name')!r} has negative cost"
                        f" {fcost} — spilling would be profitable"
                    )

    def test_user_constraint_file_set(self, converted_case):
        """user_constraint_files (plural) is set in the system JSON."""
        uc_files = converted_case["system"].get("user_constraint_files", [])
        assert len(uc_files) >= 1, "user_constraint_files not set"
        for f in uc_files:
            assert f.endswith(".pampl"), f"Expected .pampl file, got {f}"

    # -- Combined counts --

    def test_total_user_constraints(self, converted_case):
        """Total user constraints from both agreements (inline or PAMPL)."""
        ucs = converted_case["system"].get("user_constraint_array", [])
        if ucs:
            assert len(ucs) >= 2
        else:
            # Constraints are in PAMPL files — verify files exist
            uc_files = converted_case["system"].get("user_constraint_files", [])
            uc_file = converted_case["system"].get("user_constraint_file")
            assert uc_files or uc_file, "No user_constraint_array or file(s)"

    def test_total_flow_rights(self, converted_case):
        """Total = 46 flow rights under the default ``agreement`` model.

        Layout:
        * 40 from the Laja + Maule water-rights agreements (35 + the 5
          agreement-model rights listed below).  Hydro
          generator ``pmin`` is no longer converted into a
          ``*_pmin_as_flow_right`` FlowRight — every turbine-linked
          generator with ``pmin > 0`` now keeps ``pmin`` as a soft floor
          priced via ``pmin_fcost`` (the water-value anchor), so the
          former 6 gen-pmin FlowRights are gone, and the only synthesised
          transit FlowRights (``*_fmin_as_flow_right``) are absent here.
        * 3 consumptive irrigation-diversion FlowRights (RieSur123SCDZ /
          RIEGZACO / RieSaltos) — serie transit centrals with bus=0,
          ser_hid=0, ser_ver>0 whose offtake is modelled as a signed
          consumptive right rather than a free drain (see
          ``test_irrigation_diversion_becomes_flowright`` in
          ``test_junction_writer.py``).
        """
        frs = converted_case["system"].get("flow_right_array", [])
        leftover_pmin = [
            fr["name"] for fr in frs if "_pmin_as_flow_right" in fr.get("name", "")
        ]
        assert not leftover_pmin, (
            f"Unexpected gen-pmin FlowRights survived: {leftover_pmin}"
        )
        # The diversion rights are the JunctionWriter-synthesised
        # ``*_irrigation_right`` ones (purpose="irrigation" is also stamped
        # on many Laja/Maule agreement rights, so filter by the name suffix).
        diversions = [
            fr for fr in frs if fr.get("name", "").endswith("_irrigation_right")
        ]
        assert sorted(fr["name"] for fr in diversions) == [
            "RIEGZACO_irrigation_right",
            "RieSaltos_irrigation_right",
            "RieSur123SCDZ_irrigation_right",
        ], f"Unexpected irrigation diversions: {[fr['name'] for fr in diversions]}"
        # Each irrigation diversion is a signed right; RieSaltos is
        # CARRY mode (its withdrawal returns at LAJA_I — PLP
        # ICenInyRiego), the others consumptive.
        for fr in diversions:
            assert fr.get("direction") == -1
            if fr["name"] == "RieSaltos_irrigation_right":
                assert fr.get("consumptive") is False
            else:
                assert fr.get("consumptive") is True
        # +1: the `laja_qdefm` netting carrier (fixed column holding the
        # per-stage net irrigation requirement for the attribution cap;
        # the operation table already nets the lake filtration).
        # Maule adds qdrah (maule_deficit_riego), the QDefRiego carrier
        # and the Melado district deficit (PLP qrhh), plus the Cota 425
        # carrier (IExtr425 = 2 -> COLBUN_extrac_1_*).
        #
        # The default ``--irrigation-model agreement``
        # (gtopt_expand.irrigation_model, docs/irrigation-agreements.md
        # §10.6) adds rights over the PLP-flag form of the rules:
        # * ``invernada_rule = always``: the La Invernada release rule
        #   (1947 art. 8) is emitted although plp_2y has RelaxInvern = T
        #   (embalsar / no_embalsar / holgura_superior);
        # * ``invernada_economy = upper_portion``: the economias ledger
        #   extraction (maule_econ_invernada; volume invernada_vol_econ);
        # * ``offtake_requirement = available``: one ``*_exigible`` value
        #   per hard delivery (4 Laja, Res. 105 and the 1947 curve);
        # * the savings agreement: 8 flows ``maule_ahorro_*``.
        # The operation tables replace the maule_regimen_normal gate.
        names = {fr["name"] for fr in frs}
        assert len(frs) == 62, f"Expected 62 total flow rights, got {len(frs)}"
        assert "maule_cota_425" in names
        agreement_rights = {
            "invernada_embalsar",
            "invernada_no_embalsar",
            "invernada_holgura_superior",
            "maule_econ_invernada",
        }
        assert agreement_rights <= names, sorted(agreement_rights - names)
        assert "maule_regimen_normal" not in names
        assert sum(n.endswith("_exigible") for n in names) == 6
        assert sum(n.startswith("maule_ahorro_") for n in names) == 8

    def test_no_phantom_rewarded_flow_rights(self, converted_case):
        """Every rewarded (uvalue > 0) FlowRight withdraws at a junction
        or is tied to a physical flow by a PAMPL constraint."""
        frs = converted_case["system"].get("flow_right_array", [])
        pampl = "".join(
            p.read_text(encoding="utf-8")
            for p in converted_case["output_dir"].glob("*.pampl")
        )

        def rewarded(fr):
            uv = fr.get("uvalue")
            if isinstance(uv, (int, float)):
                return uv > 0
            if isinstance(uv, list):
                flat = [
                    v for row in uv for v in (row if isinstance(row, list) else [row])
                ]
                return any(v > 0 for v in flat)
            return False

        phantoms = [
            fr["name"]
            for fr in frs
            if rewarded(fr)
            and "junction_a" not in fr
            and f"flow_right('{fr['name']}')" not in pampl
        ]
        assert not phantoms, f"phantom rewarded FlowRights: {phantoms}"

    def test_total_volume_rights(self, converted_case):
        """Total volume rights = Laja (4) + Maule (10).

        Maule has 6 of the 1947 agreement, 3 of the savings agreement and
        the La Invernada economias ledger (``invernada_vol_econ``), emitted
        by the default ``agreement`` model
        (``invernada_economy = upper_portion``).
        """
        vrs = converted_case["system"].get("volume_right_array", [])
        assert len(vrs) == 14, f"Expected 14 total volume rights, got {len(vrs)}"
        names = {vr["name"] for vr in vrs}
        assert "invernada_vol_econ" in names
        assert {
            "maule_vol_ahorro",
            "maule_vol_ahorro_pehuenche",
            "maule_vol_lmaule_1sep",
        } <= names


@pytest.mark.integration
@pytest.mark.skipif(
    not _has_plp_2_years(),
    reason=missing_case_reason(_PLP_2Y_REL),
)
class TestGtoptLpBuild:
    """Test that gtopt --lp-only succeeds on the converted case."""

    @pytest.fixture(scope="class")
    def lp_build_result(self, tmp_path_factory, gtopt_bin):
        """Run plp2gtopt (with default auto-expand) + gtopt --lp-only.

        Relies on the default ``--expand-water-rights`` / ``--expand-lng``
        behaviour: plp2gtopt runs the ``gtopt_expand`` Stage-2 transforms
        internally and merges their entities into the planning JSON, so
        the downstream ``gtopt --lp-only`` sees a single coherent system
        without any manual glue.
        """
        output_dir = tmp_path_factory.mktemp("plp2y_lp_build")

        # Step 1: Convert with plp2gtopt — auto-expand is on by default.
        conv_result = subprocess.run(
            [
                sys.executable,
                "-m",
                "plp2gtopt.main",
                str(_PLP_2Y),
                "-o",
                str(output_dir),
                "--first-scenario",
                "-t",
                "1y",
                "-F",
                "csv",
                "--expand-water-rights",
                "--use-kirchhoff",
                "--demand-fail-cost",
                "1000",
                "--scale-objective",
                "1000",
                "--no-check",
            ],
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        )
        assert conv_result.returncode == 0, f"plp2gtopt failed: {conv_result.stderr}"

        json_files = [find_planning_json(output_dir)]

        # Force constraint_mode=normal so user_constraint assembly is exercised.
        with open(json_files[0], encoding="utf-8") as f:
            planning = json.load(f)
        planning.setdefault("options", {})["constraint_mode"] = "normal"
        with open(json_files[0], "w", encoding="utf-8") as f:
            json.dump(planning, f)

        # Step 2: Run gtopt --lp-only (build LP but skip solve)
        gtopt_result = subprocess.run(
            [
                gtopt_bin,
                str(json_files[0]),
                "--lp-only",
            ],
            capture_output=True,
            text=True,
            timeout=300,
            cwd=str(output_dir),
            check=False,
        )
        # gtopt routes spdlog records to rotating files under
        # ``output/logs/gtopt_*.log`` rather than stdout/stderr in the
        # common configuration, so collect those files into
        # ``stdout`` for downstream assertions on log strings.  See
        # ``test_integration_case2y._gather_gtopt_logs`` for the
        # canonical helper — duplicated here to avoid a cross-test
        # import.
        log_chunks: list[str] = []
        for log_dir in (
            output_dir / "output" / "logs",
            output_dir / "logs",
            output_dir / "results" / "logs",
        ):
            if not log_dir.is_dir():
                continue
            for log_file in sorted(log_dir.glob("gtopt_*.log")):
                try:
                    log_chunks.append(
                        log_file.read_text(encoding="utf-8", errors="replace")
                    )
                except OSError:
                    continue
        gtopt_logs = "\n".join(log_chunks)
        return {
            "returncode": gtopt_result.returncode,
            "stdout": gtopt_result.stdout + gtopt_logs,
            "stderr": gtopt_result.stderr,
            "output_dir": output_dir,
            "json_file": json_files[0],
        }

    def test_gtopt_lp_build_succeeds(self, lp_build_result):
        """gtopt --lp-only exits with code 0.

        This path only builds the LP (it does not run the SDDP aperture
        pass), so it is not affected by the aperture-writer bug tracked in
        ``test_integration_case2y.test_plp_case_2y_aperture_cache_loading``.
        """
        assert lp_build_result["returncode"] == 0, (
            f"gtopt --lp-only failed (rc={lp_build_result['returncode']}):\n"
            f"stdout: {lp_build_result['stdout']}\n"
            f"stderr: {lp_build_result['stderr']}"
        )

    def test_rights_entities_logged(self, lp_build_result):
        """gtopt logs rights entity counts."""
        output = lp_build_result["stdout"] + lp_build_result["stderr"]
        assert (
            "User constraint" in output
            or "user_constraint" in output.lower()
            or "flow_right" in output.lower()
        ), "No rights entity logging found in gtopt output"

    def test_pampl_loaded(self, lp_build_result):
        """gtopt logs PAMPL file loading."""
        output = lp_build_result["stdout"] + lp_build_result["stderr"]
        assert "PAMPL" in output or "pampl" in output.lower(), (
            "No PAMPL loading message found in gtopt output"
        )

    def test_lp_build_message(self, lp_build_result):
        """gtopt logs the lp_only skip-solve message."""
        output = lp_build_result["stdout"] + lp_build_result["stderr"]
        assert "lp_only" in output.lower(), "No lp_only message found in gtopt output"


@pytest.mark.parametrize(
    ("change", "expected"),
    [
        (None, (["Rio"], 19.0)),
        ("lake", None),
        ("fork", None),
        ("no_capacity", None),
        ("loop", None),
    ],
)
def test_river_of_an_offtake(change, expected):
    """River and canal of an offtake: one way up, numeric capacities."""
    arcs = [
        {"name": "a", "junction_a": "R", "junction_b": "C", "fmax": 25.3},
        {"name": "b", "junction_a": "C", "junction_b": "Off", "fmax": 19},
    ]
    system = {
        "waterway_array": arcs,
        "flow_array": [{"name": "Rio", "junction": "R"}],
        "reservoir_array": [],
    }
    if change == "lake":
        system["reservoir_array"] = [{"name": "L", "junction": "C"}]
    elif change == "fork":
        arcs.append({"name": "c", "junction_a": "X", "junction_b": "C", "fmax": 1})
    elif change == "no_capacity":
        arcs[1]["fmax"] = "schedule"
    elif change == "loop":
        system["flow_array"] = []
        arcs.append({"name": "c", "junction_a": "Off", "junction_b": "R", "fmax": 1})
    writer = HydroMixin()
    writer.planning = {"system": system}
    cfg = {"districts": [{"name": "Off", "anchor_junction": "Off"}, {"name": "Z"}]}
    writer._inject_district_rivers(cfg)
    found = cfg["districts"][0]
    got = (found.get("river_flow_refs"), found.get("canal_fmax"))
    assert got == (expected or (None, None))
    assert "canal_fmax" not in cfg["districts"][1]


def test_stages_with_a_central_out():
    """One block with Pmax 0 marks its stage; no maintenance, no stage."""

    class _Mance:
        def get_mance_by_name(self, name):
            if name != "COLBUN":
                return None
            return {"block": [1, 2, 3, 4], "pmax": [474.0, 474.0, 0.0, 474.0]}

    class _Parser:
        parsed_data = {"mance_parser": _Mance()}

    writer = HydroMixin()
    writer.parser = _Parser()
    writer.planning = {
        "simulation": {
            "block_array": [{"uid": u} for u in (1, 2, 3, 4)],
            "stage_array": [
                {"first_block": 0, "count_block": 2},
                {"first_block": 2, "count_block": 2},
            ],
        }
    }
    assert writer._central_out_stages("COLBUN") == [2]
    assert not writer._central_out_stages("OTHER")


def test_sources_of_an_offtake():
    """Inflows above the node, lakes apart, and the plant that feeds it."""
    writer = HydroMixin()
    writer.planning = {
        "system": {
            "waterway_array": [
                {"name": "w1", "junction_a": "Up", "junction_b": "Off"},
                {"name": "w2", "junction_a": "Lake", "junction_b": "Off"},
                {"name": "w3", "junction_a": "Tail", "junction_b": "Low"},
                {"name": "back", "junction_a": "Off", "junction_b": "Up"},
            ],
            "turbine_array": [
                {"name": "COLBUN", "junction_a": "Lake", "junction_b": "Tail"},
                {"name": "sink", "junction_a": "Low"},
            ],
            "flow_array": [
                {"name": "River", "junction": "Up"},
                {"name": "LakeFlow", "junction": "Lake"},
            ],
            "reservoir_array": [{"name": "Lake", "junction": "Lake"}],
        }
    }
    cfg = {"districts": [{"name": "Off"}, {"name": "Low"}, {"name": "Dry"}]}
    writer._inject_district_sources(cfg, "COLBUN")
    off, low, dry = cfg["districts"]
    assert off["upstream_flow_refs"] == ["River"]
    assert "fed_by_colbun" not in off
    assert low["fed_by_colbun"] is True
    assert "upstream_flow_refs" not in low
    assert dry == {"name": "Dry"}


class _Named:
    """Parser stand-in: one entry by name."""

    def __init__(self, **entries):
        self._entries = entries

    def _get(self, name):
        return self._entries.get(name)

    get_central_by_name = get_mance_by_name = get_flow_by_name = _get


def _two_stages(**system):
    writer = HydroMixin()
    writer.planning = {
        "system": system,
        "simulation": {
            "block_array": [{"uid": u, "duration": 500.0} for u in (1, 2, 3, 4)],
            "stage_array": [
                {"first_block": 0, "count_block": 2},
                {"first_block": 2, "count_block": -1},
            ],
        },
    }
    return writer


def test_flow_capacity_by_stage():
    """Pmax / Rendi, with the smallest Pmax of each stage."""
    writer = _two_stages(turbine_array=[{"name": "T", "production_factor": 4.0}])

    class _Parser:
        parsed_data = {
            "central_parser": _Named(T={"pmax": 400.0}),
            "mance_parser": _Named(T={"block": [2], "pmax": [200.0]}),
        }

    writer.parser = _Parser()
    assert writer._central_flow_caps("T") == [50.0, 100.0]
    assert not writer._central_flow_caps("OTHER")
    _Parser.parsed_data["mance_parser"] = None
    assert writer._central_flow_caps("T") == [100.0, 100.0]


@pytest.mark.parametrize("in_a_file", [False, True])
def test_volume_the_later_minimums_need(tmp_path, in_a_file):
    """Backwards: the next minimum plus what seeps, less the inflow."""
    lake = {"uid": 7, "name": "L", "junction": "L", "emin": 100.0}
    if in_a_file:
        lake["emin"] = "emin"
        (tmp_path / "Reservoir").mkdir()
        pd.DataFrame(
            {"block": [1, 2, 3, 4], "uid": 7, "value": [50.0, 50.0, 100.0, 100.0]}
        ).to_parquet(tmp_path / "Reservoir" / "emin.parquet")
    writer = _two_stages(
        reservoir_array=[lake], flow_array=[{"name": "F", "junction": "L"}]
    )
    flows = np.array([[1.0, 9.0]] * 2 + [[2.0, 12.0]] * 2)

    class _Parser:
        parsed_data = {"aflce_parser": _Named(L={"block": [1, 2, 3, 4], "flow": flows})}

    writer.parser = _Parser()
    cfg = {"filtration_segments": [{"volume": 0.0, "slope": 0.0, "constant": 10.0}]}
    writer._inject_lake_floor(cfg, "L", tmp_path)
    assert cfg["inflow_ref_laja"] == "F"
    # second stage: 10 - 2 m3/s in 1000 h in the driest hydrology
    assert cfg["laja_floor_stages"] == pytest.approx([100.0 + 8.0 * 3.6, 100.0])
    # no lake, or a floor that is not a number: nothing is added
    for name, floor in (("OTHER", 1.0), ("L", [1.0])):
        lake["emin"] = floor
        empty = {}
        writer._inject_lake_floor(empty, name, tmp_path)
        assert "laja_floor_stages" not in empty
