#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Verify that every gtopt option actually does something.

For each planning option of the catalogue (``docs/options-catalog.json.zst``)
with a finite value set (enum values, booleans) the tool runs a small case
once with the default and once per non-default value (``--set key=value``),
and compares objectively:

* the LP (``--lp-file``, comment and blank lines dropped, SHA-256),
* the objective (``solution.csv`` obj_value, USD after scale_objective),
* the output tables (file set and per-file header),
* the solver status (``solver_status.json`` minus timings).

Classification (``effect`` of the catalogue entry):

``EFFECT-OK``
    a value changes the LP, the objective or the outputs (and the option
    is not declared invariant);
``WRONG-EFFECT``
    an *invariant* option (threads, log level, compression, codecs,
    output format) changes the LP or the objective;
``NO-EFFECT``
    every value is accepted and nothing observable changes on a case
    where the option applies -- a candidate bug (like #793);
``NOT-TESTABLE-SMALL``
    nothing changes, but the small cases cannot exercise the option
    (``needs`` says what they lack: SDDP iterations, apertures, MIP,
    losses, AC check, ...);
``REJECTED``
    a catalogued value is refused (rc != 0) -- a catalogue/contract
    mismatch.

Invariant options are accepted when the objective and the LP stay put.
Results go to ``--out``/effects.json and, with ``--update-catalog``, into
the catalogue's ``effect`` / ``effect_evidence`` fields (preserved by
``tools/options_catalog.py``).

Usage::

    ulimit -c unlimited
    python tools/verify_option_effects.py --gtopt build/standalone/gtopt \\
        -j 8 --out ~/tmp/effects [--options 'model_options.*'] [--update-catalog]
"""

from __future__ import annotations

import argparse
import concurrent.futures as cf
import csv
import fnmatch
import hashlib
import json
import os
import resource
import shutil
import subprocess
import sys
import tempfile
from dataclasses import asdict, dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import options_catalog  # pylint: disable=wrong-import-position

#: small cases, one per option family (method)
CASES = {
    "monolithic": ROOT / "cases/ieee_4b_ori/ieee_4b_ori.json",
    "monolithic_stages": ROOT / "cases/c0/system_c0.json",
    "battery": ROOT / "cases/bat_4b_24/bat_4b_24.json",
    "sddp": ROOT / "cases/reservoir_water_value/ecost_sddp.json",
    "cascade": ROOT / "cases/reserve_cascade_hydro/reserve_cascade_hydro.json",
}

#: option name globs -> the cases that can exercise them
FAMILY = (
    ("sddp_options.*", ("sddp",)),
    ("cascade_options.*", ("cascade",)),
    ("monolithic_options.*", ("monolithic", "monolithic_stages")),
    ("*", ("monolithic", "monolithic_stages", "battery")),
)

#: must never change the LP or the objective
INVARIANT = (
    "*threads*",
    "*log_level",
    "*log_mode",
    "*log_*",
    "*compression*",
    "*codec*",
    "*checksum*",
    "output_format",
    "input_format",
    "*low_memory*",
    "*memory_emphasis",
    "*write_*",
    "*_file",
    "*_directory",
)

#: what a small case lacks, by option name fragment
NEEDS = (
    # internal build / I/O mechanics: same LP and outputs by design;
    # observable only in time / memory / file-system traces
    ("lp_matrix_options", "LP build internals: memory / time profile, not LP"),
    ("build_mode", "LP build internals: parallel schedule, not LP"),
    ("_cache", "input caches: time / memory profile"),
    ("long_index_build", "input index internals: time / memory profile"),
    ("output_flush", "output writer schedule: time profile"),
    ("output_fsync", "durability: fsync traces"),
    ("output_anonymous_staging", "output writer staging: file-system traces"),
    ("output_preflight", "a failing output directory"),
    ("output_probe", "output writer schedule: time profile"),
    ("_encoding", "Parquet physical encoding (same decoded table)"),
    ("output_dense_integer", "explicit 0 rows (same values)"),
    ("output_dense_continuous", "explicit 0 rows (same values)"),
    ("drop_rounded_zeros", "outputs with |x| below the rounding threshold"),
    ("signal_handling", "a signal during the run"),
    ("time_limits", "a time limit that triggers"),
    ("keep_partial_outputs", "an interrupted / failed run"),
    ("lp_debug", "LP debug dumps in log_directory (not compared)"),
    ("lp_error", "a failing LP (error dump)"),
    ("lp_scales", "--lp-file sidecars (not compared)"),
    ("sanity_options", "inputs that violate the checked rule"),
    ("constraint_mode", "user constraints that fail to resolve"),
    ("csv_", "CSV inputs (the small cases read Parquet)"),
    ("missing_rows", "input tables with missing rows"),
    ("null_cells", "input tables with null cells"),
    ("gas_options", "a gas network"),
    ("ldf_", "the LinDistFlow distribution model"),
    ("dlr", "dynamic line ratings"),
    ("travel_time", "waterways with travel time"),
    ("kvl_disjunctive", "candidate lines (expansion)"),
    ("mva_polygon", "an MVA-polygon line model"),
    ("cross_stage", "unit commitment across stages"),
    ("bidder_signature", "a confidential market case (signed bids)"),
    (
        "lp_reduction",
        "elements with foldable columns (allowance pools, carrier demands)",
    ),
    ("simultaneity", "a battery that would charge and discharge at once"),
    ("unchargeable", "storage that cannot recharge to its close level"),
    ("auto_scale", "storage / batteries with energy far from 1 MWh"),
    ("periodic_storage", "multi-stage storage with efin != eini"),
    ("storage_emin", "storage driven to emin"),
    ("ramp_wrap", "ramp-limited units across the stage boundary"),
    ("solve_mode", "several phases (sequential vs monolithic)"),
    ("sampling", "several scenarios / hydrologies"),
    ("scenario", "several scenarios"),
    ("stationary", "an SDDP run that reaches the stationary test"),
    ("convergence", "a non-trivial SDDP convergence path"),
    ("iteration", "more SDDP iterations"),
    ("aperture", "SDDP apertures (backward openings)"),
    ("cut", "several SDDP iterations with cut sharing / pruning"),
    ("elastic", "an infeasible SDDP phase (elastic filter)"),
    ("mip", "a MIP (unit commitment / integer expansion)"),
    ("loss", "lines with losses (line_losses_mode)"),
    ("ac_", "the AC check (Ipopt / power-flow plugin)"),
    ("contingency", "N-1 contingencies"),
    ("reserve", "reserve zones"),
    ("emission", "emission caps"),
    ("solver_options", "a solver-dependent effect (option x plugin matrix)"),
    ("kirchhoff", "a meshed network"),
)


@dataclass
class Observation:
    rc: int
    lp: str = ""
    objective: float | None = None
    outputs: dict[str, str] = field(default_factory=dict)
    status: dict[str, object] = field(default_factory=dict)
    message: str = ""


def _lp_hash(workdir: Path) -> str:
    h = hashlib.sha256()
    for f in sorted(workdir.glob("model*.lp")):
        for line in f.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.strip() and not line.startswith("\\"):
                h.update(line.encode())
                h.update(b"\n")
    return h.hexdigest()[:16]


def _objective(out: Path) -> float | None:
    sol = out / "solution.csv"
    if not sol.is_file():
        return None
    with sol.open(encoding="utf-8") as fh:
        vals = [float(r["obj_value"]) for r in csv.DictReader(fh) if r.get("obj_value")]
    return sum(vals) if vals else None


#: run records that echo the options or carry timestamps: they change
#: with every option and say nothing about its effect
_RUN_RECORDS = (
    "solution.csv",
    "solver_status.json",
    "planning.json",
    "gtopt_state.json",
    "README.md",
    "gtopt_manifest.json",
)


def _outputs(out: Path) -> dict[str, str]:
    """Output table -> content digest (header + values).

    CSV: the bytes; Parquet: the decoded table (the file bytes carry
    writer metadata), so precision / encoding options show up."""
    res: dict[str, str] = {}
    for f in sorted(out.rglob("*")):
        if not f.is_file() or f.name in _RUN_RECORDS:
            continue
        rel = str(f.relative_to(out))
        if f.suffix == ".parquet":
            try:
                import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

                table = pq.read_table(f)
                digest = hashlib.sha256(
                    (
                        ",".join(table.schema.names) + "|" + table.to_pandas().to_csv()
                    ).encode()
                ).hexdigest()[:16]
            except (ImportError, OSError, ValueError):
                digest = "?"
        else:
            digest = hashlib.sha256(f.read_bytes()).hexdigest()[:16]
        res[rel] = digest
    return res


_VOLATILE = (
    "time",
    "tick",
    "version",
    "revision",
    "date",
    "host",
    "pid",
    "path",
    "realtime",
    "elapsed",
    "plugin",
    "memory",
    "rss",
    "cpu",
    "worker",
    "wall",
    "sec",
    "_s",
)


def _status(out: Path) -> dict[str, object]:
    f = out / "solver_status.json"
    if not f.is_file():
        return {}
    try:
        data = json.loads(f.read_text(encoding="utf-8"))
    except ValueError:
        return {}

    def keep(d: object) -> object:
        if isinstance(d, dict):
            return {
                k: keep(v)
                for k, v in d.items()
                if not any(t in k.lower() for t in _VOLATILE)
            }
        if isinstance(d, list):
            return [keep(v) for v in d]
        return d

    kept = keep(data)
    return kept if isinstance(kept, dict) else {}


def _limit_core() -> None:
    resource.setrlimit(resource.RLIMIT_CORE, (resource.RLIM_INFINITY,) * 2)


def _gtopt(argv: list[str], cwd: Path, timeout: float) -> tuple[int, str]:
    try:
        proc = subprocess.run(
            argv,
            cwd=cwd,
            capture_output=True,
            text=True,
            timeout=timeout,
            preexec_fn=_limit_core,  # pylint: disable=subprocess-popen-preexec-fn
            check=False,
        )
    except subprocess.TimeoutExpired:
        return -999, "timeout"
    return proc.returncode, proc.stderr


def run(
    gtopt: Path, case: Path, sets: list[str], workroot: Path, timeout: float
) -> Observation:
    """Two runs: ``--lp-only --lp-file`` for the LP, then the solve.

    (A solve with ``--lp-file`` on an SDDP case segfaults on 1.4.0,
    fix/sddp-lp-file-segv, so the LP dump never rides on the solve.)"""
    work = Path(tempfile.mkdtemp(prefix="eff-", dir=workroot))
    common = [str(gtopt), str(case), "--solver", "highs", "--threads", "1"]
    for s in sets:
        common += ["--set", s]
    lp_rc, lp_err = _gtopt(
        [
            *common,
            "--lp-only",
            "--lp-file",
            "model",
            "--lp-compression",
            "none",
            "--output-directory",
            "lp_out",
            "--log-directory",
            "lp_log",
        ],
        work,
        timeout,
    )
    rc, err = _gtopt(
        [
            *common,
            "--output-directory",
            "out",
            "--log-directory",
            "log",
        ],
        work,
        timeout,
    )
    if lp_rc not in (0, 1) and rc in (0, 1):
        rc, err = lp_rc, lp_err
    obs = Observation(rc=rc, message=(err.strip().splitlines() or [""])[-1][:300])
    if rc in (0, 1):
        out = work / "out"
        obs.lp = _lp_hash(work)
        obs.objective = _objective(out)
        obs.outputs = _outputs(out)
        obs.status = _status(out)
    shutil.rmtree(work, ignore_errors=True)
    return obs


def _matches(name: str, globs: tuple[str, ...]) -> bool:
    return any(fnmatch.fnmatchcase(name, g) for g in globs)


def cases_for(name: str) -> tuple[str, ...]:
    for glob, cases in FAMILY:
        if fnmatch.fnmatchcase(name, glob):
            return cases
    return ()


def values_for(entry: dict) -> list[str]:
    if entry.get("type") == "bool":
        return ["true", "false"]
    return [v for v in entry.get("values") or [] if v]


def diff(a: Observation, b: Observation) -> list[str]:
    what = []
    if a.lp != b.lp:
        what.append("lp")
    if (a.objective is None) != (b.objective is None) or (
        a.objective is not None
        and b.objective is not None
        and abs(a.objective - b.objective) > 1e-9 * max(1.0, abs(a.objective))
    ):
        what.append("objective")
    if a.outputs != b.outputs:
        what.append("outputs")
    if a.status != b.status:
        what.append("status")
    return what


def needs_of(name: str) -> str:
    for frag, need in NEEDS:
        if frag in name:
            return need
    return "a case where the option's feature is active"


def classify(
    name: str, base: dict[str, Observation], runs: dict[str, dict[str, Observation]]
) -> tuple[str, dict]:
    evidence: dict[str, object] = {}
    changed: set[str] = set()
    rejected = []
    for value, per_case in runs.items():
        for case, obs in per_case.items():
            if obs.rc not in (0, 1):
                rejected.append(f"{value}@{case}: rc={obs.rc} {obs.message}")
                continue
            d = diff(base[case], obs)
            if d:
                evidence[f"{value}@{case}"] = d
                if base[case].objective is not None and obs.objective is not None:
                    evidence[f"{value}@{case}:objective_usd"] = [
                        base[case].objective,
                        obs.objective,
                    ]
                changed.update(d)
    if rejected:
        evidence["rejected"] = rejected
    invariant = _matches(name, INVARIANT)
    evidence["invariant"] = invariant
    if rejected and not changed:
        return "REJECTED", evidence
    if invariant:
        if {"lp", "objective"} & changed:
            return "WRONG-EFFECT", evidence
        evidence["invariant_held"] = True  # LP and objective unchanged
        return "EFFECT-OK", evidence
    if changed:
        return "EFFECT-OK", evidence
    evidence["needs"] = needs_of(name)
    # the small SDDP / cascade cases converge in one or two iterations:
    # a silent method option there is not evidence of a bug
    generic = not any(frag in name for frag, _ in NEEDS) and not name.startswith(
        ("sddp_options.", "cascade_options.")
    )
    return ("NO-EFFECT" if generic else "NOT-TESTABLE-SMALL"), evidence


def select(catalog: dict, patterns: list[str] | None) -> list[dict]:
    out = []
    for e in catalog["options"]:
        if e["surface"] != "gtopt-json" or not e.get("set_key"):
            continue
        if ".level_array." in e["name"] or e["name"].startswith(
            "cascade_options.model_options"
        ):
            continue  # per-level copies: covered by their base option
        if patterns and not _matches(e["name"], tuple(patterns)):
            continue
        if values_for(e) and cases_for(e["name"]):
            out.append(e)
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0])
    ap.add_argument("--gtopt", type=Path, required=True)
    ap.add_argument("--options", nargs="*", help="option name globs (default: all)")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--timeout", type=float, default=300.0)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument(
        "--workdir",
        type=Path,
        default=Path(os.environ.get("TMPDIR", str(Path.home() / "tmp"))),
    )
    ap.add_argument(
        "--update-catalog",
        action="store_true",
        help="write effect / effect_evidence into the catalogue",
    )
    args = ap.parse_args(argv)
    if args.jobs < 1:
        ap.error("--jobs must be >= 1")

    catalog = options_catalog.load_catalog()
    if catalog is None:
        ap.error("no options catalogue: run tools/options_catalog.py first")
    entries = select(catalog, args.options)
    args.out.mkdir(parents=True, exist_ok=True)
    args.workdir.mkdir(parents=True, exist_ok=True)
    gtopt = args.gtopt.resolve()

    jobs: dict[tuple[str, str, str], cf.Future] = {}
    with cf.ThreadPoolExecutor(args.jobs) as pool:
        base = {
            c: pool.submit(run, gtopt, path, [], args.workdir, args.timeout)
            for c, path in CASES.items()
        }
        for e in entries:
            # every value, the default too: a case JSON may set another
            # one, so the catalogue default is not the baseline's value
            for v in values_for(e):
                for c in cases_for(e["name"]):
                    jobs[(e["name"], v, c)] = pool.submit(
                        run,
                        gtopt,
                        CASES[c],
                        [f"{e['set_key']}={v}"],
                        args.workdir,
                        args.timeout,
                    )
        base_obs = {c: f.result() for c, f in base.items()}
        for c, o in base_obs.items():
            if o.rc not in (0, 1):
                print(f"baseline {c} failed: rc={o.rc} {o.message}", file=sys.stderr)
                return 3
        results: dict[str, dict] = {}
        for e in entries:
            runs: dict[str, dict[str, Observation]] = {}
            for (name, v, c), fut in jobs.items():
                if name == e["name"]:
                    runs.setdefault(v, {})[c] = fut.result()
            if not runs:
                continue
            effect, evidence = classify(e["name"], base_obs, runs)
            results[e["id"]] = {
                "name": e["name"],
                "effect": effect,
                "effect_evidence": evidence,
            }

    counts: dict[str, int] = {}
    for r in results.values():
        counts[r["effect"]] = counts.get(r["effect"], 0) + 1
    summary = {
        "options": len(results),
        "runs": len(jobs) + len(CASES),
        "effects": counts,
        "baseline": {
            c: asdict(o) | {"outputs": len(o.outputs)} for c, o in base_obs.items()
        },
    }
    (args.out / "effects.json").write_text(
        json.dumps(
            {"summary": summary, "results": results}, indent=1, ensure_ascii=False
        ),
        encoding="utf-8",
    )
    print(json.dumps(summary["effects"], indent=1))
    if args.update_catalog:
        for e in catalog["options"]:
            res = results.get(e["id"])
            if res:
                e["effect"] = res["effect"]
                e["effect_evidence"] = options_catalog.redact_host_paths(
                    res["effect_evidence"]
                )
        options_catalog.save_catalog(catalog)
    return 0


if __name__ == "__main__":
    sys.exit(main())
