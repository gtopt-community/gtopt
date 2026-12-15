# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network fingerprints in physical units (P0-5).
gtopt records, per stage, the SHA-256 of a canonical network table in
its run manifest (``"network_fingerprints"``).  gtopt-stability computes
the same hash from the same planning files before it simulates a block,
and refuses to run when the two differ.  This module

* mirrors the canonical text of ``acpf::canonical_row`` /
  ``acpf::network_fingerprint`` (``include/gtopt/ac_network.hpp``), so a
  table of rows can be re-hashed independently of the C++ code;
* holds THE Python row builder (``branch_row_per_unit``,
  ``bus_row_per_unit``, ``dc_row``), the operation-for-operation mirror
  of the C++ one, which the converters call for the rows of their source
  network (``test/fixtures/network_rows_golden.json`` pins both);
* reads the network fingerprints of a manifest (or of any JSON document
  with a ``network_fingerprints`` list, e.g. a stability report) and
  compares two of them stage by stage.

Units of a row: series r / x in Ohm/kV^2 (= p.u. on 1 MVA, the same
number for a line in Ohm on its kV and for one in p.u. on any base), the
pi charging b in MVAr at nominal voltage (bus rows: the shunt in MVAr at
1 p.u.), tap [-], shift [deg], bus kV.
"""

from __future__ import annotations

import hashlib
import json
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable

#: First line of the canonical text (``k_network_fingerprint_header``).
HEADER = "gtopt-network-v1"


@dataclass(frozen=True)
class NetworkRow:
    """One row of the canonical network table (``acpf::NetworkRow``)."""

    kind: str
    uid: int
    bus_a: int = 0
    bus_b: int = 0
    r: float = 0.0
    x: float = 0.0
    b: float = 0.0
    tap: float = 1.0
    shift_deg: float = 0.0
    kv: float = 0.0


def _num(value: float) -> str:
    # 7 significant digits (acpf::k_network_row_digits); -0 and 0 hash
    # alike (as the C++ side)
    return f"{(0.0 if value == 0.0 else value):.6e}"


def canonical_row(row: NetworkRow) -> str:
    """The hashed text of one row, identical to ``acpf::canonical_row``."""
    nums = (row.r, row.x, row.b, row.tap, row.shift_deg, row.kv)
    return " ".join(
        [row.kind, str(row.uid), str(row.bus_a), str(row.bus_b)]
        + [_num(v) for v in nums]
    )


# ── THE Python row builder (mirror of acpf::*_row_per_unit) ────────────────
#
# The converters compute the rows of their SOURCE network (pandapower,
# MATPOWER, PSS/E) here and nowhere else: no converter inlines row math.
# Every operation mirrors source/ac_network.cpp one for one (same
# operands, same order), so a row is bit-identical to the C++ one before
# the 7-digit rounding; test/fixtures/network_rows_golden.json pins it
# (test_ac_network.cpp and tests/test_network.py reproduce it byte for
# byte).


def branch_row_per_unit(
    uid: int,
    bus_a: int,
    bus_b: int,
    *,
    r: float,
    x: float,
    b: float = 0.0,
    tap: float = 1.0,
    shift_rad: float = 0.0,
    s_base_mva: float,
) -> NetworkRow:
    """One AC branch from p.u. values on ``s_base_mva`` (r, x, b total
    charging, tap, shift [rad]): ``acpf::branch_row_per_unit``."""
    return NetworkRow(
        kind="ac",
        uid=uid,
        bus_a=bus_a,
        bus_b=bus_b,
        r=r / s_base_mva,
        x=x / s_base_mva,
        b=b * s_base_mva,
        tap=tap,
        shift_deg=shift_rad * 180.0 / math.pi,
    )


def bus_row_per_unit(
    uid: int, b_shunt_pu: float, kv: float, s_base_mva: float
) -> NetworkRow:
    """One bus: the shunt in p.u. on ``s_base_mva``, nominal kV (0:
    unknown): ``acpf::bus_row_per_unit``."""
    return NetworkRow(kind="bus", uid=uid, b=b_shunt_pu * s_base_mva, kv=kv)


def dc_row(uid: int, bus_a: int, bus_b: int) -> NetworkRow:
    """One DC link (no impedance): ``acpf::dc_row``."""
    return NetworkRow(kind="dc", uid=uid, bus_a=bus_a, bus_b=bus_b)


def network_hash(rows: Iterable[NetworkRow]) -> str:
    """Hex SHA-256 of the canonical text (rows in canonical order)."""
    text = HEADER + "\n" + "".join(canonical_row(r) + "\n" for r in rows)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def sort_rows(rows: Iterable[NetworkRow]) -> list[NetworkRow]:
    """Canonical order: buses by uid, then lines (ac and dc) by uid."""
    rows = list(rows)
    buses = sorted((r for r in rows if r.kind == "bus"), key=lambda r: r.uid)
    lines = sorted((r for r in rows if r.kind != "bus"), key=lambda r: r.uid)
    return buses + lines


def load_network_fingerprints(path: Path) -> dict[int, dict[str, Any]]:
    """``stage_uid -> entry`` of the ``network_fingerprints`` of a JSON file."""
    data = json.loads(path.read_text(encoding="utf-8"))
    entries = data.get("network_fingerprints") if isinstance(data, dict) else None
    if not isinstance(entries, list):
        raise ValueError(f"{path}: no 'network_fingerprints' list")
    out: dict[int, dict[str, Any]] = {}
    for e in entries:
        out[int(e["stage_uid"])] = dict(e)
    return out


@dataclass(frozen=True)
class NetworkDiff:
    """A stage whose network differs (or exists on one side only)."""

    stage_uid: int
    a: str | None
    b: str | None

    def describe(self) -> str:
        """One line for the CLI."""
        if self.a is None or self.b is None:
            side = "A" if self.a is not None else "B"
            return f"stage {self.stage_uid}: only in {side}"
        return f"stage {self.stage_uid}: {self.a} != {self.b}"


def compare_network_fingerprints(
    a: dict[int, dict[str, Any]],
    b: dict[int, dict[str, Any]],
    stages: Iterable[int] | None = None,
) -> list[NetworkDiff]:
    """Stages whose network hashes differ (all stages, or ``stages``)."""
    keys = sorted(set(stages) if stages is not None else set(a) | set(b))
    diffs = []
    for s in keys:
        ha = a.get(s, {}).get("network")
        hb = b.get(s, {}).get("network")
        if ha != hb:
            diffs.append(NetworkDiff(s, ha, hb))
    return diffs


# ── network rows: read, write, field-level diff ─────────────────────────────

#: Numeric fields of a row, in canonical order.
ROW_FIELDS = ("r", "x", "b", "tap", "shift_deg", "kv")


def parse_canonical_row(text: str) -> NetworkRow:
    """The row of one canonical text line (inverse of ``canonical_row``)."""
    parts = text.split()
    if len(parts) != 4 + len(ROW_FIELDS):
        raise ValueError(f"not a canonical network row: {text!r}")
    nums = [float(v) for v in parts[4:]]
    return NetworkRow(
        kind=parts[0],
        uid=int(parts[1]),
        bus_a=int(parts[2]),
        bus_b=int(parts[3]),
        **dict(zip(ROW_FIELDS, nums)),
    )


def _row_of(item: Any) -> NetworkRow:
    if isinstance(item, str):
        return parse_canonical_row(item)
    if isinstance(item, dict):
        return NetworkRow(
            kind=str(item["kind"]),
            uid=int(item["uid"]),
            bus_a=int(item.get("bus_a", 0)),
            bus_b=int(item.get("bus_b", 0)),
            **{f: float(item[f]) for f in ROW_FIELDS if f in item},
        )
    raise ValueError(f"not a network row: {item!r}")


@dataclass(frozen=True)
class NetworkRows:
    """A network table read from a rows document."""

    rows: list[NetworkRow]
    declared: str | None  # the hash the document states, if any

    @property
    def network(self) -> str:
        """The hash recomputed from the rows."""
        return network_hash(sort_rows(self.rows))


def load_network_rows(path: Path) -> NetworkRows:
    """Rows of a ``{"algorithm", "network", "rows"}`` document.

    The format printed by ``gtopt_stab --fingerprint --rows`` (for a
    stability case or a gtopt planning) and written by
    ``write_network_rows``; ``rows`` holds canonical row strings or row
    objects (``kind``, ``uid``, ``bus_a``, ``bus_b``, ``r``, ...).
    """
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not isinstance(data.get("rows"), list):
        raise ValueError(f"{path}: no 'rows' list (use --fingerprint --rows)")
    algorithm = data.get("algorithm", HEADER)
    if algorithm != HEADER:
        raise ValueError(f"{path}: algorithm {algorithm!r}, expected {HEADER!r}")
    declared = data.get("network")
    return NetworkRows(
        rows=[_row_of(r) for r in data["rows"]],
        declared=str(declared) if declared is not None else None,
    )


def network_rows_document(rows: Iterable[NetworkRow]) -> dict[str, Any]:
    """The rows document of ``rows`` (rows parsed from gtopt's output).

    Re-serialises rows that gtopt built; never feed it rows computed in
    Python from physical data.
    """
    ordered = sort_rows(rows)
    return {
        "algorithm": HEADER,
        "network": network_hash(ordered),
        "rows": [canonical_row(r) for r in ordered],
    }


def write_network_rows(path: Path, rows: Iterable[NetworkRow]) -> str:
    """Write the rows document of ``rows``; return its hash."""
    doc = network_rows_document(rows)
    path.write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")
    return str(doc["network"])


@dataclass(frozen=True)
class FieldDiff:
    """One field of one element that differs between two network tables."""

    kind: str
    uid: int
    field: str  # a ROW_FIELDS name, "ends", or "presence"
    a: Any
    b: Any

    def describe(self) -> str:
        """One line for the CLI."""
        if self.field == "presence":
            side = "A" if self.a else "B"
            return f"{self.kind} {self.uid}: only in {side}"
        if self.field == "ends":
            return f"{self.kind} {self.uid} ends: {self.a} != {self.b}"
        return (
            f"{self.kind} {self.uid} {self.field}: A = {self.a:.6e}, B = {self.b:.6e}"
        )


def _same(a: float, b: float, rel_tol: float, abs_tol: float) -> bool:
    return abs(a - b) <= max(abs_tol, rel_tol * max(abs(a), abs(b)))


def diff_network_rows(
    a: Iterable[NetworkRow],
    b: Iterable[NetworkRow],
    rel_tol: float = 0.0,
    abs_tol: float = 0.0,
) -> list[FieldDiff]:
    """Field-level differences of two network tables (canonical order).

    With the default zero tolerances a difference is any change of the
    canonical text (``{:.6e}``, 7 significant digits), i.e. exactly what changes the hash.
    """
    ia = {(r.kind, r.uid): r for r in a}
    ib = {(r.kind, r.uid): r for r in b}
    keys = sorted(set(ia) | set(ib), key=lambda k: (k[0] != "bus", k[1], k[0]))
    out: list[FieldDiff] = []
    for key in keys:
        ra, rb = ia.get(key), ib.get(key)
        if ra is None or rb is None:
            out.append(
                FieldDiff(key[0], key[1], "presence", ra is not None, rb is not None)
            )
            continue
        if (ra.bus_a, ra.bus_b) != (rb.bus_a, rb.bus_b):
            out.append(
                FieldDiff(
                    key[0],
                    key[1],
                    "ends",
                    f"{ra.bus_a}-{ra.bus_b}",
                    f"{rb.bus_a}-{rb.bus_b}",
                )
            )
        for f in ROW_FIELDS:
            va, vb = getattr(ra, f), getattr(rb, f)
            if rel_tol == 0.0 and abs_tol == 0.0:
                differs = _num(va) != _num(vb)
            else:
                differs = not _same(va, vb, rel_tol, abs_tol)
            if differs:
                out.append(FieldDiff(key[0], key[1], f, va, vb))
    return out
