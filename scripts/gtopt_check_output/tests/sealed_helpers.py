# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures of the sealed-output tests: keys, a 3-bus loop run, sealing.

The run is the written output of the classic 3-bus loop (Kirschen &
Strbac): a cheap unit at b1, an expensive one at b3 with the load, the
b2-b3 line binding; the empty bus b2 prices at -80 $/MWh (KVL angular
coupling).  A must-run unit g2 at b2 provides reserve to zone z7.  The
price-revealing streams (reduced costs, ReserveZone / UserConstraint
duals) carry SENTINEL so a leak of any of them is detectable as text.
Keys are generated per test; no key file is ever committed.
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pandas as pd

from gtopt_check_output import _sealed
from gtopt_shared import sealed_file as sf

SENTINEL = 987654.321
SENTINEL_TEXTS = ("987654", "987,654", "9.87654e")

_T = {"scenario": [1, 1], "stage": [1, 1], "block": [1, 2]}

PLANNING: dict[str, Any] = {
    "options": {"model_options": {"use_kirchhoff": True}},
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 3.0}],
    },
    "system": {
        "bus_array": [
            {"uid": 1, "name": "b1"},
            {"uid": 2, "name": "b2"},
            {"uid": 3, "name": "b3"},
        ],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10.0},
            {"uid": 2, "name": "g2", "bus": "b2", "gcost": 5.0},
            {"uid": 3, "name": "g3", "bus": "b3", "gcost": 100.0},
        ],
        "line_array": [
            {"uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2", "tmax": 500},
            {
                "uid": 2,
                "name": "l2_3",
                "bus_a": "b2",
                "bus_b": "b3",
                "tmax_ab": 50.0,
                "tmax_ba": 50.0,
            },
            {"uid": 3, "name": "l1_3", "bus_a": 1, "bus_b": 3, "tmax": 500},
        ],
        "reserve_zone_array": [{"uid": 7, "name": "z7"}],
        "reserve_provision_array": [{"uid": 1, "generator": 2, "reserve_zones": [7]}],
    },
}

#: Price-revealing streams of the run (sealed in confidential mode).
PRICE_STREAMS = ("Line/flow_cost", "ReserveZone/urequirement_dual")


def planning() -> dict:
    """A fresh copy of :data:`PLANNING`."""
    return copy.deepcopy(PLANNING)


def write_stream(results: Path, stem: str, data: dict, csv: bool = False) -> None:
    """One (scene 0, phase 0) partition of *stem* (Parquet or CSV)."""
    frame = pd.DataFrame({**_T, **data})
    if csv:
        path = results / f"{stem}_s0_p0.csv"
        path.parent.mkdir(parents=True, exist_ok=True)
        frame.to_csv(path, index=False)
        return
    part = results / f"{stem}.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame.to_parquet(part / "part.parquet", index=False)


def write_run(results: Path, *, confidential: bool = False) -> Path:
    """Write the loop run into *results*; returns it."""
    write_stream(
        results,
        "Bus/balance_dual",
        {"uid:1": [10.0, 10.0], "uid:2": [-80.0, 10.0], "uid:3": [100.0, 10.0]},
    )
    write_stream(
        results,
        "Line/flow_sol",
        {"uid:1": [50.0, 10.0], "uid:2": [50.0, 10.0], "uid:3": [100.0, 20.0]},
    )
    write_stream(
        results,
        "Line/flow_cost",
        {"uid:1": [0.0, 0.0], "uid:2": [-SENTINEL, 0.0], "uid:3": [0.0, 0.0]},
    )
    write_stream(
        results,
        "Generator/generation_sol",
        {"uid:1": [150.0, 30.0], "uid:2": [20.0, 0.0], "uid:3": [130.0, 0.0]},
    )
    write_stream(results, "ReserveZone/urequirement_dual", {"uid:7": [SENTINEL, 0.0]})
    obj = "" if confidential else "4321.5"
    (results / "solution.csv").write_text(
        f"scene,phase,status,obj_value\n0,0,0,{obj}\n", encoding="utf-8"
    )
    (results / "planning.json").write_text(json.dumps(planning()), encoding="utf-8")
    return results


def make_key(directory: Path, name: str = "operator.key") -> tuple[bytes, Path]:
    """A fresh operator secret key and its 0600 key file."""
    sk = sf.generate_secret_key()
    path = directory / name
    sf.write_private_file(path, sf.format_secret_key(sk).encode("ascii"))
    return sk, path


def seal_file(path: Path, root: Path, recipients: list[bytes]) -> Path:
    """Seal *path* in place as gtopt does (``<path>.gtseal``, role
    ``output:<relpath>``); the plaintext is removed."""
    role = f"output:{path.relative_to(root).as_posix()}"
    target = path.with_name(path.name + _sealed.SEALED_SUFFIX)
    target.write_bytes(sf.seal(path.read_bytes(), role, recipients))
    path.unlink()
    return target


def seal_streams(
    results: Path, stems: tuple[str, ...] | None, recipients: list[bytes]
) -> None:
    """Seal every file of *stems* (``None`` = every table and
    ``planning.json``: ``encrypt_outputs``)."""
    for path in sorted(results.rglob("*")):
        if not path.is_file() or path.name.endswith(_sealed.SEALED_SUFFIX):
            continue
        rel = path.relative_to(results).as_posix()
        if stems is None:
            if path.name == "solution.csv":
                continue
            seal_file(path, results, recipients)
        elif any(
            rel.startswith(f"{s}.parquet/") or rel.startswith(f"{s}_s") for s in stems
        ):
            seal_file(path, results, recipients)


def leaked(text: str) -> bool:
    """True when *text* holds the sentinel in any usual rendering."""
    return any(s in text for s in SENTINEL_TEXTS)


# ── encrypt_outputs sentinel run ──────────────────────────────────────

#: Bus LMPs: block 1 (1 h) / block 2 (3 h) per bus; two negative cells.
LMP_SENTINELS = {
    "uid:1": [123456.7, -654321.9],
    "uid:2": [-765432.1, 234567.8],
    "uid:3": [345678.9, 456789.1],
}
LINE_DUAL_SENTINEL = 555555.5


def _forbidden(value: float) -> list[str]:
    return [
        f"{value:.4g}",
        f"{abs(value):.4g}",
        f"{value:.2f}",
        f"{value:.1f}",
        str(int(abs(value))),
    ]


def value_leaks(text: str) -> list[str]:
    """Renderings of any dual / LMP sentinel found in *text*."""
    values = [v for col in LMP_SENTINELS.values() for v in col]
    values += [SENTINEL, -SENTINEL, LINE_DUAL_SENTINEL]
    bad = [t for v in values for t in _forbidden(v) if t in text]
    return bad + [t for t in SENTINEL_TEXTS if t in text]


def encrypted_sentinel_run(
    tmp_path: Path, recipients_extra: int = 0
) -> tuple[Path, bytes, Path]:
    """``encrypt_outputs`` run whose bus LMPs and duals are sentinels:
    (results, operator key, key file); *recipients_extra* unknown keys."""
    res = write_run(tmp_path / "res", confidential=True)
    write_stream(res, "Bus/balance_dual", LMP_SENTINELS)
    write_stream(res, "Line/thermalp_dual", {"uid:2": [LINE_DUAL_SENTINEL, 0.0]})
    sk, key_file = make_key(tmp_path)
    extra = [
        sf.public_key_of(sf.generate_secret_key()) for _ in range(recipients_extra)
    ]
    seal_streams(res, None, [sf.public_key_of(sk), *extra])
    return res, sk, key_file


def expected_means() -> tuple[float, float]:
    """Duration-weighted (system, negative-cell) mean LMP of the run."""
    w = [1.0, 3.0]
    vals = [(v, w[i]) for col in LMP_SENTINELS.values() for i, v in enumerate(col)]
    system = sum(v * x for v, x in vals) / sum(x for _, x in vals)
    neg = [(v, x) for v, x in vals if v < 0]
    return system, sum(v * x for v, x in neg) / sum(x for _, x in neg)
