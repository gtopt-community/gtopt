# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network fingerprints in physical units (P0-5)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_check_fingerprint._cli import main
from gtopt_check_fingerprint._network import (
    HEADER,
    FieldDiff,
    NetworkDiff,
    NetworkRow,
    canonical_row,
    compare_network_fingerprints,
    diff_network_rows,
    load_network_fingerprints,
    load_network_rows,
    network_hash,
    network_rows_document,
    parse_canonical_row,
    sort_rows,
    write_network_rows,
)


def test_canonical_row_matches_the_cpp_text():
    # the same row as the C++ doctest "network fingerprint: canonical rows"
    row = NetworkRow(
        kind="ac", uid=7, bus_a=1, bus_b=2, r=1e-4, x=1e-3, b=20.0, shift_deg=-0.0
    )
    assert canonical_row(row) == (
        "ac 7 1 2 1.000000e-04 1.000000e-03 2.000000e+01 "
        "1.000000e+00 0.000000e+00 0.000000e+00"
    )


def test_hash_is_convention_free_and_order_free():
    # 48.4 Ohm on 220 kV and 0.1 p.u. on 100 MVA: the same Ohm/kV^2
    ohm = NetworkRow(kind="ac", uid=5, bus_a=1, bus_b=2, x=48.4 / 220.0**2)
    pu = NetworkRow(kind="ac", uid=5, bus_a=1, bus_b=2, x=(48.4 / 484.0) / 100.0)
    buses = [NetworkRow(kind="bus", uid=u, kv=220.0) for u in (2, 1)]
    a = network_hash(sort_rows([ohm, *buses]))
    b = network_hash(sort_rows([*reversed(buses), pu]))
    assert a == b
    assert len(a) == 64
    changed = NetworkRow(kind="ac", uid=5, bus_a=1, bus_b=2, x=ohm.x * (1 + 1e-6))
    assert network_hash(sort_rows([changed, *buses])) != a
    assert network_hash([]) != a
    assert HEADER == "gtopt-network-v1"


def _manifest(tmp_path: Path, name: str, nets: list[dict]) -> Path:
    path = tmp_path / name
    path.write_text(json.dumps({"network_fingerprints": nets}), encoding="utf-8")
    return path


def _entry(stage: int, h: str) -> dict:
    return {
        "scene_uid": 1,
        "phase_uid": 1,
        "stage_uid": stage,
        "network": f"sha256:{h}",
        "buses": 2,
        "ac_lines": 1,
        "dc_lines": 0,
    }


def test_compare_and_cli(tmp_path, capsys):
    a = _manifest(tmp_path, "a.json", [_entry(1, "aa"), _entry(2, "bb")])
    b = _manifest(tmp_path, "b.json", [_entry(1, "aa"), _entry(2, "cc")])
    c = _manifest(tmp_path, "c.json", [_entry(1, "aa")])
    na = load_network_fingerprints(a)
    nb = load_network_fingerprints(b)
    nc = load_network_fingerprints(c)
    assert not compare_network_fingerprints(na, na)
    assert compare_network_fingerprints(na, nb) == [
        NetworkDiff(2, "sha256:bb", "sha256:cc")
    ]
    assert not compare_network_fingerprints(na, nb, [1])
    only = compare_network_fingerprints(na, nc)
    assert only[0].describe() == "stage 2: only in A"
    assert compare_network_fingerprints(nc, na)[0].describe() == "stage 2: only in B"
    assert "!=" in compare_network_fingerprints(na, nb)[0].describe()

    assert main(["network", "show", str(a)]) == 0
    assert "stage 2: sha256:bb (2 buses, 1 AC lines, 0 DC links)" in (
        capsys.readouterr().out
    )
    assert main(["network", "compare", str(a), str(a)]) == 0
    assert "SAME" in capsys.readouterr().out
    assert main(["network", "compare", str(a), str(b)]) == 1
    assert "stage 2" in capsys.readouterr().out
    assert main(["network", "compare", str(a), str(b), "--stage", "1"]) == 0


def test_errors(tmp_path, capsys):
    bad = tmp_path / "bad.json"
    bad.write_text(json.dumps({"inputs": []}), encoding="utf-8")
    with pytest.raises(ValueError):
        load_network_fingerprints(bad)
    assert main(["network", "show", str(bad)]) == 2
    assert main(["network", "compare", str(bad), str(bad)]) == 2
    assert main(["network", "show", str(tmp_path / "missing.json")]) == 2
    assert "error" in capsys.readouterr().err


# ── rows documents and the field-level diff (network diff) ──────────────────


_ROWS = [
    NetworkRow(kind="bus", uid=1, kv=220.0),
    NetworkRow(kind="bus", uid=2, kv=220.0, b=30.0),
    NetworkRow(kind="ac", uid=5, bus_a=1, bus_b=2, r=1e-4, x=1e-3, b=12.0, tap=1.05),
    NetworkRow(kind="dc", uid=9, bus_a=1, bus_b=2),
]


def test_parse_canonical_row_round_trip():
    for row in _ROWS:
        assert parse_canonical_row(canonical_row(row)) == row
    with pytest.raises(ValueError, match="not a canonical"):
        parse_canonical_row("ac 1 2")


def test_rows_document_matches_the_hash(tmp_path: Path):
    path = tmp_path / "rows.json"
    h = write_network_rows(path, reversed(_ROWS))
    assert h == network_hash(sort_rows(_ROWS))
    doc = load_network_rows(path)
    assert doc.declared == h == doc.network
    assert sorted(doc.rows, key=lambda r: (r.kind, r.uid)) == sorted(
        _ROWS, key=lambda r: (r.kind, r.uid)
    )
    # row objects instead of strings
    objs = {
        "rows": [
            {"kind": "bus", "uid": 1, "kv": 220.0},
            {"kind": "ac", "uid": 5, "bus_a": 1, "bus_b": 2, "x": 1e-3},
        ]
    }
    path.write_text(json.dumps(objs), encoding="utf-8")
    doc = load_network_rows(path)
    assert doc.declared is None
    assert doc.rows[1] == NetworkRow(kind="ac", uid=5, bus_a=1, bus_b=2, x=1e-3)


@pytest.mark.parametrize(
    ("payload", "match"),
    [
        ({"algorithm": "gtopt-network-v1", "network": "x"}, "no 'rows'"),
        ({"algorithm": "other", "rows": []}, "algorithm"),
        ({"rows": [3]}, "not a network row"),
        ([1, 2], "no 'rows'"),
    ],
)
def test_rows_document_errors(tmp_path: Path, payload, match):
    path = tmp_path / "bad.json"
    path.write_text(json.dumps(payload), encoding="utf-8")
    with pytest.raises(ValueError, match=match):
        load_network_rows(path)


def test_diff_network_rows_fields_ends_presence():
    b = list(_ROWS)
    b[2] = NetworkRow(
        kind="ac", uid=5, bus_a=2, bus_b=1, r=1e-4, x=2e-3, b=0.0, tap=1.05
    )
    b[3] = NetworkRow(kind="dc", uid=10, bus_a=1, bus_b=2)
    diffs = diff_network_rows(_ROWS, b)
    assert [(d.kind, d.uid, d.field) for d in diffs] == [
        ("ac", 5, "ends"),
        ("ac", 5, "x"),
        ("ac", 5, "b"),
        ("dc", 9, "presence"),
        ("dc", 10, "presence"),
    ]
    text = [d.describe() for d in diffs]
    assert text[0] == "ac 5 ends: 1-2 != 2-1"
    assert text[1] == "ac 5 x: A = 1.000000e-03, B = 2.000000e-03"
    assert text[3] == "dc 9: only in A"
    assert text[4] == "dc 10: only in B"
    assert not diff_network_rows(_ROWS, list(reversed(_ROWS)))


def test_diff_network_rows_tolerances():
    b = [NetworkRow(kind="bus", uid=1, kv=220.0 * (1 + 1e-12))]
    a = [NetworkRow(kind="bus", uid=1, kv=220.0)]
    # below 7 significant digits: the same text, no difference
    assert not diff_network_rows(a, b)
    b = [NetworkRow(kind="bus", uid=1, kv=220.0 * (1 + 1e-5))]
    assert [d.field for d in diff_network_rows(a, b)] == ["kv"]
    assert not diff_network_rows(a, b, rel_tol=1e-4)
    assert not diff_network_rows(a, b, abs_tol=1e-2)
    assert isinstance(diff_network_rows(a, b)[0], FieldDiff)


def _write(path: Path, doc: dict) -> str:
    path.write_text(json.dumps(doc), encoding="utf-8")
    return str(path)


def test_cli_network_diff(tmp_path: Path, capsys):
    a = _write(tmp_path / "a.json", network_rows_document(_ROWS))
    assert main(["network", "diff", a, a]) == 0
    assert capsys.readouterr().out.startswith("SAME: ")

    changed = list(_ROWS)
    changed[0] = NetworkRow(kind="bus", uid=1, kv=230.0)
    changed[1] = NetworkRow(kind="bus", uid=2, kv=220.0, b=0.0)
    b = _write(tmp_path / "b.json", network_rows_document(changed))
    assert main(["network", "diff", a, b, "--max-lines", "1"]) == 1
    out = capsys.readouterr().out
    assert "DIFF: " in out and "2 field(s)" in out
    assert "bus 1 kv: A = 2.200000e+02, B = 2.300000e+02" in out
    assert "1 more" in out

    assert main(["network", "diff", a, b, "--max-lines", "0"]) == 1
    assert "bus 2 b:" in capsys.readouterr().out

    # a document whose stated hash does not match its rows
    doc = network_rows_document(_ROWS)
    doc["network"] = "0" * 64
    c = _write(tmp_path / "c.json", doc)
    assert main(["network", "diff", c, a]) == 1
    out = capsys.readouterr().out
    assert out.startswith("CORRUPT: A states")
    assert "SAME: " in out

    assert main(["network", "diff", str(tmp_path / "missing.json"), a]) == 2
