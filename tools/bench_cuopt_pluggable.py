#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A/B benchmark of cuOpt's pluggable basis LU and crossover backends.

Matrix (``--matrix``):
  native      PDLP + native LU + native crossover (baseline)
  gtlu        PDLP + gtlu (gtopt-lu) LU + native crossover
  highs       PDLP + native LU + HiGHS/IPX crossover (highs_xover_* ABI)
  gtlu_highs  PDLP + gtlu LU + HiGHS/IPX crossover
  off         PDLP + native LU + crossover off (diagnostic interior point,
              added with ``--include-off``)

Runs on an NVIDIA GPU host (cuOpt requires a GPU for PDLP). Records PDLP
time, LU time (factor / FTRAN / BTRAN / update), LU nnz and growth,
crossover time by stage (basis selection, initial factor, dual push, primal
push, clean-up), pushes, primal/dual violations, objective and (in gtopt
mode with ``--kappa-reference highs``) the HiGHS reference objective and
basis condition number kappa.

Examples::

    # cuOpt CLI directly on MPS files (decompresses .gz / .zst into work dir)
    python tools/bench_cuopt_pluggable.py \\
        --cuopt-cli ~/tmp/build-cuopt-pluggable/cuopt_cli \\
        --mps cases/c0/system_c0.mps \\
        --corpus \\
        --repeats 3 --csv-out ~/tmp/cuopt_ab.csv --json-out ~/tmp/cuopt_ab.json

    # End-to-end through gtopt's cuOpt plugin on planning cases + HiGHS kappa
    python tools/bench_cuopt_pluggable.py --mode gtopt \\
        --gtopt build/standalone/gtopt --cuopt-cli ~/tmp/build-cuopt-pluggable/cuopt_cli \\
        --case cases/c0/system_c0.json --case cases/ieee_14b/ieee_14b.json \\
        --kappa-reference highs

    # Validate the log parser on CPU (no GPU needed)
    python tools/bench_cuopt_pluggable.py --self-test
"""

from __future__ import annotations

import argparse
import csv
import gzip
import json
import lzma
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path

MATRIX: dict[str, tuple[str, str]] = {
    "native": ("native", "native"),
    "gtlu": ("gtlu", "native"),
    "highs": ("native", "highs"),
    "gtlu_highs": ("gtlu", "highs"),
    "off": ("native", "off"),
}

RE_PDLP_BACKENDS = re.compile(r"PDLP crossover backends:\s*lu=(\S+)\s+crossover=(\S+)")
RE_PDLP_TIME = re.compile(r"PDLP solve time:\s*([\d.]+)s")
RE_NATIVE_SUMMARY = re.compile(
    r"Crossover summary:\s*crossover_backend=native\s+lu_backend=(\S+)\s+"
    r"status=(\d+)\s+obj=(\S+)\s+primal_viol=(\S+)\s+dual_viol=(\S+)\s+"
    r"dual_pushes=(\d+)\s+primal_pushes=(\d+)\s+"
    r"lu_factors=(\d+)\s+lu_updates=(\d+)\s+lu_nnz=(\d+)\s+"
    r"lu_factor_s=([\d.]+)\s+lu_ftran_s=([\d.]+)\s+lu_btran_s=([\d.]+)\s+"
    r"lu_update_s=([\d.]+)\s+lu_growth=(\S+)\s+"
    r"stage_s\[basis=([\d.]+)\s+factor=([\d.]+)\s+dual_push=([\d.]+)\s+"
    r"primal_push=([\d.]+)\s+cleanup=([\d.]+)\]\s+crossover_s=([\d.]+)"
)
RE_HIGHS_SUMMARY = re.compile(
    r"Crossover summary:\s*crossover_backend=highs\s+status=(\d+)\s+"
    r"obj=(\S+)\s+highs_obj=(\S+)\s+primal_viol=(\S+)\s+dual_viol=(\S+)\s+"
    r"highs_primal_viol=(\S+)\s+highs_dual_viol=(\S+)\s+"
    r"pushes=(\d+)\s+iters=(\d+)\s+crossover_s=([\d.]+)"
)
RE_OFF_SUMMARY = re.compile(
    r"Crossover summary:\s*crossover_backend=off.*?obj=(\S+)\s+"
    r"primal_viol=(\S+)\s+dual_viol=(\S+)"
)
RE_STATUS_LINE = re.compile(
    r"Status:\s*(\S+)\s+Objective:\s*(\S+)\s+Iterations:\s*(\d+)\s+Time:\s*([\d.]+)s"
)
RE_HIGHS_KAPPA = re.compile(r"kappa[^\d]*([\d.eE+-]+)", re.IGNORECASE)


@dataclass
class RunResult:
    case: str
    config: str
    repeat: int
    lu_backend: str = ""
    crossover_backend: str = ""
    effective_crossover: str = ""
    status: str = ""
    objective: float | None = None
    ref_objective: float | None = None
    rel_obj_gap: float | None = None
    kappa: float | None = None
    pdlp_s: float | None = None
    crossover_s: float | None = None
    total_wall_s: float = 0.0
    lu_factor_s: float | None = None
    lu_ftran_s: float | None = None
    lu_btran_s: float | None = None
    lu_update_s: float | None = None
    lu_factors: int | None = None
    lu_updates: int | None = None
    lu_nnz: int | None = None
    lu_growth: float | None = None
    stage_basis_s: float | None = None
    stage_factor_s: float | None = None
    stage_dual_push_s: float | None = None
    stage_primal_push_s: float | None = None
    stage_cleanup_s: float | None = None
    pushes: int | None = None
    primal_viol: float | None = None
    dual_viol: float | None = None
    returncode: int = 0
    log_file: str = ""


def _f(value: str) -> float:
    v = float(value)
    return v


def parse_cuopt_log(case: str, config: str, repeat: int, text: str) -> RunResult:
    """Extract PDLP, LU, crossover stage and violation metrics from a log."""
    lu_cfg, xover_cfg = MATRIX[config]
    res = RunResult(
        case=case,
        config=config,
        repeat=repeat,
        lu_backend=lu_cfg,
        crossover_backend=xover_cfg,
        effective_crossover=xover_cfg,
    )
    m = RE_PDLP_BACKENDS.search(text)
    if m:
        res.lu_backend, res.effective_crossover = m.group(1), m.group(2)
    if "Crossover backend 'highs' unavailable" in text or (
        "HiGHS crossover failed" in text and "falling back to native" in text
    ):
        res.effective_crossover = "native (fallback)"

    times = RE_PDLP_TIME.findall(text)
    if times:
        res.pdlp_s = _f(times[-1])

    # Concurrent solves can run both barrier and PDLP crossovers; the last
    # summary is the one that produced the returned solution.
    idx = text.rfind("Crossover summary:")
    summary_text = text[idx:] if idx >= 0 else ""
    m = RE_NATIVE_SUMMARY.search(summary_text)
    if m:
        g = m.groups()
        if res.effective_crossover != "native (fallback)":
            res.effective_crossover = "native"
        res.lu_backend = g[0]
        res.status = f"crossover_status_{g[1]}"
        res.objective = _f(g[2])
        res.primal_viol = _f(g[3])
        res.dual_viol = _f(g[4])
        res.pushes = int(g[5]) + int(g[6])
        res.lu_factors = int(g[7])
        res.lu_updates = int(g[8])
        res.lu_nnz = int(g[9])
        res.lu_factor_s = _f(g[10])
        res.lu_ftran_s = _f(g[11])
        res.lu_btran_s = _f(g[12])
        res.lu_update_s = _f(g[13])
        res.lu_growth = _f(g[14])
        res.stage_basis_s = _f(g[15])
        res.stage_factor_s = _f(g[16])
        res.stage_dual_push_s = _f(g[17])
        res.stage_primal_push_s = _f(g[18])
        res.stage_cleanup_s = _f(g[19])
        res.crossover_s = _f(g[20])
    else:
        m = RE_HIGHS_SUMMARY.search(summary_text)
        if m:
            g = m.groups()
            res.effective_crossover = "highs"
            res.status = f"highs_status_{g[0]}"
            res.objective = _f(g[1])
            res.primal_viol = _f(g[3])
            res.dual_viol = _f(g[4])
            res.pushes = int(g[7])
            res.crossover_s = _f(g[9])
        else:
            m = RE_OFF_SUMMARY.search(summary_text)
            if m:
                res.effective_crossover = "off"
                res.objective = _f(m.group(1))
                res.primal_viol = _f(m.group(2))
                res.dual_viol = _f(m.group(3))

    status_lines = RE_STATUS_LINE.findall(text)
    if status_lines:
        last = status_lines[-1]
        res.status = last[0]
        if res.objective is None:
            res.objective = _f(last[1])
        if res.pdlp_s is None:
            res.pdlp_s = _f(last[3])
    return res


def default_work_dir() -> Path:
    base = Path(os.environ.get("TMPDIR", str(Path.home() / "tmp")))
    stamp = time.strftime("%Y%m%d-%H%M%S")
    return base / f"cuopt-pluggable-bench-{stamp}-{os.getpid()}"


def materialize_mps(src: Path, dest_dir: Path) -> Path:
    """Return a plain .mps path, decompressing .gz / .zst / .xz if needed."""
    name = src.name
    for ext in (".gz", ".zst", ".xz"):
        if name.endswith(ext):
            dest_dir.mkdir(parents=True, exist_ok=True)
            out = dest_dir / name[: -len(ext)]
            if not out.exists():
                if ext == ".gz":
                    with gzip.open(src, "rb") as fin, open(out, "wb") as fout:
                        shutil.copyfileobj(fin, fout)
                elif ext == ".xz":
                    with lzma.open(src, "rb") as fin, open(out, "wb") as fout:
                        shutil.copyfileobj(fin, fout)
                else:
                    with open(out, "wb") as fout:
                        subprocess.run(
                            ["zstd", "-dc", str(src)], stdout=fout, check=True
                        )
            return out
    return src


def discover_corpus_mps(repo: Path) -> list[tuple[str, Path]]:
    found: list[tuple[str, Path]] = []
    corpus = repo / "test" / "fixtures" / "solver_corpus"
    for meta_path in sorted(corpus.glob("*/meta.json")):
        meta = json.loads(meta_path.read_text())
        if meta.get("class", "LP").upper() != "LP":
            continue
        if meta.get("kind") == "mps" and "problem" in meta:
            p = meta_path.parent / meta["problem"]
            if p.exists():
                found.append((meta["id"], p))
    return found


def write_cli_prm(path: Path, lu: str, xover: str) -> None:
    path.write_text(
        "method = 1\n"
        "crossover = 1\n"
        "presolve = 0\n"
        f"simplex_factor_backend = {lu}\n"
        f"crossover_backend = {xover}\n"
    )


def run_cli(
    cuopt_cli: str,
    case_name: str,
    mps: Path,
    config: str,
    repeat: int,
    work_dir: Path,
    extra_args: list[str],
) -> RunResult:
    run_dir = work_dir / f"{case_name}__{config}__r{repeat}"
    run_dir.mkdir(parents=True, exist_ok=True)
    lu, xover = MATRIX[config]
    prm = run_dir / "params.prm"
    write_cli_prm(prm, lu, xover)
    log_file = run_dir / "cuopt.log"
    plain_mps = materialize_mps(mps, run_dir)
    cmd = [
        cuopt_cli,
        "--params-file",
        str(prm),
        "--log-file",
        str(log_file),
        *extra_args,
        str(plain_mps),
    ]
    t0 = time.monotonic()
    proc = subprocess.run(cmd, cwd=run_dir, capture_output=True, text=True, check=False)
    wall = time.monotonic() - t0
    text = log_file.read_text() if log_file.exists() else ""
    text += "\n" + proc.stdout + "\n" + proc.stderr
    res = parse_cuopt_log(case_name, config, repeat, text)
    res.total_wall_s = wall
    res.returncode = proc.returncode
    res.log_file = str(log_file)
    return res


def export_case_lp(
    gtopt_bin: str, case_json: Path, dump_dir: Path, dump_solver: str = "highs"
) -> Path | None:
    """Ask gtopt to assemble a planning case and write its uncompressed .lp."""
    dump_dir.mkdir(parents=True, exist_ok=True)
    out_lp = dump_dir / "model.lp"
    cmd = [
        gtopt_bin,
        str(case_json),
        "--solver",
        dump_solver,
        "--lp-only",
        "--lp-file",
        str(out_lp),
        "--set",
        "lp_compression=none",
        "--set",
        f"log_directory={dump_dir / 'logs'}",
        "--set",
        f"output_directory={dump_dir / 'out'}",
    ]
    subprocess.run(cmd, capture_output=True, text=True, check=False)
    return out_lp if out_lp.is_file() else None


def run_gtopt_case(
    gtopt_bin: str,
    case_json: Path,
    config: str,
    repeat: int,
    work_dir: Path,
    kappa_solver: str | None,
) -> tuple[RunResult, float | None, float | None]:
    """Run one gtopt planning case with the cuOpt backend matrix."""
    case_name = case_json.stem
    run_dir = work_dir / f"{case_name}__{config}__r{repeat}"
    solvers_dir = run_dir / "solvers"
    out_dir = run_dir / "output"
    solvers_dir.mkdir(parents=True, exist_ok=True)
    lu, xover = MATRIX[config]
    (solvers_dir / "cuopt.cfg").write_text(
        f"[cuopt]\nmethod = pdlp\ncrossover = on\n"
        f"simplex_factor_backend = {lu}\ncrossover_backend = {xover}\n"
    )
    (solvers_dir / "cplex.prm").write_text("# sibling anchor for cuopt.cfg\n")
    cmd = [
        gtopt_bin,
        str(case_json),
        "--solver",
        "cuopt",
        "--set",
        f"solver_options.param_file={solvers_dir / 'cplex.prm'}",
        "--set",
        f"output_directory={out_dir}",
        "--set",
        "solver_options.log_mode=detailed",
    ]
    t0 = time.monotonic()
    proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
    wall = time.monotonic() - t0
    logs = sorted(out_dir.glob("logs/*.log"))
    text = "\n".join(p.read_text() for p in logs if p.is_file())
    res = parse_cuopt_log(case_name, config, repeat, text)
    res.total_wall_s = wall
    res.returncode = proc.returncode
    res.log_file = str(logs[-1]) if logs else ""

    ref_obj: float | None = None
    kappa: float | None = None
    if kappa_solver:
        ref_dir = run_dir / "ref_output"
        ref_cmd = [
            gtopt_bin,
            str(case_json),
            "--solver",
            kappa_solver,
            "--set",
            f"output_directory={ref_dir}",
            "--set",
            "solver_options.kappa_mode=estimate",
        ]
        ref_proc = subprocess.run(ref_cmd, capture_output=True, text=True, check=False)
        sol_csv = ref_dir / "solution.csv"
        if sol_csv.exists():
            with open(sol_csv, newline="", encoding="utf-8") as fh:
                rows = list(csv.DictReader(fh))
            if rows and "obj_value" in rows[0]:
                ref_obj = sum(float(r["obj_value"]) for r in rows if r.get("obj_value"))
            if rows and "kappa" in rows[0]:
                vals = [float(r["kappa"]) for r in rows if r.get("kappa")]
                kappa = max(vals) if vals else None
        if kappa is None:
            m = RE_HIGHS_KAPPA.search(ref_proc.stdout + ref_proc.stderr)
            if m:
                kappa = _f(m.group(1))
    if ref_obj is not None and res.objective is not None:
        res.ref_objective = ref_obj
        res.rel_obj_gap = abs(res.objective - ref_obj) / (1.0 + abs(ref_obj))
    res.kappa = kappa
    return res, ref_obj, kappa


SELF_TEST_HEADER = """
PDLP finished
PDLP solve time: 1.2345s
Status: Optimal   Objective: 1.70000000e+01  Iterations: 42  Time: 1.235s
PDLP crossover backends: lu=gtlu crossover=highs
"""
SELF_TEST_NATIVE = (
    "Crossover summary: crossover_backend=native lu_backend=gtlu status=0 "
    "obj=+1.70000000e+01 primal_viol=1.000e-12 dual_viol=2.000e-11 "
    "dual_pushes=5 primal_pushes=3 lu_factors=4 lu_updates=8 lu_nnz=1234 "
    "lu_factor_s=0.0100 lu_ftran_s=0.0200 lu_btran_s=0.0300 lu_update_s=0.0050 "
    "lu_growth=0.750 stage_s[basis=0.0010 factor=0.0100 dual_push=0.0500 "
    "primal_push=0.0200 cleanup=0.0150] crossover_s=0.0960\n"
)
SELF_TEST_HIGHS = (
    "Crossover summary: crossover_backend=highs status=0 "
    "obj=+1.70000000e+01 highs_obj=+1.70000000e+01 "
    "primal_viol=1.000e-12 dual_viol=2.000e-11 "
    "highs_primal_viol=1.000e-12 highs_dual_viol=2.000e-11 "
    "pushes=7 iters=9 crossover_s=0.0420\n"
)


def self_test() -> int:
    native_log = SELF_TEST_HEADER + SELF_TEST_NATIVE
    r1 = parse_cuopt_log("synthetic", "gtlu", 0, native_log)
    assert r1.lu_backend == "gtlu"
    assert r1.effective_crossover == "native"
    assert r1.pdlp_s == 1.2345
    assert r1.objective == 17.0
    assert r1.pushes == 8
    assert r1.lu_factors == 4 and r1.lu_updates == 8 and r1.lu_nnz == 1234
    assert r1.crossover_s == 0.096
    assert abs((r1.stage_dual_push_s or 0) - 0.05) < 1e-12

    r2 = parse_cuopt_log(
        "synthetic", "gtlu_highs", 0, SELF_TEST_HEADER + SELF_TEST_HIGHS
    )
    assert r2.effective_crossover == "highs"
    assert r2.pushes == 7
    assert r2.crossover_s == 0.042

    fallback_log = (
        "PDLP crossover backends: lu=native crossover=highs\n"
        "WARNING: Crossover backend 'highs' unavailable (libhighs.so: "
        "highs_xover_* symbols not exported); using native\n" + native_log
    )
    r3 = parse_cuopt_log("synthetic", "highs", 0, fallback_log)
    assert r3.effective_crossover == "native (fallback)"

    off_log = (
        "PDLP solve time: 0.5000s\n"
        "Crossover summary: crossover_backend=off (diagnostic interior point) "
        "status=1 obj=+1.23400000e+00 primal_viol=1.0e-09 dual_viol=2.0e-08\n"
    )
    r4 = parse_cuopt_log("synthetic", "off", 0, off_log)
    assert r4.effective_crossover == "off" and r4.pdlp_s == 0.5

    print("self-test OK")
    return 0


def print_table(results: list[RunResult]) -> None:
    cols = [
        "case",
        "config",
        "effective_crossover",
        "pdlp_s",
        "crossover_s",
        "lu_factor_s",
        "lu_btran_s",
        "pushes",
        "primal_viol",
        "dual_viol",
        "objective",
        "kappa",
    ]
    print(" | ".join(f"{c:>16}" for c in cols))
    print("-+-".join("-" * 16 for _ in cols))

    def fmt(v: object) -> str:
        if v is None:
            return "-"
        if isinstance(v, float):
            return f"{v:.4g}"
        return str(v)

    for r in results:
        print(" | ".join(f"{fmt(getattr(r, c)):>16}" for c in cols))


def main(argv: list[str] | None = None) -> int:
    repo = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--mode", choices=["cli", "gtopt"], default="cli")
    parser.add_argument("--cuopt-cli", default="cuopt_cli")
    parser.add_argument("--gtopt", default=str(repo / "build" / "standalone" / "gtopt"))
    parser.add_argument("--mps", action="append", type=Path, default=[])
    parser.add_argument("--case", action="append", type=Path, default=[])
    parser.add_argument(
        "--corpus", action="store_true", help="include LP MPS cases from solver_corpus"
    )
    parser.add_argument("--matrix", default="native,gtlu,highs,gtlu_highs")
    parser.add_argument("--include-off", action="store_true")
    parser.add_argument("--repeats", type=int, default=1)
    parser.add_argument("--work-dir", type=Path, default=None)
    parser.add_argument(
        "--kappa-reference",
        default=None,
        help="solver for reference objective/kappa (e.g. highs)",
    )
    parser.add_argument("--csv-out", type=Path)
    parser.add_argument("--json-out", type=Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument(
        "extra", nargs="*", help="extra args passed to cuopt_cli (after --)"
    )
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    configs = [c.strip() for c in args.matrix.split(",") if c.strip()]
    if args.include_off and "off" not in configs:
        configs.append("off")
    for c in configs:
        if c not in MATRIX:
            parser.error(
                f"unknown matrix config '{c}' (choose from {', '.join(MATRIX)})"
            )

    work_dir = (args.work_dir or default_work_dir()).resolve()
    work_dir.mkdir(parents=True, exist_ok=True)

    mps_cases: list[tuple[str, Path]] = [(p.stem, p) for p in args.mps]
    if args.corpus:
        mps_cases.extend(discover_corpus_mps(repo))
    if not mps_cases and not args.case:
        mps_cases.append(("c0", repo / "cases" / "c0" / "system_c0.mps"))

    results: list[RunResult] = []
    for case_name, mps in mps_cases:
        if not mps.exists():
            print(f"skip missing MPS: {mps}", file=sys.stderr)
            continue
        for cfg in configs:
            for rep in range(args.repeats):
                r = run_cli(
                    args.cuopt_cli, case_name, mps, cfg, rep, work_dir, args.extra
                )
                results.append(r)
                print(
                    f"{case_name} {cfg} r{rep}: rc={r.returncode} pdlp={r.pdlp_s}s xover={r.crossover_s}s",
                    file=sys.stderr,
                )

    for case_json in args.case:
        if not case_json.exists():
            print(f"skip missing case: {case_json}", file=sys.stderr)
            continue
        exported_lp: Path | None = None
        if args.mode == "cli":
            exported_lp = export_case_lp(
                args.gtopt, case_json, work_dir / "lp_dumps" / case_json.stem
            )
            if exported_lp is None:
                print(f"skip LP export failed: {case_json}", file=sys.stderr)
                continue
        for cfg in configs:
            for rep in range(args.repeats):
                if args.mode == "gtopt":
                    r, _, _ = run_gtopt_case(
                        args.gtopt, case_json, cfg, rep, work_dir, args.kappa_reference
                    )
                else:
                    assert exported_lp is not None
                    r = run_cli(
                        args.cuopt_cli,
                        case_json.stem,
                        exported_lp,
                        cfg,
                        rep,
                        work_dir,
                        args.extra,
                    )
                results.append(r)
                print(
                    f"{case_json.stem} {cfg} r{rep}: rc={r.returncode}", file=sys.stderr
                )

    if not results:
        print("no runs executed", file=sys.stderr)
        return 2

    print_table(results)
    if args.csv_out:
        args.csv_out.parent.mkdir(parents=True, exist_ok=True)
        with open(args.csv_out, "w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(asdict(results[0]).keys()))
            writer.writeheader()
            for r in results:
                writer.writerow(asdict(r))
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(
            json.dumps([asdict(r) for r in results], indent=2) + "\n"
        )
    print(f"work dir: {work_dir}", file=sys.stderr)
    return 0 if all(r.returncode == 0 for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
