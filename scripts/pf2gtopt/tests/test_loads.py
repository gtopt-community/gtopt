# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Static load models from PowerFactory TypLod (``--load-models``)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from pf2gtopt.loads import TYPICAL_ZIP, classify, terms
from pf2gtopt.pf2gtopt import convert_pf_case
from pf2gtopt.tests.dgs_builder import LOAD_COLS, DgsBuilder

TERM = ["ID(a:40)", "loc_name(a:40)", "uknom(r)"]
XNET = ["ID(a:40)", "loc_name(a:40)", "bustp(a:2)", "pgini(r)", "usetp(r)"]
LINE_T = ["ID(a:40)", "loc_name(a:40)", "uline(r)", "rline(r)", "xline(r)"]
LINE = ["ID(a:40)", "loc_name(a:40)", "typ_id(p)", "dline(r)"]
TYPLOD = [
    "ID(a:40)",
    "loc_name(a:40)",
    "aP(r)",
    "bP(r)",
    "kpu0(r)",
    "kpu1(r)",
    "kpu(r)",
    "aQ(r)",
    "bQ(r)",
    "kqu0(r)",
    "kqu1(r)",
    "kqu(r)",
]
LOAD_T = [*LOAD_COLS, "typ_id(p)"]


def _case() -> DgsBuilder:
    """Grid - line - bus with four loads: an exponential type (Carga R),
    a ZIP type, a mixed non-ZIP type and one without a type."""
    b = DgsBuilder()
    b.add("ElmTerm", TERM, [1, "G", 220], [2, "L", 220])
    b.add("ElmXnet", XNET, [10, "Grid", "SL", 0, 1.0])
    b.connect(10, 0, 1)
    b.add("TypLne", LINE_T, [20, "T", 220, 0.05, 0.4])
    b.add("ElmLne", LINE, [21, "Ln", 20, 10])
    b.connect(21, 0, 1).connect(21, 1, 2)
    b.add(
        "TypLod",
        TYPLOD,
        [50, "Carga R", 0, 0, 0, 0, 1.3, 0, 0, 0, 0, 3],
        [51, "ZIP", 0.2, 0.3, 2, 1, 0, 0.5, 0, 2, 1, 0],
        [52, "Mixed", 0.5, 0, 0.5, 0, 2, 0, 0, 0, 0, 2],
    )
    b.add(
        "ElmLod",
        LOAD_T,
        [30, "LdR", None, "PQ", 20, 5, None, None, 0, None, 0, 50],
        [31, "LdZ", None, "PQ", 10, 2, None, None, 0, None, 0, 51],
        [32, "LdM", None, "PQ", 8, 1, None, None, 0, None, 0, 52],
        [33, "LdN", None, "PQ", 5, 1, None, None, 0, None, 0, None],
    )
    for oid in (30, 31, 32, 33):
        b.connect(oid, 0, 2)
    return b


def _side(tmp_path: Path, **opts: object) -> dict:
    dgs = tmp_path / "ld.dgs"
    dgs.write_text(_case().render(), encoding="utf-8")
    out = convert_pf_case({"input": dgs, "output_dir": tmp_path / "o", **opts})
    return json.loads(out["dynamics"].read_text(encoding="utf-8"))


def test_terms_merge_and_drop() -> None:
    assert terms(0, 0, 0, 0, 1.3) == {1.3: 1.0}
    assert terms(0.5, 0.5, 2, 2, 0) == {2.0: 1.0}  # cP = 0 dropped, merged
    assert terms(1, -1, 2, 2, 0) == {0.0: 1.0}  # cancelling: constant
    assert terms(0.2, 0.3, 2, 1, 0) == pytest.approx({2.0: 0.2, 1.0: 0.3, 0.0: 0.5})


def test_classify() -> None:
    exp = classify({1.3: 1.0}, {3.0: 1.0})
    assert (exp.model, exp.params, exp.kind) == (
        "exp_load",
        {"np": 1.3, "nq": 3.0},
        "exact",
    )
    zp = classify({2.0: 0.2, 1.0: 0.3, 0.0: 0.5}, {0.0: 1.0})
    assert zp.model == "zip_load" and zp.kind == "exact"
    assert zp.params == pytest.approx(
        {"pz": 0.2, "pi": 0.3, "pp": 0.5, "qz": 0.0, "qi": 0.0, "qp": 1.0}
    )
    mx = classify({0.5: 0.5, 2.0: 0.5}, {2.0: 1.0})
    assert mx.model == "exp_load" and mx.kind == "approximated"
    assert mx.params["np"] == pytest.approx(1.25)  # 0.5·0.5 + 0.5·2
    assert "equal dV-sensitivity" in mx.note


def test_sidecar_records_and_provenance(tmp_path: Path) -> None:
    side = _side(tmp_path)
    demands = {
        d["name"]: d["uid"]
        for d in json.loads(
            (tmp_path / "o" / "ld.net.json").read_text(encoding="utf-8")
        )["demand_array"]
    }
    exp = {r["name"]: r for r in side["exp_load_array"]}
    zips = {r["name"]: r for r in side["zip_load_array"]}
    assert set(exp) | set(zips) == set(demands)  # one record per demand
    assert not set(exp) & set(zips)
    r = next(v for k, v in exp.items() if "LdR" in k)
    assert (r["np"], r["nq"]) == (1.3, 3.0) and r["demand"] == demands[r["name"]]
    m = next(v for k, v in exp.items() if "LdM" in k)
    assert m["np"] == pytest.approx(1.25) and m["nq"] == 2.0
    z = next(v for k, v in zips.items() if "LdZ" in k)
    assert (z["pz"], z["pi"], z["pp"]) == pytest.approx((0.2, 0.3, 0.5))
    n = next(v for k, v in zips.items() if "LdN" in k)
    assert {k: n[k] for k in TYPICAL_ZIP} == TYPICAL_ZIP
    prov = {
        (p["array"], p["uid"]): p
        for p in side["provenance_array"]
        if p["array"] in ("exp_load_array", "zip_load_array")
    }
    typical = prov[("zip_load_array", n["uid"])]
    assert typical["fallback_params"] == sorted(TYPICAL_ZIP)
    assert "IEEE Task Force" in typical["fallback_source"]
    assert prov[("exp_load_array", r["uid"])]["block"] == "Carga R"
    assert "fallback_params" not in prov[("exp_load_array", r["uid"])]
    assert any("equal dV" in x for x in prov[("exp_load_array", m["uid"])]["notes"])


def test_option_off_writes_none(tmp_path: Path) -> None:
    side = _side(tmp_path, load_models="off")
    assert "exp_load_array" not in side and "zip_load_array" not in side


def test_cli_flag(tmp_path: Path) -> None:
    from pf2gtopt.main import main  # noqa: PLC0415

    dgs = tmp_path / "ld.dgs"
    dgs.write_text(_case().render(), encoding="utf-8")
    out = tmp_path / "cli"
    main([str(dgs), "-o", str(out), "--load-models", "off", "--no-diagram"])
    side = json.loads((out / "ld.dyn.json").read_text(encoding="utf-8"))
    assert "exp_load_array" not in side
