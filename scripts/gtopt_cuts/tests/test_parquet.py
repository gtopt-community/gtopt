# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parquet cut files: format parity, tamper detection,
convert round trip, internal SDDP files, auto-detection."""

from __future__ import annotations

import base64
import json
import shutil
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_cuts import _cli
from gtopt_cuts.canonical import (
    CutFormatError,
    CutRow,
    CutTable,
    payload_sha256,
    read_cut_csv,
    write_cut_csv,
)
from gtopt_cuts.emit import output_format, write_cut_file
from gtopt_cuts.manifest import (
    dump_manifest,
    manifest_path_for,
    new_manifest,
    parse_manifest,
    signature_path_for,
    state_entry,
)
from gtopt_cuts.parquet_io import (
    KEY_FORMAT,
    KEY_MANIFEST,
    KEY_SIGNATURE,
    PARQUET_FORMAT,
    detect_format,
    load_cut_file,
    read_cut_file,
    table_from_internal,
    write_cut_parquet,
)
from gtopt_cuts.signing import (
    generate_keypair,
    parse_public_keys,
    public_key_text,
    sign,
    write_keypair,
)
from gtopt_cuts.verify import verify_cut_file


@pytest.fixture(name="key")
def signing_key():
    return generate_keypair()


def _trusted(key) -> list[Any]:
    return parse_public_keys(public_key_text(key))


def _signed_csv(tmp_path: Path, fixtures: Path, key) -> Path:
    csv = tmp_path / "cuts.csv"
    table = read_cut_csv(fixtures / "basic.csv")
    m = new_manifest(origin="gtopt")
    write_cut_file(table, m, csv, sign_key=key)
    return csv


def _flip_sig(text: str) -> str:
    """Change one byte of the Ed25519 signature (second line, base64)."""
    lines = text.split("\n")
    raw = bytearray(base64.b64decode(lines[1]))
    raw[-1] ^= 0x01
    lines[1] = base64.b64encode(bytes(raw)).decode()
    return "\n".join(lines)


def _kv(path: Path) -> dict[bytes, bytes]:
    return dict(pq.read_schema(path).metadata or {})


def _rewrite(path: Path, tbl: pa.Table, meta: dict[bytes, bytes]) -> None:
    pq.write_table(tbl.replace_schema_metadata(meta), path)


# ── format detection / fixture parity ────────────────────────────────────


def test_detect_format(tmp_path: Path, fixtures: Path) -> None:
    assert detect_format(fixtures / "basic.csv") == "text"
    assert detect_format(fixtures / "basic.parquet") == "parquet"
    empty = tmp_path / "empty"
    empty.write_bytes(b"")
    assert detect_format(empty) == "text"
    assert output_format("x.parquet") == "parquet"
    assert output_format("x.PARQUET") == "parquet"
    assert output_format("x.csv") == "text"
    assert output_format("x.csv", "parquet") == "parquet"
    with pytest.raises(ValueError):
        output_format("x.csv", "xml")


def test_fixture_parquet_has_the_text_hash(fixtures: Path, expected) -> None:
    pq_table = read_cut_file(fixtures / expected["basic_parquet"])
    assert payload_sha256(pq_table) == expected["basic_payload_sha256"]
    assert (
        payload_sha256(read_cut_file(fixtures / "basic.csv"))
        == (expected["basic_payload_sha256"])
    )
    assert _kv(fixtures / "basic.parquet")[KEY_FORMAT] == PARQUET_FORMAT.encode()


def test_parquet_roundtrip_layout(tmp_path: Path) -> None:
    table = CutTable(
        states=["Reservoir:a", "Battery:b"],
        rows=[
            CutRow(rhs=1.5, coeffs=[-2.0, 0.25], phase=1, iteration=None, scene=3),
            CutRow(rhs=-0.0, coeffs=[1e-300, -7.0], phase=2, iteration=4, scene=None),
        ],
        has_phase=True,
        has_iteration=True,
        has_scene=True,
    )
    path = write_cut_parquet(tmp_path / "t.parquet", table)
    schema = pq.read_schema(path)
    assert schema.names == [
        "phase",
        "iteration",
        "scene",
        "rhs",
        "Reservoir:a",
        "Battery:b",
    ]
    assert schema.field("phase").type == pa.int32()
    back = read_cut_file(path)
    assert back.rows[0].iteration is None and back.rows[1].scene is None
    assert payload_sha256(back) == payload_sha256(table)
    # no phase / iteration columns at all
    t2 = CutTable(states=["x"], rows=[CutRow(rhs=1.0, coeffs=[2.0], scene=1)])
    p2 = write_cut_parquet(tmp_path / "t2.parquet", t2)
    assert pq.read_schema(p2).names == ["scene", "rhs", "x"]
    assert payload_sha256(read_cut_file(p2)) == payload_sha256(t2)
    assert not (tmp_path / "t2.parquet.tmp").exists()  # atomic: tmp renamed


@pytest.mark.parametrize(
    "int_type",
    [pa.int8(), pa.int16(), pa.int32(), pa.int64(), pa.uint16(), pa.uint32()],
    ids=str,
)
def test_any_integer_width_accepted(tmp_path: Path, int_type: pa.DataType) -> None:
    """Index columns of any Arrow integer width read the same values."""
    tbl = pa.table(
        {
            "phase": pa.array([1, 2], int_type),
            "scene": pa.array([1, 1], int_type),
            "rhs": pa.array([1.0, 2.0]),
            "s": pa.array([3.0, 4.0]),
        }
    )
    p = tmp_path / "ints.parquet"
    pq.write_table(tbl, p)
    t = read_cut_file(p)
    assert [r.phase for r in t.rows] == [1, 2]
    assert [r.scene for r in t.rows] == [1, 1]


@pytest.mark.parametrize(
    "columns,match",
    [
        ({"rhs": pa.array([1.0], pa.float32()), "s": pa.array([1.0])}, "float64"),
        ({"rhs": pa.array([1.0]), "s": pa.array([1], pa.int32())}, "float64"),
        ({"rhs": pa.array([float("nan")]), "s": pa.array([1.0])}, "finite"),
        ({"rhs": pa.array([1.0]), "s": pa.array([float("inf")])}, "finite"),
        ({"rhs": pa.array([None], pa.float64()), "s": pa.array([1.0])}, "null"),
        ({"phase": pa.array([1.5]), "rhs": pa.array([1.0])}, "must be an integer type"),
        ({"s": pa.array([1.0])}, "rhs"),
        ({"bogus": pa.array([1]), "rhs": pa.array([1.0])}, "unexpected column"),
        (
            {"scene": pa.array([1]), "phase": pa.array([1]), "rhs": pa.array([1.0])},
            "out of order",
        ),
    ],
)
def test_bad_parquet_refused(tmp_path: Path, columns, match) -> None:
    p = tmp_path / "bad.parquet"
    pq.write_table(pa.table(columns), p)
    with pytest.raises(CutFormatError, match=match):
        read_cut_file(p)


def test_bad_state_headers_refused(tmp_path: Path) -> None:
    p = tmp_path / "bad.parquet"
    pq.write_table(pa.table({"rhs": pa.array([1.0]), "a\tb": pa.array([1.0])}), p)
    with pytest.raises(CutFormatError, match="bad state"):
        read_cut_file(p)
    arrays = [pa.array([1.0]), pa.array([1.0]), pa.array([2.0])]
    dup = pa.Table.from_arrays(arrays, names=["rhs", "s", "s"])
    pq.write_table(dup, p)
    with pytest.raises(CutFormatError, match="duplicate"):
        read_cut_file(p)


def test_unknown_parquet_format_and_garbage(tmp_path: Path, fixtures: Path) -> None:
    p = tmp_path / "f.parquet"
    tbl = pq.read_table(fixtures / "basic.parquet")
    _rewrite(p, tbl, {KEY_FORMAT: b"gtopt-cuts-parquet/9"})
    with pytest.raises(CutFormatError, match="unsupported"):
        read_cut_file(p)
    junk = tmp_path / "junk.parquet"
    junk.write_bytes(b"PAR1 not really parquet")
    with pytest.raises(CutFormatError, match="unreadable"):
        load_cut_file(junk)
    r = verify_cut_file(junk, [])
    assert not r.has_manifest and r.problems


# ── convert / verify parity / tamper detection ──────────────────────────


def test_convert_roundtrip_keeps_hash_and_signature(
    tmp_path: Path, fixtures: Path, key
) -> None:
    csv = _signed_csv(tmp_path, fixtures, key)
    trusted = _trusted(key)
    r_txt = verify_cut_file(csv, trusted)
    assert r_txt.trusted, r_txt.problems
    pqf = tmp_path / "cuts.parquet"
    assert _cli.main(["convert", str(csv), str(pqf)]) == 0
    assert detect_format(pqf) == "parquet"
    kv = _kv(pqf)
    assert kv[KEY_MANIFEST] == manifest_path_for(csv).read_bytes()
    assert kv[KEY_SIGNATURE] == signature_path_for(csv).read_bytes()
    assert not manifest_path_for(pqf).exists()
    r_pq = verify_cut_file(pqf, trusted)
    assert r_pq.trusted, r_pq.problems
    assert r_pq.payload_sha256 == r_txt.payload_sha256
    assert r_pq.manifest_sha256 == r_txt.manifest_sha256
    back = tmp_path / "back.csv"
    assert _cli.main(["convert", str(pqf), str(back)]) == 0
    r_back = verify_cut_file(back, trusted)
    assert r_back.trusted and r_back.payload_sha256 == r_txt.payload_sha256
    assert manifest_path_for(back).read_bytes() == manifest_path_for(csv).read_bytes()
    # explicit --to overrides the suffix
    odd = tmp_path / "odd.bin"
    assert _cli.main(["convert", str(csv), str(odd), "--to", "parquet"]) == 0
    assert detect_format(odd) == "parquet"
    assert verify_cut_file(odd, trusted).trusted
    # onto itself: refused
    assert _cli.main(["convert", str(csv), str(csv)]) == 2


def test_convert_unsigned_removes_stale_sidecars(
    tmp_path: Path, fixtures: Path
) -> None:
    src = tmp_path / "plain.csv"
    shutil.copy(fixtures / "basic.csv", src)
    out = tmp_path / "out.csv"
    manifest_path_for(out).write_text("stale", encoding="utf-8")
    signature_path_for(out).write_text("stale", encoding="utf-8")
    pqf = tmp_path / "plain.parquet"
    assert _cli.main(["convert", str(src), str(pqf)]) == 0
    assert KEY_MANIFEST not in _kv(pqf)
    assert _cli.main(["convert", str(pqf), str(out)]) == 0
    assert not manifest_path_for(out).exists()
    assert not signature_path_for(out).exists()
    assert verify_cut_file(pqf, []).problems[0].startswith("no provenance manifest")


def _tamper_table(path: Path, fn) -> None:
    tbl = pq.read_table(path)
    meta = dict(tbl.schema.metadata or {})
    _rewrite(path, fn(tbl), meta)


def _set_col(tbl: pa.Table, name: str, idx: int, delta: float) -> pa.Table:
    vals = tbl.column(name).to_pylist()
    vals[idx] += delta
    i = tbl.schema.get_field_index(name)
    return tbl.set_column(i, tbl.schema.field(i), pa.array(vals, pa.float64()))


@pytest.mark.parametrize(
    "tamper",
    [
        lambda t: _set_col(t, "rhs", 0, 1.0),
        lambda t: _set_col(t, "Reservoir:rsv1", 1, 1e-12),
        lambda t: t.slice(1),
    ],
    ids=["rhs", "coef", "row-drop"],
)
def test_tamper_certified_parquet(tmp_path: Path, fixtures: Path, key, tamper) -> None:
    csv = _signed_csv(tmp_path, fixtures, key)
    pqf = tmp_path / "c.parquet"
    assert _cli.main(["convert", str(csv), str(pqf)]) == 0
    _tamper_table(pqf, tamper)
    r = verify_cut_file(pqf, _trusted(key))
    assert r.signature_ok and not r.payload_ok and not r.trusted
    assert any("payload hash mismatch" in p for p in r.problems)


def test_tamper_manifest_and_signature_parquet(
    tmp_path: Path, fixtures: Path, key
) -> None:
    csv = _signed_csv(tmp_path, fixtures, key)
    pqf = tmp_path / "c.parquet"
    assert _cli.main(["convert", str(csv), str(pqf)]) == 0
    tbl = pq.read_table(pqf)
    meta = dict(tbl.schema.metadata or {})
    # manifest edit (keeps the payload hash): signature breaks
    m = json.loads(meta[KEY_MANIFEST])
    m["discount"]["annual_discount_rate"] = 0.5
    bad = dict(meta)
    bad[KEY_MANIFEST] = dump_manifest(m).encode()
    _rewrite(pqf, tbl, bad)
    r = verify_cut_file(pqf, _trusted(key))
    assert r.payload_ok and not r.signature_ok and not r.trusted
    # signature edit
    bad = dict(meta)
    bad[KEY_SIGNATURE] = _flip_sig(meta[KEY_SIGNATURE].decode()).encode()
    _rewrite(pqf, tbl, bad)
    assert not verify_cut_file(pqf, _trusted(key)).trusted
    # signature removed: unsigned
    bad = dict(meta)
    del bad[KEY_SIGNATURE]
    _rewrite(pqf, tbl, bad)
    r = verify_cut_file(pqf, _trusted(key))
    assert not r.has_signature and any("unsigned" in p for p in r.problems)
    # a foreign key does not verify
    other = generate_keypair()
    _rewrite(pqf, tbl, meta)
    assert not verify_cut_file(pqf, _trusted(other)).trusted
    assert verify_cut_file(pqf, _trusted(key)).trusted
    # malformed embedded manifest
    bad = dict(meta)
    bad[KEY_MANIFEST] = b"{not json"
    _rewrite(pqf, tbl, bad)
    r = verify_cut_file(pqf, _trusted(key))
    assert r.has_manifest and not r.trusted


@pytest.mark.parametrize("what", ["rhs", "coef", "row", "manifest", "sig", "nosig"])
def test_tamper_text(tmp_path: Path, fixtures: Path, key, what: str) -> None:
    csv = _signed_csv(tmp_path, fixtures, key)
    table = read_cut_csv(csv)
    mpath, spath = manifest_path_for(csv), signature_path_for(csv)
    if what == "rhs":
        table.rows[0].rhs += 1.0
        csv.write_text(write_cut_csv(table), encoding="utf-8")
    elif what == "coef":
        table.rows[0].coeffs[-1] *= 1.0 + 1e-15  # 12 -> 12.000000000000012
        csv.write_text(write_cut_csv(table), encoding="utf-8")
    elif what == "row":
        table.rows.pop()
        csv.write_text(write_cut_csv(table), encoding="utf-8")
    elif what == "manifest":
        text = mpath.read_text(encoding="utf-8").replace("gtopt_cuts", "x")
        mpath.write_text(text, encoding="utf-8")
    elif what == "sig":
        spath.write_text(_flip_sig(spath.read_text(encoding="utf-8")), encoding="utf-8")
    else:
        spath.unlink()
    r = verify_cut_file(csv, _trusted(key))
    assert not r.trusted


def test_parquet_sidecar_fallback(tmp_path: Path, fixtures: Path, key) -> None:
    csv = _signed_csv(tmp_path, fixtures, key)
    pqf = tmp_path / "side.parquet"
    write_cut_parquet(pqf, read_cut_csv(csv))  # no embedded manifest
    shutil.copy(manifest_path_for(csv), manifest_path_for(pqf))
    shutil.copy(signature_path_for(csv), signature_path_for(pqf))
    loaded = load_cut_file(pqf)
    assert not loaded.manifest_embedded and loaded.manifest_raw is not None
    assert verify_cut_file(pqf, _trusted(key)).trusted
    # the embedded copy wins over a (tampered) sidecar
    pq2 = tmp_path / "emb.parquet"
    assert _cli.main(["convert", str(csv), str(pq2)]) == 0
    manifest_path_for(pq2).write_text("{}", encoding="utf-8")
    assert verify_cut_file(pq2, _trusted(key)).trusted


def test_certify_parquet_embeds(tmp_path: Path, fixtures: Path, key) -> None:
    pqf = tmp_path / "c.parquet"
    write_cut_parquet(pqf, read_cut_csv(fixtures / "basic.csv"))
    keyf = tmp_path / "k.key"
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, keyf, trust / "k.pub")
    assert _cli.main(["certify", str(pqf), "--key", str(keyf)]) == 0
    assert KEY_MANIFEST in _kv(pqf) and KEY_SIGNATURE in _kv(pqf)
    assert not manifest_path_for(pqf).exists()
    assert _cli.main(["verify", str(pqf), "--trust-dir", str(trust), "--strict"]) == 0
    assert _cli.main(["inspect", str(pqf)]) == 0
    m = parse_manifest(_kv(pqf)[KEY_MANIFEST].decode())
    assert m["payload"]["file_sha256"] == ""
    assert m["status"] == "imported"


# ── internal SDDP Parquet files ──────────────────────────────────────────


def _internal(
    rows: list[dict[str, Any]], metadata: dict[bytes, bytes] | None = None
) -> pa.Table:
    coeff = pa.struct(
        [
            ("cls", pa.utf8()),
            ("var", pa.utf8()),
            ("uid", pa.int32()),
            ("val", pa.float64()),
        ]
    )
    schema = pa.schema(
        [
            ("type", pa.int8()),
            ("phase", pa.int32()),
            ("scene", pa.int32()),
            ("iteration", pa.int32()),
            ("extra", pa.int32()),
            ("rhs", pa.float64()),
            ("coeffs", pa.list_(coeff)),
        ],
        metadata=metadata,
    )
    return pa.Table.from_pylist(rows, schema=schema)


def _alpha(a: float) -> dict[str, Any]:
    return {"cls": "Sddp", "var": "alpha", "uid": 0, "val": a}


def _rsv(uid: int, v: float) -> dict[str, Any]:
    return {"cls": "Reservoir", "var": "efin", "uid": uid, "val": v}


def _internal_manifest() -> dict[str, Any]:
    return new_manifest(
        states=[
            state_entry("Reservoir:r1", "Reservoir", "r1", uid=1),
            state_entry("Reservoir:r2", "Reservoir", "r2", uid=2),
        ]
    )


def _internal_rows() -> list[dict[str, Any]]:
    def row(t, ph, it, rhs, co):
        return {
            "type": t,
            "phase": ph,
            "scene": 1,
            "iteration": it,
            "extra": -1,
            "rhs": rhs,
            "coeffs": co,
        }

    return [
        row(0, 1, 1, 200.0, [_alpha(2.0), _rsv(1, 4.0), _rsv(2, -1.0)]),
        row(0, 2, 1, 50.0, [_rsv(2, 3.0), _alpha(1.0)]),
        row(1, 1, 1, 9.0, [_rsv(1, 1.0)]),  # feasibility: skipped
        row(0, 1, 2, 1.0, [_rsv(1, 1.0)]),  # no alpha: skipped
        row(0, 1, 3, 1.0, [_alpha(0.0), _rsv(1, 1.0)]),  # alpha 0: skipped
        row(0, 1, 4, 1.0, [_alpha(1.0), _alpha(1.0)]),  # two alphas: skipped
        row(0, 1, 5, 1.0, [_alpha(1.0), _rsv(99, 1.0)]),  # unknown state
    ]


def test_internal_payload_rule(tmp_path: Path) -> None:
    m = _internal_manifest()
    t = table_from_internal(_internal(_internal_rows()), m, tmp_path / "x")
    assert t.has_phase and t.has_iteration and t.has_scene
    assert len(t.rows) == 2
    r1 = t.rows[0]
    assert r1.rhs == 100.0
    assert dict(zip(t.states, r1.coeffs)) == {"Reservoir:r1": -2.0, "Reservoir:r2": 0.5}
    r2 = t.rows[1]
    assert dict(zip(t.states, r2.coeffs)) == {"Reservoir:r1": 0.0, "Reservoir:r2": -3.0}
    expected = CutTable(
        states=["Reservoir:r2", "Reservoir:r1"],
        rows=[
            CutRow(rhs=100.0, coeffs=[0.5, -2.0], phase=1, iteration=1, scene=1),
            CutRow(rhs=50.0, coeffs=[-3.0, 0.0], phase=2, iteration=1, scene=1),
        ],
        has_phase=True,
        has_iteration=True,
    )
    assert payload_sha256(t) == payload_sha256(expected)  # order independent
    with pytest.raises(CutFormatError, match="without 'coeffs'"):
        table_from_internal(
            pa.table({"type": [0], "phase": [1], "rhs": [1.0]}), m, Path("x")
        )


def test_internal_with_manifest_verifies_and_detects_tamper(
    tmp_path: Path, key
) -> None:
    m = _internal_manifest()
    t = table_from_internal(_internal(_internal_rows()), m, tmp_path / "x")
    m["payload"]["canonical_sha256"] = payload_sha256(t)
    raw = dump_manifest(m).encode()
    meta = {
        KEY_MANIFEST: raw,
        KEY_SIGNATURE: sign(raw, key, "sddp_cuts.parquet").encode(),
        b"version": b"4",
    }
    path = tmp_path / "sddp_cuts.parquet"
    pq.write_table(_internal(_internal_rows(), meta), path)
    loaded = load_cut_file(path)
    assert loaded.fmt == "internal" and loaded.manifest_embedded
    r = verify_cut_file(path, _trusted(key))
    assert r.trusted, r.problems
    assert r.payload_sha256 == payload_sha256(t)
    # a ROW edit in the internal layout breaks the payload hash
    rows = _internal_rows()
    rows[0]["rhs"] = 202.0
    pq.write_table(_internal(rows, meta), path)
    assert not verify_cut_file(path, _trusted(key)).payload_ok
    rows = _internal_rows()
    rows[1]["coeffs"][0]["val"] = 3.5
    pq.write_table(_internal(rows, meta), path)
    assert not verify_cut_file(path, _trusted(key)).payload_ok
    pq.write_table(_internal(_internal_rows()[1:], meta), path)
    assert not verify_cut_file(path, _trusted(key)).payload_ok
    # convert the internal file to the certified layout: same hash, signature
    pq.write_table(_internal(_internal_rows(), meta), path)
    cert = tmp_path / "cert.parquet"
    assert _cli.main(["convert", str(path), str(cert)]) == 0
    rc = verify_cut_file(cert, _trusted(key))
    assert rc.trusted and rc.payload_sha256 == r.payload_sha256
    # certify refuses the internal layout
    keyf = tmp_path / "k.key"
    write_keypair(key, keyf, tmp_path / "k.pub")
    assert _cli.main(["certify", str(path), "--key", str(keyf)]) == 1


def test_internal_without_manifest(tmp_path: Path) -> None:
    path = tmp_path / "plain.parquet"
    pq.write_table(_internal(_internal_rows()), path)
    loaded = load_cut_file(path)
    assert loaded.fmt == "internal" and loaded.table is None
    with pytest.raises(CutFormatError, match="without a manifest"):
        read_cut_file(path)
    r = verify_cut_file(path, [])
    assert not r.has_manifest
    assert _cli.main(["convert", str(path), str(tmp_path / "o.csv")]) == 1
    assert _cli.main(["inspect", str(path)]) == 0
    # a broken manifest is reported, not a crash
    pq.write_table(_internal(_internal_rows(), {KEY_MANIFEST: b"{nope"}), path)
    assert load_cut_file(path).table is None
    assert not verify_cut_file(path, []).trusted
