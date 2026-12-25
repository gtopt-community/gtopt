# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_opsim`` command line.

::

    gtopt_opsim example -o scenario.json          # write the example scenario
    gtopt_opsim run scenario.json -o out/         # closed loop, stub engine
    gtopt_opsim run scenario.json -o out/ --set engine.period_s=60 \\
        --set agc.allocation=engine
    gtopt_opsim run scenario.json -o out/ --engine sced \\
        --sced-case cases/sced_3b_solar/sced_3b_solar.json \\
        --sced-upstream up/ --sced-solve-upstream   # real engine (gtopt_sced)

Exit codes: 0 done, 1 invalid scenario / engine set-up, 2 usage.
"""

from __future__ import annotations

import argparse
import json
import logging
import subprocess
import sys
from collections.abc import Sequence
from pathlib import Path

from gtopt_opsim.config import ConfigError, UnitSpec, load_scenario
from gtopt_opsim.engine import DispatchEngine
from gtopt_opsim.events import EventError
from gtopt_opsim.examples import example_scenario
from gtopt_opsim.metrics import compute
from gtopt_opsim.output import report_markdown, write_outputs
from gtopt_opsim.replay import ReplayError
from gtopt_opsim.simulator import Simulator
from gtopt_shared.check_options import parse_args_checked

logger = logging.getLogger("gtopt_opsim")


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    p = argparse.ArgumentParser(
        prog="gtopt_opsim",
        description="Operation simulator: closed-loop SCADA emulator that "
        "drives a dispatch engine (stub or gtopt_sced).",
    )
    sub = p.add_subparsers(dest="cmd", required=True)
    ex = sub.add_parser("example", help="write the example scenario (JSON)")
    ex.add_argument("-o", "--out", type=Path, help="file (default: stdout)")
    ex.add_argument(
        "--match-case",
        action="store_true",
        help="demands and initial commitment of cases/sced_3b_solar (--engine sced)",
    )
    run = sub.add_parser("run", help="simulate a scenario")
    run.add_argument("scenario", type=Path, help="scenario JSON")
    run.add_argument("-o", "--out", type=Path, required=True, help="output dir")
    run.add_argument(
        "--set",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="override a scenario value, e.g. engine.period_s=60 (repeatable)",
    )
    run.add_argument("--seed", type=int, help="override options.seed")
    run.add_argument(
        "--engine",
        choices=("merit", "participation", "sced"),
        help="override engine.kind",
    )
    run.add_argument("--sced-case", type=Path, help="gtopt case of the sced engine")
    run.add_argument(
        "--sced-upstream", type=Path, help="solved upstream output dir (CSV)"
    )
    run.add_argument(
        "--sced-solve-upstream",
        action="store_true",
        help="solve the upstream case first into --sced-upstream",
    )
    run.add_argument("--sced-interval", type=int, default=5, help="SCED minutes")
    run.add_argument("--sced-horizon", type=int, default=12, help="SCED intervals")
    run.add_argument(
        "--sced-gen-mw",
        choices=("telemetry", "consistent", "none"),
        default="consistent",
        help="measured outputs sent as the window's initial power",
    )
    run.add_argument("--gtopt", help="gtopt binary (default: GTOPT_BIN / PATH)")
    run.add_argument("-q", "--quiet", action="store_true", help="no report on stdout")
    return p


def _sced_engine(
    args: argparse.Namespace, scenario_units: list[UnitSpec]
) -> DispatchEngine:
    from gtopt_shared.gtopt_binary import find_gtopt_binary

    from gtopt_opsim.sced_engine import ScedEngine

    if args.sced_case is None or args.sced_upstream is None:
        raise ConfigError("--engine sced needs --sced-case and --sced-upstream")
    exe = args.gtopt or find_gtopt_binary()
    if not exe:
        raise ConfigError("gtopt binary not found (set GTOPT_BIN or --gtopt)")
    if args.sced_solve_upstream:
        args.sced_upstream.mkdir(parents=True, exist_ok=True)
        cmd = [
            exe,
            str(args.sced_case),
            "-d",
            str(args.sced_upstream),
            "--set",
            "output_format=csv",
            "--set",
            "output_compression=uncompressed",
        ]
        subprocess.run(cmd, check=True, capture_output=True)  # noqa: S603 - argv list
    return ScedEngine(
        args.sced_case,
        args.sced_upstream,
        args.out / "sced_steps",
        exe,
        scenario_units,
        interval_minutes=args.sced_interval,
        horizon=args.sced_horizon,
        gen_mw_mode=args.sced_gen_mw,
    )


def _run(args: argparse.Namespace) -> int:
    overrides = list(args.set)
    if args.seed is not None:
        overrides.append(f"options.seed={args.seed}")
    if args.engine is not None:
        overrides.append(f"engine.kind={json.dumps(args.engine)}")
    scenario = load_scenario(args.scenario, overrides)
    engine = None
    if scenario.engine.kind == "sced":
        engine = _sced_engine(args, scenario.units)
    result = Simulator(scenario, engine).run()
    metrics = compute(result)
    write_outputs(result, metrics, args.out)
    if not args.quiet:
        print(report_markdown(metrics, f"Operation simulation: {args.scenario.name}"))
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    args = parse_args_checked(build_parser(), argv)
    if args.cmd == "example":
        text = json.dumps(example_scenario(args.match_case), indent=2) + "\n"
        if args.out is None:
            sys.stdout.write(text)
        else:
            args.out.write_text(text, encoding="utf-8")
        return 0
    try:
        return _run(args)
    except (
        ConfigError,
        EventError,
        ReplayError,
        RuntimeError,
        OSError,
        subprocess.CalledProcessError,
        json.JSONDecodeError,
    ) as exc:
        logger.error("%s", exc)
        return 1
