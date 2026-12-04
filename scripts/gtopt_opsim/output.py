# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Run outputs: Parquet logs, ``summary.json`` and ``report.md``.

Files in the output directory:

* ``system.parquet`` -- one row per logged step (frequency, ACE, AGC,
  demand, generation, renewables, cost rate, ramp shortfall, ...);
* ``units.parquet``  -- one row per (step, unit) (``options.log_units``);
* ``engine.parquet`` -- one row per engine call (latency, deadline,
  miss, fallback, mean price);
* ``lines.parquet``  -- one row per (step, line) with ``network.check``;
* ``events.parquet`` -- the applied scenario events;
* ``telemetry.parquet`` -- failed reads / set points of a protocol
  transport (``scada.transport``), when there were any;
* ``summary.json``   -- the metrics (:mod:`gtopt_opsim.metrics`);
* ``report.md``      -- the human-readable summary.
"""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_opsim.simulator import SimResult

TABLES = ("system", "units", "engine", "lines", "events", "telemetry")


def write_parquet(result: SimResult, out_dir: Path) -> list[Path]:
    """Write the non-empty logs as zstd Parquet files."""
    out_dir.mkdir(parents=True, exist_ok=True)
    written = []
    for name in TABLES:
        rows = getattr(result.logs, name)
        if not rows:
            continue
        path = out_dir / f"{name}.parquet"
        pq.write_table(pa.Table.from_pylist(rows), path, compression="zstd")
        written.append(path)
    return written


def _clean(obj: Any) -> Any:
    """NaN / inf -> None so the JSON stays standard."""
    if isinstance(obj, float) and not math.isfinite(obj):
        return None
    if isinstance(obj, dict):
        return {k: _clean(v) for k, v in obj.items()}
    if isinstance(obj, list):
        return [_clean(v) for v in obj]
    return obj


def _fmt(value: Any, digits: int = 2) -> str:
    if value is None or (isinstance(value, float) and not math.isfinite(value)):
        return "n/a"
    if isinstance(value, bool):
        return "yes" if value else "no"
    if isinstance(value, float):
        return f"{value:,.{digits}f}"
    return str(value)


def report_markdown(
    metrics: dict[str, Any], title: str = "Operation simulation"
) -> str:
    """The summary report as Markdown."""
    m = metrics
    nerc, fr, eng = m["nerc"], m["frequency"], m["engine"]
    lines = [
        f"# {title}",
        "",
        f"{m['steps']} steps, {_fmt(m['duration_s'] / 60.0, 1)} min simulated; "
        f"B = {_fmt(m['bias_mw_per_0p1hz'])} MW/0.1 Hz.",
        "",
        "| Metric | Value |",
        "|---|---|",
        f"| Production cost [$] | {_fmt(m['cost']['total'])} |",
        f"| Shed load [MWh] | {_fmt(m['cost']['shed_mwh'], 3)} |",
        f"| Renewable / curtailed [MWh] | {_fmt(m['energy_mwh']['renewable'])} / "
        f"{_fmt(m['energy_mwh']['curtailed'])} |",
        f"| Frequency min / max [Hz] | {_fmt(fr['min_hz'], 3)} / {_fmt(fr['max_hz'], 3)} |",
        f"| RMS frequency deviation [mHz] | {_fmt(fr['rms_df_hz'] * 1000.0, 1)} |",
        f"| ACE RMS / max [MW] | {_fmt(m['ace']['rms_mw'])} / "
        f"{_fmt(m['ace']['max_abs_mw'])} |",
        f"| CPS1 [%] | {_fmt(nerc['cps1_pct'], 1)} |",
        f"| CPS2-like [%] (L10 = {_fmt(nerc['l10_mw'])} MW) | "
        f"{_fmt(nerc['cps2_pct'], 1)} |",
        f"| BAAL exceedance minutes (longest) | {nerc['baal_exceed_minutes']} "
        f"({nerc['baal_longest_minutes']}) |",
        f"| Ramp shortfall [MWh] | {_fmt(m['ramp']['shortfall_mwh'], 3)} |",
        f"| Regulation max up / down [MW] | "
        f"{_fmt(m['reserves']['regulation_max_up_mw'])} / "
        f"{_fmt(m['reserves']['regulation_max_down_mw'])} |",
        f"| Regulation saturated [% of steps] | "
        f"{_fmt(m['reserves']['regulation_saturated_pct'], 1)} |",
        f"| Engine fallbacks | {eng['fallbacks']} |",
    ]
    for kind in ("dispatch", "regulate"):
        if kind in eng:
            e = eng[kind]
            lines.append(
                f"| Engine {kind}: calls / missed / wall p95 [s] / deadline [s] | "
                f"{e['calls']} / {e['missed']} / {_fmt(e['wall_p95_s'], 3)} / "
                f"{_fmt(e['deadline_s'], 1)} |"
            )
    if "telemetry" in m:
        tm = m["telemetry"]
        lines.append(
            f"| Telemetry ({tm['transport']}): reads failed / set points "
            f"rejected / failed / reconnects | {tm['failed_reads']} of "
            f"{tm['reads']} / {tm['rejected_writes']} / {tm['failed_writes']} of "
            f"{tm['writes']} / {tm['reconnects']} |"
        )
    if "network" in m:
        lines.append(
            f"| Network overload [MWh] (steps; islanded) | "
            f"{_fmt(m['network']['overload_mwh'], 3)} "
            f"({m['network']['overload_steps']}; {m['network']['islanded_steps']}) |"
        )
    if m["disturbances"]:
        lines += [
            "",
            "## Disturbances",
            "",
            "| Time [s] | Unit | Nadir [mHz] | Recovery [s] | <= 15 min |",
            "|---|---|---|---|---|",
        ]
        for d in m["disturbances"]:
            lines.append(
                f"| {_fmt(d['time_s'], 0)} | {d['unit']} | "
                f"{_fmt(d['nadir_df_hz'] * 1000.0, 1)} | {_fmt(d['recovery_s'], 0)} | "
                f"{_fmt(d['recovered_in_15min'])} |"
            )
    return "\n".join(lines) + "\n"


def write_outputs(
    result: SimResult, metrics: dict[str, Any], out_dir: str | Path
) -> list[Path]:
    """Parquet logs + ``summary.json`` + ``report.md``."""
    out = Path(out_dir)
    written = write_parquet(result, out)
    summary = out / "summary.json"
    summary.write_text(json.dumps(_clean(metrics), indent=2) + "\n", encoding="utf-8")
    report = out / "report.md"
    report.write_text(report_markdown(metrics), encoding="utf-8")
    return [*written, summary, report]
