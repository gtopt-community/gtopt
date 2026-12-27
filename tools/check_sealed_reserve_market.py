#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reserve-market offers in the clear, as raw + mapping, and sealed.

Every mode solves the same case three ways and compares the PUBLIC
results:

1. the gtopt-form book in the clear (the case as committed);
2. the raw offer table + plaintext mapping in the clear, with
   ``--lp-debug``: confidential mode must stay off and an LP file must be
   written (plaintext is the validation mode, every feature available);
3. the raw offer table sealed (Parquet or CSV ``.gtseal``) + the same
   plaintext mapping + a sealed operator delta, plus one unmapped row:
   confidential market mode, the unmapped row only in the sealed rejects,
   no sentinel (offer price 987654.321, delta 123456.789) and no model or
   core file anywhere.

``--case-json cases/rm_4b_hard/rm_4b_hard.json`` (small e2e, the
``rm_4b_*`` cases): run 1 must also match the committed goldens, the
sealed audit (decrypted by the Python twin) must hold the sentinels, and
a fourth run with ``--encrypt-outputs`` must leave only sealed outputs
(plus run metadata) whose decryption equals run 3.

``--ieee118`` (large integration, slow): the synthetic IEEE 118 market
day of ``check_reserve_market_ieee118.py`` (``hard_priority``, CEN
blocks, hour-ending raw hours 1..24); run 1 must pass that script's
checks and the decrypted sealed audit its audit checks.

Exit 0 = pass, 1 = check failed, 2 = run / input error, 77 = skipped (the
solver is not available).
"""

from __future__ import annotations

import argparse
import copy
import csv
import io
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position  # after the sys.path setup above
import check_reserve_market_ieee118 as base
from gtopt_cuts import signing
from gtopt_shared import sealed_file as sf

# pylint: enable=wrong-import-position

PRICE_SENTINELS = ("987654.32",)
SENTINEL_PRICE = 987654.321
DELTA_SENTINEL = 123456.789
SENTINEL_TEXTS = ("987654.32", "123456.78", "123456.79")
CONFIDENTIAL_OUTPUTS = (
    "payment_sol",
    "payment_total_sol",
    "clearing_price_sol",
    "priority_dual",
    "_offer_audit",
    "_offer_results",
    "_raw_offer_rejects",
    "_offered_mw",
)
# Column of the public summary that confidential mode seals apart
# (``<market>_offered_mw``): bidder data, sealed like a price.
SEALED_SUMMARY_COLUMN = "offered_mw"
PUBLIC_DUAL_CLASSES = ("Bus", "Line")
METADATA = ("solution.csv", "solver_status.json", "pricing.csv", "README.md")
MODEL_SUFFIXES = (".lp", ".mps", ".ilp", ".iis", ".lp.gz", ".lp.zst")
# Outputs that pin ONE optimal vertex of the market MIP: the rm_4b_* cases
# have alternate optima of the same objective (tied offers, BESS timing,
# the relaxed commitment of the evening blocks), and CPLEX and HiGHS (even
# one HiGHS release on two machines) return different awards, payments,
# bidder MW, commitment and dispatch.  Against the generic output/ golden
# (not the running solver's own) they are checked for shape (header,
# finite values) and, for the SUMMED ones, their total over the day (the
# same at every optimum seen: CPLEX 22.1, HiGHS 1.16.0 / 1.16.1 on several
# machines); a per-solver output_<solver>/ golden compares them in full.
# Everything else (objective, status, clearing prices, priority duals,
# requirements, audit, public summary) is compared in full always.
VERTEX_OUTPUTS = (
    "generation_sol",
    "award_sol",
    "payment_sol",
    "payment_total_sol",
    "bidder_mw_sol",
    "status_sol",
)
VERTEX_SUMMED = (
    "generation_sol",
    "payment_sol",
    "payment_total_sol",
    "bidder_mw_sol",
    "status_sol",
)
TOL = 1e-6
# Solver flags of every solve compared against a golden or another run.
DETERMINISTIC = ["--set", "solver_options.deterministic_parallel=true"]


_SIGNER: list = []  # the bidder minisign key of this run (signs every seal)


def _keys(work: Path) -> tuple[Path, bytes]:
    """Operator X25519 key (``operator.key``) and a bidder minisign key whose
    public half is the allow-list ``signers/`` next to it."""
    sk = sf.generate_secret_key()
    key = work / "operator.key"
    if key.exists():
        key.unlink()
    sf.write_private_file(key, sf.format_secret_key(sk).encode("ascii"))
    # gtopt refuses a group- or world-writable allow-list (directory or
    # key file): set the modes explicitly, whatever the umask (002 on
    # hosts with per-user groups).
    os.chmod(key, 0o600)
    signers = work / "signers"
    signers.mkdir(exist_ok=True)
    os.chmod(signers, 0o700)
    bidder = signing.generate_keypair()
    pub = signers / "bidder.pub"
    pub.write_text(signing.public_key_text(bidder), encoding="ascii")
    os.chmod(pub, 0o644)
    _SIGNER[:] = [bidder]
    return key, sk


def _seal(path: Path, data: bytes, role: str, pk: bytes) -> None:
    """Seal ``data`` to ``pk`` and sign the ciphertext (``.minisig``)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    sealed = sf.seal(data, role, [pk])
    path.write_bytes(sealed)
    if _SIGNER:
        Path(str(path) + ".minisig").write_text(
            signing.sign(sealed, _SIGNER[0], file_name=path.name),
            encoding="ascii",
        )


def _parquet_bytes(rows: list[dict], numeric: tuple[str, ...]) -> bytes:
    cols = list(rows[0].keys())
    arrays = {}
    for c in cols:
        vals = [r[c] for r in rows]
        arrays[c] = (
            pa.array([float(v) for v in vals], pa.float64())
            if c in numeric
            else pa.array([str(v) for v in vals], pa.string())
        )
    buf = io.BytesIO()
    pq.write_table(pa.table(arrays), buf)
    return buf.getvalue()


def _run(
    gtopt: str, files: list[Path], out: Path, key: Path | None, extra: list[str]
) -> subprocess.CompletedProcess[str]:
    if out.exists():
        shutil.rmtree(out)
    cmd = [gtopt, *map(str, files), "--output-directory", str(out)]
    if key is not None:
        cmd += ["--decrypt-key-file", str(key)]
        cmd += ["--bidder-keys-dir", str(key.parent / "signers")]
    cmd += extra
    env = dict(os.environ)
    env.setdefault("GTOPT_SOLVER", "cplex")
    return subprocess.run(
        cmd, cwd=out.parent, env=env, capture_output=True, text=True, check=False
    )


def _files(root: Path) -> list[Path]:
    return [p for p in root.rglob("*") if p.is_file()] if root.exists() else []


def _leaks(roots: list[Path], extra_text: str = "") -> list[str]:
    bad = [
        str(p)
        for root in roots
        for p in _files(root)
        if any(s.encode() in p.read_bytes() for s in SENTINEL_TEXTS)
    ]
    if any(s in extra_text for s in SENTINEL_TEXTS):
        bad.append("<gtopt stdout / stderr>")
    return bad


def _model_files(roots: list[Path]) -> list[str]:
    return [
        str(p)
        for root in roots
        for p in _files(root)
        if p.name.endswith(MODEL_SUFFIXES)
        or p.name == "core"
        or p.name.startswith("core.")
    ]


def _confidential(rel: Path) -> bool:
    """Mirror of the C++ confidential-mode output policy
    (``price_revealing_output`` + the market's own sealed tables): every
    reduced cost, every dual but the bus / line ones, the clearing price,
    the payments, the audit, the offer results and the rejects."""
    name = rel.name
    if any(c in name for c in CONFIDENTIAL_OUTPUTS):
        return True
    if "_cost_s" in name or name.endswith("_cost.parquet"):
        return True
    cls = rel.parent.name
    return ("_dual_s" in name or "_dual.parquet" in name) and (
        cls not in PUBLIC_DUAL_CLASSES
    )


def _table_rows(data: bytes, name: str) -> list[dict[str, str]]:
    """Rows of a market table (Parquet or CSV bytes; the tables follow
    ``output_format``) as ``{column: text}``."""
    if name.endswith(".parquet"):
        return [
            {k: "" if v is None else str(v) for k, v in row.items()}
            for row in pq.read_table(pa.BufferReader(data)).to_pylist()
        ]
    return list(csv.DictReader(io.StringIO(data.decode())))


def _find_table(stem: Path, suffix: str = "") -> Path | None:
    """``<stem>.parquet<suffix>`` or ``<stem>.csv<suffix>``."""
    for ext in (".parquet", ".csv"):
        cand = stem.with_name(stem.name + ext + suffix)
        if cand.exists():
            return cand
    return None


def _sealed_table(
    out: Path, stem: str, sk: bytes
) -> tuple[Path | None, list[dict[str, str]]]:
    """Decrypt ``<out>/<stem>.(parquet|csv).gtseal`` (role ``output:<rel>``)."""
    path = _find_table(out / stem, sf.FILE_SUFFIX)
    if path is None:
        return None, []
    rel = path.relative_to(out).as_posix()[: -len(sf.FILE_SUFFIX)]
    data = sf.open_sealed(path.read_bytes(), sk, f"output:{rel}")
    return path, _table_rows(data, rel)


def _read_csv(text: str) -> tuple[list[str], list[list[str]]]:
    rows = list(csv.reader(io.StringIO(text)))
    return (rows[0], rows[1:]) if rows else ([], [])


def _num(v: str) -> float | str:
    try:
        return float(v)
    except ValueError:
        return v


def _rows_equal(a: str, b: str) -> bool:
    ha, ra = _read_csv(a)
    hb, rb = _read_csv(b)
    if ha != hb or len(ra) != len(rb):
        return False
    for x, y in zip(ra, rb):
        for u, v in zip(x, y):
            nu, nv = _num(u), _num(v)
            if isinstance(nu, float) and isinstance(nv, float):
                if not math.isclose(nu, nv, rel_tol=1e-6, abs_tol=TOL):
                    return False
            elif u != v:
                return False
    return True


def _drop_column(text: str, column: str) -> str:
    """CSV ``text`` without ``column`` (unchanged when absent)."""
    header, rows = _read_csv(text)
    if column not in header:
        return text
    i = header.index(column)
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(header[:i] + header[i + 1 :])
    w.writerows(r[:i] + r[i + 1 :] for r in rows)
    return buf.getvalue()


def _drop_zero_rows(text: str) -> str:
    """Long-form CSV ``text`` without the rows whose ``value`` is 0: an
    output lists every cell (dense, the default) or leaves the zeros out,
    and the goldens are of the second kind."""
    header, rows = _read_csv(text)
    if not header or header[-1] != "value":
        return text
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(header)
    w.writerows(r for r in rows if _num(r[-1]) != 0.0)
    return buf.getvalue()


def _summary_ok(public: str, golden: str) -> bool:
    """Confidential public summary: the golden one without the sealed
    ``offered_mw`` column."""
    if SEALED_SUMMARY_COLUMN in _read_csv(public)[0]:
        return False
    return _rows_equal(public, _drop_column(golden, SEALED_SUMMARY_COLUMN))


def _award_subset_ok(public: str, golden: str) -> bool:
    """Public award rows are the golden rows of awarded offers; every
    golden row left out is zero."""
    hp, rp = _read_csv(public)
    hg, rg = _read_csv(golden)
    if hp != hg:
        return False
    key = hg.index("uid")
    val = hg.index("value")
    shown = {r[key] for r in rp}
    gold = {tuple(r[:val]): float(r[val]) for r in rg}
    for r in rp:
        g = gold.get(tuple(r[:val]))
        if g is None or not math.isclose(g, float(r[val]), rel_tol=1e-6, abs_tol=TOL):
            return False
    return all(abs(v) <= TOL for k, v in gold.items() if k[key] not in shown)


def _same_shape(a: str, b: str, *, total: bool) -> bool:
    """Same header and finite values (long-form outputs drop zero cells, so
    the row sets of two optima differ); ``total``: the same sum of
    ``value`` too.  The part of a vertex-specific output every optimum
    shares."""
    ha, ra = _read_csv(a)
    hb, rb = _read_csv(b)
    if ha != hb or "value" not in ha:
        return ha == hb and len(ra) == len(rb)
    val = ha.index("value")
    va = [float(r[val]) for r in ra]
    if not all(math.isfinite(v) for v in va):
        return False
    if not total:
        return True
    vb = sum(float(r[val]) for r in rb)
    return math.isclose(sum(va), vb, rel_tol=1e-6, abs_tol=1e-4)


def _solution_equal(a: str, b: str, *, confidential: bool = False) -> bool:
    """Status and objective of ``solution.csv`` (timings, versions vary).
    ``confidential``: ``a`` is a confidential-mode run, whose objective is
    withheld (empty ``obj_value``)."""
    ra = list(csv.DictReader(io.StringIO(a)))
    rb = list(csv.DictReader(io.StringIO(b)))
    if len(ra) != len(rb):
        return False
    for x, y in zip(ra, rb):
        if x["status_name"] != y["status_name"]:
            return False
        if confidential:
            if x["obj_value"].strip():
                return False
        elif not math.isclose(
            float(x["obj_value"]), float(y["obj_value"]), rel_tol=1e-6
        ):
            return False
    return True


_PER_PHASE_NAME = re.compile(r"(?P<stem>.+_s\d+)_p(?P<phase>\d+)\.csv")


def _out_csv(out: Path, rel: Path) -> str | None:
    """Text of the output ``out / rel`` named as in a golden, whatever the
    run's ``output_partition``: a golden ``<field>_s<S>_p<P>.csv`` (the
    per_phase layout) is also found as the per_scene ``<field>_s<S>.csv``,
    whose rows of phase ``P`` are taken and whose ``phase`` column is
    dropped.  None when neither exists."""
    o = out / rel
    if o.exists():
        return o.read_text()
    m = _PER_PHASE_NAME.fullmatch(rel.name)
    if m is None:
        return None
    scene_file = out / rel.parent / f"{m['stem']}.csv"
    if not scene_file.exists():
        return None
    header, rows = _read_csv(scene_file.read_text())
    if "phase" not in header:
        return None
    i = header.index("phase")
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(header)
    w.writerows(r for r in rows if r[i] == m["phase"])
    return _drop_column(buf.getvalue(), "phase")


def _compare_public(
    out: Path, golden: Path, *, plaintext: bool = False, vertex_exact: bool = True
) -> list[str]:
    """Public outputs of ``out`` against ``golden``.  ``plaintext``: ``out``
    is a run in the clear (every output compared, but the audit, whose
    prices carry the sentinel).  ``vertex_exact=False``: ``golden`` comes
    from another solver or machine, so the ``VERTEX_OUTPUTS`` are compared
    for shape and day totals only (``_same_shape``)."""
    fails = []
    for g in sorted(golden.rglob("*.csv")):
        rel = g.relative_to(golden)
        if plaintext and "_offer_audit" in g.name:
            continue
        text = _out_csv(out, rel)
        if not plaintext and _confidential(rel):
            if text is not None:
                fails.append(f"confidential output written in plaintext: {rel}")
            continue
        if text is None:
            fails.append(f"missing public output {rel}")
            continue
        if g.name == "solution.csv":
            ok = _solution_equal(text, g.read_text(), confidential=not plaintext)
        elif not vertex_exact and any(v in g.name for v in VERTEX_OUTPUTS):
            ok = _same_shape(
                text,
                g.read_text(),
                total=any(v in g.name for v in VERTEX_SUMMED),
            )
        elif "award_sol" in g.name and not plaintext:
            ok = _award_subset_ok(text, g.read_text())
        elif "_public_summary" in g.name and not plaintext:
            ok = _summary_ok(text, g.read_text())
        else:
            ok = _rows_equal(_drop_zero_rows(text), _drop_zero_rows(g.read_text()))
        if not ok:
            fails.append(f"public output differs from the golden: {rel}")
    return fails


# ── raw offers + plaintext mapping ────────────────────────────────────────

CEN_BLOCKS = [
    ("B1", 0, 6),
    ("B2", 6, 10),
    ("B3", 10, 17),
    ("B4", 17, 21),
    ("B5", 21, 24),
]
# Price-only raw offers (default offer_quantity_source = "availability",
# as CEN SSCC): no mw column, the quantity is the capacity rows' Ō.
RAW_SCHEMA = "reserve_market_raw_prices/1"
RAW_COLUMNS = ("config_id", "service", "day", "hour", "band", "price", "owner")
UNMAPPED_ID = "CFG-UNMAPPED-7"


def _market_blocks(m: dict) -> list[tuple[str, int, int]]:
    if m.get("rules") == "cen":
        return CEN_BLOCKS
    blocks = m.get("block_array") or [{"name": "ALL"}]
    return [
        (b["name"], int(b.get("start_hour", 0)), int(b.get("end_hour", 24)))
        for b in blocks
    ]


def _to_raw(m: dict, hour_base: int) -> list[dict]:
    """Move the gtopt-form offers of market ``m`` into raw rows.

    ``m`` becomes the plaintext mapping: market ids on configurations and
    services, ``raw_offer_table`` instead of ``offer_array``; the capacity
    rows (the computed availability) stay as they are: the raw rows carry
    prices only.
    """
    for c in m["configuration_array"]:
        c["market_id"] = f"ID-{c['name']}"
    for s in m["service_array"]:
        s["market_id"] = f"S-{s['name']}"
    owner = {c["name"]: c["participant"] for c in m["configuration_array"]}
    hours = {b: range(lo, hi) for b, lo, hi in _market_blocks(m)}
    rows = []
    for o in m.pop("offer_array"):
        for h in hours[o["block"]]:
            rows.append(
                {
                    "config_id": f"ID-{o['configuration']}",
                    "service": f"S-{o['service']}",
                    "day": 0,
                    "hour": h + hour_base,
                    "band": 1,
                    "price": float(o["price"]),
                    "owner": owner[o["configuration"]],
                }
            )
    if rows:  # bands 2 and 3: dropped by the expansion
        rows.append({**rows[0], "band": 2, "price": 0.0})
        rows.append({**rows[0], "band": 3})
    m["raw_offer_table"] = f"{m['name']}_raw_offers"
    return rows


def _raw_csv(rows: list[dict]) -> bytes:
    buf = io.StringIO()
    buf.write(f"# gtopt_schema: {RAW_SCHEMA}\n")
    w = csv.DictWriter(buf, fieldnames=RAW_COLUMNS, lineterminator="\n")
    w.writeheader()
    w.writerows(rows)
    return buf.getvalue().encode()


def _raw_parquet(rows: list[dict]) -> bytes:
    types = {"day": pa.int32(), "hour": pa.int32(), "band": pa.int32()}
    types |= {"price": pa.float64()}
    table = pa.table(
        {
            c: pa.array([r[c] for r in rows], types.get(c, pa.string()))
            for c in RAW_COLUMNS
        }
    ).replace_schema_metadata({"gtopt_schema": RAW_SCHEMA})
    buf = io.BytesIO()
    pq.write_table(table, buf)
    return buf.getvalue()


def _prepare_raw(
    planning: dict,
    dirs: dict[str, Path],
    pk: bytes,
    *,
    hour_base: int,
    sealed_format: str,
) -> dict[str, list[Path]]:
    """Write the plaintext-raw and the sealed-raw variants of a case.

    Returns the planning files of each run.  The plaintext variant keeps
    the operator delta in the clear; the sealed one moves it to a sealed
    planning file and adds one unmapped row (discarded in confidential
    mode, listed only in the sealed rejects).
    """
    raw = copy.deepcopy(planning)
    rmo = raw["options"].setdefault("reserve_market_options", {})
    if hour_base:
        rmo["raw_hour_base"] = hour_base
    tables: dict[str, list[dict]] = {}
    for m in raw["system"]["reserve_market_array"]:
        tables[m["raw_offer_table"]] = _to_raw(m, hour_base)

    files: dict[str, list[Path]] = {}
    # (2) plaintext raw + plaintext mapping
    d = dirs["raw_plain"]
    case = copy.deepcopy(raw)
    case["options"]["input_directory"] = str(d / "input")
    for name, rows in tables.items():
        p = d / "input" / "ReserveMarket" / f"{name}.csv"
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(_raw_csv(rows))
    (d / "case.json").write_text(json.dumps(case))
    files["raw_plain"] = [d / "case.json"]

    # (3) sealed raw + plaintext mapping + sealed delta
    d = dirs["raw_sealed"]
    case = copy.deepcopy(raw)
    case["options"]["input_directory"] = str(d / "input")
    deltas = case["options"]["reserve_market_options"].pop("delta_array", [])
    for name, rows in tables.items():
        extra = {**rows[0], "config_id": UNMAPPED_ID} if rows else None
        rows = rows + ([extra] if extra else [])
        ext = ".parquet" if sealed_format == "parquet" else ".csv"
        data = _raw_parquet(rows) if ext == ".parquet" else _raw_csv(rows)
        _seal(
            d / "input" / "ReserveMarket" / f"{name}{ext}.gtseal",
            data,
            f"table:ReserveMarket/{name}{ext}",
            pk,
        )
    (d / "case.json").write_text(json.dumps(case))
    files["raw_sealed"] = [d / "case.json"]
    if deltas:
        delta = {"options": {"reserve_market_options": {"delta_array": deltas}}}
        _seal(
            d / "delta.json.gtseal",
            json.dumps(delta).encode(),
            "planning:delta.json",
            pk,
        )
        files["raw_sealed"].append(d / "delta.json.gtseal")
    return files


def _plain_equal(a: Path, b: Path, skip: tuple[str, ...]) -> list[str]:
    """Every CSV of run ``b`` equals run ``a`` (both in the clear)."""
    fails = []
    for g in sorted(b.rglob("*.csv")):
        rel = g.relative_to(b)
        if any(s in g.name for s in skip):
            continue
        o = a / rel
        if not o.exists():
            fails.append(f"missing {rel}")
        elif g.name == "solution.csv":
            if not _solution_equal(o.read_text(), g.read_text()):
                fails.append(f"differs: {rel}")
        elif not _rows_equal(o.read_text(), g.read_text()):
            fails.append(f"differs: {rel}")
    return fails


def _logs(proc: subprocess.CompletedProcess[str], out: Path) -> str:
    text = proc.stdout + proc.stderr
    return text + "".join(f.read_text() for f in (out / "logs").glob("*.log"))


def _three_runs(
    gtopt: str,
    planning: dict,
    work: Path,
    *,
    hour_base: int,
    sealed_format: str,
    extra: list[str],
) -> tuple[list[str], dict[str, Path], bytes, Path, dict[str, list[Path]]]:
    """(1) plaintext gtopt-form book, (2) plaintext raw + mapping with
    lp_debug, (3) sealed raw + mapping: public results must agree."""
    fails: list[str] = []
    dirs = {k: work / k for k in ("book", "raw_plain", "raw_sealed", "encrypted")}
    for d in dirs.values():
        d.mkdir(parents=True)
    key, sk = _keys(work)
    pk = sf.public_key_of(sk)

    # (1) the case as given, in the clear.
    book = copy.deepcopy(planning)
    (dirs["book"] / "case.json").write_text(json.dumps(book))
    out_book = dirs["book"] / "out"
    proc = _run(gtopt, [dirs["book"] / "case.json"], out_book, None, extra)
    if proc.returncode != 0:
        raise RuntimeError(f"book run failed: {proc.stderr[-2000:]}")

    files = _prepare_raw(
        planning,
        dirs,
        pk,
        hour_base=hour_base,
        sealed_format=sealed_format,
    )

    # (2) plaintext raw: every debug feature stays available.
    out_plain = dirs["raw_plain"] / "out"
    proc = _run(
        gtopt,
        files["raw_plain"],
        out_plain,
        None,
        [
            *extra,
            "--lp-debug",
            "--set",
            f"log_directory={dirs['raw_plain'] / 'lpdebug'}",
        ],
    )
    if proc.returncode != 0:
        raise RuntimeError(f"plaintext raw run failed: {proc.stderr[-2000:]}")
    if "confidential market mode" in _logs(proc, out_plain):
        fails.append("plaintext raw run entered confidential market mode")
    if not _model_files([dirs["raw_plain"]]):
        fails.append("plaintext raw run with --lp-debug wrote no LP file")
    fails += [
        f"plaintext raw vs book: {f}"
        for f in _plain_equal(
            out_plain, out_book, ("_offer_audit", "_raw_offer_rejects")
        )
    ]

    # (3) sealed raw: public outputs as in the clear, nothing leaks.
    out_sealed = dirs["raw_sealed"] / "out"
    proc = _run(gtopt, files["raw_sealed"], out_sealed, key, extra)
    if proc.returncode != 0:
        raise RuntimeError(f"sealed raw run failed: {proc.stderr[-2000:]}")
    log = _logs(proc, out_sealed)
    if "confidential market mode" not in log:
        fails.append("the sealed run did not report confidential market mode")
    fails += [f"sealed raw vs book: {f}" for f in _compare_public(out_sealed, out_book)]
    fails += [f"sentinel leaked: {p}" for p in _leaks([dirs["raw_sealed"]], log)]
    fails += [f"model / core file: {p}" for p in _model_files([dirs["raw_sealed"]])]
    for m in planning["system"]["reserve_market_array"]:
        stem = f"ReserveMarket/{m['name']}_offered_mw"
        if _sealed_table(out_sealed, stem, sk)[0] is None:
            fails.append(f"missing {stem}.(parquet|csv).gtseal")
        stem = f"ReserveMarket/{m['name']}_raw_offer_rejects"
        rej, rows = _sealed_table(out_sealed, stem, sk)
        if rej is None:
            fails.append(f"missing {stem}.(parquet|csv).gtseal")
            continue
        if not any(
            r.get("config_id") == UNMAPPED_ID
            and r.get("reason", "").startswith("unmapped_configuration")
            for r in rows
        ):
            fails.append("the sealed rejects lack the unmapped row")
    return fails, dirs, sk, key, files


# ── small e2e: rm_4b_* ────────────────────────────────────────────────────


def _removed_offer(out: Path, market: str) -> tuple[str, str, str] | None:
    """An offer the market rules removed, from the offer audit of ``out``."""
    audit = _find_table(out / "ReserveMarket" / f"{market}_offer_audit")
    if audit is None:
        return None
    for r in _table_rows(audit.read_bytes(), audit.name):
        if r["decision"] == "removed":
            return r["configuration"], r["service"], r["block"]
    return None


def _probe_removed_offer(
    gtopt: str, case_json: Path, work: Path, market: str
) -> tuple[str, str, str] | None:
    """Solve the case as committed and read the removed offer from its own
    audit: the sentinel does not depend on a committed golden."""
    probe = work / "probe"
    probe.mkdir()
    out = probe / "out"
    proc = _run(gtopt, [case_json], out, None, [])
    if proc.returncode != 0:
        raise RuntimeError(f"probe run failed: {proc.stderr[-2000:]}")
    return _removed_offer(out, market)


def _golden(case_dir: Path) -> tuple[Path | None, bool]:
    """The golden directory, and whether it is the running solver's own
    (``output_<solver>/``: every output compared) or the generic
    ``output/`` (``VERTEX_OUTPUTS`` compared for shape and totals)."""
    solver = os.environ.get("GTOPT_SOLVER", "cplex")
    own = case_dir / f"output_{solver}"
    if own.is_dir():
        return own, True
    generic = case_dir / "output"
    return (generic, False) if generic.is_dir() else (None, False)


def run_case(gtopt: str, case_json: Path, work: Path) -> list[str]:
    work = work / case_json.parent.name
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    planning = json.loads(case_json.read_text())
    markets = planning["system"]["reserve_market_array"]
    sentinel = _probe_removed_offer(gtopt, case_json, work, markets[0]["name"])
    for o in markets[0]["offer_array"]:
        if sentinel and (o["configuration"], o["service"], o["block"]) == sentinel:
            o["price"] = SENTINEL_PRICE
    # A sentinel delta on every (service, block): every group is pivotal
    # in these cases, so it moves no cap.
    rmo = planning["options"].setdefault("reserve_market_options", {})
    rmo.setdefault("delta_array", [])
    rmo["delta_array"] += [
        {"service": s["name"], "block": b, "delta": DELTA_SENTINEL}
        for s in markets[0]["service_array"]
        for b, _, _ in _market_blocks(markets[0])
    ]
    fails, dirs, sk, key, files = _three_runs(
        gtopt,
        planning,
        work,
        hour_base=0,
        sealed_format="parquet" if "hard" in case_json.stem else "csv",
        # As run_gtopt.cmake: the goldens pin one optimal vertex, and the
        # opportunistic parallel CPLEX solve picks a load-dependent one of
        # the degenerate day (book and raw runs then split the energy
        # differently over the hours, the same objective).
        extra=DETERMINISTIC,
    )
    if sentinel is None:
        fails.append("no removed offer to carry the price sentinel")
    out_book = dirs["book"] / "out"
    out_sealed = dirs["raw_sealed"] / "out"
    golden, vertex_exact = _golden(case_json.parent)
    if golden is None:
        fails.append("book vs golden: no golden (output_<solver>/ or output/)")
    else:
        fails += [
            f"book vs golden {golden.name}/: {f}"
            for f in _compare_public(
                out_book, golden, plaintext=True, vertex_exact=vertex_exact
            )
        ]

    # The sealed audit decrypts (Python twin of the C++ writer) and holds
    # the sentinels.
    for m in markets:
        stem = f"ReserveMarket/{m['name']}_offer_audit"
        sealed, rows = _sealed_table(out_sealed, stem, sk)
        if sealed is None:
            fails.append(f"missing {stem}.(parquet|csv).gtseal")
            continue
        prices = {float(r["price"]) for r in rows}
        deltas = {float(r["delta"]) for r in rows}
        if not any(math.isclose(v, SENTINEL_PRICE) for v in prices) or not any(
            math.isclose(v, DELTA_SENTINEL) for v in deltas
        ):
            fails.append("the sealed audit lacks the sentinels")

    # Every output sealed: decryption equals run (3).
    out_enc = dirs["encrypted"] / "out"
    proc = _run(
        gtopt, files["raw_sealed"], out_enc, key, [*DETERMINISTIC, "--encrypt-outputs"]
    )
    if proc.returncode != 0:
        return fails + [f"encrypted run failed: {proc.stderr[-2000:]}"]
    for p in _files(out_enc):
        rel = p.relative_to(out_enc).as_posix()
        if p.suffix == sf.FILE_SUFFIX:
            raw = sf.open_sealed(p.read_bytes(), sk, f"output:{rel[:-7]}")
            twin = out_sealed / rel[:-7]
            if (
                twin.exists()
                and twin.suffix == ".csv"
                and twin.name != "solution.csv"
                and not _rows_equal(raw.decode(), twin.read_text())
            ):
                fails.append(f"decrypted output differs: {rel}")
            continue
        if not (
            rel in METADATA
            or rel.startswith(("logs/", "gtopt_manifest", "gtopt_output"))
        ):
            fails.append(f"plaintext output with --encrypt-outputs: {rel}")
    fails += [f"sentinel leaked: {p}" for p in _leaks([out_enc], _logs(proc, out_enc))]

    # A tampered output and a wrong key are refused.
    some = next((p for p in _files(out_enc) if p.suffix == sf.FILE_SUFFIX), None)
    if some is not None:
        data = bytearray(some.read_bytes())
        data[-2] ^= 1
        try:
            sf.open_sealed(bytes(data), sk, None)
            fails.append("a tampered output was accepted")
        except sf.SealError:
            pass
        try:
            sf.open_sealed(some.read_bytes(), sf.generate_secret_key(), None)
            fails.append("another key opened an output")
        except sf.SealError:
            pass
    return fails


# ── large: IEEE 118 market day ────────────────────────────────────────────


def run_ieee118(gtopt: str, work: Path) -> list[str]:
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    planning = base.build_case("hard_priority")
    market = planning["system"]["reserve_market_array"][0]
    # The sentinel price on an offer the cap removes anyway (above θ + δ).
    for o in market["offer_array"]:
        if float(o["price"]) > base.THETA["ocgt"] + base.DELTA:
            o["price"] = float(PRICE_SENTINELS[0])  # 2 decimals: rules "cen"
            break
    extra = DETERMINISTIC
    fails, dirs, sk, _, _ = _three_runs(
        gtopt,
        planning,
        work,
        hour_base=1,  # CEN-style hour-ending numbering 1..24
        sealed_format="csv",
        extra=extra,
    )
    out_book = dirs["book"] / "out"
    fails += base.check_outputs(out_book, planning, "book")
    name = market["name"]
    sealed, rows = _sealed_table(
        dirs["raw_sealed"] / "out", f"ReserveMarket/{name}_offer_audit", sk
    )
    if sealed is None:
        fails.append("missing sealed audit")
    else:
        fails += base.check_audit(rows, market, "sealed")
    return fails


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--gtopt", required=True)
    ap.add_argument("--work-dir", type=Path)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--case-json", type=Path)
    mode.add_argument("--ieee118", action="store_true")
    args = ap.parse_args(argv)

    solver = os.environ.get("GTOPT_SOLVER", "cplex")
    listed = subprocess.run(
        [args.gtopt, "--solvers"], capture_output=True, text=True, check=False
    )
    if solver not in (listed.stdout + listed.stderr):
        print(f"SKIP: solver '{solver}' not available")
        return 77
    if (
        args.ieee118
        and solver != "cplex"
        and os.environ.get("GTOPT_LARGE_MIP_ANY_SOLVER") != "1"
    ):
        print(
            "SKIP: the IEEE 118 market day is a large MIP and runs with "
            "CPLEX only (GTOPT_LARGE_MIP_ANY_SOLVER=1 forces "
            f"'{solver}')"
        )
        return 77
    work = args.work_dir or Path(tempfile.mkdtemp(prefix="gtopt-sealed-"))
    try:
        if args.ieee118:
            fails = run_ieee118(args.gtopt, work)
        else:
            fails = run_case(args.gtopt, args.case_json.resolve(), work)
    except (OSError, RuntimeError, sf.SealError) as exc:
        print(f"run error: {exc}", file=sys.stderr)
        return 2
    for f in fails:
        print("FAIL:", f)
    print("PASS" if not fails else f"{len(fails)} failure(s)")
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
