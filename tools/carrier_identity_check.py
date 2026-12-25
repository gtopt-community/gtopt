#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Prove that a refactor leaves LPs and results byte-identical.

Two steps, so the "before" images can be taken with a baseline binary
that is later rebuilt in the same build directory:

    # 1. snapshot every case with one binary (LP dump + CSV outputs)
    python tools/carrier_identity_check.py snapshot \\
        --gtopt BASE/standalone/gtopt --out ~/tmp/ident/before \\
        cases/gas_case6/gas_case6.json scripts/cases/plp_min_hydro ...

    # 2. same with the new binary, then compare the two snapshots
    python tools/carrier_identity_check.py snapshot --gtopt NEW/... \\
        --out ~/tmp/ident/after <same cases>
    python tools/carrier_identity_check.py compare \\
        ~/tmp/ident/before ~/tmp/ident/after

A case may carry an option variant, ``CASE@LABEL:key=value[,key=value]``
(e.g. ``cases/ieee_14b@cycle:model_options.kirchhoff_mode=cycle_basis``):
each ``key=value`` becomes a ``--set`` of that run, and the snapshot key
gets the ``@LABEL`` suffix, so one case is checked under several modes.
``--cases-file FILE`` reads further cases, one per line (``#`` comments).

``snapshot`` runs ``gtopt <case> -l <dir>/lp/model -d <dir>/output``
with HiGHS, one thread, uncompressed CSV output, from the case's own
directory.  ``compare`` walks both trees and reports, per case, the
first differing line of every LP file and output file (exact text
comparison: identity, not a tolerance), files present on one side only,
and the objective of ``solution.csv``.  Volatile files (logs, timings,
run manifests) are skipped; ``--ignore`` adds glob patterns.

Snapshot keys are the case's path relative to ``--root`` (default: the
current directory; outside it, from the last ``cases`` directory on),
``/`` written as ``__``, so ``a/full`` and ``b/full`` never collide.
``snapshot -j N`` runs N cases at once (no ``xargs`` needed), records
every case with its exit code in ``<out>/snapshot_cases.json`` and lists
each failed case by name.  ``compare`` takes the expected case list from
the same specs (``--cases-file`` / positional cases) or else from the
two ``snapshot_cases.json`` files, names every case missing on either
side, and fails when the number of compared cases is not the number
expected.  A case that fails on both sides with the same exit code and
message is a *same failure*, reported apart from the identical cases
(exit 0 unless ``--strict``).  ``cascade_progress.json`` is compared
without its ``run_id`` and with the snapshot path removed from its
``cuts_file`` entries; any snapshot path echoed in a text file is
replaced by ``<snapshot>``.

Exit status: 0 when every case is identical (or the same failure),
1 on any difference, a failed or missing case or a count mismatch,
2 on usage errors.
"""

from __future__ import annotations

import argparse
import csv
import fnmatch
import json
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path

#: Record of the cases a ``snapshot`` ran, at the snapshot root.
SNAPSHOT_INDEX = "snapshot_cases.json"

#: Files whose content legitimately differs run to run.
DEFAULT_IGNORES: tuple[str, ...] = (
    "*.log",
    "*.log.*",
    "*timing*",
    "*elapsed*",
    "*_s",
    "run_manifest*",
    "*manifest*.json",
    "*.scales.json",
    "gtopt_run.json",
)


@dataclass
class CaseDiff:
    """Differences found for one case."""

    case: str
    only_before: list[str] = field(default_factory=list)
    only_after: list[str] = field(default_factory=list)
    changed: list[tuple[str, int, str, str]] = field(default_factory=list)

    @property
    def identical(self) -> bool:
        """True when nothing differs."""
        return not (self.only_before or self.only_after or self.changed)


def case_key(case: Path, root: Path | None = None) -> str:
    """Unique, stable name of a case in the snapshot tree.

    The case path relative to ``root`` (default: the current directory),
    or, outside it, from its last ``cases`` component on (else the whole
    absolute path), with ``/`` as ``__`` and without ``.json``.  Two
    cases whose directories end in the same leaf (``a/full``,
    ``b/full``) get different keys.
    """
    path = case.expanduser().resolve()
    base = (root or Path.cwd()).expanduser().resolve()
    try:
        parts = list(path.relative_to(base).parts)
    except ValueError:
        parts = list(path.parts[1:])
        if "cases" in parts:
            last = len(parts) - 1 - parts[::-1].index("cases")
            parts = parts[last:]
    if parts and parts[-1].endswith(".json"):
        parts[-1] = parts[-1][: -len(".json")]
    if not parts:
        raise ValueError(f"{case}: empty case key")
    return "__".join(parts)


def resolve_case(case: Path) -> Path:
    """Planning JSON for a case path (file, or directory with one JSON)."""
    if case.is_file():
        return case
    cands = sorted(case.glob("*.json"))
    named = [c for c in cands if c.stem == case.name]
    if named:
        return named[0]
    if len(cands) == 1:
        return cands[0]
    raise ValueError(f"{case}: cannot pick the planning JSON among {cands}")


def split_variant(spec: str) -> tuple[Path, str, list[str]]:
    """Split ``CASE[@LABEL:k=v,...]`` into (case, key suffix, --set args)."""
    if "@" not in spec:
        return Path(spec), "", []
    path, _, variant = spec.partition("@")
    label, _, assigns = variant.partition(":")
    if not label or not assigns:
        raise ValueError(f"{spec}: a variant needs CASE@LABEL:key=value[,...]")
    sets: list[str] = []
    for assign in assigns.split(","):
        if "=" not in assign:
            raise ValueError(f"{spec}: '{assign}' is not key=value")
        sets += ["--set", assign]
    return Path(path), f"@{label}", sets


def read_cases_file(path: Path) -> list[str]:
    """Case specs of a cases file: one per line, ``#`` starts a comment."""
    specs = []
    for line in path.read_text(encoding="utf-8").splitlines():
        spec = line.split("#", 1)[0].strip()
        if spec:
            specs.append(spec)
    return specs


def snapshot_case(
    gtopt: Path,
    spec: str,
    out_root: Path,
    extra: list[str],
    root: Path | None = None,
) -> tuple[str, int]:
    """Run one case (spec as in :func:`split_variant`); return (key, rc)."""
    case, suffix, sets = split_variant(spec)
    planning = resolve_case(case).resolve()
    key = case_key(case, root) + suffix
    dest = out_root / key
    if dest.exists():
        shutil.rmtree(dest)
    (dest / "lp").mkdir(parents=True)
    cmd = [
        str(gtopt),
        str(planning),
        "-l",
        str(dest / "lp" / "model"),
        "-d",
        str(dest / "output"),
        "--solver",
        "highs",
        "-t",
        "1",
        "--set",
        "output_format=csv",
        "--set",
        "output_compression=uncompressed",
        "--set",
        "lp_compression=none",
        *sets,
        *extra,
    ]
    with (dest / "run.log").open("w", encoding="utf-8") as log:
        proc = subprocess.run(
            cmd,
            cwd=planning.parent,
            stdout=log,
            stderr=subprocess.STDOUT,
            check=False,
        )
    (dest / "cmd.json").write_text(
        json.dumps({"cmd": cmd, "rc": proc.returncode}, indent=1),
        encoding="utf-8",
    )
    return key, proc.returncode


def spec_key(spec: str, root: Path | None = None) -> str:
    """Snapshot key of a case spec (without running it)."""
    case, suffix, _ = split_variant(spec)
    return case_key(case, root) + suffix


def check_unique_keys(specs: list[str], root: Path | None = None) -> list[str]:
    """Keys of ``specs``; ValueError naming the specs that share a key."""
    by_key: dict[str, list[str]] = {}
    for spec in specs:
        by_key.setdefault(spec_key(spec, root), []).append(spec)
    clashes = {k: v for k, v in by_key.items() if len(v) > 1}
    if clashes:
        lines = "; ".join(f"{k}: {', '.join(v)}" for k, v in sorted(clashes.items()))
        raise ValueError(f"cases with the same snapshot key: {lines}")
    return list(by_key)


def is_ignored(rel: str, ignores: tuple[str, ...]) -> bool:
    """True when the relative path matches an ignore pattern."""
    name = os.path.basename(rel)
    return rel in ("run.log", "cmd.json") or any(
        fnmatch.fnmatch(name, pat) or fnmatch.fnmatch(rel, pat) for pat in ignores
    )


def tree_files(root: Path, ignores: tuple[str, ...]) -> set[str]:
    """Relative paths of the compared files under ``root``."""
    return {
        p.relative_to(root).as_posix()
        for p in root.rglob("*")
        if p.is_file() and not is_ignored(p.relative_to(root).as_posix(), ignores)
    }


#: Run-environment JSON keys (paths, timings, memory, build identity):
#: dropped before comparing, at any depth.
VOLATILE_JSON_KEYS: tuple[str, ...] = (
    "*time*",
    "*elapsed*",
    "*_s",
    "*memory*",
    "*_mb",
    "*revision*",
    "*_directory",
    "solver_plugins",
    "pid",
)

#: Run-environment columns of the CSV outputs (``solution.csv``; the wall
#: times of ``contingency_rounds_*.csv`` and ``ac_check*.csv``).
VOLATILE_CSV_COLUMNS = frozenset(
    {"solve_ticks", "solve_time_s", "gtopt_version", "gtopt_revision"}
)
VOLATILE_CSV_PATTERNS = ("*seconds*",)


def _volatile_column(name: str) -> bool:
    return name in VOLATILE_CSV_COLUMNS or any(
        fnmatch.fnmatch(name, pat) for pat in VOLATILE_CSV_PATTERNS
    )


def _drop_volatile_columns(lines: list[str]) -> list[str]:
    """CSV lines without the volatile columns.

    A file may hold several tables separated by blank lines (the AC
    check summary); the first line of each table is its header.
    """
    out: list[str] = []
    keep: list[int] | None = None
    for row in csv.reader(lines):
        if not row:
            out.append("")
            keep = None
            continue
        if keep is None:
            keep = [i for i, h in enumerate(row) if not _volatile_column(h)]
        out.append(",".join(row[i] for i in keep if i < len(row)))
    return out


def _volatile_key(key: str) -> bool:
    return any(fnmatch.fnmatch(key, pat) for pat in VOLATILE_JSON_KEYS)


def _drop_empty_arrays(node: object) -> object:
    """``node`` without empty-list members and volatile keys.

    An empty list and an absent member are the same input (every list
    field defaults to empty), so a new list field echoed as ``[]`` is
    not a difference.
    """
    if isinstance(node, dict):
        return {
            k: _drop_empty_arrays(v)
            for k, v in node.items()
            if v != [] and not _volatile_key(k)
        }
    if isinstance(node, list):
        return [_drop_empty_arrays(v) for v in node]
    return node


def _normalise_cascade_progress(data: object, root: str) -> object:
    """``cascade_progress.json`` without its run identity.

    ``run_id`` changes every run and ``cuts_file`` echoes the snapshot
    path; both are run environment, not results.
    """
    if not isinstance(data, dict):
        return data
    out = {k: v for k, v in data.items() if k != "run_id"}
    levels = out.get("levels")
    if isinstance(levels, list):
        norm = []
        for level in levels:
            if isinstance(level, dict) and isinstance(level.get("cuts_file"), str):
                cuts = level["cuts_file"]
                if root and cuts.startswith(root):
                    cuts = "<snapshot>" + cuts[len(root) :]
                level = {**level, "cuts_file": cuts}
            norm.append(level)
        out["levels"] = norm
    return out


def normalised_lines(path: Path, root: Path | None = None) -> list[str]:
    """Text lines of ``path``; ``*.json`` without empty-list members.

    A new element family adds an empty ``<family>_array`` (and a new
    list field such as ``Generator.fuel_schedule`` an empty ``[]``) to
    every echoed ``planning.json``: the intended difference of the
    carrier refactor, so it is normalised away (a non-empty list still
    differs).  ``root`` is the case's snapshot directory: its path, when
    echoed in a file, becomes ``<snapshot>`` (the two snapshots live in
    different directories).
    """
    text = path.read_text(encoding="utf-8", errors="replace")
    root_s = str(root.resolve()) if root is not None else ""
    if root_s:
        text = text.replace(root_s, "<snapshot>")
    if path.suffix == ".json":
        try:
            data = json.loads(text)
        except json.JSONDecodeError:
            return text.splitlines()
        if path.name == "cascade_progress.json":
            data = _normalise_cascade_progress(data, "<snapshot>")
        return json.dumps(
            _drop_empty_arrays(data), indent=1, sort_keys=True
        ).splitlines()
    if path.suffix == ".csv":
        return _drop_volatile_columns(text.splitlines())
    return text.splitlines()


def first_difference(
    a: Path,
    b: Path,
    roots: tuple[Path | None, Path | None] = (None, None),
) -> tuple[int, str, str] | None:
    """First differing line (1-based) of two text files, or None."""
    if a.read_bytes() == b.read_bytes():
        return None
    la = normalised_lines(a, roots[0])
    lb = normalised_lines(b, roots[1])
    if la == lb:
        return None
    for i, (x, y) in enumerate(zip(la, lb), start=1):
        if x != y:
            return i, x, y
    n = min(len(la), len(lb)) + 1
    return n, f"<{len(la)} lines>", f"<{len(lb)} lines>"


def compare_case(before: Path, after: Path, ignores: tuple[str, ...]) -> CaseDiff:
    """Compare one case's snapshot trees."""
    diff = CaseDiff(case=before.name)
    fa = tree_files(before, ignores)
    fb = tree_files(after, ignores)
    diff.only_before = sorted(fa - fb)
    diff.only_after = sorted(fb - fa)
    for rel in sorted(fa & fb):
        if (
            d := first_difference(before / rel, after / rel, (before, after))
        ) is not None:
            diff.changed.append((rel, *d))
    return diff


def run_rc(case_dir: Path) -> int | None:
    """Exit code recorded by ``snapshot`` (None when missing)."""
    meta = case_dir / "cmd.json"
    if not meta.exists():
        return None
    return int(json.loads(meta.read_text(encoding="utf-8"))["rc"])


_LOG_PREFIX = re.compile(r"^(\[[^\]]*\]\s*)+")
_ERROR_WORDS = re.compile(r"error|exception|terminate|abort|fatal|fail", re.IGNORECASE)


def failure_message(case_dir: Path) -> str:
    """The error line of a failed run's ``run.log`` (normalised).

    The last line that names an error (else the last non-empty line),
    without the log's ``[time] [level]`` prefixes and with the snapshot
    path written as ``<snapshot>``.
    """
    log = case_dir / "run.log"
    if not log.exists():
        return ""
    root = str(case_dir.resolve())
    lines: list[str] = []
    errors: list[str] = []
    for raw in log.read_text(encoding="utf-8", errors="replace").splitlines():
        line = _LOG_PREFIX.sub("", raw).replace(root, "<snapshot>").strip()
        if not line:
            continue
        lines.append(line)
        if _ERROR_WORDS.search(raw.replace(root, "")):
            errors.append(line)
    return (errors or lines or [""])[-1]


@dataclass
class CaseResult:
    """Outcome of one case in ``compare``."""

    key: str
    status: str
    """identical, same_failure, failure_changed, exit_code, different,
    missing_before, missing_after"""
    detail: list[str] = field(default_factory=list)


@dataclass
class CompareReport:
    """Every case of a ``compare`` and the expected case list."""

    results: list[CaseResult]
    expected: list[str] | None

    def keys(self, *status: str) -> list[str]:
        """Keys of the cases with one of the given statuses."""
        return [r.key for r in self.results if r.status in status]

    @property
    def compared(self) -> int:
        """Cases present on both sides."""
        return sum(not r.status.startswith("missing") for r in self.results)

    def unexpected(self) -> list[str]:
        """Snapshot cases that are not in the expected list."""
        if self.expected is None:
            return []
        want = set(self.expected)
        return [r.key for r in self.results if r.key not in want]

    def ok(self, strict: bool = False) -> bool:
        """True when nothing differs, nothing is missing and counts agree."""
        allowed = {"identical"} if strict else {"identical", "same_failure"}
        if any(r.status not in allowed for r in self.results):
            return False
        if self.unexpected():
            return False
        return self.expected is None or self.compared == len(self.expected)


def _snapshot_index(root: Path) -> list[str] | None:
    """Case keys recorded by ``snapshot`` (None for an old snapshot)."""
    path = root / SNAPSHOT_INDEX
    if not path.exists():
        return None
    data = json.loads(path.read_text(encoding="utf-8"))
    return [str(c["key"]) for c in data.get("cases", [])]


def compare_one(b: Path, a: Path, key: str, ignores: tuple[str, ...]) -> CaseResult:
    """Compare one case present on both sides."""
    rcs = (run_rc(b), run_rc(a))
    if rcs[0] != rcs[1]:
        msgs = [failure_message(d) for d, rc in ((b, rcs[0]), (a, rcs[1])) if rc]
        return CaseResult(key, "exit_code", [f"rc {rcs[0]} -> {rcs[1]}", *msgs])
    if rcs[0] not in (0, None):
        mb, ma = failure_message(b), failure_message(a)
        if mb == ma:
            return CaseResult(key, "same_failure", [f"rc={rcs[0]}: {mb}"])
        return CaseResult(
            key, "failure_changed", [f"rc={rcs[0]}", f"- {mb}", f"+ {ma}"]
        )
    diff = compare_case(b, a, ignores)
    if diff.identical:
        return CaseResult(key, "identical", [f"rc={rcs[0]}"])
    detail = [f"only before: {rel}" for rel in diff.only_before]
    detail += [f"only after:  {rel}" for rel in diff.only_after]
    detail += [
        f"{rel}:{line}\n      - {x[:160]}\n      + {y[:160]}"
        for rel, line, x, y in diff.changed
    ]
    return CaseResult(key, "different", detail)


def compare_snapshots(
    before: Path,
    after: Path,
    ignores: tuple[str, ...] = DEFAULT_IGNORES,
    expected: list[str] | None = None,
) -> CompareReport:
    """Compare two snapshot roots case by case.

    ``expected`` is the case-key list; None takes the union of the two
    ``snapshot_cases.json`` indexes (when both snapshots have one).
    Every expected case and every case directory found is reported.
    """
    if expected is None:
        ib, ia = _snapshot_index(before), _snapshot_index(after)
        if ib is not None and ia is not None:
            expected = sorted(set(ib) | set(ia))
    found = {p.name for p in before.iterdir() if p.is_dir()} | {
        p.name for p in after.iterdir() if p.is_dir()
    }
    keys = sorted(found | set(expected or ()))
    results = []
    for key in keys:
        b, a = before / key, after / key
        if not b.is_dir():
            results.append(CaseResult(key, "missing_before"))
        elif not a.is_dir():
            results.append(CaseResult(key, "missing_after"))
        else:
            results.append(compare_one(b, a, key, ignores))
    return CompareReport(results, expected)


def cmd_snapshot(args: argparse.Namespace) -> int:
    """``snapshot`` sub-command."""
    out = Path(args.out).expanduser()
    out.mkdir(parents=True, exist_ok=True)
    gtopt = Path(args.gtopt).expanduser().resolve()
    root = Path(args.root).expanduser() if args.root else None
    specs = _specs(args)
    if not specs:
        raise ValueError("no cases given")
    keys = check_unique_keys(specs, root)

    def run(spec: str) -> tuple[str, str, int | None, str]:
        key = spec_key(spec, root)
        try:
            _, rc = snapshot_case(gtopt, spec, out, args.extra or [], root)
        except (OSError, ValueError) as err:
            print(f"{key:50s} not run: {err}", flush=True)
            return spec, key, None, str(err)
        msg = failure_message(out / key) if rc else ""
        print(f"{key:50s} {'ok' if rc == 0 else f'rc={rc}'}", flush=True)
        return spec, key, rc, msg

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        done = list(pool.map(run, specs))
    (out / SNAPSHOT_INDEX).write_text(
        json.dumps(
            {
                "gtopt": str(gtopt),
                "cases": [
                    {"spec": sp, "key": k, "rc": rc, "error": m}
                    for sp, k, rc, m in done
                ],
            },
            indent=1,
        ),
        encoding="utf-8",
    )
    failed = [(k, rc, m) for _, k, rc, m in done if rc != 0]
    ran_ok = len(done) - len(failed)
    print(f"\n{ran_ok}/{len(keys)} cases ran ok")
    if failed:
        print(f"FAILED ({len(failed)}):")
        for key, rc, msg in failed:
            print(f"  {key}: {'not run' if rc is None else f'rc={rc}'}: {msg}")
    if len(done) != len(keys):
        print(f"ERROR: {len(done)} runs for {len(keys)} cases", file=sys.stderr)
        return 1
    return 1 if failed else 0


def _specs(args: argparse.Namespace) -> list[str]:
    specs = list(args.cases or [])
    for cases_file in args.cases_file or []:
        specs += read_cases_file(Path(cases_file).expanduser())
    return specs


_HEADINGS = (
    ("different", "DIFFERENT"),
    ("exit_code", "EXIT CODE CHANGED"),
    ("failure_changed", "FAILURE MESSAGE CHANGED"),
    ("missing_before", "MISSING in before"),
    ("missing_after", "MISSING in after"),
    ("same_failure", "SAME FAILURE on both sides (not proven identical)"),
)


def cmd_compare(args: argparse.Namespace) -> int:
    """``compare`` sub-command."""
    before = Path(args.before).expanduser()
    after = Path(args.after).expanduser()
    ignores = DEFAULT_IGNORES + tuple(args.ignore or ())
    root = Path(args.root).expanduser() if args.root else None
    specs = _specs(args)
    expected = check_unique_keys(specs, root) if specs else None
    report = compare_snapshots(before, after, ignores, expected)
    for r in report.results:
        print(f"{r.key:50s} {r.status}")
    for status, title in _HEADINGS:
        sel = [r for r in report.results if r.status == status]
        if not sel:
            continue
        print(f"\n{title} ({len(sel)}):")
        for r in sel:
            print(f"  {r.key}")
            for line in r.detail[: args.max_files]:
                print(f"    {line}")
    n_ident = len(report.keys("identical"))
    n_same = len(report.keys("same_failure"))
    total = len(report.expected) if report.expected is not None else len(report.results)
    print(
        f"\n{n_ident}/{total} cases identical, {n_same} same failure, "
        f"{report.compared} compared"
    )
    if report.expected is not None and report.compared != len(report.expected):
        print(
            f"ERROR: compared {report.compared} cases, expected {len(report.expected)}",
            file=sys.stderr,
        )
    if extra := report.unexpected():
        print(
            f"ERROR: {len(extra)} snapshot cases not in the case list: "
            + ", ".join(extra),
            file=sys.stderr,
        )
    return 0 if report.ok(args.strict) else 1


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    sub = parser.add_subparsers(dest="command", required=True)
    snap = sub.add_parser("snapshot", help="run cases with one binary")
    snap.add_argument("--gtopt", required=True, help="gtopt binary")
    snap.add_argument("--out", required=True, help="snapshot root directory")
    snap.add_argument(
        "--extra", action="append", help="extra gtopt argument (repeatable)"
    )
    snap.add_argument(
        "--cases-file",
        action="append",
        help="file with one case spec per line (repeatable)",
    )
    snap.add_argument("-j", "--jobs", type=int, default=1, help="cases run in parallel")
    snap.add_argument(
        "--root", help="directory the snapshot keys are relative to (default cwd)"
    )
    snap.add_argument(
        "cases", nargs="*", help="planning JSON files or case dirs [@LABEL:k=v,...]"
    )
    snap.set_defaults(func=cmd_snapshot)
    comp = sub.add_parser("compare", help="compare two snapshots")
    comp.add_argument("before")
    comp.add_argument("after")
    comp.add_argument(
        "--cases-file",
        action="append",
        help="expected case list (repeatable; default: the snapshot indexes)",
    )
    comp.add_argument("--cases", nargs="*", help="further expected case specs")
    comp.add_argument(
        "--root", help="directory the snapshot keys are relative to (default cwd)"
    )
    comp.add_argument(
        "--strict",
        action="store_true",
        help="a same failure on both sides also fails the check",
    )
    comp.add_argument("--ignore", action="append", help="extra glob to skip")
    comp.add_argument(
        "--max-files", type=int, default=20, help="changed files listed per case"
    )
    comp.set_defaults(func=cmd_compare)
    args = parser.parse_args(argv)
    try:
        return int(args.func(args))
    except ValueError as err:
        print(f"error: {err}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
