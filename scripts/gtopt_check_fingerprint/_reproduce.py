# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_check_fingerprint reproduce``: did run B reproduce run A?

Compares two output directories written with the run manifest (ideally
both with ``--deterministic``):

1. inputs -- every input file of A was read by B with the same SHA-256
   (matched on role and path as opened), same solver and gtopt revision;
2. options -- the resolved options are equal, ignoring keys that only
   name where a run reads or writes (``input_directory``,
   ``output_directory``, ``log_directory``, ...);
3. LP -- per (scene, phase), the structural hash and, when both runs
   computed it (fingerprint level >= 2 / 3), the value root and the exact
   flat-LP hash are identical;
4. results -- objective values in ``solution.csv`` and the SDDP bounds in
   ``solver_status.json`` agree within a relative tolerance (multithreaded
   solvers and SDDP are not bit-reproducible, so results get a tolerance
   while the LP gets exact equality).
"""

from __future__ import annotations

import csv
import json
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from ._manifest import MANIFEST_FILE, diff_manifests, load_manifest

#: Option keys that only say where a run reads or writes; ignored when
#: comparing (the input files themselves are compared by SHA-256).
LOCATION_KEYS = frozenset(
    {
        "input_directory",
        "output_directory",
        "log_directory",
        "cut_directory",
        "sentinel_file",
        "cuts_output_file",
    }
)


@dataclass(frozen=True)
class Check:
    """One reproduce check."""

    status: str  # ok | differ | skipped
    what: str
    detail: str = ""


@dataclass
class ReproduceReport:
    """Outcome of :func:`reproduce`."""

    checks: list[Check] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """True when no check differs."""
        return all(c.status != "differ" for c in self.checks)


def strip_locations(value: Any) -> Any:
    """Drop :data:`LOCATION_KEYS` recursively from an options tree."""
    if isinstance(value, dict):
        return {
            k: strip_locations(v) for k, v in value.items() if k not in LOCATION_KEYS
        }
    if isinstance(value, list):
        return [strip_locations(v) for v in value]
    return value


def _rel_close(a: float, b: float, rtol: float, atol: float) -> bool:
    if math.isnan(a) or math.isnan(b):
        return math.isnan(a) and math.isnan(b)
    return abs(a - b) <= max(atol, rtol * max(abs(a), abs(b)))


def _read_objectives(out_dir: Path) -> dict[tuple[str, str], float]:
    path = out_dir / "solution.csv"
    if not path.is_file():
        return {}
    with path.open(encoding="utf-8", newline="") as fh:
        return {
            (row["scene"], row["phase"]): float(row["obj_value"])
            for row in csv.DictReader(fh)
            if row.get("obj_value", "") != ""
        }


def _read_bounds(out_dir: Path) -> dict[str, float]:
    path = out_dir / "solver_status.json"
    if not path.is_file():
        return {}
    data = json.loads(path.read_text(encoding="utf-8"))
    return {
        k: float(data[k])
        for k in ("lower_bound", "upper_bound")
        if isinstance(data.get(k), (int, float))
    }


def _fingerprints(manifest: dict[str, Any]) -> dict[tuple[int, int], dict[str, Any]]:
    return {
        (int(f["scene_uid"]), int(f["phase_uid"])): dict(f.get("hashes", {}))
        for f in manifest.get("fingerprints", [])
    }


def _check_lp(a: dict[str, Any], b: dict[str, Any], report: ReproduceReport) -> None:
    fa, fb = _fingerprints(a), _fingerprints(b)
    if not fa or not fb:
        report.checks.append(
            Check(
                "skipped",
                "lp",
                "no LP fingerprints in the manifests (run with "
                "--deterministic or integrity_options.fingerprint_level >= 1)",
            )
        )
        return
    if fa.keys() != fb.keys():
        report.checks.append(
            Check("differ", "lp", f"cells {sorted(fa)} vs {sorted(fb)}")
        )
        return
    exact_checked = False
    for cell in sorted(fa):
        ha, hb = fa[cell], fb[cell]
        for key in ("structural", "values_exact", "flat"):
            if key not in ha or key not in hb:
                continue
            exact_checked |= key == "flat"
            status = "ok" if ha[key] == hb[key] else "differ"
            report.checks.append(
                Check(status, f"lp.{key}", f"scene {cell[0]} phase {cell[1]}")
            )
    if not exact_checked:
        report.checks.append(
            Check(
                "skipped",
                "lp.flat",
                "no exact flat-LP hash (fingerprint level < 3 in a run)",
            )
        )


def reproduce(
    a_dir: Path,
    b_dir: Path,
    *,
    rtol: float = 1e-6,
    atol: float = 1e-9,
    allow_input_changes: bool = False,
) -> ReproduceReport:
    """Compare the outputs of run A (reference) and run B (re-run)."""
    a_manifest = a_dir / MANIFEST_FILE
    b_manifest = b_dir / MANIFEST_FILE
    a = load_manifest(a_manifest)
    b = load_manifest(b_manifest)
    report = ReproduceReport()

    # 1. inputs (and solver / revision).  model_input_hash / options_sha256
    # carry the output paths, so they are compared via the options below.
    diffs = [
        d
        for d in diff_manifests(a_manifest, b_manifest)
        if d.role not in ("model_input_hash", "options_sha256")
    ]
    if diffs:
        status = "ok" if allow_input_changes else "differ"
        for d in diffs:
            report.checks.append(
                Check(status, f"input.{d.role}", f"{d.status} {d.path}".strip())
            )
    else:
        report.checks.append(Check("ok", "inputs", "same files, solver, gtopt"))

    # 2. options
    oa = strip_locations(a.get("options", {}))
    ob = strip_locations(b.get("options", {}))
    report.checks.append(
        Check(
            "ok" if oa == ob else "differ",
            "options",
            "equal (ignoring output locations)" if oa == ob else "differ",
        )
    )

    # 3. LP
    _check_lp(a, b, report)

    # 4. results
    obj_a, obj_b = _read_objectives(a_dir), _read_objectives(b_dir)
    if not obj_a or not obj_b:
        report.checks.append(Check("skipped", "objective", "no solution.csv"))
    elif obj_a.keys() != obj_b.keys():
        report.checks.append(Check("differ", "objective", "different cells"))
    else:
        for cell in sorted(obj_a):
            va, vb = obj_a[cell], obj_b[cell]
            ok = _rel_close(va, vb, rtol, atol)
            report.checks.append(
                Check(
                    "ok" if ok else "differ",
                    "objective",
                    f"scene {cell[0]} phase {cell[1]}: {va!r} vs {vb!r}",
                )
            )
    ba, bb = _read_bounds(a_dir), _read_bounds(b_dir)
    for key in sorted(ba.keys() & bb.keys()):
        ok = _rel_close(ba[key], bb[key], rtol, atol)
        report.checks.append(
            Check("ok" if ok else "differ", key, f"{ba[key]!r} vs {bb[key]!r}")
        )
    return report
