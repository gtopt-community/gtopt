#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LP fingerprint goldens: check or regenerate them with one command.

    python tools/fingerprint_goldens.py check  [CASE ...] [--level 1|2] [--gtopt BIN]
    python tools/fingerprint_goldens.py update [CASE ...] [--level 1|2] [--gtopt BIN]

The cases live in ``integration_test/fingerprints/cases.json``; the goldens
in ``integration_test/fingerprints/level<N>/<case>/lp_fingerprint_*.json``.
Each case is built with ``gtopt --lp-only`` (no solve, so no solver
dependence) and every ``lp_fingerprint_scene_*_phase_*.json`` it writes is
compared with the golden of the same name:

* level 1 (CTest ``fingerprint_golden_<case>``): the structural template
  (``gtopt_check_fingerprint compare``) -- which LP variable and row types
  exist;
* level 2 (nightly, ``tools/nightly_full.sh``): also the value digests
  (``values.exact``: every bound, cost, coefficient and RHS); a mismatch
  prints ``gtopt_check_fingerprint values-diff``, which names the class and
  element that changed.

A missing or extra (scene, phase) file is a failure too.  After an
intended formulation or data change, regenerate with ``update`` and
commit the new goldens together with the change.  Exit: 0 match, 1
mismatch, 2 usage / run error.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
GOLDEN_ROOT = ROOT / "integration_test" / "fingerprints"
PATTERN = "lp_fingerprint_*.json"


def load_cases(root: Path = GOLDEN_ROOT) -> dict[str, Any]:
    """The case list (``cases.json``)."""
    return json.loads((root / "cases.json").read_text(encoding="utf-8"))


def find_gtopt(explicit: str | None) -> str:
    """``--gtopt``, ``$GTOPT_BIN``, else ``build/standalone/gtopt``."""
    for cand in (explicit, os.environ.get("GTOPT_BIN")):
        if cand:
            return cand
    return str(ROOT / "build" / "standalone" / "gtopt")


def build_fingerprints(
    gtopt: str, case: dict[str, Any], level: int, out_dir: Path
) -> list[Path]:
    """Run ``gtopt --lp-only`` on *case*; the fingerprint files it wrote."""
    json_path = (ROOT / case["json"]).resolve()
    cmd = [
        gtopt,
        str(json_path),
        "--lp-only",
        "--output-directory",
        str(out_dir),
        "--set",
        "lp_fingerprint=true",
        "--set",
        f"integrity_options.fingerprint_level={level}",
        *case.get("args", []),
    ]
    res = subprocess.run(
        cmd,
        cwd=json_path.parent,
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"gtopt failed (exit {res.returncode}): {' '.join(cmd)}\n"
            + (res.stdout + res.stderr)[-3000:]
        )
    files = sorted(out_dir.rglob(PATTERN))
    if not files:
        raise RuntimeError(f"gtopt wrote no {PATTERN} under {out_dir}")
    return files


def _fp_cli(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, "-m", "gtopt_check_fingerprint", *args],
        capture_output=True,
        text=True,
        check=False,
    )


def _value_root(path: Path) -> str:
    doc = json.loads(path.read_text(encoding="utf-8"))
    return str((doc.get("values") or {}).get("exact", ""))


def compare_one(golden: Path, actual: Path, level: int) -> list[str]:
    """Problems of one (scene, phase) file; empty when it matches."""
    res = _fp_cli("compare", "--actual", str(actual), "--expected", str(golden))
    if res.returncode != 0:
        return [f"{golden.name}: structure differs\n{res.stdout}{res.stderr}"]
    if level >= 2 and _value_root(golden) != _value_root(actual):
        diff = _fp_cli("values-diff", str(golden), str(actual))
        return [f"{golden.name}: LP values differ\n{diff.stdout}{diff.stderr}"]
    return []


def check_case(gtopt: str, name: str, case: dict[str, Any], level: int) -> list[str]:
    """Build *name* and compare with its goldens; the problems."""
    gold_dir = GOLDEN_ROOT / f"level{level}" / name
    goldens = {p.name: p for p in sorted(gold_dir.glob(PATTERN))}
    if not goldens:
        return [f"{name}: no goldens in {gold_dir} (run `update {name}`)"]
    with tempfile.TemporaryDirectory(prefix=f"fp-{name}-") as tmp:
        actual = {p.name: p for p in build_fingerprints(gtopt, case, level, Path(tmp))}
        problems = []
        for fname in sorted(set(goldens) | set(actual)):
            if fname not in actual:
                problems.append(f"{fname}: golden cell no longer built")
            elif fname not in goldens:
                problems.append(f"{fname}: new cell without a golden")
            else:
                problems += compare_one(goldens[fname], actual[fname], level)
    return [f"{name}: {p}" for p in problems]


def update_case(gtopt: str, name: str, case: dict[str, Any], level: int) -> int:
    """Rewrite the goldens of *name*; the number of files."""
    gold_dir = GOLDEN_ROOT / f"level{level}" / name
    with tempfile.TemporaryDirectory(prefix=f"fp-{name}-") as tmp:
        files = build_fingerprints(gtopt, case, level, Path(tmp))
        if gold_dir.exists():
            shutil.rmtree(gold_dir)
        gold_dir.mkdir(parents=True)
        for f in files:
            shutil.copyfile(f, gold_dir / f.name)
    return len(files)


def main(argv: list[str] | None = None) -> int:
    """CLI."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n", maxsplit=1)[0])
    ap.add_argument("action", choices=("check", "update"))
    ap.add_argument("cases", nargs="*", help="Case names (default: all of the level)")
    ap.add_argument("--level", type=int, choices=(1, 2), default=1)
    ap.add_argument("--gtopt", default=None, help="gtopt binary ($GTOPT_BIN)")
    a = ap.parse_args(argv)
    spec = load_cases()
    names = a.cases or (
        list(spec["cases"]) if a.level == 1 else list(spec.get("level2", []))
    )
    unknown = [n for n in names if n not in spec["cases"]]
    if unknown:
        print(f"unknown case(s): {', '.join(unknown)}", file=sys.stderr)
        return 2
    gtopt = find_gtopt(a.gtopt)
    if not Path(gtopt).is_file():
        print(f"gtopt not found: {gtopt} (--gtopt or GTOPT_BIN)", file=sys.stderr)
        return 2
    failed = False
    for name in names:
        try:
            if a.action == "update":
                n = update_case(gtopt, name, spec["cases"][name], a.level)
                print(f"{name}: {n} level-{a.level} golden(s) written")
                continue
            problems = check_case(gtopt, name, spec["cases"][name], a.level)
        except RuntimeError as exc:
            print(f"ERROR {name}: {exc}", file=sys.stderr)
            return 2
        if problems:
            failed = True
            print(f"FAIL {name} (level {a.level}):")
            for p in problems:
                print(f"  - {p}")
            print(
                f"  intended change? regenerate: python tools/"
                f"fingerprint_goldens.py update {name} --level {a.level}"
            )
        else:
            print(f"OK {name} (level {a.level})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
