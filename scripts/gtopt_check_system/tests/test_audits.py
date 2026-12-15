# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The lines / units / location audits on the synthetic system."""

from __future__ import annotations

import pytest

from gtopt_check_system._case import CaseGenerator
from gtopt_check_system._cne import CneIndex, cne_keys, read_cne
from gtopt_check_system._geo import read_centrals, read_substations
from gtopt_check_system._names import CentralMatcher, fuel_class
from gtopt_check_system._reference import (
    RefBess,
    anchor_bars,
    read_anchor_table,
    read_turbines,
)
from gtopt_check_system._results import merge_congestion, merge_energy, read_run
from gtopt_check_system.lines import (
    LineOptions,
    _series_comp,
    audit_lines,
    calibrate,
    line_corrections,
    pattern_flags,
)
from gtopt_check_system.location import (
    Geo,
    LocationAudit,
    read_verified,
    relocation_table,
)
from gtopt_check_system.units import (
    UnitOptions,
    audit_units,
    aux_summary,
    group_pmax,
    unit_tokens,
    unit_corrections,
)


def _by(rows, key="element"):
    return {r[key]: r for r in rows}


def test_reference(ref, inputs):
    assert len(ref.buses) == 6 and len(ref.branches) == 4  # one out of service
    assert ref.centrals["HE ALFA"].pmax == 100.0
    assert ref.centrals["TER GAMMA"].pnet == 190.0
    assert ref.bess[0].p_mw == 10.0 and ref.bess[0].e_mwh == 40.0
    assert ref.bess[0].eff_charge == 0.95 and ref.bess[0].eff_discharge is None
    assert ref.series_caps[0][:3] == ("beta", 220.0, 20.0)
    assert "6 buses" in ref.describe()
    assert read_turbines(ref, inputs["turbines"]) == 3
    assert ref.turbines["HE ALFA"] == (100.0, 50.0)
    anchor_bars(ref, ["Alfa220", "Omega220", "Beta220", "Beta220_aux"],
                [{"bar": "Omega220", "bus_names": "DELTA 220", "note": "n"},
                 {"bar": "Beta220", "bus_names": "", "note": "none"},
                 {"bar": "Other", "bus_names": "X", "note": ""}])  # fmt: skip
    assert ref.anchors["Omega220"] == {5}
    assert ref.anchor_note["Beta220"].startswith("no Infotécnica counterpart")
    assert read_anchor_table()  # the packaged table parses
    p = inputs["network"] / "anchors.csv"
    p.write_text("# comment\nbar,bus_names,note\nA,B,C\n", encoding="utf-8")
    assert read_anchor_table(p) == [{"bar": "A", "bus_names": "B", "note": "C"}]


def test_reference_cache_unusable(inputs, monkeypatch):
    import infotec2gtopt._fetch as fetch_mod  # pylint: disable=import-outside-toplevel

    from gtopt_check_system._reference import load_reference

    def boom(client, lists):
        raise OSError("offline")

    monkeypatch.setattr(fetch_mod, "fetch", boom)
    ref = load_reference(inputs["network"], inputs["network"] / "nocache")
    assert not ref.bess and ref.centrals["TER GAMMA"].pnet is None


def test_lines(case, peer, ref):
    ref.series_caps.clear()
    rows = audit_lines(
        case, ref, LineOptions(), peer, {"Beta220->Gamma220": (0.5, "r=0.5")}
    )
    by = _by(rows, "line")
    ab = by["Alfa220->Beta220"]
    assert ab["class"] == "OK" and ab["verdict"] == ""
    bg = by["Beta220->Gamma220"]
    assert bg["class"] == "DIFF_X" and "FACTOR_3" in bg["flags"]
    assert bg["verdict"] == "case_wrong" and bg["confidence"] == "high"
    # series capacitor at BETA 220: the reactance verdict is not evidence
    assert "SERIES_COMPENSATION" not in bg["flags"]
    assert bg["congestion_share"] == 0.5
    gd = by["Gamma220->Delta220"]
    assert gd["class"] == "DIFF_CAP" and gd["verdict"] == "case_wrong"
    assert by["Alfa220->Alfa066"]["ref_kind"] == "transformer"
    assert by["Gamma220->Omega220"]["class"] == "NO_MATCH"
    assert by["Alfa220->Gamma220"]["flags"] == "TOPOLOGY_DIFF"
    assert by["Delta220->Eps220"]["flags"] == "REFERENCE_ISLAND"
    assert "same reference bus" in by["Alfa220_BP2->Alfa220"]["notes"]
    corr = line_corrections(rows, case)
    fields = {(c["element"], c["field"]): c for c in corr}
    assert fields[("Beta220->Gamma220", "reactance")]["to_value"] == pytest.approx(96.8)
    assert fields[("Gamma220->Delta220", "tmax_ab")]["to_value"] == pytest.approx(150.0)
    assert all(c["source_format"] == "plp" for c in corr)
    assert calibrate(rows, "err_x") is not None
    assert calibrate([], "err_x") is None


def test_lines_without_peer(case, ref):
    by = _by(audit_lines(case, ref), "line")
    assert by["Beta220->Gamma220"]["verdict"] == "unresolved"


def test_line_flags_and_series_comp():
    assert not pattern_flags(None, 220.0, 10.0)
    assert pattern_flags(3.0, None, None) == ["FACTOR_3"]
    assert "FACTOR_SQRT3" in pattern_flags(1 / 3**0.5, None, None)
    assert pattern_flags(220.0**2 / 110.0**2, 220.0, None) == ["KV_BASE(220/110)"]
    assert pattern_flags(1 / 50.0, None, 50.0) == ["PER_KM_WITHOUT_LENGTH"]
    row = {
        "flags": "",
        "notes": "",
        "class": "DIFF_X;DIFF_R",
        "verdict": "case_wrong",
        "confidence": "high",
        "verdict_fields": "reactance:case_wrong;resistance:infotecnica_suspect",
    }
    _series_comp(row, ["CS 1"])
    assert row["verdict"] == "infotecnica_suspect" and row["confidence"] == ""
    assert row["verdict_fields"].startswith("reactance:unresolved")
    row = {"flags": "X", "notes": "n", "class": "OK"}
    _series_comp(row, ["CS 1"])
    assert row["flags"] == "X;SERIES_COMPENSATION"


def test_line_series_comp_and_lossless(case, ref):
    ref.series_caps.append(("gamma", None, None, "CS GAMMA"))
    for ln in case.lines:
        if ln.name == "Gamma220->Delta220":
            ln.tmax_normal_ab, ln.soft_cap = 150.0, True
        if ln.name == "Alfa220->Beta220":
            ln.r_pu, ln.use_losses = 0.0, True
            ln.tmax_ab = 100.0
    by = _by(audit_lines(case, ref), "line")
    assert "SERIES_COMPENSATION" in by["Beta220->Gamma220"]["flags"]
    assert by["Beta220->Gamma220"]["verdict"] == "unresolved"
    assert "SOFT_CAP" in by["Gamma220->Delta220"]["flags"]
    flags = by["Alfa220->Beta220"]["flags"]
    assert "R0_LOSSY" in flags and "ASYMMETRIC_RATING" in flags


def test_units(case, peer, ref, inputs):
    read_turbines(ref, inputs["turbines"])
    cne = CneIndex(read_cne(inputs["cne"]))
    rows = audit_units(case, ref, UnitOptions(), peer, cne, {"TER_GAMMA": 0.4})
    gens = _by([r for r in rows if r["element_class"] == "Generator"])
    assert gens["ALFA_U1"]["class"] == "OK" and gens["ALFA_U1"]["group_pmax"] == 100.0
    assert gens["ALFA_U2"]["class"] == "GROUPED"
    ter = gens["TER_GAMMA"]
    assert ter["class"] == "DIFF_PMAX" and ter["verdict"] == "case_wrong"
    assert ter["confidence"] == "high" and ter["group_energy_share"] == 0.4
    assert gens["RIO"]["class"] == "DIFF_PF"
    assert gens["RIO"]["verdict"] == "case_wrong"  # peer PF agrees with Infotécnica
    assert gens["MISTERIO"]["class"] == "NO_MATCH"
    mot = gens["MOTORES"]
    assert "INFOTEC_PER_MACHINE_VALUE" in mot["flags"]
    assert mot["verdict"] == "infotecnica_suspect" and mot["ref_pmax_grouped"] == 20.0
    assert "CNE project Parque Nuevo" in gens["NUEVO_FV"]["notes"]
    assert "TER_GAMMA_LOAD" not in gens
    bats = _by([r for r in rows if r["element_class"] == "Battery"])
    assert bats["BAT_BETA"]["class"] == "OK" and bats["BAT_BETA"]["ref_p_mw"] == 10.0
    assert bats["BAT_NUEVO_FV"]["match_method"] == "CNE BESS table"
    missing = {r["element"] for r in rows if r["element_class"] == "InfotecnicaCentral"}
    assert missing == {"PE VIENTO", "PMGD PFV LEJOS"}
    corr = unit_corrections(rows, case)
    by_f = {(c["element"], c["field"]): c for c in corr}
    assert by_f[("TER_GAMMA", "pmax")]["to_value"] == 200.0
    assert by_f[("RIO", "production_factor")]["to_value"] == 2.0


def test_units_pmin_battery_cases(case, ref):
    ref.bess.append(
        RefBess("CA S/E DELTA F1", "S/E DELTA", 5, 50.0, 1000.0, None, None, 9)
    )
    for g in case.generators:
        if g.name == "TER_GAMMA":
            g.pmax, g.capacity, g.commitment_pmin = 200.0, 200.0, 250.0
        if g.name == "ALFA_U1":
            g.pmin = 40.0
        if g.name == "SOL_FV":
            g.capacity = 50.0
    case.batteries[1].name = "BAT_DELTA"
    rows = audit_units(case, ref)
    gens = _by(rows)
    assert "PMIN_GT_PMAX" in gens["TER_GAMMA"]["flags"]
    assert gens["ALFA_U1"]["class"] == "DIFF_PMIN"
    assert "NAMEPLATE_UNDER_NET" in gens["SOL_FV"]["flags"]
    dl = gens["BAT_DELTA"]
    # Infotécnica E/P = 20 h fails plausibility, the case 4 h does not
    assert dl["class"] == "DIFF_BAT" and dl["verdict"] == "infotecnica_suspect"
    corr = unit_corrections(rows, case)
    assert any(c["field"] == "pmin" for c in corr)


def test_units_pmin_missing_and_derated(case, ref):
    for g in case.generators:
        if g.name == "TER_GAMMA":
            g.pmax, g.capacity, g.commitment_pmin, g.pmin = 150.0, None, None, None
        if g.name == "ALFA_U1":
            g.commitment_pmin = 0.0
    gens = _by(audit_units(case, ref))
    assert "PMIN_MISSING" in gens["TER_GAMMA"]["flags"]
    assert "DERATED" in gens["TER_GAMMA"]["flags"]


def test_group_pmax():
    g = [CaseGenerator(1, "X_U1", "b", "t", 10.0, 10.0, 0, 10.0),
         CaseGenerator(2, "X_U1_GNL", "b", "t", 12.0, 12.0, 0, None),
         CaseGenerator(3, "X_U2", "b", "t", 5.0, 5.0, 0, None),
         CaseGenerator(4, "X_U3", "b", "t", None, None, 0, None)]  # fmt: skip
    assert group_pmax(g) == 17.0
    assert group_pmax(g, "capacity") == 10.0
    assert group_pmax(g[3:]) is None
    cc = [CaseGenerator(1, "K-TG1_DIE", "b", "t", 150.0, 0, 0, None),
          CaseGenerator(2, "K-TG1+TG2+TV_GN_A", "b", "t", 460.0, 0, 0, None),
          CaseGenerator(3, "K-FA_GN_A", "b", "t", 300.0, 0, 0, None)]  # fmt: skip
    assert group_pmax(cc) == 460.0  # configurations of one plant
    blocks = [CaseGenerator(1, "ATA-TG1A+TG1B+TV1C", "b", "t", 370.0, 0, 0, None),
              CaseGenerator(2, "ATA-TG2A+TG2B+TV2C", "b", "t", 360.0, 0, 0, None)]  # fmt: skip
    assert group_pmax(blocks) == 730.0  # two combined-cycle blocks
    assert unit_tokens("ATA-TG1A+TG1B+TV1C_GN") == {"TG1A", "TG1B", "TV1C"}
    assert unit_tokens("ANGAMOS_2") == {"2"} and unit_tokens("ESPINOS_BL1") == {"BL1"}


def test_matcher_ties(ref):
    from gtopt_check_system._reference import RefCentral, RefUnit

    for name, pmax in (("PFV DOBLE", 10.0), ("PMGD PFV DOBLE", 3.0)):
        u = RefUnit(99, name, name, 3, "solar", pmax, 0.0, None)
        ref.centrals[name] = RefCentral(name, [u])
    m = CentralMatcher(ref)
    assert m.match("PMGD_DOBLE_FV", "solar", None)[0] == ["PMGD PFV DOBLE"]
    cs, meth, conf = m.match("DOBLE_FV", "solar", 9.5)
    assert cs == ["PFV DOBLE"] and conf == "low" and "Pmax" in meth
    assert m.match("DOBLE_FV", "solar", 6.0)[2] == "ambiguous"
    assert m.match("DOBLE_FV", "solar", None)[2] == "ambiguous"
    assert m.match("NADA", "solar", None) == ([], "", "")
    assert m.tech_of("HE ALFA") == "hydro"


def test_cne(inputs):
    projects = read_cne(inputs["cne"])
    assert {p.sheet for p in projects} == {"PMGD", "P.Generación", "BESS"}
    chico = next(p for p in projects if p.sheet == "PMGD")
    assert chico.mw_net == 2.5 and chico.mw_installed == 3.0
    idx = CneIndex(projects)
    assert idx.lookup(["NUEVO"], battery=True).project == "BESS Nuevo"
    assert idx.lookup(["NUEVO"], battery=False).project == "Parque Nuevo"
    assert idx.lookup(["AB"], battery=False) is None
    assert cne_keys("PMGD Chico Solar II")[0] == "CHICO 2"


def test_results(inputs, case):
    stats = read_run(inputs["results"], label="r1")
    assert stats.congestion["Beta220->Gamma220"] == 0.5
    assert stats.energy["ALFA_U1"] == pytest.approx(1 / 3)
    (inputs["results"] / "planning.json").unlink()
    s2 = read_run(inputs["results"], {"system": {}})
    assert s2.label == "res" and "2" in s2.congestion
    cong = merge_congestion([stats, s2])
    assert (
        cong["Beta220->Gamma220"][0] == 0.5
        and "r1=0.500" in cong["Beta220->Gamma220"][1]
    )
    assert merge_energy([stats, s2])["ALFA_U1"] == pytest.approx(1 / 3)
    assert not read_run(inputs["results"] / "none").energy
    assert case.name


def test_location(case, peer, ref, inputs):
    geo = Geo(read_substations(inputs["substations"]), read_centrals(inputs["centrals"]),
              read_verified(inputs["verified"]))  # fmt: skip
    cne = CneIndex(read_cne(inputs["cne"]))
    audit = LocationAudit(case, ref, geo, cne, peer, {"Alfa220->Gamma220": (0.3, "")})
    rows = audit.run()
    by = _by(rows)
    sol = by["SOL_FV"]
    assert sol["class"] == "WRONG_AREA" and sol["expected_bar"] == "Gamma220"
    assert sol["verdict"] == "case_wrong" and sol["confidence"] == "high"
    assert "binds 30%" in sol["corridor"]
    assert by["RIO"]["class"] == "NOT_DETERMINED" and "CONFLICT" in by["RIO"]["notes"]
    assert by["NUEVO_FV"]["status"] == "future"
    assert by["NUEVO_FV"]["match_method"].startswith("CNE")
    assert by["BAT_NUEVO_FV"]["match_method"] == "verified connection table"
    assert by["BAT_BETA"]["class"] == "OK"
    assert by["MISTERIO"]["match_method"] == "NOT MATCHED"
    reloc = relocation_table(rows, case)
    assert [(r["central"], r["to_bar"]) for r in reloc][0] == ("SOL_FV", "Gamma220")
    # helpers
    assert audit.net.resolve_se("no substation here")[0] == []
    assert audit.net.resolve_se("S/E Nowhere 220 kV")[0] == []
    assert audit.corridor("Alfa220", "Nowhere") == (None, "", 0.0)


def test_location_without_inputs(case, ref):
    rows = LocationAudit(case, ref).run()
    by = _by(rows)
    # no coordinates: the electrical class stands, no distance flag
    assert by["SOL_FV"]["class"] == "WRONG_AREA"
    assert by["SOL_FV"]["dist_flag"] == "NOT_DETERMINED"
    assert by["SOL_FV"]["verdict"] == "unresolved"
    # BAT_NUEVO_FV co-located with NUEVO_FV (no match): not determined
    assert by["BAT_NUEVO_FV"]["class"] == "NOT_DETERMINED"


def test_location_cne_backing(case, ref, inputs):
    """A CNE point of connection that agrees with the case bar backs it."""
    cne = CneIndex(read_cne(inputs["cne"]))
    for g in case.generators:
        if g.name == "SOL_FV":
            g.name = "NUEVO_FV_2"
    for g in case.generators:
        if g.name == "NUEVO_FV":
            g.pmax_first = 40.0  # operating: located by Infotécnica (none) then CNE
    rows = LocationAudit(case, ref, Geo(), cne).run()
    assert _by(rows)["NUEVO_FV"]["class"] == "WRONG_AREA"


@pytest.mark.parametrize(
    ("pmax", "lossfactor", "klass", "flag", "definition"),
    [
        (200.0, None, "DIFF_AUX", "AUX_NOT_DEDUCTED", "gross"),
        (190.0, 0.05, "DIFF_AUX", "AUX_DOUBLE_COUNTED", "net_twice"),
        (190.0, None, "OK", "", "net"),
        (200.0, 0.05, "OK", "", "net"),
        (180.5, None, "OK", "", "below_net"),
        (200.0, 0.025, "OK", "", "neither"),
    ],
)
def test_units_aux(case, ref, pmax, lossfactor, klass, flag, definition):
    """TER GAMMA: Infotécnica gross 200 MW, net 190 MW (5 % station service)."""
    for g in case.generators:
        if g.name == "TER_GAMMA":
            g.pmax, g.capacity, g.lossfactor = pmax, pmax, lossfactor
            g.commitment_pmin = g.pmin = None
    rows = audit_units(case, ref)
    ter = _by(rows)["TER_GAMMA"]
    assert ter["class"] == klass and ter["case_definition"] == definition
    assert flag in ter["flags"]
    assert ter["ref_aux_share"] == pytest.approx(0.05)
    md = "\n".join(aux_summary(rows))
    assert "| other | 1 | 5.0 %" in md


def test_fuel_class_and_empty_summary():
    assert fuel_class("thermal:carbon") == "coal" and fuel_class("gas") == "gas"
    assert (
        fuel_class("thermal:diesel") == "diesel" and fuel_class("biomass") == "biomass"
    )
    assert fuel_class("renewable:solar") == "solar" and fuel_class("thermal") == "other"
    assert fuel_class("", "X") == "?"
    assert not aux_summary([{"ref_aux_share": ""}])


def test_units_over_gross_is_implausible(case, ref):
    """Above the gross with no explanation: DIFF_PMAX, case implausible."""
    for g in case.generators:
        if g.name == "TER_GAMMA":
            g.pmax, g.capacity, g.lossfactor = 215.0, 215.0, None
    ter = _by(audit_units(case, ref))["TER_GAMMA"]
    assert ter["class"].startswith("DIFF_PMAX")
    assert "PMAX_OVER_NOMINAL" in ter["flags"]
    assert ter["verdict"] == "case_wrong"


def test_units_net_implausible(case, ref):
    """A 'net' far below the gross is not station service: ignored."""
    rc = next(c for c in ref.centrals.values() if c.pnet == pytest.approx(190.0))
    for u in rc.units:
        u.pnet = u.pnet * 0.2
    ter = _by(audit_units(case, ref))["TER_GAMMA"]
    assert "INFOTEC_NET_IMPLAUSIBLE" in ter["flags"]
    assert ter["ref_pmax_net"] == "" and float(ter["ref_pmax_net_raw"]) < 100
