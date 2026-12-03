# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Carbon value of stored water and energy from a pure-emission solve.

Workflow::

    gtopt_emission_dual case.json --out emission_dual/

1. Solve ``case.json`` with ``--set model_options.objective_mode=emissions``
   into ``<out>/emissions_run`` (skipped with ``--emissions-output DIR``,
   an existing emissions-objective run).
2. Read its ``Reservoir/water_value_dual`` and ``Battery/energy_dual``.
3. Write ``<out>/Reservoir/emission_value_dual.parquet`` and
   ``<out>/Battery/emission_value_dual.parquet``.

Units.  In the emissions objective every objective coefficient is in
tCO2-eq of the reference zone (``model_options.emission_slack_zone``,
the only zone by default), so the duals are too:
tCO2-eq per hm³ for reservoirs, tCO2-eq per MWh for batteries, with the
same sign convention and the same probability / discount back-scaling
as the cost-mode duals.  Multiply by the reference zone ``price`` for
money.  ``--cost-output DIR`` adds the cost-mode dual of the same cell
as ``cost_value`` ($ per stored unit) for side-by-side reading.
"""

from __future__ import annotations

import argparse
import logging
import subprocess  # noqa: S404 - runs the gtopt solver binary
from collections.abc import Sequence
from pathlib import Path

import pandas as pd

from gtopt_shared.gtopt_binary import find_gtopt_binary
from gtopt_shared.dataframe import write_parquet
from gtopt_shared.results_reader import find_stream

logger = logging.getLogger(__name__)

#: storage class -> (input dual stream, unit of the emission value)
STORAGE_STREAMS: dict[str, tuple[str, str]] = {
    "Reservoir": ("water_value_dual", "tCO2e/hm3"),
    "Battery": ("energy_dual", "tCO2e/MWh"),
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
    for assignment in emissions_overrides(slack_zone):
        cmd += ["--set", assignment]
    cmd += list(extra_args)
    logger.info("running %s", " ".join(cmd))
    subprocess.run(cmd, check=True)  # noqa: S603 - argv list, no shell


def _read_stream(class_dir: Path, field: str) -> pd.DataFrame | None:
    paths = find_stream(class_dir, field)
    if not paths:
        return None
    frames = []
    for path in paths:
        if ".parquet" in path.name:
            frames.append(pd.read_parquet(path))
        else:
            frames.append(pd.read_csv(path))
    df = pd.concat(frames, ignore_index=True)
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
            "Carbon value of stored water and energy: solve a case with the "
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
    args = build_parser().parse_args(argv)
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
