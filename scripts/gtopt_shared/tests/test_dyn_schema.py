# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The Python mirror of the gtopt-stability ``*.dyn.json`` schema."""

from __future__ import annotations

import pytest

from gtopt_shared.dyn_schema import (
    ARRAY_ORDER,
    DYN_SCHEMA_VERSION,
    INTEGER_PARAMS,
    MODELS,
    SchemaError,
    empty_sidecar,
    make_record,
    provenance,
    prune_empty,
)


def test_table_is_consistent() -> None:
    assert DYN_SCHEMA_VERSION == 2
    for key, spec in MODELS.items():
        assert spec.array == f"{key}_array"
        # the PSS/E name, or it with its version digit (REGCA1 -> regca)
        assert spec.psse.lower() in (key, f"{key}1"), key
        assert len(set(spec.params)) == len(spec.params), key
        assert spec.optional <= set(spec.icons + spec.cons), key
    assert ARRAY_ORDER[0] == "gencls_array"
    assert {"ics", "m", "n", "uel"} <= INTEGER_PARAMS
    # PSS/E CON order of a few models (the dyr round trip relies on it)
    assert MODELS["sexs"].cons == ("ta_tb", "tb", "k", "te", "emin", "emax")
    assert MODELS["stab1"].cons[0] == "k_t"
    assert MODELS["pss2a"].icons == ("ics1", "ib1", "ics2", "ib2", "m", "n")
    assert MODELS["regca"].kind == "converter"
    assert MODELS["regca"].icons == ("lvplsw",)
    assert MODELS["regca"].cons[:3] == ("tg", "rrpwr", "brkpt")
    assert MODELS["regca"].cons[-1] == "accel"
    assert MODELS["csvgn1"].kind == "facts"
    assert MODELS["csvgn1"].cons == (
        "k",
        "t1",
        "t2",
        "t3",
        "t4",
        "t5",
        "rmin",
        "vmax",
        "vmin",
        "cbase",
    )
    assert "infinite_inertia" in MODELS["gencls"].extra
    # IEEEG3: 14 CONs in PSS/E order, no ICON, all required
    g3 = MODELS["ieeeg3"]
    assert (g3.psse, g3.kind, g3.icons) == ("IEEEG3", "governor", ())
    assert g3.cons == tuple(
        "tg tp uo uc pmax pmin sigma delta tr tw a11 a13 a21 a23".split()
    )
    assert g3.required == g3.cons


def test_make_record_orders_and_checks() -> None:
    rec = make_record(
        "pss2a",
        1,
        "P",
        7,
        {
            "vstmin": -0.1,
            "m": 5.0,
            **{k: 1.0 for k in MODELS["pss2a"].cons if k != "vstmin"},
        },
    )
    assert list(rec)[:4] == ["uid", "name", "generator", "m"]
    assert rec["m"] == 5 and isinstance(rec["m"], int)
    with pytest.raises(SchemaError, match="unknown parameters ta"):
        make_record("sexs", 1, "e", 1, {"ta": 1.0})
    with pytest.raises(SchemaError, match="missing parameters"):
        make_record("sexs", 1, "e", 1, {"tb": 1.0})
    gencls = make_record("gencls", 1, "g", 2, {"h": 3.0, "xdp": 0.2, "d": None})
    assert gencls == {"uid": 1, "name": "g", "generator": 2, "h": 3.0, "xdp": 0.2}


def test_sidecar_helpers() -> None:
    side = empty_sidecar(source_format="PSS/E dyr", source_file="x.dyr")
    assert side["version"] == 2 and side["options"]["unmodeled_generator"] == "error"
    assert all(side[a] == [] for a in ARRAY_ORDER)
    pruned = prune_empty(side)
    assert "genrou_array" not in pruned and pruned["source"]["file"] == "x.dyr"
    with pytest.raises(SchemaError):
        empty_sidecar(source_format="x", unmodeled_generator="drop")
    assert provenance("genrou_array", 3) == {"array": "genrou_array", "uid": 3}
    full = provenance(
        "genrou_array",
        3,
        block="b",
        frame="f",
        notes=["n"],
        fallback_params=["h"],
        fallback_source="s",
    )
    assert full["fallback_params"] == ["h"] and full["fallback_source"] == "s"
