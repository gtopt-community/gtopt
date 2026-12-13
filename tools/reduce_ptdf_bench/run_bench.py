#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Run the reduction-equivalent bench end to end.
1. ``make_case.py``: the IEEE 39 day case and its 18-bus partition;
2. gtopt on the full case (remote host, HiGHS);
3. ``gtopt-net reduce --bus-groups``: ``sp`` (series-parallel, the
   default) and ``fit`` (``--reactance-rule ptdf-fit`` on the TRAIN
   blocks' full flows);
4. gtopt on ``sp`` and ``fit``; then ``sp_shift`` / ``fit_shift``: the
   same cases with ``gtopt-net loop-shifts`` calibrated on the previous
   reduced solution and re-solved, ``--iterations`` times;
5. ``analyze.py`` writes the tables.

gtopt runs on ``--host`` over ssh (argument lists, no shell on this side),
under ``--remote-dir``, with ``nice -n 19``, ``ulimit -c unlimited`` and
``LD_LIBRARY_PATH=$HOME/.local/lib``; one run at a time.

    python3 run_bench.py OUT_DIR --host contabo \\
        --gtopt '~/opt/gtopt-73694b9ab1/bin/gtopt' --remote-dir '~/tmp/proj-ptdf'
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
TRAIN = "1-12"
INPUT_DIR = "ieee39_day"


def _sh(cmd: list[str], **kw: object) -> None:
    print("+", " ".join(cmd), file=sys.stderr)
    subprocess.run(cmd, check=True, **kw)  # type: ignore[call-overload]


def remote_solve(
    args: argparse.Namespace, case_dir: Path, case: str, out: Path
) -> None:
    """Ship ``case_dir`` (the JSON and its input dir), solve it remotely,
    fetch ``output`` into ``out``."""
    rdir = f"{args.remote_dir}/{case_dir.name}"
    remote = (
        f"rm -rf {rdir} && mkdir -p {rdir} && cd {rdir} && tar xzf - && "
        "ulimit -c unlimited && export LD_LIBRARY_PATH=$HOME/.local/lib && "
        f"nice -n 19 {args.gtopt} {case} --solver highs --output-directory output "
        "> gtopt.log 2>&1; rc=$?; tail -3 gtopt.log; exit $rc"
    )
    with subprocess.Popen(
        ["tar", "czf", "-", "-C", str(case_dir), case, INPUT_DIR],
        stdout=subprocess.PIPE,
    ) as tar:
        _sh(["ssh", args.host, remote], stdin=tar.stdout)
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    with subprocess.Popen(
        ["ssh", args.host, f"tar czf - -C {rdir} output"], stdout=subprocess.PIPE
    ) as fetch:
        _sh(["tar", "xzf", "-", "-C", str(out)], stdin=fetch.stdout)


def reduce(out: Path, name: str, extra: list[str]) -> Path:
    """``gtopt-net reduce`` into ``out/red/<name>`` with the input dir."""
    d = out / "red" / name
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    _sh(
        [
            sys.executable,
            "-m",
            "gtopt_reduce_network.main",
            "reduce",
            str(out / "ieee39_day.json"),
            "--bus-groups",
            str(out / "groups.csv"),
            "-o",
            str(d / "reduced.json"),
            *extra,
        ]
    )
    shutil.copytree(out / INPUT_DIR, d / INPUT_DIR)
    return d


def main(argv: list[str] | None = None) -> int:
    """Run every step (see the module docstring)."""
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("out", type=Path)
    ap.add_argument("--host", required=True)
    ap.add_argument("--gtopt", required=True, help="gtopt path on the host")
    ap.add_argument("--remote-dir", required=True)
    ap.add_argument("--iterations", type=int, default=3)
    ap.add_argument(
        "--split-bus3", action="store_true", help="19-bus partition (make_case.py)"
    )
    args = ap.parse_args(argv)
    out: Path = args.out.resolve()
    _sh(
        [
            sys.executable,
            str(HERE / "make_case.py"),
            str(out),
            *(["--split-bus3"] if args.split_bus3 else []),
        ]
    )
    full = out / "runs" / "full"
    remote_solve(args, out, "ieee39_day.json", full)
    flows = str(full / "output")
    bases = {
        "sp": reduce(out, "sp", []),
        "fit": reduce(
            out,
            "fit",
            [
                "--reactance-rule",
                "ptdf-fit",
                "--fit-flows",
                flows,
                "--fit-blocks",
                TRAIN,
            ],
        ),
    }
    for name, d in bases.items():
        remote_solve(args, d, "reduced.json", out / "runs" / name / "it0")
        sd = out / "red" / f"{name}_shift"
        if sd.exists():
            shutil.rmtree(sd)
        shutil.copytree(d, sd)
        prev = out / "runs" / name / "it0" / "output"
        for it in range(1, args.iterations + 1):
            _sh(
                [
                    sys.executable,
                    "-m",
                    "gtopt_reduce_network.main",
                    "loop-shifts",
                    str(out / "ieee39_day.json"),
                    str(sd / "reduced.json"),
                    "--busmap",
                    str(sd / "reduced.busmap.csv"),
                    "--solution",
                    str(prev),
                ]
            )
            run = out / "runs" / f"{name}_shift" / f"it{it}"
            remote_solve(args, sd, "reduced.json", run)
            prev = run / "output"
    _sh(
        [
            sys.executable,
            str(HERE / "analyze.py"),
            str(out),
            "--iterations",
            str(args.iterations),
        ]
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
