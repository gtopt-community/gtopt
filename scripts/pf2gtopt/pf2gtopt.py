# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""High-level entry points of ``pf2gtopt`` (the façade used by the CLI).

* :func:`resolve_dgs_file` -- the ``.dgs`` to convert (file or directory).
* :func:`validate_pf_case` -- parse and run light checks.
* :func:`convert_pf_case` -- full conversion: planning JSON, dynamic
  side-car and mapping reports.
* :func:`display_pf_info` -- ``--info`` summary.
"""

from __future__ import annotations

import csv
import io
import json
import logging
from collections import Counter
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import write_text_atomic
from gtopt_shared.json_planning import write_planning
from gtopt_shared.sanity_report import run_sanity_report
from gtopt_shared.source_versions import apply_source_version

from .dgs_reader import SOURCE_FORMAT, DgsFile, read_dgs
from .dynamics import (
    IBR_DSL_FORMAT,
    DynamicResult,
    build_dynamics,
    read_machine_data,
    restrict_to_generators,
    unmodeled_share,
)
from .graphics import build_diagram, write_diagram
from .gtopt_writer import (
    WriterOptions,
    apply_machine_hs,
    build_planning,
    resolve_line_kv,
)
from .network import ConvertOptions, Network, extract_network, read_line_data
from .oltc import OltcResult, adjust_taps, describe
from .report import write_reports
from .repairs import RepairOptions, RepairResult, repair_network
from .loads import add_load_models
from .stab_network import StabNetwork, build_stab_network

logger = logging.getLogger(__name__)

_COMPRESS_EXT = (".xz", ".gz", ".zst", ".lz4", ".bz2")


def _repair_rows(
    stab_net: StabNetwork | None, dyn: DynamicResult | None
) -> list[dict[str, Any]] | None:
    """Rows of the repairs CSV: network repairs, then suspect units."""
    rows: list[dict[str, Any]] = []
    if stab_net is not None:
        rows += stab_net.repairs
    if dyn is not None:
        rows += dyn.suspect_units
    if stab_net is None and not rows:
        return None
    return rows


def _is_dgs(path: Path) -> bool:
    name = path.name.lower()
    return path.is_file() and (
        name.endswith(".dgs") or any(name.endswith(".dgs" + e) for e in _COMPRESS_EXT)
    )


def dgs_stem(path: Path) -> str:
    """Case name of a DGS file: ``case.dgs`` / ``case.dgs.xz`` -> ``case``."""
    name = path.name
    for ext in _COMPRESS_EXT:
        if name.lower().endswith(ext):
            name = name[: -len(ext)]
            break
    return name[:-4] if name.lower().endswith(".dgs") else Path(name).stem


def resolve_dgs_file(input_path: Path, selector: str | None = None) -> Path:
    """The DGS file to convert: ``input_path`` itself or one in a directory.

    Raises:
        FileNotFoundError: missing path or a directory without ``.dgs``.
        ValueError: ``selector`` matches no file or several.
    """
    if not input_path.exists():
        raise FileNotFoundError(f"input path does not exist: {input_path}")
    if input_path.is_file():
        return input_path
    files = sorted(
        (p for p in input_path.iterdir() if _is_dgs(p)), key=lambda p: p.name.lower()
    )
    if not files:
        raise FileNotFoundError(f"no .dgs files found in directory: {input_path}")
    if selector is not None:
        matches = [p for p in files if selector.lower() in p.name.lower()]
        if len(matches) != 1:
            names = ", ".join(p.name for p in (matches or files))
            what = "matched no file" if not matches else "is ambiguous"
            raise ValueError(f"--dgs '{selector}' {what} ({names})")
        return matches[0]
    if len(files) > 1:
        logger.warning(
            "%d .dgs files in %s; converting '%s' (use --dgs to pick another)",
            len(files),
            input_path,
            files[0].name,
        )
    return files[0]


def _opt_float(options: dict[str, Any], key: str, default: float) -> float:
    value = options.get(key)
    return default if value is None else float(value)


def convert_options(options: dict[str, Any]) -> ConvertOptions:
    """Static-extraction options from the CLI option dict."""
    return ConvertOptions(
        keep_dead_islands=bool(options.get("keep_dead_islands", False)),
        vector_group_shift=bool(options.get("vector_group_shift", False)),
        frequency_hz=options.get("frequency"),
        missing_impedance=options.get("missing_impedance") or "skip",
        line_data=(
            read_line_data(Path(options["line_data"]))
            if options.get("line_data")
            else {}
        ),
        reference_units=tuple(options.get("reference_units") or ()),
    )


def _load(options: dict[str, Any]) -> tuple[Path, DgsFile, Network]:
    raw = options.get("input")
    if raw is None:
        raise ValueError("'input' option is required")
    dgs_file = resolve_dgs_file(Path(raw), options.get("dgs"))
    dgs = read_dgs(dgs_file)
    apply_source_version(
        SOURCE_FORMAT, dgs.version, options.get("source_version"), log=logger
    )
    net = extract_network(
        dgs,
        convert_options(options),
        xnet_pmax=float(options.get("xnet_pmax") or 99999.0),
    )
    return dgs_file, dgs, net


def validate_pf_case(options: dict[str, Any]) -> bool:
    """Parse a DGS case and check that it has an energised network."""
    try:
        dgs_file, _dgs, net = _load(options)
    except (FileNotFoundError, ValueError) as exc:
        logger.error("validate failed: %s", exc)
        return False
    if not net.buses or not net.units:
        logger.error("validate failed: %s has no energised buses with units", dgs_file)
        return False
    logger.info(
        "validation OK: %s (%d buses, %d lines, %d units, %d loads)",
        dgs_file,
        len(net.buses),
        len(net.branches),
        len(net.units),
        len(net.loads),
    )
    return True


def writer_options(options: dict[str, Any], name: str) -> WriterOptions:
    """Planning-writer options from the CLI option dict."""
    return WriterOptions(
        name=name,
        gcost=float(options.get("gcost", 10.0)),
        xnet_cost=options.get("xnet_cost"),
        demand_fail_cost=options.get("demand_fail_cost"),
        scale_objective=float(options.get("scale_objective", 1000.0)),
        single_bus=bool(options.get("single_bus", False)),
        dispatch=options.get("dispatch") or "opf",
        line_losses_mode=options.get("line_losses_mode"),
        ac_check=options.get("ac_check"),
        ac_q_limits=options.get("ac_q_limits"),
        pq_fixed_q=bool(options.get("pq_fixed_q", True)),
        rating_pf=_opt_float(options, "rating_pf", 1.0),
        declare_impedance_units=bool(options.get("declare_impedance_units", False)),
    )


def _moved_branches(net: Network, result: OltcResult) -> list[tuple[Any, Any]]:
    """(move, branch) of every moved tap (one OLTC per branch name)."""
    by_name = {br.name: br for br in net.branches if br.oltc is not None}
    return [(mv, by_name[mv.branch]) for mv in result.moved]


def _log_oltc(result: OltcResult) -> None:
    moved = result.moved
    logger.info(
        "oltc: %d automatic tap changers, %d moved in %d rounds (max %d steps); %s",
        len(result.moves),
        len(moved),
        result.rounds,
        max((abs(m.steps) for m in moved), default=0),
        ", ".join(
            f"{k} {v}"
            for k, v in sorted(Counter(m.status for m in result.moves).items())
        )
        or "none",
    )


def _write_oltc(path: Path, result: OltcResult) -> Path:
    """``pf2gtopt_oltc.csv``: one row per automatic tap changer."""
    fields = (
        "branch",
        "controlled_bus",
        "v_low",
        "v_up",
        "v_before",
        "v_after",
        "pos_before",
        "pos_after",
        "steps",
        "status",
    )
    buf = io.StringIO()
    writer = csv.writer(buf, lineterminator="\n")
    writer.writerow(fields)
    for m in result.moves:
        writer.writerow(
            (
                m.branch,
                m.bus,
                m.v_low,
                m.v_up,
                round(m.v_before, 6),
                round(m.v_after, 6),
                m.pos_before,
                m.pos_after,
                m.steps,
                m.status,
            )
        )
    write_text_atomic(path, buf.getvalue())
    return path


def convert_pf_case(options: dict[str, Any]) -> dict[str, Path]:
    """Convert a DGS export to a gtopt case directory.

    Writes ``<out>/<name>.json`` (planning), ``<out>/<name>.dyn.json``
    (unless ``no_dynamics``), ``<out>/<name>.diagram.json`` (when the
    export has diagram pages, unless ``no_diagram``) and the
    ``pf2gtopt_*`` reports.  Returns
    the written paths.
    """
    dgs_file, dgs, net = _load(options)
    input_path = Path(options["input"])
    stem = dgs_stem(dgs_file)
    out_dir = options.get("output_dir")
    out_dir = (
        Path(out_dir)
        if out_dir
        else (
            (input_path.parent if input_path.is_file() else input_path)
            / f"gtopt_{stem}"
        )
    )
    name = options.get("name") or stem
    stab_wanted = not options.get("no_dynamics") and not options.get("single_bus")
    if not options.get("single_bus"):
        # before the repairs: their z floor reads the line kV
        resolve_line_kv(net)
    repaired = (
        repair_network(
            net,
            RepairOptions(
                island=options.get("stab_island") or "main",
                z_min=_opt_float(options, "stab_z_min", 1e-4),
                z_min_tap=_opt_float(options, "stab_z_min_tap", 1e-3),
            ),
        )
        if stab_wanted
        else RepairResult()
    )
    for what, count in sorted(repaired.counts.items()):
        logger.info("network repair (planning and stability case): %d %s", count, what)
    wopt = writer_options(options, name)
    wopt.repair_notes = repaired.descriptions()
    planning, maps = build_planning(net, wopt)
    oltc: OltcResult | None = None
    if options.get("oltc_adjust") and not options.get("single_bus"):
        probe = build_stab_network(net, maps, name)
        oltc = adjust_taps(net, probe.case, maps.bus)
        _log_oltc(oltc)
        if oltc.moved:
            for mv, br in _moved_branches(net, oltc):
                note = describe(mv)
                old_note = wopt.repair_notes.get(id(br))
                wopt.repair_notes[id(br)] = f"{old_note} | {note}" if old_note else note
            planning, maps = build_planning(net, wopt)
    planning_path = out_dir / f"{name}.json"
    paths: dict[str, Path] = {"planning": planning_path}

    dyn = None
    stab_net: StabNetwork | None = None
    if not options.get("no_dynamics"):
        network_file = ""
        if stab_wanted:
            stab_net = build_stab_network(net, maps, name, repairs=repaired.records())
            net_path = out_dir / f"{name}.net.json"
            write_text_atomic(
                net_path,
                json.dumps(stab_net.case, indent=2, ensure_ascii=False) + "\n",
            )
            paths["network"] = net_path
            network_file = net_path.name
        machine_data = None
        if options.get("machine_data"):
            machine_data = read_machine_data(
                Path(options["machine_data"]),
                options.get("machine_data_mode") or "fill",
            )
        dyn = build_dynamics(
            dgs,
            net,
            maps,
            planning_file=planning_path.name,
            network_file=network_file,
            source_file=dgs_file.name,
            limit_order=options.get("dsl_limit_order"),
            machine_data=machine_data,
            unmodeled_generator=options.get("unmodeled_generator") or "constant_power",
            fix_suspect_units=bool(options.get("fix_suspect_units", False)),
        )
        if stab_net is not None:
            restrict_to_generators(dyn, stab_net.generators)
            if (options.get("load_models") or "dgs") == "dgs":
                loads = add_load_models(
                    dyn.sidecar,
                    dgs,
                    net,
                    stab_net.case.get("demand_array", []),
                )
                logger.info("load models: %s", loads.as_dict())
                if loads.by_kind.get("typical"):
                    logger.warning(
                        "%d demands (%.1f MW) without TypLod: typical ZIP "
                        "(P constant current, Q constant impedance), flagged",
                        loads.by_kind["typical"],
                        loads.mw_by_kind.get("typical", 0.0),
                    )
            if stab_net.repairs:
                dyn.sidecar["network_repair_array"] = stab_net.repairs
            dyn.unmodeled = unmodeled_share(
                stab_net.case,
                dyn.sidecar,
                options.get("unmodeled_generator") or "constant_power",
            )
            if dyn.unmodeled.warning():
                logger.warning("%s", dyn.unmodeled.warning())
        for row in dyn.suspect_units:
            logger.warning("%s: %s", row["name"], row["detail"])
        dyn_path = out_dir / f"{name}.dyn.json"
        write_text_atomic(
            dyn_path, json.dumps(dyn.sidecar, indent=2, ensure_ascii=False) + "\n"
        )
        paths["dynamics"] = dyn_path
        if dyn.ibr_dsl:
            ibr_path = out_dir / f"{name}.ibr_dsl.json"
            write_text_atomic(
                ibr_path,
                json.dumps(
                    {
                        "format": IBR_DSL_FORMAT,
                        "source_file": dgs_file.name,
                        "ibr_dsl_array": dyn.ibr_dsl,
                    },
                    indent=1,
                    ensure_ascii=False,
                )
                + "\n",
            )
            paths["ibr_dsl"] = ibr_path
            logger.info(
                "%d REGC_A / REEC_B DSL parameter sets of %d units -> %s "
                "(pf2gtopt.controllers --ibr uses them)",
                len(dyn.ibr_dsl),
                len({e["generator"] for e in dyn.ibr_dsl}),
                ibr_path.name,
            )

    # the planning carries the machine H/S the dynamics resolved (the
    # unit's source of truth; an InertiaProvision inherits them)
    if dyn is not None:
        stamped = apply_machine_hs(planning, dyn.machine_hs)
        if stamped:
            logger.info(
                "%d generator(s) carry inertia_constant/rated_power "
                "(from the dynamic data)",
                stamped,
            )
    write_planning(
        planning, planning_path, credential=bool(options.get("credential", False))
    )
    if oltc is not None:
        paths["oltc"] = _write_oltc(out_dir / "pf2gtopt_oltc.csv", oltc)
    if not options.get("no_diagram") and dgs.objects("IntGrfnet"):
        diagram = build_diagram(
            dgs,
            net,
            maps,
            source_file=dgs_file.name,
            planning_file=planning_path.name,
        )
        paths.update(write_diagram(out_dir, name, diagram))
    paths.update(
        write_reports(
            out_dir,
            dgs,
            net,
            maps,
            dyn,
            case_name=name,
            source=str(dgs_file),
            repairs=_repair_rows(stab_net, dyn),
        )
    )
    skipped = Counter(s.reason for s in net.skipped)
    logger.info(
        "converted %s (DGS %s) -> %s; %d skipped elements (%s)",
        dgs_file,
        dgs.version or "?",
        planning_path,
        len(net.skipped),
        ", ".join(f"{r}: {n}" for r, n in skipped.most_common(4)) or "none",
    )
    run_sanity_report(planning_path, json_path=options.get("sanity_report"), log=logger)
    return paths


def display_pf_info(options: dict[str, Any]) -> None:
    """Print a summary of the DGS case (no files written)."""
    dgs_file, dgs, net = _load(options)
    counts = dgs.counts()
    print(f"PowerFactory DGS case: {dgs_file}")
    print(
        f"  DGS version     : {dgs.version or '?'} ({dgs.encoding}); PowerFactory "
        f"{dgs.banner.get('PowerFactory', '?')}"
    )
    if dgs.banner.get("Project"):
        print(f"  project         : {dgs.banner['Project']}")
    print(f"  classes         : {len(counts)} ({sum(counts.values())} objects)")
    for cls in (
        "ElmTerm",
        "ElmCoup",
        "ElmLne",
        "ElmTr2",
        "ElmTr3",
        "ElmSym",
        "ElmGenstat",
        "ElmPvsys",
        "ElmXnet",
        "ElmLod",
        "ElmShnt",
        "ElmDsl",
    ):
        if counts.get(cls):
            print(f"  {cls:<15} : {counts[cls]}")
    print(
        f"  network         : {len(net.buses)} buses, {len(net.branches)} lines, "
        f"{len(net.units)} units, {len(net.loads)} loads"
    )
    print(
        f"  load            : {sum(ld.p for ld in net.loads):,.1f} MW; dispatch "
        f"{sum(u.p0 for u in net.units):,.1f} MW"
    )
    print(f"  skipped         : {len(net.skipped)} elements")
