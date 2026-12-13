# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typical controllers / converter models added to a pf2gtopt side-car."""

from __future__ import annotations

import copy
import csv
import io
import json
from pathlib import Path

import pytest

from pf2gtopt import controllers as ctl

SEXS = {"ta_tb": 0.2, "tb": 10.0, "k": 100.0, "te": 0.1, "emin": -3.0, "emax": 3.0}
TGOV1 = {
    "r": 0.05,
    "t1": 0.5,
    "vmax": 1.0,
    "vmin": 0.0,
    "t2": 1.0,
    "t3": 2.0,
    "dt": 0.0,
}
HYGOV = {
    "r_perm": 0.05, "r_temp": 0.3, "tr": 5.0, "tf": 0.05, "tg": 0.5, "velm": 0.2,
    "gmax": 1.0, "gmin": 0.0, "tw": 1.0, "at": 1.0, "dturb": 0.0, "qnl": 0.0,
}  # fmt: skip
REGCA = {
    "lvplsw": 0, "tg": 0.02, "rrpwr": 10.0, "brkpt": 0.9, "zerox": 0.5, "lvpl1": 1.22,
    "volim": 2.0, "lvpnt1": 0.3, "lvpnt0": 0.2, "iolim": -1.3, "tfltr": 0.02,
    "khv": 0.7, "iqrmax": 999.0, "iqrmin": -999.0,
}  # fmt: skip
REECB = {
    "pfflag": 0, "vflag": 0, "qflag": 0, "pqflag": 0, "vdip": -99.0, "vup": 99.0,
    "trv": 0.02, "dbd1": 0.0, "dbd2": 0.0, "kqv": 0.0, "iqh1": 1.5, "iql1": -1.5,
    "vref0": 0.0, "tp": 0.05, "qmax": 0.5, "qmin": -0.5, "vmax": 1.1, "vmin": 0.9,
    "kqp": 0.0, "kqi": 0.1, "kvp": 0.0, "kvi": 0.0, "tiq": 0.02, "dpmax": 99.0,
    "dpmin": -99.0, "pmax": 1.0, "pmin": 0.0, "imax": 1.1, "tpord": 0.04,
}  # fmt: skip


def _ibr(name: str, pmin: float = 0.0) -> dict:
    return {
        "name": name,
        "reference": "ibr ref",
        "devices": [
            {"role": "converter", "model": "regca", "suffix": "conv", "values": REGCA},
            {
                "role": "electrical",
                "model": "reecb",
                "suffix": "reec",
                "values": {**REECB, "pmin": pmin},
            },
        ],
    }


def _library() -> dict:
    return copy.deepcopy(_LIBRARY)


_LIBRARY = {
    "format": "gtopt-stability plant types v1",
    "plant_type_array": [
        {
            "name": "sen_typ_thermal",
            "reference": "Kundur",
            "devices": [
                {"role": "exciter", "model": "sexs", "suffix": "avr", "values": SEXS},
                {
                    "role": "governor",
                    "model": "tgov1",
                    "suffix": "gov",
                    "values": TGOV1,
                },
            ],
        },
        {
            "name": "sen_typ_hydro",
            "reference": "PSS/E",
            "devices": [
                {"role": "exciter", "model": "sexs", "suffix": "avr", "values": SEXS},
                {
                    "role": "governor",
                    "model": "hygov",
                    "suffix": "gov",
                    "values": HYGOV,
                },
            ],
        },
        _ibr("sen_typ_ibr_pv"),
        _ibr("sen_typ_ibr_wind"),
        _ibr("sen_typ_ibr_bess", pmin=-1.0),
    ],
}


GENS = [
    {"uid": 1, "name": "TER A U1", "type": "thermal", "capacity": 150.0},
    {"uid": 2, "name": "HE B U1", "type": "hydro", "capacity": 100.0},
    {"uid": 3, "name": "PFV C", "type": "solar", "capacity": 50.0},
    {"uid": 4, "name": "BESS D", "type": "battery", "capacity": 20.0},
    {"uid": 5, "name": "inj_E", "type": "injection", "capacity": 0.0},
    {"uid": 6, "name": "TER F", "type": "thermal", "capacity": 10.0},
]


def _dyn() -> dict:
    return {
        "version": 2,
        "network": "x.net.json",
        "genrou_array": [
            {"uid": 1, "name": "TER A U1", "generator": 1, "h": 5.0, "mbase": 160.0}
        ],
        "gensal_array": [
            {"uid": 1, "name": "HE B U1", "generator": 2, "h": 3.0, "mbase": 110.0}
        ],
        "provenance_array": [
            {
                "array": "gensal_array",
                "uid": 1,
                "fallback_params": ["h"],
                "fallback_source": "infotecnica_h: H of 'HE B U1'",
            }
        ],
    }


CENSUS = (
    "unit_name,infotecnica_id,droop_pct,dgs_name\n"
    "TER A U1,11,4.0,TER A U1\n"
    "HE B U1,12,35,HE B U1\n"
    "TER A U1 dup,13,6.0,TER A U1\n"
)


def _lib() -> dict:
    return ctl.load_library(json.dumps(_library()))


def test_load_library_rejects_unknown_model_and_missing_param() -> None:
    bad = _library()
    bad["plant_type_array"][0]["devices"][0]["model"] = "nope"
    with pytest.raises(ValueError, match="unknown model"):
        ctl.load_library(json.dumps(bad))
    bad = _library()
    del bad["plant_type_array"][0]["devices"][1]["values"]["t1"]
    with pytest.raises(ValueError, match="missing"):
        ctl.load_library(json.dumps(bad))
    with pytest.raises(ValueError, match="plant_type_array"):
        ctl.load_library("{}")
    dup = _library()
    dup["plant_type_array"].append(dup["plant_type_array"][0])
    with pytest.raises(ValueError, match="duplicate"):
        ctl.load_library(json.dumps(dup))


def test_read_census_first_name_wins() -> None:
    c = ctl.read_census(CENSUS)
    assert c["TER A U1"]["droop_pct"] == "4.0"
    assert set(c) == {"TER A U1", "HE B U1"}


@pytest.mark.parametrize(
    ("row", "value", "word"),
    [
        (None, None, ""),
        ({"droop_pct": ""}, None, ""),
        ({"droop_pct": "x"}, None, "not a number"),
        ({"droop_pct": "35", "unit_name": "U", "infotecnica_id": "1"}, None, "outside"),
        (
            {"droop_pct": "5", "unit_name": "U", "infotecnica_id": "1"},
            0.05,
            "Infotécnica",
        ),
    ],
)
def test_sheet_droop(row: dict | None, value: float | None, word: str) -> None:
    got, note = ctl.sheet_droop(row)
    assert got == (pytest.approx(value) if value is not None else None)
    assert word in note


def test_complete_machines_get_controllers_with_sheet_droop() -> None:
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", ctl.read_census(CENSUS))
    assert [r["generator"] for r in dyn["sexs_array"]] == [1, 2]
    tg = dyn["tgov1_array"][0]
    assert tg["generator"] == 1 and tg["r"] == pytest.approx(0.04)
    assert tg["t1"] == 0.5
    hy = dyn["hygov_array"][0]
    assert hy["r_perm"] == 0.05  # 35 % sheet droop rejected
    by = {r.uid: r for r in rows}
    assert by[1].governor == "typical+r" and by[1].exciter == "typical"
    assert by[2].governor == "typical" and "outside" in by[2].notes[0]
    assert by[1].machine == "genrou:source"
    assert by[2].machine == "gensal:source+h:infotecnica_h"
    assert by[6].machine == "none" and by[6].governor == "none"
    prov = [p for p in dyn["provenance_array"] if p["array"] == "tgov1_array"][0]
    assert "r" not in prov["fallback_params"] and "t1" in prov["fallback_params"]
    assert prov["fallback_source"] == "typical: Kundur"
    assert any("droop 4 %" in n for n in prov["notes"])
    # no IBR without the flag
    assert "regca_array" not in dyn and by[3].converter == "none"


def test_complete_ibr_and_existing_roles_kept() -> None:
    dyn = _dyn()
    dyn["esst4b_array"] = [{"uid": 7, "name": "x", "generator": 1}]
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True)
    by = {r.uid: r for r in rows}
    assert by[1].exciter == "source"  # kept, no SEXS added for unit 1
    assert [r["generator"] for r in dyn["sexs_array"]] == [2]
    assert [r["generator"] for r in dyn["regca_array"]] == [3, 4]
    assert dyn["regca_array"][0]["mbase"] == 50.0
    assert dyn["reecb_array"][1]["pmin"] == -1.0
    prov = [p for p in dyn["provenance_array"] if p["array"] == "regca_array"][0]
    assert "mbase" not in prov["fallback_params"]
    assert by[3].converter == "typical" and by[5].converter == "none"
    # a converter already present is kept
    dyn2 = _dyn()
    dyn2["regca_array"] = [{"uid": 1, "name": "c", "generator": 3, "mbase": 60.0}]
    rows2 = ctl.complete(dyn2, GENS, _lib(), "lib.json", None, ibr=True)
    assert {r.uid: r for r in rows2}[3].converter == "source"
    assert len(dyn2["regca_array"]) == 2  # only BESS D added


def test_unknown_plant_type_is_named() -> None:
    with pytest.raises(KeyError, match="sen_typ_thermal"):
        ctl.complete(_dyn(), GENS, {}, "empty.json")


def test_fix_converter_bases_and_pgen() -> None:
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True)
    net = {
        "generator_array": [
            {"uid": 1, "pgen": 120.0},
            {"uid": 3, "pgen": 57.0, "qgen": 5.0},
            {"uid": 4, "pgen": 15.0, "qgen": 12.0},
        ]
    }
    missing = ctl.apply_pgen(rows, net)
    assert "HE B U1" in missing
    notes = ctl.fix_converter_bases(dyn, net)
    mb = {r["generator"]: r["mbase"] for r in dyn["regca_array"]}
    assert mb[3] == pytest.approx(60.0)  # 57 / 0.95
    assert mb[4] == pytest.approx(24.0)  # |Q| 12 / qmax 0.5
    assert len(notes) == 2
    conv = [p for p in dyn["provenance_array"] if p["array"] == "regca_array"]
    assert all(isinstance(n, str) for p in conv for n in p.get("notes", []))
    assert sum("mbase" in n for p in conv for n in p.get("notes", [])) == 2
    summ = ctl.coverage_summary(rows)
    assert summ["synchronous"]["machine"]["source"] == pytest.approx(120.0)
    assert summ["inverter-based"]["converter"]["typical"] == pytest.approx(72.0)
    assert "other" in summ
    md = ctl.coverage_md(rows)
    assert "| synchronous | governor | typical | 120.0 | 100.0 |" in md
    table = list(csv.DictReader(io.StringIO(ctl.coverage_csv(rows))))
    assert table[0]["name"] == "TER A U1" and table[0]["pgen_mw"] == "120"


def test_bucket() -> None:
    assert ctl._bucket("none") == "none"  # pylint: disable=protected-access
    assert ctl._bucket("typical+r") == "typical+sheet"  # pylint: disable=protected-access
    assert ctl._bucket("gensal:source+h:infotecnica_h") == "source+infotecnica_h"  # pylint: disable=protected-access
    assert ctl._bucket("genrou:source") == "source"  # pylint: disable=protected-access


def test_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    (tmp_path / "x.dyn.json").write_text(json.dumps(_dyn()), encoding="utf-8")
    (tmp_path / "x.json").write_text(
        json.dumps({"system": {"generator_array": GENS}}), encoding="utf-8"
    )
    (tmp_path / "x.net.json").write_text(
        json.dumps(
            {"generator_array": [{"uid": 1, "pgen": 100.0}, {"uid": 3, "pgen": 40.0}]}
        ),
        encoding="utf-8",
    )
    (tmp_path / "lib.json").write_text(json.dumps(_library()), encoding="utf-8")
    (tmp_path / "census.csv").write_text(CENSUS, encoding="utf-8")
    rc = ctl.main([
        "--dyn", str(tmp_path / "x.dyn.json"), "--planning", str(tmp_path / "x.json"),
        "--library", str(tmp_path / "lib.json"), "--census", str(tmp_path / "census.csv"),
        "--ibr", "-o", str(tmp_path / "out.dyn.json"), "--coverage", str(tmp_path / "cov"),
    ])  # fmt: skip
    assert rc == 0
    out = json.loads((tmp_path / "out.dyn.json").read_text(encoding="utf-8"))
    assert out["tgov1_array"][0]["r"] == pytest.approx(0.04)
    assert (tmp_path / "cov.csv").is_file() and (tmp_path / "cov.md").is_file()
    summary = json.loads(capsys.readouterr().out)
    assert summary["generators"] == len(GENS)


def _run_chain(
    dgs: Path, out: Path, fill_h: float | None = None
) -> tuple[dict, list[dict[str, str]]]:
    """pf2gtopt conversion (with ``fill_h``: a second pass giving that H
    to every machine the export has none for), then this step with the
    test library."""
    from pf2gtopt.inertia import missing_h  # noqa: PLC0415
    from pf2gtopt.pf2gtopt import convert_pf_case  # noqa: PLC0415

    opts: dict[str, object] = {"input": dgs, "output_dir": out, "no_diagram": True}
    paths = convert_pf_case(opts)
    if fill_h is not None:
        side = json.loads(paths["dynamics"].read_text(encoding="utf-8"))
        h_csv = out / "h.csv"
        with h_csv.open("w", encoding="utf-8", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["name", "h", "source"])
            for name in missing_h(side):
                w.writerow([name, fill_h, "typical: test value"])
        paths = convert_pf_case({**opts, "machine_data": h_csv})
    lib = out / "lib.json"
    lib.write_text(json.dumps(_library()), encoding="utf-8")
    rc = ctl.main([
        "--dyn", str(paths["dynamics"]), "--planning", str(paths["planning"]),
        "--library", str(lib), "--ibr", "-o", str(out / "ctl.dyn.json"),
        "--coverage", str(out / "coverage"),
    ])  # fmt: skip
    assert rc == 0
    dyn = json.loads((out / "ctl.dyn.json").read_text(encoding="utf-8"))
    with (out / "coverage.csv").open(encoding="utf-8", newline="") as fh:
        return dyn, list(csv.DictReader(fh))


#: Suffixes of the records this step adds (library ``suffix``).
_ADDED = (".avr", ".gov", ".conv", ".reec")


def _holders(dyn: dict, kind: str) -> set[int]:
    from gtopt_shared.dyn_schema import MODELS  # noqa: PLC0415

    return {
        r["generator"]
        for m in MODELS.values()
        if m.kind == kind
        for r in dyn.get(m.array, [])
    }


def _check_chain(dyn: dict, rows: list[dict[str, str]]) -> None:
    machines = _holders(dyn, "machine")
    assert machines
    assert machines <= _holders(dyn, "exciter")
    assert machines <= _holders(dyn, "governor")
    conv = _holders(dyn, "converter")
    assert conv == _holders(dyn, "electrical")
    ibr = {int(r["uid"]) for r in rows if r["type"] in ctl.IBR_TYPES}
    charging = {int(r["uid"]) for r in rows if float(r["pgen_mw"]) < 0.0}
    assert conv == ibr - charging
    # every added record is flagged as typical
    flagged = {
        (p["array"], p["uid"])
        for p in dyn["provenance_array"]
        if p.get("fallback_params")
        and str(p.get("fallback_source")).startswith("typical")
    }
    added = [
        (arr, rec["uid"])
        for arr, recs in dyn.items()
        if arr.endswith("_array") and isinstance(recs, list)
        for rec in recs
        if isinstance(rec, dict) and str(rec.get("name", "")).endswith(_ADDED)
    ]
    assert added and set(added) <= flagged
    # converter bases hold the load-flow P
    net_p = {int(r["uid"]): float(r["pgen_mw"]) for r in rows}
    for rec in dyn.get("regca_array", []):
        assert rec["mbase"] >= abs(net_p[rec["generator"]]) - 1e-9


def test_e2e_synthetic(synthetic_path: Path, tmp_path: Path) -> None:
    """Synthetic DGS -> pf2gtopt -> controllers: every machine and
    converter modelled and flagged."""
    dyn, rows = _run_chain(synthetic_path, tmp_path / "out")
    _check_chain(dyn, rows)
    assert dyn.get("regca_array")


@pytest.mark.integration
def test_cen_sen_export(tmp_path: Path) -> None:
    """The CEN national export (2602-BD-OP-COORD-DMAP, Base SEN): every
    machine and every PV / wind / BESS unit modelled; skips without the
    external file."""
    from pf2gtopt.tests.conftest import external_dgs  # noqa: PLC0415

    dyn, rows = _run_chain(external_dgs("CEN_dgs_v2.dgs"), tmp_path / "cen", fill_h=4.0)
    _check_chain(dyn, rows)
    ibr_mw = sum(abs(float(r["pgen_mw"])) for r in rows if r["type"] in ctl.IBR_TYPES)
    assert ibr_mw > 5000.0  # solar + wind + BESS of the Base SEN snapshot
    assert len(dyn["regca_array"]) > 150


def test_turbine_rating_raises_governor_limit(tmp_path: Path) -> None:
    """A turbine larger than the generator rating lifts gmax / vmax
    (rating / mbase); a smaller one keeps the typical value."""
    text = (
        "name,p_max_mw,source\n"
        "TER A U1,200,sheet A\n"
        "HE B U1,100,sheet B\n"
        "PFV C,99,sheet C\n"
    )
    turbine = ctl.read_turbine(text)
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, turbine=turbine)
    tg = dyn["tgov1_array"][0]
    assert tg["vmax"] == pytest.approx(200 / 160)
    assert dyn["hygov_array"][0]["gmax"] == 1.0  # 100 / 110 < 1
    prov = [p for p in dyn["provenance_array"] if p["array"] == "tgov1_array"][0]
    assert "vmax" not in prov["fallback_params"]
    assert any("turbine rating 200 MW / mbase 160 MVA" in n for n in prov["notes"])
    assert {r.uid: r for r in rows}[1].governor == "typical+vmax"
    (tmp_path / "t.csv").write_text(text, encoding="utf-8")
    (tmp_path / "x.dyn.json").write_text(json.dumps(_dyn()), encoding="utf-8")
    (tmp_path / "x.json").write_text(
        json.dumps({"system": {"generator_array": GENS}}), encoding="utf-8"
    )
    (tmp_path / "lib.json").write_text(json.dumps(_library()), encoding="utf-8")
    rc = ctl.main([
        "--dyn", str(tmp_path / "x.dyn.json"), "--planning", str(tmp_path / "x.json"),
        "--library", str(tmp_path / "lib.json"), "--turbine-rating", str(tmp_path / "t.csv"),
        "-o", str(tmp_path / "o.dyn.json"),
    ])  # fmt: skip
    assert rc == 0
    out = json.loads((tmp_path / "o.dyn.json").read_text(encoding="utf-8"))
    assert out["tgov1_array"][0]["vmax"] == pytest.approx(1.25)


def test_charging_units_keep_no_converter(caplog: pytest.LogCaptureFixture) -> None:
    """REEC_B cannot absorb power: a charging BESS loses its records."""
    dyn = _dyn()
    rows = ctl.complete(dyn, GENS, _lib(), "lib.json", None, ibr=True)
    net = {"generator_array": [{"uid": 3, "pgen": 40.0}, {"uid": 4, "pgen": -15.0}]}
    ctl.apply_pgen(rows, net)
    assert ctl.drop_charging_converters(dyn, rows, net) == ["BESS D"]
    assert [r["generator"] for r in dyn["regca_array"]] == [3]
    assert [r["generator"] for r in dyn["reecb_array"]] == [3]
    arrays = {(p["array"], p["uid"]) for p in dyn["provenance_array"]}
    assert ("regca_array", 2) not in arrays and ("regca_array", 1) in arrays
    bess = {r.uid: r for r in rows}[4]
    assert bess.converter == "none" and "charging" in bess.notes[-1]
