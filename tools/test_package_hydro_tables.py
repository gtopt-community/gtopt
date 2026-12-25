# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The packaged plp2gtopt hydro tables stay in sync with the analysis."""

from __future__ import annotations

import csv
import io
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position,wrong-import-order
import package_hydro_tables as pht


def _text(path: Path) -> str:
    """Text of a packaged table (``x.csv`` or its committed ``x.csv.zst``)."""
    text = pht.packaged_text(path)
    assert text is not None, path
    return text


REPO = Path(__file__).resolve().parents[1]
needs_analysis = pytest.mark.skipif(
    not (REPO / "docs/analysis/hydro_travel_time").is_dir(),
    reason="the analysis tables are not in the public repository",
)


@needs_analysis
def test_packaged_tables_in_sync() -> None:
    """Re-run ``python tools/package_hydro_tables.py`` when this fails."""
    for name, text in pht.build_all().items():
        packaged = pht.packaged_text(pht.ROOT / name)
        assert packaged == text, f"{name} is stale"


@needs_analysis
def test_check_mode(tmp_path: Path) -> None:
    assert pht.main(["--check"]) == 0
    assert pht.main(["--check", "--root", str(tmp_path)]) == 1
    assert pht.main(["--root", str(tmp_path)]) == 0
    assert pht.main(["--check", "--root", str(tmp_path)]) == 0


def test_build_regulation_ponds_filters() -> None:
    rows = [
        {
            "plant": "A",
            "pond_volume_m3": "150000",
            "plp_type": "serie",
            "proposed_model": "cyclic weekly",
            "source": "s",
        },
        {"plant": "R", "pond_volume_m3": "9e8", "plp_type": "reservoir (vmin/vmax)"},
        {"plant": "F", "pond_volume_m3": "24", "flag": "implausible volume"},
        {"plant": "Z", "pond_volume_m3": ""},
        {
            "plant": "B",
            "pond_volume_m3": "1000",
            "vmin_m3": "100",
            "pond_energy_mwh": "5",
            "real_production_factor": "2.5",
        },
        {"plant": "C", "pond_volume_m3": "1000"},
        {"plant": "N", "pond_volume_m3": "", "class": "b1_evidence"},
        {"plant": "Q", "real_production_factor": "3.3", "class": "assumed_4h"},
        {"plant": "U", "usable_volume_m3": "2e6"},
    ]
    out = {r["plant"]: r for r in pht.build_regulation_ponds(rows, {"C": 1.5})}
    assert set(out) == {"A", "B", "C", "N", "Q", "U"}
    assert out["N"]["regulation_class"] == "b1_evidence"
    assert out["N"]["regulation_volume_hm3"] == ""
    assert out["Q"]["regulation_class"] == "assumed"
    assert out["U"]["usable_volume_hm3"] == "2"
    assert out["A"]["regulation_class"] == "documented"
    assert out["A"]["regulation_volume_hm3"] == "0.15"
    assert out["A"]["regulation_cycle"] == "weekly"
    assert out["B"]["regulation_vmin_hm3"] == "0.0001"
    assert out["B"]["regulation_energy_mwh"] == "5"
    assert out["B"]["real_production_factor"] == "2.5"
    assert out["C"]["real_production_factor"] == "1.5"


def test_build_topology_override_rows() -> None:
    rows = [
        {
            "plant": "U",
            "verdict": "missing series / double-count risk",
            "proposed_fix": "override: U turbined+spill -> D-2; subtract the U inflow",
        },
        {
            "plant": "L",
            "verdict": "missing series",
            "proposed_fix": "override: L turbined+spill -> P",
        },
        {
            "plant": "M",
            "verdict": "missing series",
            "proposed_fix": "override: route C1 turbined flow (today -> C2 drain) "
            "into M, M turbined+spill -> drain",
        },
        {"plant": "V", "verdict": "check (adjacent)", "proposed_fix": "review"},
        {"plant": "W", "verdict": "unverified (no path)", "plp_turbined_to": "X"},
        {"plant": "OK", "verdict": "OK", "proposed_fix": ""},
    ]
    out = pht.build_topology_override(rows)
    assert [(r["kind"], r["plant"]) for r in out] == [
        ("series", "U"),
        ("series", "L"),
        ("insert", "M"),
        ("review", "V"),
        ("review", "W"),
    ]
    assert out[0]["downstream"] == "D-2" and out[0]["subtract_inflow"] == "true"
    assert out[1]["subtract_inflow"] == "false"
    assert (out[2]["canal_from"], out[2]["canal_to"]) == ("C1", "C2")
    assert out[4]["apply"] == "false" and out[4]["downstream"] == "X"


def test_final_rows_win_and_dead_storage() -> None:
    """Owner table: volumes/classes win; an inventory vmin >= the volume is
    dead storage (noted, never a vmin); production factors from real_pf."""
    inventory = [
        {
            "plant": "M",
            "plp_type": "serie",
            "pond_volume_m3": "13e6",
            "vmin_m3": "42e6",
            "real_production_factor": "0.3",
        },
        {"plant": "D", "plp_type": "serie", "pond_volume_m3": "1e6", "vmin_m3": "5e6"},
        {"plant": "P", "plp_type": "pasada", "pond_volume_m3": "456000"},
        {"plant": "K", "plp_type": "serie", "pond_volume_m3": "1000"},
    ]
    final = [
        {
            "plant": "M",
            "class": "documented",
            "regulation_source": "memoria",
            "usable_volume_m3": "13000000",
            "pf_mw_per_m3s": "0.339",
            "mwh_cascade": "1969",
            "source_url": "u",
        },
        {"plant": "P", "class": "documented", "usable_volume_m3": "340000"},
        {
            "plant": "S",
            "class": "documented",
            "usable_volume_m3": "0",
            "regulation_source": "shares P pond",
        },
        {"plant": "A", "class": "assumed_4h", "usable_volume_m3": "936000"},
        {"plant": "C", "class": "assumed_4h_conditional", "note": "doubtful"},
        {"plant": "B", "class": "b1_evidence"},
        {"plant": "N", "class": "no_pond"},
        {"plant": "L", "class": "already_modelled"},
    ]
    out = {
        r["plant"]: r
        for r in pht.build_regulation_ponds(inventory, {"M": 0.3393}, final)
    }
    assert set(out) == {"M", "D", "P", "K", "S", "A", "C", "B", "N"}
    assert out["M"]["regulation_volume_hm3"] == "13"
    assert out["M"]["regulation_vmin_hm3"] == ""
    assert out["M"]["real_production_factor"] == "0.3393"
    assert out["M"]["regulation_energy_mwh"] == "1969"
    assert out["M"]["regulation_note"].startswith("memoria; dead storage 42 hm3")
    assert out["D"]["regulation_vmin_hm3"] == ""
    assert "dead storage 5 hm3" in out["D"]["regulation_note"]
    assert out["P"]["regulation_volume_hm3"] == "0.34"
    assert out["S"]["regulation_class"] == "no_pond"
    assert out["S"]["regulation_volume_hm3"] == ""
    assert out["S"]["regulation_note"] == "shares P pond"
    assert out["A"]["regulation_class"] == "assumed"
    assert out["A"]["regulation_volume_hm3"] == ""
    assert out["C"]["regulation_note"] == "conditional: doubtful"
    assert out["B"]["regulation_class"] == "b1_evidence"
    assert out["N"]["regulation_class"] == "no_pond"


def test_build_ror_equivalence() -> None:
    ponds = [
        {
            "plant": "M",
            "regulation_volume_hm3": "13",
            "regulation_vmin_hm3": "",
            "real_production_factor": "0.3393",
            "regulation_class": "documented",
            "regulation_note": "memoria",
            "source": "u",
        },
        {  # 1000 m3 x 1 MW/(m3/s) = 0.28 MWh < 0.5
            "plant": "K",
            "regulation_volume_hm3": "0.001",
            "regulation_vmin_hm3": "",
            "real_production_factor": "1",
            "regulation_class": "documented",
            "regulation_note": "",
            "source": "",
        },
        {
            "plant": "A",
            "regulation_volume_hm3": "",
            "regulation_vmin_hm3": "",
            "real_production_factor": "1",
            "regulation_class": "assumed",
            "regulation_note": "",
            "source": "",
        },
        {
            "plant": "X",
            "regulation_volume_hm3": "0.1",
            "regulation_vmin_hm3": "0.01",
            "real_production_factor": "",
            "regulation_class": "documented",
            "regulation_note": "",
            "source": "",
        },
    ]
    plants = {"M": {"plp_type": "serie", "plp_pmax_mw": "90", "source": "ficha"}}
    out = pht.build_ror_equivalence(ponds, plants)
    assert [r["name"] for r in out] == ["M"]
    row = out[0]
    assert row["vmax_hm3"] == "13"
    assert row["production_factor"] == "0.3393"
    assert row["pmax_mw"] == "90"
    assert row["enabled"] == "true"
    assert "1225.2 MWh" in row["description"]
    assert row["description"].endswith("pond: u; pf: ficha")


def test_canal_fed_plants_get_no_pond() -> None:
    """Owner rule: a canal-fed plant (topology-override insert row) has no
    pond and no default hours, whatever the other tables say."""
    override = pht.build_topology_override(
        [
            {
                "plant": "M",
                "verdict": "missing series",
                "proposed_fix": "route BX turbined flow (today -> RX drain) into M",
            }
        ]
    )
    canal = pht.canal_fed_plants(override)
    assert canal == {"M": "BX -> RX"}
    inventory = [{"plant": "M", "plp_type": "pasada", "pond_volume_m3": "5e5"}]
    final = [{"plant": "L", "class": "assumed_4h"}]
    out = {
        r["plant"]: r
        for r in pht.build_regulation_ponds(
            inventory, {"L": 0.8}, final, {**canal, "L": "BY -> RY"}
        )
    }
    for plant in ("M", "L"):
        assert out[plant]["regulation_class"] == "no_pond"
        assert out[plant]["regulation_volume_hm3"] == ""
        assert out[plant]["regulation_note"].startswith("canal-fed (")
    assert out["L"]["real_production_factor"] == "0.8"
    lone = pht.build_regulation_ponds([], {}, None, {"Z": "a -> b"})
    assert lone[0]["plant"] == "Z" and lone[0]["regulation_class"] == "no_pond"


def test_measured_corrections_in_packaged_tables() -> None:
    """Validation (CEN 15-min meters): ponds, travel times, topology and the
    LIRCAY own-inflow decision are in the packaged tables."""
    root = pht.ROOT / pht.PACKAGE_REL
    with io.StringIO(_text(root / "regulation_ponds.csv")) as fh:
        ponds = {r["plant"]: r for r in csv.DictReader(fh)}
    assert ponds["LAS_LAJAS"]["regulation_volume_hm3"] == "0.3"
    assert ponds["ALFALFAL"]["regulation_volume_hm3"] == "0.25"
    assert ponds["PEUCHEN"]["regulation_volume_hm3"] == "0.456"
    assert ponds["MAMPIL"]["regulation_class"] == "no_pond"
    assert ponds["MACHICURA"]["regulation_volume_hm3"] == "13"
    assert "5.24 km2" in ponds["MACHICURA"]["regulation_note"]
    assert ponds["ANTUCO"]["regulation_volume_hm3"] == "1"
    for plant in ("LAS_LAJAS", "ALFALFAL", "PEUCHEN"):
        assert ponds[plant]["regulation_class"] == "documented"
        assert "Plabacom" in ponds[plant]["source"]
    with io.StringIO(_text(root / "water_travel_times.csv")) as fh:
        travel = {(r["element"], r["link"]): r for r in csv.DictReader(fh)}
    for key, row in travel.items():
        if row["tau_source"] == "measured" and row["travel_time_h"]:
            assert row["confidence"] == "measured", key
            assert "measured" in row["source"], key
    with io.StringIO(_text(root / "topology_override.csv")) as fh:
        topo = list(csv.DictReader(fh))
    series = {(r["plant"], r["downstream"]) for r in topo if r["kind"] == "series"}
    assert ("ALFALFAL", "LAS_LAJAS") in series
    assert ("ALFALFAL", "MAITENES") not in series
    alf = next(r for r in topo if r["plant"] == "ALFALFAL")
    assert "UA-1302-810095" in alf["note"]
    inserts = {r["plant"]: r["own_inflow"] for r in topo if r["kind"] == "insert"}
    assert inserts == {"MARIPOSAS": "zero", "LIRCAY": "monthly_ratio"}


def test_apply_measured_ponds_new_and_confirmed() -> None:
    ponds = [
        {
            **dict.fromkeys(pht.POND_COLUMNS, ""),
            "plant": "MACHICURA",
            "regulation_volume_hm3": "13",
            "regulation_note": "memoria",
        },
        {
            **dict.fromkeys(pht.POND_COLUMNS, ""),
            "plant": "PEUCHEN",
            "regulation_volume_hm3": "0.34",
            "regulation_note": "IBENER",
            "real_production_factor": "2",
        },
    ]
    out = {
        r["plant"]: r
        for r in pht.apply_own_energy(
            pht.apply_measured_ponds(ponds, {"LAS_LAJAS": 4.2})
        )
    }
    assert out["MACHICURA"]["regulation_note"].startswith("memoria; confirmed")
    assert out["PEUCHEN"]["regulation_volume_hm3"] == "0.456"
    assert not out["PEUCHEN"]["regulation_note"].startswith("IBENER")
    assert out["PEUCHEN"]["regulation_energy_mwh"] == "253.333"
    assert out["LAS_LAJAS"]["real_production_factor"] == "4.2"
    assert out["LAS_LAJAS"]["regulation_volume_hm3"] == "0.3"
    assert out["ALFALFAL"]["regulation_energy_mwh"] == ""


def test_review_decisions() -> None:
    """Reviewed rows leave the table; DOS_VALLES_AMPL2 -> EL_PASO is added
    (packaged table too); no review row is left."""
    rows = [
        {
            **dict.fromkeys(pht.OVERRIDE_COLUMNS, ""),
            "kind": "review",
            "plant": "VOLCAN",
            "basin": "Maipo",
        },
        {
            **dict.fromkeys(pht.OVERRIDE_COLUMNS, ""),
            "kind": "review",
            "plant": "OTHER",
            "basin": "X",
        },
        {
            **dict.fromkeys(pht.OVERRIDE_COLUMNS, ""),
            "kind": "series",
            "plant": "PALACIOS",
            "downstream": "EL_PASO",
            "basin": "Tinguiririca",
        },
    ]
    out = pht.apply_review_decisions(rows)
    meter = [p for p, _, _, _ in pht.METER_REVIEW_CANDIDATES]
    assert [r["plant"] for r in out] == [
        "OTHER",
        "PALACIOS",
        "DOS_VALLES_AMPL2",
        *meter,
    ]
    added = out[2]
    assert added["downstream"] == "EL_PASO"
    assert added["subtract_inflow"] == "true" and added["apply"] == "true"
    assert added["basin"] == "Tinguiririca"
    with io.StringIO(_text(pht.ROOT / pht.PACKAGE_REL / "topology_override.csv")) as fh:
        topo = list(csv.DictReader(fh))
    # Only the meter-scan candidates are listed for review (never applied).
    review = {(r["plant"], r["downstream"]) for r in topo if r["kind"] == "review"}
    assert review == {(p, d) for p, d, _, _ in pht.METER_REVIEW_CANDIDATES}
    assert all(r["apply"] == "false" for r in topo if r["kind"] == "review")
    assert any(
        r["plant"] == "DOS_VALLES_AMPL2" and r["downstream"] == "EL_PASO" for r in topo
    )


def test_pond_verdicts_and_own_energy() -> None:
    """b1 / no-pond verdicts clear the volume; a pf flag only appends a
    note; the energy is always the own energy V·1e6·pf/3600."""
    ponds = [
        {
            **dict.fromkeys(pht.POND_COLUMNS, ""),
            "plant": "COSAPILLA",
            "regulation_volume_hm3": "0.024",
            "regulation_class": "documented",
            "regulation_energy_mwh": "999",
        },
        {
            **dict.fromkeys(pht.POND_COLUMNS, ""),
            "plant": "MACHICURA",
            "regulation_volume_hm3": "13",
            "real_production_factor": "0.3393",
            "regulation_energy_mwh": "1969",  # cascade value: replaced
        },
    ]
    out = {r["plant"]: r for r in pht.apply_own_energy(pht.apply_pond_verdicts(ponds))}
    assert out["COSAPILLA"]["regulation_class"] == "b1_evidence"
    assert out["COSAPILLA"]["regulation_volume_hm3"] == ""
    assert out["COSAPILLA"]["regulation_energy_mwh"] == ""
    assert out["CONVENTO_VIEJO"]["regulation_class"] == "no_pond"
    assert "placeholder" in out["PULELFU"]["regulation_note"]
    assert out["PULELFU"]["regulation_class"] == ""
    assert out["MACHICURA"]["regulation_energy_mwh"] == "1225.25"
    assert pht.own_energy_mwh(None, 1.0) is None


def test_series_verdicts() -> None:
    rows = [
        {
            **dict.fromkeys(pht.OVERRIDE_COLUMNS, ""),
            "kind": "series",
            "plant": "CHACAYES",
            "downstream": "COYA",
            "apply": "true",
            "note": "old",
        },
        {
            **dict.fromkeys(pht.OVERRIDE_COLUMNS, ""),
            "kind": "series",
            "plant": "LOS_BAJOS",
            "downstream": "LOS_MORROS",
            "subtract_inflow": "true",
            "apply": "true",
        },
    ]
    out = {r["plant"]: r for r in pht.apply_series_verdicts(rows)}
    assert out["CHACAYES"]["apply"] == "false"
    assert out["CHACAYES"]["note"].endswith("; was: old")
    assert out["LOS_BAJOS"]["subtract_inflow"] == "false"
    assert out["LOS_BAJOS"]["apply"] == "true"


def test_own_inflow_ratio_table() -> None:
    rows = pht.build_own_inflow_ratio()
    lircay = [r for r in rows if r["plant"] == "LIRCAY"]
    assert [r["month"] for r in lircay] == [str(m) for m in range(1, 13)]
    assert lircay[6]["ratio"] == "0.47"
    assert "DGA" in lircay[0]["source"]


@needs_analysis
def test_seepage_rows_never_delayed_and_no_eltoro_spill() -> None:
    """Seepage (filtration) has no travel lag, ever, and ELTORO has no
    spill: its spill row is dropped (owner rules)."""
    rows = [
        {"element": "filt_X_1_2", "link": "waterway", "travel_time_h": "2.5"},
        {
            "element": "X",
            "link": "filtration",
            "travel_time_h": "1",
            "travel_mode": "lag",
        },
        {"element": "ELTORO", "link": "spill", "travel_time_h": "1.0"},
        {"element": "RIVER", "link": "waterway", "travel_time_h": "1.5"},
    ]
    rows = [{**dict.fromkeys(pht.TRAVEL_COLUMNS, ""), **r} for r in rows]
    out = {(r["element"], r["link"]): r for r in pht.apply_travel_rules(rows)}
    assert out[("filt_X_1_2", "waterway")]["travel_time_h"] == "0.0"
    assert out[("X", "filtration")]["travel_time_h"] == "0.0"
    assert out[("X", "filtration")]["travel_mode"] == ""
    assert ("ELTORO", "spill") not in out
    assert out[("RIVER", "waterway")]["travel_time_h"] == "1.5"
    packaged = pht.build_all()[
        "scripts/gtopt_shared/data/hydro_network/water_travel_times.csv"
    ]
    for rec in csv.DictReader(io.StringIO(packaged)):
        if rec["link"] == "filtration" or rec["element"].lower().startswith("filt_"):
            assert float(rec["travel_time_h"] or 0.0) == 0.0, rec["element"]
        assert not (rec["element"] == "ELTORO" and rec["link"] == "spill")


def test_recalibrated_travel_table() -> None:
    """The packaged table is the recalibrated celerity model with the
    review fixes; it loads, and a few rows hold the agreed values."""
    sys.path.insert(0, str(pht.ROOT / "scripts"))
    from gtopt_shared.water_travel import (
        load_travel_time_table,
    )

    path = pht.ROOT / pht.PACKAGE_REL / "water_travel_times.csv"
    table = load_travel_time_table(path)
    assert len(table) > 100
    assert table[("turbined", "JUNCAL")].travel_time == 0.0
    assert table[("turbined", "BLANCO")].travel_time == 0.0
    assert table[("waterway", "CANACO_gen_57_59")].travel_time == 1.5
    assert table[("waterway", "CANCOLOR_gen_58_59")].travel_time == 1.0
    assert table[("waterway", "CANCHAC_gen_60_61")].travel_time == 1.5
    assert table[("waterway", "BLANCO_ver_56_57")].travel_time == 1.0
    # Machicura -> San Ignacio, measured 1.75 h (was 8 h).
    assert table[("waterway", "RieSur123SCDZ_ver_34_35")].travel_time == 1.75
    assert table[("turbined", "LA_CONFLUENCIA")].travel_time == 0.0
    with io.StringIO(_text(path)) as fh:
        rows = {(r["element"], r["link"]): r for r in csv.DictReader(fh)}
    classes = {
        "measured",
        "recalibrated-geometric",
        "L-corrected",
        "unresolved",
        "extrapolated",
        "zero",
    }
    assert {r["tau_source"] for r in rows.values()} <= classes
    assert rows[("CANACO_gen_57_59", "waterway")]["tau_source"] == "measured"
    assert "1.5 h end to end" in rows[("CANACO_gen_57_59", "waterway")]["source"]
    assert "measured" not in rows[("JUNCAL", "turbined")]["source"]
    assert "L to verify" in rows[("BLANCO_ver_56_57", "waterway")]["source"]
    assert rows[("LA_CONFLUENCIA", "turbined")]["tau_source"] == "unresolved"
    extrapolated = {k[0] for k, r in rows.items() if r["tau_source"] == "extrapolated"}
    assert {"RIO_TENO_gen_62_63", "TUCAPEL_ver_46_48", "EL_PINAR"} <= extrapolated


@needs_analysis
def test_tables_follow_the_committed_csv_rule(tmp_path: Path) -> None:
    """Packaged tables >= 4 KiB are written as .csv.zst (a stale plain
    variant is replaced); the RoR template stays plain (allow-listed)."""
    assert pht.main(["--root", str(tmp_path)]) == 0
    pkg = tmp_path / pht.PACKAGE_REL
    assert (pkg / "water_travel_times.csv.zst").is_file()
    assert not (pkg / "water_travel_times.csv").exists()
    assert (pkg / "own_inflow_ratio.csv").is_file()  # < 4 KiB: plain
    assert (tmp_path / pht.ROR_TEMPLATE_REL).is_file()
    # a plain copy of a >= 4 KiB table is stale even with the same text
    text = pht.packaged_text(pkg / "water_travel_times.csv")
    assert text is not None
    (pkg / "water_travel_times.csv.zst").unlink()
    (pkg / "water_travel_times.csv").write_text(text, encoding="utf-8")
    assert pht.main(["--check", "--root", str(tmp_path)]) == 1
    assert pht.main(["--root", str(tmp_path)]) == 0
    assert not (pkg / "water_travel_times.csv").exists()
    assert pht.packaged_text(tmp_path / "missing.csv") is None
