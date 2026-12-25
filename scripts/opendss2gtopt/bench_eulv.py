# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validation case: the IEEE European LV Test Feeder and its reduced model.

Data: M. A. Khan, B. Hayes, "A Reduced Electrically-Equivalent Model of
the IEEE European Low Voltage Test Feeder", IEEE PES GM 2021; dataset
IEEE DataPort doi:10.21227/0d2n-j565 (CC BY 4.0) -- 116 buses, 115
lines, 55 single-phase loads with 1-minute load shapes over 24 h,
416 V, fed from 11 kV through a 0.8 MVA Dyn transformer.  It is derived
from the IEEE PES European Low Voltage Test Feeder (906 buses; IEEE PES
Distribution System Analysis Subcommittee, Test Feeder Working Group).
Both ship as CSV/xlsx tables, read by :mod:`opendss2gtopt.csv_feeder`.

Subcommands:

``build``
    the gtopt LinDistFlow case: ``--phase-model balanced`` (positive-
    sequence equivalent, every load spread over the three phases) or
    ``per-phase`` (default; one decoupled network per phase, see
    :mod:`opendss2gtopt.phase_split`) or ``coupled`` (per-phase plus the
    mutual impedance, three-phase LinDistFlow), at the chosen minutes
    (``--minutes 1,566,1440``: the IEEE feeder's reference snapshots) or
    in ``--block-minutes N`` windows averaged over the day.
``reference``
    the reference: the OpenDSS (unbalanced, phase-coordinate) power flow
    of the same feeder at the same loads, written as a CSV of the
    phase-to-neutral voltage of every load's phase.  Needs the optional
    ``opendssdirect.py`` package (EPRI OpenDSS via DSS C-API).
``compare``
    gtopt's solution (LinDistFlow ``vsq_sol`` and, with ``ldf_ac_check =
    report``, the AC check ``vac_sol``) against a reference CSV; or two
    reference CSVs against each other (``--other``: the reduced model's
    equivalence to the full 906-bus feeder).
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import math
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning

from .convert import build_planning
from .csv_feeder import CsvFeeder, load_kw, read_csv_feeder, to_dss
from .dss_parser import DssParser
from .network import Network, build_network
from .phase_split import IMPEDANCES, phase_bus, split_phases

logger = logging.getLogger(__name__)

PHASE_MODELS = ("per-phase", "balanced", "coupled")
#: The IEEE feeder's reference snapshots: 00:01 (off peak), 09:26 (on
#: peak, minute 566) and 24:00 (off peak).
REFERENCE_MINUTES = (1, 566, 1440)
#: EN 50160 band of the LV phase voltage (230 V +/- 10 %).
VBAND = (0.90, 1.10)
IMPORT_USD_MWH = 100.0
REF_FIELDS = ("block", "start_minute", "minutes", "load", "bus", "node", "v_pu")


@dataclass(frozen=True)
class Window:
    """A block: ``minutes`` load-shape points averaged from ``start``."""

    start: int  # 1-based minute of the day
    minutes: int


def windows(minutes: list[int] | None, block_minutes: int | None) -> list[Window]:
    """The blocks: single minutes, or the day cut in equal windows."""
    if block_minutes:
        if block_minutes <= 0 or 1440 % block_minutes:
            raise ValueError("--block-minutes must divide 1440")
        return [
            Window(1 + i * block_minutes, block_minutes)
            for i in range(1440 // block_minutes)
        ]
    mins = minutes or list(REFERENCE_MINUTES)
    for m in mins:
        if not 1 <= m <= 1440:
            raise ValueError(f"minute {m} outside 1..1440")
    return [Window(m, 1) for m in mins]


def _mean(mult: list[float], w: Window) -> float:
    seg = [mult[(w.start - 1 + i) % len(mult)] for i in range(w.minutes)]
    return sum(seg) / len(seg)


def feeder_network(
    feeder: CsvFeeder, *, phase_model: str = "per-phase", impedance: str = "self"
) -> Network:
    """The (optionally phase-split) network of a CSV feeder."""
    if phase_model not in PHASE_MODELS:
        raise ValueError(f"unknown phase model '{phase_model}'")
    net = build_network(DssParser().parse_text(to_dss(feeder)))
    if phase_model in ("per-phase", "coupled"):
        net = split_phases(net, impedance=impedance, coupled=phase_model == "coupled")
    return net


def build_case(  # pylint: disable=too-many-arguments
    feeder: CsvFeeder,
    *,
    name: str,
    phase_model: str = "per-phase",
    impedance: str = "self",
    blocks: list[Window] | None = None,
    vband: tuple[float, float] = VBAND,
    ac_check: bool = True,
) -> dict[str, Any]:
    """The gtopt LinDistFlow planning of *feeder* at *blocks*."""
    blocks = blocks or windows(None, None)
    net = feeder_network(feeder, phase_model=phase_model, impedance=impedance)
    planning = build_planning(
        net,
        name=name,
        network_model="lindistflow",
        time_mode="snapshot",
        import_cost=IMPORT_USD_MWH,
        vmin=vband[0],
        vmax=vband[1],
    )
    sim = planning["simulation"]
    sim["block_array"] = [
        {"uid": i + 1, "duration": w.minutes / 60.0} for i, w in enumerate(blocks)
    ]
    sim["stage_array"][0]["count_block"] = len(blocks)
    loads = {ld.name: ld for ld in net.loads}
    for dem in planning["system"]["demand_array"]:
        ld = loads.get(dem["name"])
        if ld is None:  # an export sink: constant over the blocks
            dem["lmax"] = [dem["lmax"][0][:1] * len(blocks)]
            continue
        mult = net.loadshapes.get(ld.extra.get("shape", ""))
        dem["lmax"] = [
            [round(ld.p_mw * (_mean(mult, w) if mult else 1.0), 9) for w in blocks]
        ]
    mo = planning["options"]["model_options"]
    mo["scale_objective"] = 1000
    if ac_check:
        mo["ldf_ac_check"] = "report"
    planning["system"]["name"] = name
    return planning


def reference(feeder: CsvFeeder, blocks: list[Window]) -> list[dict[str, Any]]:
    """OpenDSS phase voltages [p.u.] at every load, one row per block.

    The loads of a block are the shape means of its window (as in
    :func:`build_case`).  Needs ``opendssdirect.py``.
    """
    try:
        import opendssdirect as dss  # noqa: PLC0415  # pylint: disable=import-outside-toplevel,import-error
    except ImportError as exc:
        raise RuntimeError(
            "the OpenDSS reference needs the optional package opendssdirect.py "
            "(pip install opendssdirect.py)"
        ) from exc
    for line in to_dss(feeder, shapes=False).splitlines():
        if line and not line.startswith("!"):
            dss.Text.Command(line)
    rows: list[dict[str, Any]] = []
    for b, w in enumerate(blocks, start=1):
        for ld in feeder.loads:
            kw, mult = load_kw(feeder, ld)
            dss.Text.Command(
                f"Load.{ld.name}.kW={kw * (_mean(mult, w) if mult else 1.0)}"
            )
        dss.Text.Command("Solve")
        if not dss.Solution.Converged():
            raise RuntimeError(f"OpenDSS did not converge at block {b}")
        for ld in feeder.loads:
            dss.Circuit.SetActiveBus(ld.bus)
            mags = dss.Bus.puVmagAngle()[0::2]
            node = ld.node or 1
            volts = dict(zip(dss.Bus.Nodes(), mags, strict=False))
            rows.append(
                {
                    "block": b,
                    "start_minute": w.start,
                    "minutes": w.minutes,
                    "load": ld.name,
                    "bus": ld.bus,
                    "node": node,
                    "v_pu": round(float(volts[node]), 7),
                }
            )
    return rows


def write_rows(path: Path, rows: list[dict[str, Any]], fields: tuple[str, ...]) -> None:
    """Write *rows* as CSV."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as fh:
        wr = csv.DictWriter(fh, fieldnames=list(fields))
        wr.writeheader()
        wr.writerows(rows)


def read_rows(path: Path) -> list[dict[str, str]]:
    """Read a CSV written by :func:`write_rows`."""
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


def _bus_values(out: Path, stream: str) -> dict[tuple[int, int], float]:
    from gtopt_shared import output_reader  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    df = output_reader.read_stream_pandas(out, stream)
    if df is None:
        return {}
    return {
        (int(b), int(u)): float(v)
        for b, u, v in zip(df["block"], df["uid"], df["value"], strict=True)
    }


def gtopt_voltages(planning: dict[str, Any], out: Path) -> list[dict[str, Any]]:
    """gtopt's LinDistFlow and AC-check voltage at every load and block."""
    uid = {b["name"]: int(b["uid"]) for b in planning["system"]["bus_array"]}
    vsq = _bus_values(out, "Bus/vsq_sol")
    vac = _bus_values(out, "Bus/vac_sol")
    nblocks = len(planning["simulation"]["block_array"])
    rows: list[dict[str, Any]] = []
    for dem in planning["system"]["demand_array"]:
        if dem.get("type") == "export":
            continue
        bus = dem["bus"]
        for b in range(1, nblocks + 1):
            w = vsq.get((b, uid[bus]))
            rows.append(
                {
                    "block": b,
                    "load": dem["name"],
                    "bus": bus,
                    "v_ldf": math.sqrt(w) if w is not None else float("nan"),
                    "v_ac": vac.get((b, uid[bus]), float("nan")),
                }
            )
    return rows


def compare(
    planning: dict[str, Any], out: Path, ref: list[dict[str, str]]
) -> dict[str, Any]:
    """Max / mean voltage error of gtopt against the reference, per block."""
    per_phase = any(b["name"].endswith("_a") for b in planning["system"]["bus_array"])
    got = {(r["block"], r["load"]): r for r in gtopt_voltages(planning, out)}
    blocks: dict[int, dict[str, list[float]]] = {}
    for r in ref:
        b = int(r["block"])
        g = got.get((b, r["load"]))
        if g is None:
            continue
        if per_phase and g["bus"] != phase_bus(r["bus"].lower(), int(r["node"])):
            raise ValueError(f"load {r['load']}: bus {g['bus']} vs reference node")
        acc = blocks.setdefault(b, {"ldf": [], "ac": [], "ref": []})
        v = float(r["v_pu"])
        acc["ref"].append(v)
        acc["ldf"].append(g["v_ldf"] - v)
        acc["ac"].append(g["v_ac"] - v)
    summary: dict[str, Any] = {"per_phase": per_phase, "blocks": []}
    for b in sorted(blocks):
        acc = blocks[b]
        row: dict[str, Any] = {
            "block": b,
            "ref_vmin": min(acc["ref"]),
            "ref_vmax": max(acc["ref"]),
        }
        for key in ("ldf", "ac"):
            errs = [e for e in acc[key] if not math.isnan(e)]
            row[f"{key}_max_abs"] = max((abs(e) for e in errs), default=float("nan"))
            row[f"{key}_mean"] = sum(errs) / len(errs) if errs else float("nan")
        summary["blocks"].append(row)
    return summary


def compare_references(
    ref: list[dict[str, str]], other: list[dict[str, str]]
) -> dict[str, Any]:
    """Max |dV| between two reference CSVs, matched by (block, load)."""
    base = {(r["block"], r["load"]): float(r["v_pu"]) for r in other}
    per_block: dict[str, float] = {}
    for r in ref:
        key = (r["block"], r["load"])
        if key in base:
            d = abs(float(r["v_pu"]) - base[key])
            per_block[r["block"]] = max(per_block.get(r["block"], 0.0), d)
    return {"max_abs_dv": per_block}


def _ints(text: str | None) -> list[int] | None:
    return [int(t) for t in text.split(",") if t.strip()] if text else None


def _parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="python -m opendss2gtopt.bench_eulv",
        description=__doc__.split("\n\n", 1)[0] if __doc__ else None,
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    def common(p: argparse.ArgumentParser) -> None:
        p.add_argument("-i", "--input", type=Path, required=True, help="CSV feeder dir")
        p.add_argument(
            "--minutes", default=None, help="comma list (default 1,566,1440)"
        )
        p.add_argument("--block-minutes", type=int, default=None, help="window length")

    bp = sub.add_parser("build", help="write the gtopt case")
    common(bp)
    bp.add_argument("-o", "--output-dir", type=Path, required=True)
    bp.add_argument("--name", default="eulv")
    bp.add_argument("--phase-model", choices=PHASE_MODELS, default="per-phase")
    bp.add_argument("--impedance", choices=IMPEDANCES, default="self")
    bp.add_argument("--no-ac-check", action="store_true")
    rp = sub.add_parser("reference", help="OpenDSS reference voltages (CSV)")
    common(rp)
    rp.add_argument("-o", "--output", type=Path, required=True)
    cp = sub.add_parser("compare", help="gtopt (or a 2nd reference) vs reference")
    cp.add_argument("--reference", type=Path, required=True)
    cp.add_argument("--case", type=Path, help="gtopt case JSON")
    cp.add_argument("--out", type=Path, help="gtopt output dir")
    cp.add_argument("--other", type=Path, help="another reference CSV")
    cp.add_argument("--json", type=Path, help="write the summary here")
    return ap


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    args = _parser().parse_args(argv)
    try:
        if args.cmd == "compare":
            ref = read_rows(args.reference)
            if args.other:
                summary = compare_references(ref, read_rows(args.other))
            elif args.case and args.out:
                planning = json.loads(args.case.read_text(encoding="utf-8"))
                summary = compare(planning, args.out, ref)
            else:
                print(
                    "error: compare needs --other or --case and --out", file=sys.stderr
                )
                return 2
            text = json.dumps(summary, indent=1)
            if args.json:
                args.json.write_text(text + "\n", encoding="utf-8")
            print(text)
            return 0
        feeder = read_csv_feeder(args.input)
        blocks = windows(_ints(args.minutes), args.block_minutes)
        if args.cmd == "reference":
            write_rows(args.output, reference(feeder, blocks), REF_FIELDS)
            return 0
        planning = build_case(
            feeder,
            name=args.name,
            phase_model=args.phase_model,
            impedance=args.impedance,
            blocks=blocks,
            ac_check=not args.no_ac_check,
        )
    except (FileNotFoundError, ValueError, RuntimeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    args.output_dir.mkdir(parents=True, exist_ok=True)
    out = args.output_dir / f"{args.name}.json"
    write_planning(planning, out)
    logger.info("wrote %s", out)
    return 0


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
