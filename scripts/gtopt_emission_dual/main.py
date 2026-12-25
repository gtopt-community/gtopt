# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Carbon value of stored water, energy and LNG from a pure-emission solve.

Workflow::

    gtopt_emission_dual case.json --out emission_dual/

1. Solve ``case.json`` with ``--set model_options.objective_mode=emissions``
   into ``<out>/emissions_run`` (skipped with ``--emissions-output DIR``,
   an existing emissions-objective run).
2. Read its ``Reservoir/water_value_dual``, ``Battery/energy_dual``,
   ``LngTerminal/energy_dual`` and ``GasNode/balance_dual``.
3. Write ``<out>/<Class>/emission_value_dual.parquet`` for each class
   present.

Units.  In the emissions objective every objective coefficient is in
tCO2-eq of the reference zone (``model_options.emission_slack_zone``,
the only zone by default), so the duals are too:
tCO2-eq per hm³ for reservoirs, tCO2-eq per MWh for batteries,
tCO2-eq per m³ of LNG for LNG tanks (the flare's CO2 and methane slip
are counted in the emissions objective, reported only in the cost one),
tCO2-eq per km³ of gas at gas nodes, with the
same sign convention and the same probability / discount back-scaling
as the cost-mode duals.  Multiply by the reference zone ``price`` for
money.  ``--cost-output DIR`` adds the cost-mode dual of the same cell
as ``cost_value`` ($ per stored unit) for side-by-side reading.
"""

from __future__ import annotations

import argparse
import json
import logging
import subprocess  # noqa: S404 - runs the gtopt solver binary
from collections.abc import Sequence
from pathlib import Path

import pandas as pd

from gtopt_shared import output_reader
from gtopt_shared.gtopt_binary import find_gtopt_binary
from gtopt_shared.dataframe import write_parquet
from gtopt_shared.check_options import parse_args_checked

logger = logging.getLogger(__name__)


def _input_directory_assignment(planning: Path) -> list[str]:
    """``--set input_directory=...`` for a case whose JSON names one.

    gtopt resolves the case's relative input files against
    ``input_directory`` as given; when the tool is run from another
    working directory the relative path dangles.  Forward the path
    resolved against the planning JSON's own directory so the solve
    reads the same inputs the case was built with.
    """
    try:
        with planning.open(encoding="utf-8") as fh:
            options = json.load(fh).get("options", {}) or {}
        raw = options.get("input_directory")
    except (OSError, ValueError) as exc:
        logger.warning("%s: cannot read options.input_directory (%s)", planning, exc)
        return []
    if not raw:
        return []
    path = Path(str(raw))
    if not path.is_absolute():
        path = planning.parent / path
    return ["--set", f"input_directory={path}"]


#: storage class -> (input dual stream, unit of the emission value)
STORAGE_STREAMS: dict[str, tuple[str, str]] = {
    "Reservoir": ("water_value_dual", "tCO2e/hm3"),
    "Battery": ("energy_dual", "tCO2e/MWh"),
    # LNG tank: the emission value of one more m³ of LNG in the tank
    # (e.g. +1.47 tCO2e/m3_LNG when it would be flared, the flare CO2 +
    # GWP100 x CH4 slip; the plant's combustion when it would be burnt).
    # Unit catalog spelling: per m³ of LNG (liquid).
    "LngTerminal": ("energy_dual", "tCO2e/m3"),
    # Gas-network node balance: the emission value of one more km³ of gas
    # delivered at the node.
    # gtopt's gas "km³" is a thousand m³: dam³ in the unit catalog.
    "GasNode": ("balance_dual", "tCO2e/dam3"),
}

OUTPUT_FIELD = "emission_value_dual"
_KEYS = ("scenario", "stage", "block", "uid")


def emissions_overrides(slack_zone: str | None = None) -> list[str]:
    """``--set`` assignments that turn a case into its emissions solve."""
    sets = ["model_options.objective_mode=emissions"]
    if slack_zone:
        sets.append(f"model_options.emission_slack_zone={slack_zone}")
    return sets


def run_emissions_solve(
    planning: Path,
    output_dir: Path,
    *,
    gtopt_bin: str,
    slack_zone: str | None = None,
    extra_args: Sequence[str] = (),
) -> None:
    """Solve @p planning with the emissions objective into @p output_dir."""
    output_dir.mkdir(parents=True, exist_ok=True)
    cmd = [gtopt_bin, str(planning), "-d", str(output_dir)]
    cmd += _input_directory_assignment(planning)
    for assignment in emissions_overrides(slack_zone):
        cmd += ["--set", assignment]
    cmd += list(extra_args)
    logger.info("running %s", " ".join(cmd))
    subprocess.run(cmd, check=True)  # noqa: S603 - argv list, no shell


def _read_stream(class_dir: Path, field: str) -> pd.DataFrame | None:
    df = output_reader.read_stream_pandas(class_dir.parent, f"{class_dir.name}/{field}")
    if df is None:
        return None
    keys = [k for k in _KEYS if k in df.columns]
    if "value" not in df.columns:
        # Legacy wide layout: one ``uid:<N>`` column per element.
        wide = [c for c in df.columns if str(c).startswith("uid:")]
        df = df.melt(id_vars=keys, value_vars=wide, var_name="uid", value_name="value")
        df["uid"] = df["uid"].str.slice(4)
        keys = [k for k in _KEYS if k in df.columns]
    for col in keys:
        df[col] = pd.to_numeric(df[col]).astype("int64")
    df["value"] = pd.to_numeric(df["value"]).astype(float)
    return df[[*keys, "value"]]


def read_storage_duals(output_dir: Path) -> dict[str, pd.DataFrame]:
    """Storage dual tables of a gtopt output directory, by storage class."""
    out: dict[str, pd.DataFrame] = {}
    for cls, (field, _unit) in STORAGE_STREAMS.items():
        df = _read_stream(output_dir / cls, field)
        if df is not None:
            out[cls] = df
    return out


def emission_value_duals(
    emission_duals: dict[str, pd.DataFrame],
    cost_duals: dict[str, pd.DataFrame] | None = None,
) -> dict[str, pd.DataFrame]:
    """Label emissions-run duals as ``emission_value_dual`` tables.

    Adds ``unit`` and ``objective_mode`` columns and, when @p cost_duals
    has the same class, the cost-mode dual of each cell as ``cost_value``.
    """
    out: dict[str, pd.DataFrame] = {}
    for cls, df in emission_duals.items():
        table = df.copy()
        table["unit"] = STORAGE_STREAMS[cls][1]
        table["objective_mode"] = "emissions"
        if cost_duals is not None and cls in cost_duals:
            cost = cost_duals[cls].rename(columns={"value": "cost_value"})
            keys = [k for k in _KEYS if k in table.columns and k in cost.columns]
            table = table.merge(cost[[*keys, "cost_value"]], on=keys, how="left")
        out[cls] = table
    return out


def write_tables(tables: dict[str, pd.DataFrame], out_dir: Path) -> list[Path]:
    """Write each table to ``<out_dir>/<Class>/emission_value_dual.parquet``."""
    written = []
    for cls, table in tables.items():
        path = out_dir / cls / f"{OUTPUT_FIELD}.parquet"
        path.parent.mkdir(parents=True, exist_ok=True)
        write_parquet(table, path)
        written.append(path)
    return written


def build_parser() -> argparse.ArgumentParser:
    """Command-line parser."""
    p = argparse.ArgumentParser(
        prog="gtopt_emission_dual",
        description=(
            "Carbon value of stored water, energy and LNG: solve a case with the "
            "emissions objective and write the storage duals in tCO2-eq."
        ),
    )
    p.add_argument("planning", type=Path, help="planning JSON of the case")
    p.add_argument(
        "--out",
        type=Path,
        required=True,
        help="directory for <Class>/emission_value_dual.parquet",
    )
    p.add_argument(
        "--emissions-output",
        type=Path,
        default=None,
        help="reuse this emissions-objective output directory (no solve)",
    )
    p.add_argument(
        "--cost-output",
        type=Path,
        default=None,
        help="cost-mode output directory: adds its dual as cost_value",
    )
    p.add_argument(
        "--slack-zone",
        default=None,
        help="model_options.emission_slack_zone of the emissions solve",
    )
    p.add_argument(
        "--gtopt",
        default=None,
        help="gtopt binary (default: GTOPT_BIN, PATH, the build tree)",
    )
    p.add_argument(
        "--gtopt-arg",
        action="append",
        default=[],
        help="extra argument passed to gtopt (repeatable)",
    )
    p.add_argument("-v", "--verbose", action="store_true", help="INFO logging")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Run the workflow; returns the process exit code."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s %(message)s",
    )
    em_dir = args.emissions_output
    if em_dir is None:
        exe = args.gtopt or find_gtopt_binary()
        if exe is None:
            logger.error("no gtopt binary found: pass --gtopt or set GTOPT_BIN")
            return 2
        em_dir = args.out / "emissions_run"
        try:
            run_emissions_solve(
                args.planning,
                em_dir,
                gtopt_bin=exe,
                slack_zone=args.slack_zone,
                extra_args=args.gtopt_arg,
            )
        except subprocess.CalledProcessError as exc:
            logger.error("gtopt failed with exit code %d", exc.returncode)
            return 1
    duals = read_storage_duals(em_dir)
    if not duals:
        logger.error("%s: no Reservoir or Battery dual streams", em_dir)
        return 1
    cost = read_storage_duals(args.cost_output) if args.cost_output else None
    for path in write_tables(emission_value_duals(duals, cost), args.out):
        print(path)
    return 0
