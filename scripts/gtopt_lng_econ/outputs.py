"""Read a gtopt output directory into a :class:`~.lp_ref.Result`.

Streams are read with the shared, layout-aware
:mod:`gtopt_shared.output_reader` (per-scene ``<field>_s<S>.csv`` shards
in long form ``scenario, stage, block, uid, value, phase`` -- the gtopt
default --, per-phase shards, Parquet datasets or a single legacy
``<field>.csv``) and the objective with :mod:`gtopt_shared.solution_csv`.

A stream that is needed and absent is an error
(:class:`MissingOutputError`), never an empty table read as zeros:

* the streams of the requested ``fields`` are required;
* with ``fields=None`` the core streams (generation, LMP, unserved
  demand, tank volume and value) are required and the mode-dependent ones
  (room dual, flare, regas, spot, diversion, sendout dual, gas network,
  line flows) are read when gtopt wrote them -- it writes them only when
  the column / row exists (e.g. ``flare_sol`` only in flare mode).  An
  absent optional stream leaves its :class:`Result` field empty, so a
  comparison on it reports a mismatch instead of matching zeros.

Units: ``Bus/balance_dual`` [USD/MWh], ``LngTerminal/energy_dual``
[USD/m³], ``room_dual`` raw (≤ 0) [USD/m³], ``GasNode/balance_dual``
[USD/km³].  ``LngTerminal/flare_sol`` is the gas-side flare [km³ gas/h];
it is read as m³ LNG/h (÷ the terminal's ``regas_factor``), the
reference's unit.  gtopt writes primal ``*_sol`` streams sparse (zero values
dropped), so a missing (uid, block) row of a ``_sol`` stream is 0, while
a dual stream must hold every block of the horizon (1-based block uids)
for every element; stage-keyed quantities (``spot_sol``,
``diversion_sol``) are 0 in a stage without a row; ``room_dual`` is
``None`` in a stage without a room row.  The element uids come from the
planning JSON the run read; only scenario ``scenario`` (default 1) is
read.
"""

from __future__ import annotations

import math
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Literal

import pyarrow.csv as pacsv

from gtopt_lng_econ.lp_ref import Result
from gtopt_shared import output_reader
from gtopt_shared.solution_csv import (
    cost_cells,
    default_scale_objective,
    method_of,
    resolve_objective,
)

Key = Literal["sol", "dual", "stage", "room"]


class MissingOutputError(FileNotFoundError):
    """A gtopt output stream (or ``solution.csv``) needed is absent."""


@dataclass(frozen=True)
class Stream:
    """Where one :class:`Result` field lives in the gtopt output."""

    array: str  #: planning ``system`` array of the elements
    stem: str  #: ``<Class>/<field>`` stream
    key: Key = "sol"
    required: bool = False  #: required even when not requested


#: Result field -> output stream.
STREAMS: dict[str, Stream] = {
    "gen": Stream("generator_array", "Generator/generation_sol", required=True),
    "lmp": Stream("bus_array", "Bus/balance_dual", "dual", required=True),
    "fail": Stream("demand_array", "Demand/fail_sol", required=True),
    "volume": Stream("lng_terminal_array", "LngTerminal/energy_sol", required=True),
    "value": Stream(
        "lng_terminal_array", "LngTerminal/energy_dual", "dual", required=True
    ),
    "room": Stream("lng_terminal_array", "LngTerminal/room_dual", "room"),
    "flare": Stream("lng_terminal_array", "LngTerminal/flare_sol"),
    "regas": Stream("lng_terminal_array", "LngTerminal/regas_sol"),
    "spot": Stream("lng_terminal_array", "LngTerminal/spot_sol", "stage"),
    "release": Stream("lng_terminal_array", "LngTerminal/diversion_sol", "stage"),
    "sendout_dual": Stream("lng_terminal_array", "LngTerminal/sendout_dual", "dual"),
    "gas_price": Stream("gas_node_array", "GasNode/balance_dual", "dual"),
    "pipe_flow": Stream("gas_pipe_array", "GasPipe/flow_sol"),
    "supply": Stream("gas_supply_array", "GasSupply/flow_sol"),
    "gas_fail": Stream("gas_demand_array", "GasDemand/fail_sol"),
    "line_flow": Stream("line_array", "Line/flow_sol"),
}


def read_table(
    outdir: Path, stem: str, scenario: int, *, required: bool = True
) -> dict[int, dict[int, float]] | None:
    """``{uid: {block_or_stage: value}}`` of stream ``stem`` (one scenario).

    Rows with ``block == 0`` (stage rows such as ``room_dual``) are keyed
    by stage.  An absent stream raises :class:`MissingOutputError` when
    ``required``, else returns ``None``.
    """
    df = output_reader.read_stream_pandas(outdir, stem, scenario=scenario)
    if df is None:
        if required:
            raise MissingOutputError(
                f"gtopt output stream {stem!r} not found under {outdir} "
                f"(looked for {stem}_s<S>.csv[.zst|.gz], {stem}.parquet, "
                f"{stem}.csv)"
            )
        return None
    if "uid" not in df.columns:
        raise ValueError(f"{stem} under {outdir} is not long form (no uid column)")
    out: dict[int, dict[int, float]] = {}
    for row in df.itertuples(index=False):
        block = int(row.block)
        key = block if block > 0 else int(row.stage)
        out.setdefault(int(row.uid), {})[key] = float(row.value)
    return out


def _series(
    table: dict[int, dict[int, float]], stem: str, uid: int, n: int, key: Key
) -> list[Any]:
    vals = table.get(uid)
    if vals is None:
        if key == "dual":
            raise MissingOutputError(f"{stem}: no rows for uid {uid}")
        vals = {}
    if key == "room":
        return [vals.get(k + 1) for k in range(n)]
    if key != "dual":  # sparse primal: zero rows are not written
        return [vals.get(k + 1, 0.0) for k in range(n)]
    missing = [k + 1 for k in range(n) if k + 1 not in vals]
    if missing:
        raise MissingOutputError(f"{stem}: uid {uid} has no rows for blocks {missing}")
    return [vals[k + 1] for k in range(n)]


def objective(
    outdir: Path, planning: dict[str, Any] | None = None
) -> tuple[str, float]:
    """(status name, objective [USD]) of ``solution.csv``, the total
    of its (scene, phase) rows.  Raises :class:`MissingOutputError` if absent.

    gtopt writes an infeasible cell as ``status_name = infeasible`` with
    ``obj_value = nan``, so the total is NaN then.
    """
    path = outdir / "solution.csv"
    if not path.exists():
        raise MissingOutputError(f"gtopt wrote no solution.csv under {outdir}")
    rows = pacsv.read_csv(path).to_pylist()
    if not rows:
        raise MissingOutputError(f"{path} has no rows")
    fallback = default_scale_objective((planning or {}).get("options", {}))
    total, status = 0.0, "optimal"
    for row in rows:
        name = str(row.get("status_name", "optimal"))
        if name != "optimal":
            status = name
    for row in cost_cells(rows, method_of(planning)):
        obj = resolve_objective(row, fallback_scale=fallback)
        total += obj.value if obj is not None else math.nan
    return status, total


def _uids(planning: dict[str, Any], array: str) -> dict[str, int]:
    return {e["name"]: int(e["uid"]) for e in planning["system"].get(array, [])}


def read_result(
    outdir: Path,
    planning: dict[str, Any],
    scenario: int = 1,
    fields: Iterable[str] | None = None,
    require: Iterable[str] = (),
) -> Result:
    """Read the gtopt output of ``planning`` into a Result.

    ``fields``: the Result fields to read, all required; ``None`` reads
    every field of the planning's elements (see the module doc), with the
    core fields and those in ``require`` (e.g. the compared ones)
    required.  A non-optimal run returns only its status and objective.
    """
    status, obj = objective(outdir, planning)
    res = Result(status=status, objective=obj)
    if status != "optimal":
        return res
    wanted = set(STREAMS) if fields is None else set(fields)
    must = set(require)
    unknown = (wanted | must) - set(STREAMS)
    if unknown:
        raise ValueError(f"unknown Result fields {sorted(unknown)}")
    n = {
        "block": len(planning["simulation"]["block_array"]),
        "stage": len(planning["simulation"]["stage_array"]),
    }
    for name in sorted(wanted):
        spec = STREAMS[name]
        elements = planning["system"].get(spec.array, [])
        if not elements:
            continue
        table = read_table(
            outdir,
            spec.stem,
            scenario,
            required=fields is not None or spec.required or name in must,
        )
        if table is None:
            continue
        target: dict[str, list[Any]] = getattr(res, name)
        size = n["stage"] if spec.key in ("stage", "room") else n["block"]
        for e in elements:
            label = e["bus"] if name == "fail" else e["name"]
            vals = _series(table, spec.stem, int(e["uid"]), size, spec.key)
            if name == "flare":  # gas-side flare [km³/h] → m³ LNG/h
                rho = float(e.get("regas_factor", 0.6))
                vals = [v / rho for v in vals]
            target[label] = vals
    if "value" in wanted:
        _read_twin_values(outdir, planning, scenario, n["block"], res)
    return res


def _read_twin_values(
    outdir: Path, planning: dict[str, Any], scenario: int, nb: int, res: Result
) -> None:
    """Stock values of the ``Reservoir`` twins of a terminal (USD/m³)."""
    stem = "Reservoir/water_value_dual"
    twins = _uids(planning, "reservoir_array")
    table = read_table(outdir, stem, scenario, required=False) if twins else None
    if table is None:
        return
    for name, uid in twins.items():
        res.value[name] = _series(table, stem, uid, nb, "dual")


def line_losses(outdir: Path, planning: dict[str, Any]) -> dict[str, list[float]]:
    """``Line/loss_sol`` per line name [MW] (scenario 1); required when the
    planning has lines."""
    lines = _uids(planning, "line_array")
    if not lines:
        return {}
    nb = len(planning["simulation"]["block_array"])
    stem = "Line/loss_sol"
    table = read_table(outdir, stem, 1) or {}
    return {name: _series(table, stem, uid, nb, "sol") for name, uid in lines.items()}
