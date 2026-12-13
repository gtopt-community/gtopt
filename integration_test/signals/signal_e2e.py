#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end tests of gtopt's signal manager (CTest ``signals_*``).

Each scenario fork/execs the real ``gtopt`` binary on a small case with
HiGHS, sends it signals and checks the exit code, the files left behind
and the log.  See ``include/gtopt/signal_manager.hpp`` and docs/usage.md
"Signals and graceful stop".

Exit status: 0 pass, 1 fail, 77 skipped (no HiGHS plugin).
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

EXIT_STOPPED = 4
EXIT_STOPPED_INCOMPLETE = 5
EXIT_FORCED = 6
EXIT_OUTPUT_FAILURE = 7

SDDP_CASE = "sddp_hydro_3phase/sddp_hydro_3phase.json"


class Failure(Exception):
    """A scenario check failed."""


def check(cond: bool, what: str) -> None:
    """Raise Failure with ``what`` unless ``cond`` holds."""
    if not cond:
        raise Failure(what)


class Run:
    """One gtopt process with its output directory and log."""

    def __init__(
        self,
        gtopt: str,
        work: Path,
        args: list[str],
        env: dict[str, str] | None = None,
    ) -> None:
        self.out = work
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True)
        self.stdout = (work.parent / f"{work.name}.stdout").open("w", encoding="utf-8")
        self.stderr_path = work.parent / f"{work.name}.stderr"
        self.stderr = self.stderr_path.open("w", encoding="utf-8")
        cmd = [
            gtopt,
            *args,
            "--solver",
            "highs",
            "--log-flush-interval",
            "0.1",
            "--set",
            f"output_directory={work}",
        ]
        print("+", " ".join(cmd), flush=True)
        self.t0 = time.monotonic()
        # A session of its own: only the signals this test sends reach it.
        self.proc = subprocess.Popen(  # pylint: disable=consider-using-with
            cmd,
            stdout=self.stdout,
            stderr=self.stderr,
            start_new_session=True,
            env={**os.environ, **(env or {})},
        )

    def log_text(self) -> str:
        """Concatenated gtopt_N.log files (empty before the first flush)."""
        logs = sorted((self.out / "logs").glob("gtopt_*.log"))
        return "".join(p.read_text(errors="replace") for p in logs)

    def wait_log(self, pattern: str, timeout: float = 60.0) -> re.Match[str]:
        """Wait until ``pattern`` appears in the log."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if m := re.search(pattern, self.log_text()):
                return m
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
        m = re.search(pattern, self.log_text())
        check(m is not None, f"log never matched {pattern!r}")
        assert m is not None
        return m

    def send(self, sig: int) -> None:
        """Send ``sig`` to the gtopt process."""
        print(f"  -> {signal.Signals(sig).name}", flush=True)
        os.kill(self.proc.pid, sig)

    def wait(self, timeout: float = 300.0) -> int:
        """Wait for the exit; the code (128+N when killed by N)."""
        rc = self.proc.wait(timeout=timeout)
        self.stdout.close()
        self.stderr.close()
        print(f"  exit {rc} after {time.monotonic() - self.t0:.1f} s", flush=True)
        return 128 - rc if rc < 0 else rc

    def status(self) -> dict:
        """The solver_status.json document."""
        return json.loads((self.out / "solver_status.json").read_text())


def endless_sddp_args(cases: Path) -> list[str]:
    """SDDP on the 3-phase hydro case that never converges by itself."""
    return [
        str(cases / SDDP_CASE),
        "--set",
        "sddp_options.max_iterations=1000000",
        "--set",
        "sddp_options.min_iterations=1000000",
    ]


def fixed_sddp_args(cases: Path, iterations: int) -> list[str]:
    """SDDP on the 3-phase hydro case for exactly ``iterations``."""
    return [
        str(cases / SDDP_CASE),
        "--set",
        f"sddp_options.max_iterations={iterations}",
        "--set",
        f"sddp_options.min_iterations={iterations}",
    ]


def cuts_file(out: Path) -> Path | None:
    """The combined cut file of a run, if any."""
    found = sorted((out / "cuts").glob("sddp_cuts.*"))
    return found[0] if found else None


def scn_sddp_sigterm(gtopt: str, cases: Path, work: Path) -> None:
    """SIGTERM after iteration 1: exit 4, loadable cuts, outputs, status."""
    run = Run(gtopt, work / "run", endless_sddp_args(cases))
    run.wait_log(r"SDDP Forward \[i3\]")
    run.send(signal.SIGTERM)
    rc = run.wait()
    log = run.log_text()
    check(rc == EXIT_STOPPED, f"exit {rc}, expected {EXIT_STOPPED}")
    check("SIGTERM received: saving cuts and outputs" in log, "no SIGTERM line")
    cuts = cuts_file(run.out)
    check(cuts is not None, "no combined cut file")
    status = run.status()
    check(status.get("status") == "stopped", f"status {status}")
    check(int(status.get("iteration", 0)) >= 1, f"no iteration done: {status}")
    check((run.out / "solution.csv").exists(), "no solution.csv")
    # The cuts are loadable by a hot start.
    hot = Run(
        gtopt,
        work / "hot",
        [
            str(cases / SDDP_CASE),
            "--hot-start",
            "--verbose",
            "--set",
            f"sddp_options.cuts_input_file={cuts}",
            "--set",
            "sddp_options.max_iterations=1",
        ],
    )
    hrc = hot.wait()
    check(hrc in (0, 1), f"hot start exit {hrc}")
    m = re.search(r"SDDP HotStart: cuts=(\d+)", hot.log_text())
    check(m is not None and int(m.group(1)) > 0, "hot start loaded no cuts")


def scn_sigint_twice(gtopt: str, cases: Path, work: Path) -> None:
    """Two SIGINTs: the second exits at once with code 6.

    GTOPT_TEST_STOP_HOLD_MS holds the graceful save for 60 s, so the
    second SIGINT deterministically arrives while the save is running.
    """
    run = Run(
        gtopt,
        work / "run",
        endless_sddp_args(cases),
        env={"GTOPT_TEST_STOP_HOLD_MS": "60000"},
    )
    run.wait_log(r"SDDP Forward \[i3\]")
    run.send(signal.SIGINT)
    run.wait_log(r"SIGINT \(Ctrl-C\) received")
    check(run.proc.poll() is None, "run ended before the second SIGINT")
    t_sig = time.monotonic()
    run.send(signal.SIGINT)
    rc = run.wait(timeout=60)
    check(time.monotonic() - t_sig < 20.0, "second SIGINT did not exit at once")
    check(rc == EXIT_FORCED, f"exit {rc}, expected {EXIT_FORCED}")
    check(
        "exiting immediately" in run.stderr_path.read_text(),
        "no forced-exit line on stderr",
    )


def objective(out: Path) -> float:
    """obj_value of solution.csv."""
    with (out / "solution.csv").open(newline="", encoding="utf-8") as fh:
        rows = [r for r in csv.reader(fh) if r]
    header = [c.strip() for c in rows[0]]
    if "obj_value" in header and len(header) > 2:
        # header/row layout: first row has the names, second the values
        return float(rows[1][header.index("obj_value")])
    # legacy key,value layout
    return float(next(r[1] for r in rows if r[0].strip() == "obj_value"))


def scn_tstp_cont(gtopt: str, cases: Path, work: Path) -> None:
    """SIGTSTP + SIGCONT mid-run: same objective, resume logged, no stall."""
    base = fixed_sddp_args(cases, 300)
    ref = Run(gtopt, work / "ref", base)
    check(ref.wait() in (0, 1), "reference run failed")
    run = Run(gtopt, work / "run", base)
    run.wait_log(r"SDDP Forward \[i3\]")
    run.send(signal.SIGTSTP)
    time.sleep(0.5)
    # The process is stopped (state T in /proc).
    stat = Path(f"/proc/{run.proc.pid}/stat").read_text(encoding="utf-8")
    check(stat.split(")")[1].split()[0] == "T", f"not stopped: {stat}")
    time.sleep(2.0)
    run.send(signal.SIGCONT)
    rc = run.wait()
    log = run.log_text()
    check(rc in (0, 1), f"exit {rc}")
    # gtopt runs in a session of its own (an orphaned process group), so
    # the kernel discards SIGTSTP and the manager stops with SIGSTOP.
    check("stopping with SIGSTOP" in log, "no orphaned-group SIGSTOP line")
    check(
        re.search(r"SIGCONT: resumed after \d+\.\d s suspended", log) is not None,
        "no resume line",
    )
    check("no progress for" not in log, "stall warning fired")
    a, b = objective(ref.out), objective(run.out)
    check(abs(a - b) <= 1e-6 * max(1.0, abs(a)), f"objective {b} != {a}")


def scn_usr1_checkpoint(gtopt: str, cases: Path, work: Path) -> None:
    """SIGUSR1: cuts written while the run continues to convergence."""
    run = Run(gtopt, work / "run", fixed_sddp_args(cases, 300))
    run.wait_log(r"SDDP Forward \[i3\]")
    run.send(signal.SIGUSR1)
    run.wait_log(r"SIGUSR1 checkpoint at iteration \d+: cuts saved")
    check(cuts_file(run.out) is not None, "checkpoint wrote no cut file")
    check(run.proc.poll() is None, "run ended at the checkpoint")
    run.send(signal.SIGUSR2)
    run.wait_log(r"SIGUSR2: SDDP iteration \d+")
    rc = run.wait()
    check(rc in (0, 1), f"exit {rc}")
    check("stop requested" not in run.log_text(), "checkpoint stopped the run")


def scn_pipe_head(gtopt: str, _cases: Path, _work: Path) -> None:
    """``gtopt --help | head -1``: no SIGPIPE death, quiet exit."""
    for args in (["--help"], ["--json-schema"]):
        p1 = subprocess.Popen(  # pylint: disable=consider-using-with
            [gtopt, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )
        assert p1.stdout is not None
        p1.stdout.readline()
        p1.stdout.close()  # the reader goes away, like `head -1`
        _, err = p1.communicate(timeout=60)
        rc = p1.returncode
        print(f"  {args}: exit {rc}", flush=True)
        check(rc >= 0, f"{args}: killed by signal {-rc}")
        check(rc in (0, EXIT_OUTPUT_FAILURE), f"{args}: exit {rc}")
        check(b"Broken pipe" not in err, f"{args}: noise on stderr: {err!r}")


def write_mip_case(
    path: Path, units: int = 60, hours: int = 336, *, solver_log: bool = False
) -> None:
    """A unit-commitment MIP that keeps HiGHS busy for a few seconds.

    ``solver_log``: write the per-cell HiGHS log (``log_mode = detailed``)
    under ``<output>/logs``, so a test can follow the MIP progress.
    """
    gens, ucs = [], []
    for i in range(units):
        cap = 50 + (i * 37) % 150
        gens.append(
            {
                "uid": i + 1,
                "name": f"g{i}",
                "bus": 1,
                "gcost": 20 + (i * 13) % 61 + 0.01 * i,
                "capacity": cap,
            }
        )
        ucs.append(
            {
                "uid": i + 1,
                "name": f"uc{i}",
                "generator": i + 1,
                "pmin": 0.4 * cap,
                "noload_cost": 100 + (i * 29) % 400,
                "startup_cost": 500 + (i * 53) % 3000,
                "min_up_time": 3 + i % 6,
                "min_down_time": 2 + i % 5,
            }
        )
    load = [
        3000 + 2500 * (1 - abs((h % 24) - 14) / 14) + 200 * ((h * 7) % 5)
        for h in range(hours)
    ]
    case = {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "demand_fail_cost": 10000,
                "scale_objective": 1,
            },
            "solver_options": {
                "mip_gap": 0.0,
                **({"log_mode": "detailed", "log_level": 1} if solver_log else {}),
            },
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1} for h in range(hours)],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": hours,
                    "chronological": True,
                }
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "uc_signal",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": [load]}],
            "generator_array": gens,
            "commitment_array": ucs,
        },
    }
    path.write_text(json.dumps(case))


# One row of the HiGHS MIP progress table whose BestSol column holds a
# number: the MIP has an incumbent.  Columns: Src, Proc., InQueue,
# Leaves, Expl.%, BestBound, BestSol, ...  (BestSol is "inf" before the
# first incumbent.)
HIGHS_INCUMBENT_ROW = re.compile(
    r"^\s*[A-Za-z]?\s+\S+\s+\S+\s+\S+\s+\S+%\s+\S+\s+-?\d[\d.]*(?:e[+-]?\d+)?\s",
    re.MULTILINE,
)


def highs_log_text(out: Path) -> str:
    """The per-cell HiGHS log of the monolithic solve (solver log_mode)."""
    logs = sorted((out / "logs").glob("highs_sc0_ph0*"))
    return "".join(p.read_text(errors="replace") for p in logs)


def has_incumbent(out: Path) -> bool:
    """True once the HiGHS MIP log shows a finite best solution."""
    return HIGHS_INCUMBENT_ROW.search(highs_log_text(out)) is not None


def solution_row(out: Path) -> dict[str, str]:
    """The single (scene, phase) row of solution.csv."""
    with (out / "solution.csv").open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh))
    check(len(rows) == 1, f"solution.csv rows: {len(rows)}")
    return rows[0]


def scn_mip_sigterm(gtopt: str, _cases: Path, work: Path) -> None:
    """SIGTERM while HiGHS solves a MIP, before and after its first incumbent.

    The trigger is the solver's own progress log (``log_mode = detailed``),
    not a timer:

    (a) SIGTERM as soon as the solve starts, while the HiGHS log shows no
        incumbent yet: exit 5 (outputs incomplete) and solution.csv does
        not present a solution (status -1, no finite objective).
    (b) SIGTERM once the HiGHS log shows an incumbent: exit 4, the
        incumbent is polished (the interrupt word is lowered for the
        polish LP), so the bus duals are written.
    """
    work.mkdir(parents=True, exist_ok=True)
    case = work / "uc_signal.json"
    write_mip_case(case, solver_log=True)

    # (a) before any incumbent
    run = Run(gtopt, work / "run_a", [str(case)])
    run.wait_log(r"=== System optimization ===")
    early = has_incumbent(run.out)
    run.send(signal.SIGTERM)
    rc = run.wait()
    log = run.log_text()
    check("SIGTERM received" in log, "(a) no SIGTERM line")
    check(not early, "(a) HiGHS had an incumbent before the solve began?")
    check(rc == EXIT_STOPPED_INCOMPLETE, f"(a) exit {rc}, expected 5")
    row = solution_row(run.out)
    check(row["status"] != "0", f"(a) status {row['status']} claims optimal")
    check(
        row["obj_value"] in ("", "inf", "nan", "-inf"),
        f"(a) objective {row['obj_value']} for an interrupted, solution-less MIP",
    )
    check("skipping the algorithm fallbacks" in log, "(a) fallbacks not skipped")

    # (b) after the first incumbent
    run = Run(gtopt, work / "run_b", [str(case)])
    run.wait_log(r"=== System optimization ===")
    deadline = time.monotonic() + 300.0
    while not has_incumbent(run.out):
        if run.proc.poll() is not None:
            raise Failure("(b) MIP finished before its log showed an incumbent")
        check(time.monotonic() < deadline, "(b) no incumbent within 300 s")
        time.sleep(0.05)
    if run.proc.poll() is not None:
        raise Failure("(b) MIP solved before the signal; enlarge write_mip_case")
    t_sig = time.monotonic()
    run.send(signal.SIGTERM)
    rc = run.wait()
    took = time.monotonic() - t_sig
    log = run.log_text()
    print(f"  (b) stopped {took:.1f} s after SIGTERM", flush=True)
    check(rc == EXIT_STOPPED, f"(b) exit {rc}, expected 4")
    check(took < 60.0, f"(b) interrupt took {took:.1f} s")
    row = solution_row(run.out)
    check(row["obj_value"] not in ("", "inf", "nan"), "(b) no objective")
    # "stopped, outputs complete": the polish / dual-recovery LP after
    # the interrupted MIP must not be aborted by the interrupt word.
    duals = list((run.out / "Bus").glob("balance_dual*"))
    check(bool(duals), "(b) exit 4 without bus duals (polish LP aborted?)")
    status = run.out / "solver_status.json"
    if status.exists():
        check(run.status().get("status") == "stopped", f"status {run.status()}")


def scn_os_mode(gtopt: str, cases: Path, work: Path) -> None:
    """``--signal-handling os``: SIGTERM kills at once (old behaviour)."""
    run = Run(
        gtopt, work / "run", [*endless_sddp_args(cases), "--signal-handling", "os"]
    )
    run.wait_log(r"SDDP Forward \[i3\]")
    run.send(signal.SIGTERM)
    rc = run.wait(timeout=60)
    check(rc == 128 + signal.SIGTERM, f"exit {rc}, expected killed by SIGTERM")
    # JSON / --set form: the dispatcher re-raises with the default action.
    run2 = Run(
        gtopt, work / "run2", [*endless_sddp_args(cases), "--set", "signal_handling=os"]
    )
    run2.wait_log(r"SDDP Forward \[i3\]")
    run2.send(signal.SIGTERM)
    rc2 = run2.wait(timeout=60)
    check(rc2 == 128 + signal.SIGTERM, f"--set form: exit {rc2}")


SCENARIOS = {
    "sddp_sigterm": scn_sddp_sigterm,
    "sigint_twice": scn_sigint_twice,
    "tstp_cont": scn_tstp_cont,
    "usr1_checkpoint": scn_usr1_checkpoint,
    "pipe_head": scn_pipe_head,
    "mip_sigterm": scn_mip_sigterm,
    "os_mode": scn_os_mode,
}


def main() -> int:
    """Run one scenario."""
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--gtopt", required=True)
    ap.add_argument("--cases", required=True, type=Path)
    ap.add_argument("--work", required=True, type=Path)
    ap.add_argument("--scenario", required=True, choices=sorted(SCENARIOS))
    a = ap.parse_args()
    solvers = subprocess.run(
        [a.gtopt, "--solvers"], capture_output=True, text=True, check=False
    )
    if "highs" not in solvers.stdout:
        print("SKIP: no HiGHS plugin")
        return 77
    try:
        SCENARIOS[a.scenario](a.gtopt, a.cases.resolve(), a.work.resolve())
    except Failure as exc:
        print(f"FAIL: {exc}", flush=True)
        return 1
    print("PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
