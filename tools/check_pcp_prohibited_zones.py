#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Slow regression: prohibited operating zones on a CEN PCP day (MIP).

Converts a CEN PCP PLEXOS bundle with ``plexos2gtopt`` (hourly, first
``--horizon-days`` days, integer commitments, ``--prohibited-zones all``),
runs gtopt, and checks that no unit with ``Commitment.prohibited_zones``
(CEN: ANTUCO_U1 60.4-79.9 MW, ANTUCO_U2 60.4-69.9 MW, PANGUE_U1/U2
21-80 MW) is dispatched strictly inside one of its zones in any block.
Prints, per unit, the hours in each allowed band and at a zone edge.

Exit 0 = pass, 1 = a dispatch inside a zone (or no zone in the case),
2 = run / input error.

Run by hand::

    python3 tools/check_pcp_prohibited_zones.py --gtopt build/standalone/gtopt \\
      --bundle "$GTOPT_CASES_DIR/chile/daily_scheduling/<pcp_date>/source/DATOS<date>.zip.xz" \\
      --work-dir ~/tmp/pz_pcp [--solver cplex]
    # only re-check an existing run:
    python3 tools/check_pcp_prohibited_zones.py --work-dir ~/tmp/pz_pcp --check-only
"""

from __future__ import annotations

import argparse
import json
import math
import os
import subprocess
import sys
from collections.abc import Iterable, Mapping
from pathlib import Path

#: A dispatch this far inside a zone [MW] counts as a violation.
TOL_MW = 1e-3

_REPO = Path(__file__).resolve().parents[1]


def zone_units(plan: Mapping) -> dict[int, tuple[str, list[tuple[float, float]]]]:
    """``{generator uid: (name, zones)}`` of every Commitment with zones."""
    system = plan["system"]
    gen_uid = {g["name"]: int(g["uid"]) for g in system.get("generator_array", [])}
    gen_uid.update(
        {str(g["uid"]): int(g["uid"]) for g in system.get("generator_array", [])}
    )
    out: dict[int, tuple[str, list[tuple[float, float]]]] = {}
    for cm in system.get("commitment_array", []):
        zones = cm.get("prohibited_zones") or []
        if not zones or "generator" not in cm:
            continue
        uid = gen_uid.get(str(cm["generator"]))
        if uid is None:
            continue
        out[uid] = (
            str(cm["generator"]),
            sorted((float(z["lower"]), float(z["upper"])) for z in zones),
        )
    return out


def zone_violations(
    units: Mapping[int, tuple[str, list[tuple[float, float]]]],
    rows: Iterable[tuple[float, int, float]],
    tol: float = TOL_MW,
) -> tuple[list[str], dict[str, dict[str, int]]]:
    """Dispatches strictly inside a zone, and per-unit band / edge counts.

    ``rows`` are ``(block, generator uid, generation MW)``.
    """
    bad: list[str] = []
    stats: dict[str, dict[str, int]] = {}
    for block, uid, value in rows:
        if uid not in units:
            continue
        name, zones = units[uid]
        st = stats.setdefault(name, {"blocks": 0, "off": 0, "edge": 0, "inside": 0})
        st["blocks"] += 1
        if abs(value) <= tol:
            st["off"] += 1
            continue
        for lo, hi in zones:
            if lo + tol < value < hi - tol:
                st["inside"] += 1
                bad.append(
                    f"{name} block {int(block)}: {value:.4f} MW inside "
                    f"({lo:g}, {hi:g}) MW"
                )
            elif abs(value - lo) <= tol or abs(value - hi) <= tol:
                st["edge"] += 1
    return bad, stats


def find_case_json(case_dir: Path) -> Path | None:
    """The planning JSON of a converted case (the file with a ``system``)."""
    for path in sorted(case_dir.glob("*.json")):
        try:
            data = json.loads(path.read_text())
        except (OSError, ValueError):
            continue
        if isinstance(data, dict) and "system" in data:
            return path
    return None


def _generation_rows(out: Path) -> list[tuple[float, int, float]]:
    sys.path.insert(0, str(_REPO / "tools"))
    import gtopt_result_stream  # pylint: disable=import-outside-toplevel

    df = gtopt_result_stream.read_stream(out, "Generator/generation_sol")
    if df is None:
        raise FileNotFoundError(f"Generator/generation_sol not found under {out}")
    rows: list[tuple[float, int, float]] = []
    if {"uid", "value"}.issubset(df.columns):
        for block, uid, value in zip(df["block"], df["uid"], df["value"], strict=True):
            rows.append((float(block), int(uid), float(value)))
        return rows
    for col in (c for c in df.columns if str(c).startswith("uid:")):
        for block, value in zip(df["block"], df[col], strict=True):
            if not math.isnan(float(value)):
                rows.append((float(block), int(col[4:]), float(value)))
    return rows


def _convert(bundle: Path, case_dir: Path, days: int) -> int:
    env = dict(os.environ)
    env["PYTHONPATH"] = os.pathsep.join(
        p for p in (str(_REPO / "scripts"), env.get("PYTHONPATH", "")) if p
    )
    cmd = [
        sys.executable,
        "-m",
        "plexos2gtopt",
        "-i",
        str(bundle),
        "-o",
        str(case_dir),
        "--no-check",
        "--horizon-mode",
        "hourly",
        "--horizon-days",
        str(days),
        "--prohibited-zones",
        "all",
    ]
    return subprocess.run(cmd, env=env, check=False).returncode


def _solve(args: argparse.Namespace, case_dir: Path, out: Path) -> Path | None:
    """Convert and solve (unless ``--check-only``); the case JSON or None."""
    if not args.check_only:
        if args.gtopt is None or args.bundle is None:
            print(
                "--gtopt and --bundle are required unless --check-only", file=sys.stderr
            )
            return None
        args.work_dir.mkdir(parents=True, exist_ok=True)
        if _convert(args.bundle, case_dir, args.horizon_days) != 0:
            print("plexos2gtopt failed", file=sys.stderr)
            return None
    case_json = find_case_json(case_dir)
    if case_json is None:
        print(f"no case JSON under {case_dir}", file=sys.stderr)
        return None
    if not args.check_only:
        cmd = [
            str(args.gtopt),
            str(case_json),
            "--set",
            f"input_directory={case_dir}",
            "--set",
            "output_format=csv",
            "--set",
            "output_compression=uncompressed",
            "-d",
            str(out),
        ]
        if args.solver:
            cmd += ["--solver", args.solver]
        rc = subprocess.run(cmd, cwd=args.work_dir, check=False).returncode
        if rc != 0:
            print(f"gtopt exited with {rc}", file=sys.stderr)
            return None
    return case_json


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bundle", type=Path, help="CEN PCP PLEXOS bundle (zip[.xz])")
    ap.add_argument("--work-dir", type=Path, required=True)
    ap.add_argument("--gtopt", type=Path)
    ap.add_argument("--solver", default="")
    ap.add_argument("--horizon-days", type=int, default=1)
    ap.add_argument(
        "--check-only",
        action="store_true",
        help="skip conversion and solve; read <work-dir>/case and output",
    )
    args = ap.parse_args(argv)

    case_json = _solve(args, args.work_dir / "case", args.work_dir / "output")
    if case_json is None:
        return 2
    units = zone_units(json.loads(case_json.read_text()))
    if not units:
        print(f"FAIL: no Commitment.prohibited_zones in {case_json}")
        return 1
    try:
        rows = _generation_rows(args.work_dir / "output")
    except (FileNotFoundError, KeyError, ValueError) as exc:
        print(f"input error: {exc}", file=sys.stderr)
        return 2
    bad, stats = zone_violations(units, rows)
    for uid, (name, zones) in sorted(units.items()):
        st = stats.get(name, {})
        print(
            f"{name} (uid {uid}) zones {zones} MW: {st.get('blocks', 0)} blocks, "
            f"{st.get('off', 0)} off, {st.get('edge', 0)} at a zone edge, "
            f"{st.get('inside', 0)} inside"
        )
    for line in bad:
        print(line)
    print("PASS" if not bad else "FAIL")
    return 0 if not bad else 1


if __name__ == "__main__":
    sys.exit(main())
