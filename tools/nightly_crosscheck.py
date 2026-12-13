# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Nightly profiling / coverage cross-check and trends.

Helper of the nightly full-run script.  Three sub-commands, each writes a
machine-readable JSON summary (diffed against the previous night's copy)
and a Markdown fragment that the nightly report embeds verbatim:

``profile``
    Per profiled case: wall time (``/usr/bin/time -v``), peak RSS, total
    callgrind instructions (Ir, deterministic) and the hottest functions.
    Flags regressions above ``--threshold`` percent vs the previous night.

``join``
    Joins the callgrind line/function costs of the profiled cases with the
    C++ lcov coverage (``coverage.info``) of the unit + integration tests,
    restricted to gtopt's own sources (``source/``, ``include/gtopt/``,
    ``plugins/``):

    1. hot and not covered   -- hot lines (inclusive Ir share of a run
       above ``--hot-line-pct``) whose lcov hit count is
       ``<= --low-hits``: untested hot paths;
    2. used but not covered  -- lines with Ir > 0 in a profiled run and
       zero test hits;
    3. covered but unused    -- per-file count of lines hit by the tests
       but never executed by any profiled run (informational);
    4. hot functions         -- top functions by inclusive Ir with the
       test coverage of the lines they executed.

``coverage``
    C++ (lcov) line/function/branch and Python (coverage.py JSON) totals,
    with the drop vs the previous night flagged.

Paths of the two builds are mapped onto the repository through
``--repo-root`` (repeatable): a path under a root becomes repo-relative;
otherwise the last ``/source/``, ``/include/gtopt/`` or ``/plugins/``
component is used when that file exists under the first root.

Run:  python tools/nightly_crosscheck.py {profile,join,coverage} --help
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import statistics
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

GTOPT_PREFIXES = ("source/", "include/gtopt/", "plugins/")
_MARKERS = ("/source/", "/include/gtopt/", "/plugins/")


# ---------------------------------------------------------------------------
# callgrind
# ---------------------------------------------------------------------------
@dataclass
class FnCost:
    """Self / inclusive Ir of one function (keyed by its name)."""

    file: str = ""
    self_ir: int = 0
    call_ir: int = 0
    lines: set[tuple[str, int]] = field(default_factory=set)

    @property
    def incl_ir(self) -> int:
        """Self cost plus the inclusive cost of its (non-recursive) calls."""
        return self.self_ir + self.call_ir


@dataclass
class CallgrindProfile:
    """Per-line and per-function Ir of one callgrind run."""

    total_ir: int = 0
    line_self: dict[tuple[str, int], int] = field(
        default_factory=lambda: defaultdict(int)
    )
    line_incl: dict[tuple[str, int], int] = field(
        default_factory=lambda: defaultdict(int)
    )
    functions: dict[str, FnCost] = field(default_factory=dict)


def _expand_name(kind: str, raw: str, table: dict[tuple[str, str], str]) -> str:
    """Resolve callgrind name compression: ``(id) name`` / ``(id)``."""
    m = re.match(r"^\((\d+)\)\s*(.*)$", raw)
    if not m:
        return raw.strip()
    key = (kind, m.group(1))
    if m.group(2):
        table[key] = m.group(2).strip()
    return table.get(key, "")


def _sub_positions(tokens: list[str], prev: list[int]) -> list[int]:
    """Decode (possibly relative ``+N``/``-N``/``*``) sub-positions."""
    out: list[int] = []
    for i, tok in enumerate(tokens):
        last = prev[i] if i < len(prev) else 0
        if tok == "*":
            out.append(last)
        elif tok[0] in "+-":
            out.append(last + int(tok, 0))
        else:
            out.append(int(tok, 0))
    return out


# File-name kinds share one compression table ("fl", "fi", "fe", "cfi",
# "cfl", "jfi" all use the file table), as do "fn"/"cfn"/"jfn" and
# "ob"/"cob".
_KIND = {
    "fl": "fl",
    "fi": "fl",
    "fe": "fl",
    "cfi": "fl",
    "cfl": "fl",
    "jfi": "fl",
    "fn": "fn",
    "cfn": "fn",
    "jfn": "fn",
    "ob": "ob",
    "cob": "ob",
}


def parse_callgrind(path: Path) -> CallgrindProfile:
    """Parse a callgrind.out file (line positions, first event = Ir)."""
    # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    prof = CallgrindProfile()
    names: dict[tuple[str, str], str] = {}
    npos = 1
    line_idx = 0
    ir_idx = 0
    prev: list[int] = []
    cur_file = ""
    cur_fn = ""
    cfn = ""
    in_call = False
    with path.open(encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            c0 = line[0]
            if c0.isdigit() or c0 in "+-*":
                toks = line.split()
                pos = _sub_positions(toks[:npos], prev)
                prev = pos
                costs = toks[npos:]
                ir = int(costs[ir_idx]) if len(costs) > ir_idx else 0
                key = (cur_file, pos[line_idx])
                fn = prof.functions.get(cur_fn)
                if fn is None:
                    fn = prof.functions[cur_fn] = FnCost(file=cur_file)
                if in_call:
                    in_call = False
                    prof.line_incl[key] += ir
                    if cfn != cur_fn:
                        fn.call_ir += ir
                else:
                    prof.line_self[key] += ir
                    prof.line_incl[key] += ir
                    fn.self_ir += ir
                if ir > 0:
                    fn.lines.add(key)
                continue
            tag, sep, rest = line.partition("=")
            if tag in _KIND and sep:
                value = _expand_name(_KIND[tag], rest, names)
                if tag in ("fl", "fi", "fe"):
                    cur_file = value
                elif tag == "fn":
                    cur_fn = value
                    if cur_fn not in prof.functions:
                        prof.functions[cur_fn] = FnCost(file=cur_file)
                elif tag == "cfn":
                    cfn = value
                continue
            if tag == "calls":
                in_call = True
                continue
            if line.startswith("positions:"):
                kinds = line.split(":", 1)[1].split()
                npos = len(kinds)
                line_idx = kinds.index("line") if "line" in kinds else 0
            elif line.startswith("events:"):
                events = line.split(":", 1)[1].split()
                ir_idx = events.index("Ir") if "Ir" in events else 0
            elif line.startswith(("summary:", "totals:")):
                vals = line.split(":", 1)[1].split()
                if len(vals) > ir_idx:
                    prof.total_ir = max(prof.total_ir, int(vals[ir_idx]))
    if prof.total_ir == 0:
        prof.total_ir = sum(prof.line_self.values())
    return prof


# ---------------------------------------------------------------------------
# lcov
# ---------------------------------------------------------------------------
@dataclass
class LcovData:
    """Per-file line hits plus the LF/LH, FNF/FNH, BRF/BRH totals."""

    lines: dict[str, dict[int, int]] = field(default_factory=dict)
    totals: dict[str, int] = field(default_factory=lambda: defaultdict(int))


def parse_lcov(path: Path) -> LcovData:
    """Parse an lcov tracefile (SF/DA/LF/LH/FNF/FNH/BRF/BRH records)."""
    data = LcovData()
    cur_sf: str | None = None
    with path.open(encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.strip()
            if line.startswith("SF:"):
                cur_sf = line[3:]
                data.lines.setdefault(cur_sf, {})
            elif line.startswith("DA:") and cur_sf is not None:
                parts = line[3:].split(",")
                ln, hits = int(parts[0]), int(float(parts[1]))
                file_lines = data.lines[cur_sf]
                file_lines[ln] = file_lines.get(ln, 0) + hits
            elif line[:3] in ("LF:", "LH:") or line[:4] in (
                "FNF:",
                "FNH:",
                "BRF:",
                "BRH:",
            ):
                key, _, val = line.partition(":")
                data.totals[key] += int(val)
            elif line == "end_of_record":
                cur_sf = None
    return data


# ---------------------------------------------------------------------------
# path mapping
# ---------------------------------------------------------------------------
class PathMapper:
    """Map absolute build/source paths onto repo-relative gtopt paths."""

    def __init__(self, roots: list[str]) -> None:
        self.roots = [os.path.normpath(os.path.realpath(r)) for r in roots]
        self._cache: dict[str, str | None] = {}

    def __call__(self, path: str) -> str | None:
        """Repo-relative path of a gtopt source, else None."""
        if path in self._cache:
            return self._cache[path]
        rel = self._map(path)
        if rel is not None and not rel.startswith(GTOPT_PREFIXES):
            rel = None
        self._cache[path] = rel
        return rel

    def _map(self, path: str) -> str | None:
        norm = os.path.normpath(path)
        for root in self.roots:
            if norm.startswith(root + os.sep):
                return norm[len(root) + 1 :]
        real = os.path.realpath(norm) if os.path.isabs(norm) else norm
        for root in self.roots:
            if real.startswith(root + os.sep):
                return real[len(root) + 1 :]
        for marker in _MARKERS:
            idx = norm.rfind(marker)
            if idx >= 0:
                rel = norm[idx + 1 :]
                if self.roots and Path(self.roots[0], rel).is_file():
                    return rel
        if (
            not os.path.isabs(norm)
            and self.roots
            and Path(self.roots[0], norm).is_file()
        ):
            return norm
        return None


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------
def _pct(part: float, total: float) -> float:
    return 100.0 * part / total if total else 0.0


def _change(cur: float | None, prev: float | None) -> float | None:
    if cur is None or prev is None or prev == 0:
        return None
    return 100.0 * (cur - prev) / prev


def _fmt_change(chg: float | None, threshold: float) -> str:
    if chg is None:
        return "—"
    flag = " ⚠" if chg > threshold else ""
    return f"{chg:+.1f}%{flag}"


def _load_json(path: str | None) -> dict[str, Any] | None:
    if not path:
        return None
    try:
        with open(path, encoding="utf-8") as fh:
            data = json.load(fh)
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


def _write_json(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def _short_fn(name: str, width: int = 70) -> str:
    name = name.replace("|", "\\|")
    return name if len(name) <= width else name[: width - 1] + "…"


def parse_timing(path: Path) -> dict[str, Any]:
    """Wall seconds and peak RSS from ``/usr/bin/time -v`` repetitions."""
    walls: list[float] = []
    rss: list[int] = []
    status: list[int] = []
    if path.is_file():
        for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            m = re.match(r"Elapsed \(wall clock\) time.*: *([0-9:.]+)$", line)
            if m:
                secs = 0.0
                for part in m.group(1).split(":"):
                    secs = secs * 60 + float(part)
                walls.append(secs)
            m = re.match(r"Maximum resident set size \(kbytes\): *(\d+)", line)
            if m:
                rss.append(int(m.group(1)))
            m = re.match(r"Exit status: *(\d+)", line)
            if m:
                status.append(int(m.group(1)))
    return {
        "reps": len(walls),
        "wall_s_median": statistics.median(walls) if walls else None,
        "wall_s_min": min(walls) if walls else None,
        "rss_mb_max": max(rss) / 1024.0 if rss else None,
        "exit_status": max(status) if status else None,
    }


def _case_dirs(profiling_dir: Path) -> list[Path]:
    return sorted(
        d
        for d in profiling_dir.iterdir()
        if d.is_dir()
        and ((d / "timing.txt").is_file() or (d / "callgrind.out").is_file())
    )


# ---------------------------------------------------------------------------
# profile
# ---------------------------------------------------------------------------
def cmd_profile(args: argparse.Namespace) -> int:
    """Per-case wall time / RSS / Ir / hot functions + trend."""
    pdir = Path(args.profiling_dir)
    cases: dict[str, Any] = {}
    for cdir in _case_dirs(pdir):
        entry = parse_timing(cdir / "timing.txt")
        cg = cdir / "callgrind.out"
        entry["total_ir"] = None
        entry["top_functions"] = []
        if cg.is_file():
            prof = parse_callgrind(cg)
            entry["total_ir"] = prof.total_ir
            top = sorted(
                prof.functions.items(), key=lambda kv: kv[1].self_ir, reverse=True
            )[: args.top]
            entry["top_functions"] = [
                {
                    "name": name,
                    "file": os.path.basename(fn.file),
                    "self_pct": round(_pct(fn.self_ir, prof.total_ir), 2),
                }
                for name, fn in top
            ]
        cases[cdir.name] = entry
    summary = {"cases": cases}
    _write_json(Path(args.out_json), summary)

    prev = (_load_json(args.prev_json) or {}).get("cases", {})
    thr = args.threshold
    md = [
        (
            "| case | wall (s, median) | Δ wall | peak RSS (MB) | Δ RSS "
            "| Ir (M) | Δ Ir | exit |"
        ),
        "|---|---|---|---|---|---|---|---|",
    ]
    regressions: list[str] = []
    for name, cur in cases.items():
        old = prev.get(name, {})
        d_wall = _change(cur["wall_s_median"], old.get("wall_s_median"))
        d_rss = _change(cur["rss_mb_max"], old.get("rss_mb_max"))
        d_ir = _change(cur["total_ir"], old.get("total_ir"))
        for label, chg in (("wall", d_wall), ("RSS", d_rss), ("Ir", d_ir)):
            if chg is not None and chg > thr:
                regressions.append(f"{name}: {label} {chg:+.1f}%")
        cells = [name]
        for val, chg, fmt in (
            (cur["wall_s_median"], d_wall, "{:.2f}"),
            (cur["rss_mb_max"], d_rss, "{:.0f}"),
            (cur["total_ir"] / 1e6 if cur["total_ir"] else None, d_ir, "{:.0f}"),
        ):
            cells += [fmt.format(val), _fmt_change(chg, thr)] if val else ["n/a", "—"]
        ex = cur["exit_status"]
        cells.append("?" if ex is None else str(ex))
        md.append("| " + " | ".join(cells) + " |")
    md.append("")
    if not prev:
        md.append("No previous night to compare against.")
    elif regressions:
        md.append(f"**Regressions > {thr:g}%:** " + "; ".join(regressions))
    else:
        md.append(f"No regression > {thr:g}% vs the previous night.")
    md.append("")
    md.append(
        "Wall time is measured under `nice -n 19` on a shared box (noisy); "
        "Ir (callgrind instructions) is deterministic."
    )
    for name, cur in cases.items():
        if not cur["top_functions"]:
            continue
        md += ["", f"<details><summary>{name}: top functions (self Ir)</summary>", ""]
        md += ["| self % | function | file |", "|---|---|---|"]
        md += [
            f"| {f['self_pct']:.1f} | `{_short_fn(f['name'])}` | {f['file']} |"
            for f in cur["top_functions"]
        ]
        md += ["", "</details>"]
    Path(args.md).write_text("\n".join(md) + "\n", encoding="utf-8")
    return 0


# ---------------------------------------------------------------------------
# join
# ---------------------------------------------------------------------------
@dataclass
class _LineAgg:
    incl_pct: float = 0.0
    self_pct: float = 0.0
    cases: set[str] = field(default_factory=set)


def _collect_profiles(
    pdir: Path, mapper: PathMapper
) -> tuple[dict[tuple[str, int], _LineAgg], dict[str, dict[str, Any]]]:
    """Per gtopt line: max inclusive/self Ir share over the cases."""
    lines: dict[tuple[str, int], _LineAgg] = defaultdict(_LineAgg)
    fns: dict[str, dict[str, Any]] = {}
    for cdir in _case_dirs(pdir):
        cg = cdir / "callgrind.out"
        if not cg.is_file():
            continue
        prof = parse_callgrind(cg)
        total = prof.total_ir
        for (f, ln), incl in prof.line_incl.items():
            rel = mapper(f)
            if rel is None or ln <= 0 or incl <= 0:
                continue
            agg = lines[(rel, ln)]
            agg.incl_pct = max(agg.incl_pct, _pct(incl, total))
            agg.self_pct = max(
                agg.self_pct, _pct(prof.line_self.get((f, ln), 0), total)
            )
            agg.cases.add(cdir.name)
        for name, fn in prof.functions.items():
            rel = mapper(fn.file)
            if rel is None:
                continue
            entry = fns.setdefault(
                name,
                {"file": rel, "incl_pct": 0.0, "self_pct": 0.0, "lines": set()},
            )
            entry["incl_pct"] = max(entry["incl_pct"], _pct(fn.incl_ir, total))
            entry["self_pct"] = max(entry["self_pct"], _pct(fn.self_ir, total))
            for f, ln in fn.lines:
                lrel = mapper(f)
                if lrel is not None and ln > 0:
                    entry["lines"].add((lrel, ln))
    return lines, fns


def cmd_join(args: argparse.Namespace) -> int:
    """Cross-check profiled lines/functions against lcov coverage."""
    # pylint: disable=too-many-locals,too-many-statements,too-many-branches
    mapper = PathMapper(args.repo_root)
    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    lines, fns = _collect_profiles(Path(args.profiling_dir), mapper)
    lcov = parse_lcov(Path(args.coverage_info))
    cov: dict[str, dict[int, int]] = {}
    for sf, das in lcov.lines.items():
        rel = mapper(sf)
        if rel is None:
            continue
        tgt = cov.setdefault(rel, {})
        for ln, hits in das.items():
            tgt[ln] = tgt.get(ln, 0) + hits

    hot_unc: list[tuple[str, int, _LineAgg, int]] = []
    used_unc: list[tuple[str, int, _LineAgg]] = []
    not_instrumented = 0
    for (f, ln), agg in lines.items():
        file_hits = cov.get(f)
        if file_hits is None or ln not in file_hits:
            not_instrumented += 1
            continue
        hits = file_hits[ln]
        if agg.incl_pct >= args.hot_line_pct and hits <= args.low_hits:
            hot_unc.append((f, ln, agg, hits))
        if hits == 0:
            used_unc.append((f, ln, agg))
    hot_unc.sort(key=lambda t: -t[2].incl_pct)
    used_unc.sort(key=lambda t: (t[0], t[1]))

    per_file_unused: list[tuple[str, int, int]] = []
    covered_unused_total = 0
    for f, das in sorted(cov.items()):
        covered = [ln for ln, h in das.items() if h > 0]
        unused = sum(1 for ln in covered if (f, ln) not in lines)
        covered_unused_total += unused
        if covered:
            per_file_unused.append((f, len(covered), unused))

    hot_fns: list[dict[str, Any]] = []
    for name, ent in fns.items():
        instr = [(f, ln) for f, ln in ent["lines"] if ln in cov.get(f, {})]
        covd = sum(1 for f, ln in instr if cov[f][ln] > 0)
        hot_fns.append(
            {
                "name": name,
                "file": ent["file"],
                "incl_pct": round(ent["incl_pct"], 3),
                "self_pct": round(ent["self_pct"], 3),
                "executed_lines": len(instr),
                "covered_lines": covd,
                "coverage_pct": round(_pct(covd, len(instr)), 1) if instr else None,
            }
        )
    hot_fns.sort(key=lambda d: -d["incl_pct"])
    hot_fns = hot_fns[: args.top]

    with (out / "hot_uncovered.csv").open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["file", "line", "incl_ir_pct", "self_ir_pct", "test_hits", "cases"])
        for f, ln, agg, hits in hot_unc:
            w.writerow(
                [
                    f,
                    ln,
                    f"{agg.incl_pct:.4f}",
                    f"{agg.self_pct:.4f}",
                    hits,
                    " ".join(sorted(agg.cases)),
                ]
            )
    with (out / "used_uncovered.csv").open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["file", "line", "incl_ir_pct", "self_ir_pct", "cases"])
        for f, ln, agg in used_unc:
            w.writerow(
                [
                    f,
                    ln,
                    f"{agg.incl_pct:.4f}",
                    f"{agg.self_pct:.4f}",
                    " ".join(sorted(agg.cases)),
                ]
            )
    with (out / "covered_unused.csv").open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["file", "covered_lines", "covered_unused_lines"])
        for row in sorted(per_file_unused, key=lambda r: -r[2]):
            w.writerow(row)
    with (out / "hot_functions.csv").open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        cols = [
            "name",
            "file",
            "incl_pct",
            "self_pct",
            "executed_lines",
            "covered_lines",
            "coverage_pct",
        ]
        w.writerow(cols)
        for d in hot_fns:
            w.writerow([d[c] for c in cols])

    summary = {
        "profiled_gtopt_lines": len(lines),
        "profiled_not_instrumented": not_instrumented,
        "hot_uncovered_lines": len(hot_unc),
        "used_uncovered_lines": len(used_unc),
        "covered_unused_lines": covered_unused_total,
        "hot_line_pct": args.hot_line_pct,
        "low_hits": args.low_hits,
        "hot_uncovered": [f"{f}:{ln}" for f, ln, _a, _h in hot_unc],
        "hot_functions": hot_fns,
    }
    _write_json(out / "summary.json", summary)

    prev = _load_json(args.prev_json)
    md: list[str] = []
    md.append(
        f"- profiled gtopt lines: {len(lines)} "
        f"({not_instrumented} without an lcov line record, skipped)"
    )

    def trend(key: str) -> str:
        if not prev or key not in prev:
            return ""
        delta = summary[key] - prev[key]
        flag = " ⚠" if delta > 0 and key == "hot_uncovered_lines" else ""
        return f" (Δ {delta:+d} vs previous night{flag})"

    md.append(
        f"- **1. hot and not covered** (incl. Ir ≥ {args.hot_line_pct:g}% of a run, "
        f"test hits ≤ {args.low_hits}): **{len(hot_unc)}** lines"
        + trend("hot_uncovered_lines")
    )
    if prev and "hot_uncovered" in prev:
        new = sorted(set(summary["hot_uncovered"]) - set(prev["hot_uncovered"]))
        if new:
            md.append(
                f"  - new since previous night: {', '.join(new[:15])}"
                + (" …" if len(new) > 15 else "")
            )
    md.append(
        f"- **2. used in profiled runs but not covered:** {len(used_unc)} lines"
        + trend("used_uncovered_lines")
    )
    md.append(
        f"- **3. covered but unused by the profiled runs:** "
        f"{covered_unused_total} lines (informational)" + trend("covered_unused_lines")
    )
    if hot_unc:
        md += [
            "",
            "Hot and not covered (top 25):",
            "",
            "| file:line | incl Ir % | self Ir % | test hits | cases |",
            "|---|---|---|---|---|",
        ]
        md += [
            f"| `{f}:{ln}` | {agg.incl_pct:.2f} | {agg.self_pct:.2f} | {hits} "
            f"| {' '.join(sorted(agg.cases))} |"
            for f, ln, agg, hits in hot_unc[:25]
        ]
    if used_unc:
        by_file: dict[str, int] = defaultdict(int)
        for f, _ln, _agg in used_unc:
            by_file[f] += 1
        md += [
            "",
            "Used but not covered, by file (top 15):",
            "",
            "| file | lines |",
            "|---|---|",
        ]
        md += [
            f"| `{f}` | {n} |"
            for f, n in sorted(by_file.items(), key=lambda kv: -kv[1])[:15]
        ]
    md += [
        "",
        (
            f"**4. hot functions** (top {min(args.top, len(hot_fns))} by "
            "inclusive Ir; coverage = test-covered share of the lines the "
            "profiled runs executed):"
        ),
        "",
        "| incl % | self % | cov % | function | file |",
        "|---|---|---|---|---|",
    ]
    for d in hot_fns[: args.top]:
        cov_s = f"{d['coverage_pct']:.0f}" if d["coverage_pct"] is not None else "n/a"
        md.append(
            f"| {d['incl_pct']:.1f} | {d['self_pct']:.1f} | {cov_s} "
            f"| `{_short_fn(d['name'])}` | {d['file']} |"
        )
    md += [
        "",
        "<details><summary>3. covered but unused, by file (top 15)</summary>",
        "",
        "| file | covered | unused by profile |",
        "|---|---|---|",
    ]
    md += [
        f"| `{f}` | {c} | {u} |"
        for f, c, u in sorted(per_file_unused, key=lambda r: -r[2])[:15]
    ]
    md += ["", "</details>", "", f"CSV/JSON: `{out}`"]
    Path(args.md).write_text("\n".join(md) + "\n", encoding="utf-8")
    return 0


# ---------------------------------------------------------------------------
# coverage
# ---------------------------------------------------------------------------
def cmd_coverage(args: argparse.Namespace) -> int:
    """C++ + Python coverage totals with the drop vs the previous night."""
    summary: dict[str, float] = {}
    if args.lcov_info and Path(args.lcov_info).is_file():
        tot = parse_lcov(Path(args.lcov_info)).totals
        for label, hit, found in (
            ("cpp_lines", "LH", "LF"),
            ("cpp_functions", "FNH", "FNF"),
            ("cpp_branches", "BRH", "BRF"),
        ):
            if tot.get(found):
                summary[label] = round(_pct(tot[hit], tot[found]), 2)
    py = _load_json(args.py_coverage_json)
    if py and isinstance(py.get("totals"), dict):
        pct = py["totals"].get("percent_covered")
        if isinstance(pct, (int, float)):
            summary["python_total"] = round(float(pct), 2)
    _write_json(Path(args.out_json), summary)
    prev = _load_json(args.prev_json) or {}
    md = ["| metric | today | previous | Δ (pp) |", "|---|---|---|---|"]
    drops: list[str] = []
    for key, val in summary.items():
        old = prev.get(key)
        if isinstance(old, (int, float)):
            delta = val - old
            flag = " ⚠" if delta <= -args.drop else ""
            if flag:
                drops.append(f"{key} {delta:+.2f} pp")
            md.append(f"| {key} | {val:.2f}% | {old:.2f}% | {delta:+.2f}{flag} |")
        else:
            md.append(f"| {key} | {val:.2f}% | — | — |")
    md.append("")
    if not summary:
        md.append("No coverage data today.")
    elif drops:
        md.append("**Coverage drops:** " + "; ".join(drops))
    elif prev:
        md.append("No coverage drop vs the previous night.")
    else:
        md.append("No previous night to compare against.")
    Path(args.md).write_text("\n".join(md) + "\n", encoding="utf-8")
    return 0


def _parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description=(__doc__ or "").split("\n\n", maxsplit=1)[0]
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    pp = sub.add_parser("profile", help="per-case wall/RSS/Ir + trend")
    pp.add_argument("--profiling-dir", required=True)
    pp.add_argument("--out-json", required=True)
    pp.add_argument("--md", required=True)
    pp.add_argument("--prev-json")
    pp.add_argument("--top", type=int, default=10)
    pp.add_argument(
        "--threshold",
        type=float,
        default=10.0,
        help="regression flag threshold in percent",
    )
    pp.set_defaults(func=cmd_profile)

    pj = sub.add_parser("join", help="profiling x coverage cross-check")
    pj.add_argument("--profiling-dir", required=True)
    pj.add_argument("--coverage-info", required=True)
    pj.add_argument("--repo-root", action="append", required=True)
    pj.add_argument("--out-dir", required=True)
    pj.add_argument("--md", required=True)
    pj.add_argument("--prev-json")
    pj.add_argument("--hot-line-pct", type=float, default=0.5)
    pj.add_argument("--low-hits", type=int, default=0)
    pj.add_argument("--top", type=int, default=25)
    pj.set_defaults(func=cmd_join)

    pc = sub.add_parser("coverage", help="coverage totals + trend")
    pc.add_argument("--lcov-info")
    pc.add_argument("--py-coverage-json")
    pc.add_argument("--out-json", required=True)
    pc.add_argument("--md", required=True)
    pc.add_argument("--prev-json")
    pc.add_argument(
        "--drop",
        type=float,
        default=0.1,
        help="flag drops of at least this many percentage points",
    )
    pc.set_defaults(func=cmd_coverage)
    return p


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    args = _parser().parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
