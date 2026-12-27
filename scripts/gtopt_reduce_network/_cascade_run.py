# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Thin orchestration wrapper: reduce → run gtopt on the reduced case →
project results back to the nodal grid.

Pure subprocess driver — no LP smarts.  For SDDP cascades prefer the
in-solver path: point ``cascade_options.level_array[i].system_file`` at a
reduced JSON written by ``gtopt-net reduce`` (see docs/methods/cascade.md,
"Reduced networks per level"), so cuts transfer between levels.
"""

from __future__ import annotations

import logging
import subprocess
from pathlib import Path

from gtopt_shared.gtopt_binary import find_gtopt_binary, not_found_hint

logger = logging.getLogger(__name__)


def cascade_run(
    case_path: str | Path,
    *,
    target_buses: int,
    output_dir: str | Path,
    gtopt_bin: str | Path | None = None,
    distance: str = "reactance-shortest-path",
    extra_gtopt_args: list[str] | None = None,
    skip_full: bool = True,
    loop_shift_iterations: int = 0,
    loop_shift_damping: float = 1.0,
) -> dict[str, Path]:
    """Run the reduce → solve → project pipeline.

    With ``loop_shift_iterations`` N > 0, after the reduced run the loop
    shifts are calibrated against the full network and the reduced case
    re-solved, N times (``_loop_shifts``; the schedule goes under the
    reduced case's input directory, resolved from ``output_dir``).

    Returns a dict with ``reduced_case``, ``reduced_dir``, ``projected_dir``,
    and (optionally) ``full_dir`` paths.
    """
    if loop_shift_iterations < 0:
        raise ValueError(
            f"loop_shift_iterations must be >= 0, got {loop_shift_iterations}"
        )
    from gtopt_reduce_network._busmap import (
        save_aggregator,
        save_busmap,
        save_linemap,
        save_reducer_config,
    )
    from gtopt_reduce_network._io import load_case, save_case
    from gtopt_reduce_network._line_conversion import save_line_conversion
    from gtopt_reduce_network._project_dispatch import project_results
    from gtopt_reduce_network._reduce import ReduceConfig, reduce_case

    out = Path(output_dir)
    out.mkdir(parents=True, exist_ok=True)
    reduced_path = out / "reduced.json"
    busmap_path = out / "busmap.csv"
    linemap_path = out / "linemap.csv"
    aggregator_path = out / "aggregator_table.csv"
    reducer_config_path = out / "reducer_config.json"

    case = load_case(case_path)
    cfg = ReduceConfig(target_buses=target_buses, distance=distance)
    result = reduce_case(case, cfg)
    save_case(result.case, reduced_path)
    save_busmap(result.busmap, busmap_path)
    save_linemap(result.linemap, linemap_path)
    save_line_conversion(result.line_conversion, out / "line_conversion.csv")
    save_aggregator(result.aggregator, aggregator_path)
    save_reducer_config(cfg.as_dict(), reducer_config_path)

    bin_path = _resolve_gtopt_bin(gtopt_bin)
    reduced_outdir = out / "reduced_out"
    reduced_outdir.mkdir(parents=True, exist_ok=True)
    cmd = [str(bin_path), str(reduced_path), "--output-directory", str(reduced_outdir)]
    if extra_gtopt_args:
        cmd.extend(extra_gtopt_args)
    logger.info("running gtopt on reduced case: %s", " ".join(cmd))
    subprocess.run(cmd, check=True)  # noqa: S603 - argument list, no shell

    if loop_shift_iterations:
        from gtopt_reduce_network._loop_shifts import (  # noqa: PLC0415
            apply_loop_shifts,
            calibrate_loop_shifts,
        )

        busmap = {r.original_bus_uid: r.cluster_bus_uid for r in result.busmap}
        for it in range(loop_shift_iterations):
            shifts = calibrate_loop_shifts(
                case,
                result.case,
                busmap,
                reduced_outdir,
                damping=loop_shift_damping,
                case_dir=out,
            )
            apply_loop_shifts(result.case, shifts, out)
            save_case(result.case, reduced_path)
            logger.info(
                "loop shifts %d/%d: DC corridor error RMS %.3f -> %.3f MW",
                it + 1,
                loop_shift_iterations,
                shifts.rms_before_mw,
                shifts.rms_after_mw,
            )
            subprocess.run(cmd, check=True)  # noqa: S603 - argument list, no shell

    projected_outdir = out / "projected_out"
    project_results(
        reduced_outdir,
        busmap=result.busmap,
        line_conversion=result.line_conversion,
        aggregator=result.aggregator,
        output_dir=projected_outdir,
    )

    paths = {
        "reduced_case": reduced_path,
        "reduced_dir": reduced_outdir,
        "projected_dir": projected_outdir,
    }

    if not skip_full:
        full_outdir = out / "full_out"
        full_outdir.mkdir(parents=True, exist_ok=True)
        full_cmd = [
            str(bin_path),
            str(case_path),
            "--output-directory",
            str(full_outdir),
        ]
        if extra_gtopt_args:
            full_cmd.extend(extra_gtopt_args)
        logger.info("running gtopt on full case: %s", " ".join(full_cmd))
        subprocess.run(full_cmd, check=True)  # noqa: S603 - argument list, no shell
        paths["full_dir"] = full_outdir

    return paths


def _resolve_gtopt_bin(explicit: str | Path | None) -> Path:
    """An existing ``--gtopt-bin``, else this install's gtopt.

    Never a bare ``PATH`` search and never code imported from the
    checkout's ``tools/``.
    """
    if explicit:
        p = Path(explicit)
        if p.exists():
            return p
    found = find_gtopt_binary()
    if found:
        return Path(found)
    raise FileNotFoundError(
        "gtopt binary not found; pass --gtopt-bin or " + not_found_hint()
    )
