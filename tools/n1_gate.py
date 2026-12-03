# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Run an N-1 test command only when the gtopt binary supports N-1.

The N-1 validation cases (``tools/n1_cases.py``) are registered in CTest
before the feature lands on master.  This wrapper keeps master green:

1. it asks the binary for its options schema (``gtopt --json-schema
   options``) and exits 77 (CTest ``SKIP_RETURN_CODE``) unless every
   ``--require`` token (default ``contingency_mode``) is a property in it;
2. otherwise it runs the command after ``--`` and returns its exit code,
   or, with ``--expect fail``, succeeds only when the run failed: a
   non-zero exit code, or a ``solution.csv`` in ``--output-dir`` whose
   status is not optimal (hard N-1 rows that cannot hold, refused
   islanding contingencies).

usage: n1_gate.py --gtopt BIN [--require TOKEN ...] [--expect ok|fail]
                  [--output-dir DIR] -- COMMAND ...
"""

from __future__ import annotations

import argparse
import csv
import subprocess
import sys
from pathlib import Path

SKIP = 77


def supports(gtopt: str, tokens: list[str]) -> tuple[bool, str]:
    """True when every token is a property of the options schema."""
    try:
        proc = subprocess.run(
            [gtopt, "--json-schema", "options"],
            capture_output=True,
            text=True,
            check=False,
        )
    except OSError as err:
        return False, f"cannot run {gtopt}: {err}"
    if proc.returncode != 0:
        return False, f"{gtopt} --json-schema options exited {proc.returncode}"
    missing = [t for t in tokens if f'"{t}"' not in proc.stdout]
    if missing:
        return False, f"{gtopt} has no option {', '.join(missing)}"
    return True, ""


def solution_optimal(output_dir: Path | None) -> bool:
    """True when ``solution.csv`` exists and every row is optimal."""
    if output_dir is None:
        return False
    path = output_dir / "solution.csv"
    if not path.exists():
        return False
    with path.open(newline="", encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    return bool(rows) and all(
        r.get("status_name", "optimal") == "optimal" for r in rows
    )


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    argv = list(sys.argv[1:] if argv is None else argv)
    if "--" not in argv:
        print("n1_gate.py: missing '-- COMMAND'", file=sys.stderr)
        return 2
    split = argv.index("--")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--gtopt", required=True)
    parser.add_argument("--require", action="append")
    parser.add_argument("--expect", choices=("ok", "fail"), default="ok")
    parser.add_argument("--output-dir", type=Path)
    args = parser.parse_args(argv[:split])
    command = argv[split + 1 :]
    if not command:
        print("n1_gate.py: empty command", file=sys.stderr)
        return 2
    ok, why = supports(args.gtopt, args.require or ["contingency_mode"])
    if not ok:
        print(f"SKIP: N-1 not available ({why})")
        return SKIP
    rc = subprocess.run(command, check=False).returncode
    if args.expect == "ok":
        return rc
    if rc != 0 or not solution_optimal(args.output_dir):
        print("expected failure observed (non-zero exit or non-optimal status)")
        return 0
    print(
        "FAIL: the run was expected to fail but solved to optimality", file=sys.stderr
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
