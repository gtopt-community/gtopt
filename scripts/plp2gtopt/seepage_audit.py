# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Audit of reservoir seepage (filtration) lines.

The seepage row of gtopt (and of PLP's ``plpfilemb.dat`` model) is

    q_filt = constant_k + slope_k · efin,     q_filt ∈ [qmin, qmax]

with the segment ``k`` selected at the start-of-stage volume.  The flow
bounds therefore restrict the volume: with ``slope > 0``

    (qmin − constant)/slope  ≤  efin  ≤  (qmax − constant)/slope

so a negative constant hides a floor above ``emin`` and a finite
``qmax`` a ceiling below ``emax``.  This module mirrors the C++ check
(``include/gtopt/reservoir_seepage_check.hpp``) in Python so the PLP
sources (``plpfilemb.dat`` + ``plpcnfce*.dat``), the CEN monthly history
and gtopt planning JSON files can be audited without building an LP.

Usage::

    python -m plp2gtopt.seepage_audit <plp_dir | case.json> ...
    python -m plp2gtopt.seepage_audit --filemb plpfilemb.dat \\
        --history ~/data/fuentes/cen/plp_hist
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable, Sequence

from .compressed_open import compressed_open, find_compressed_path
from .filemb_parser import FilembParser

DEFAULT_TOLERANCE = 1e-3
INF = math.inf

ISSUES = (
    "hidden_vmin",
    "hidden_vmax",
    "infeasible",
    "negative_slope",
    "non_monotone",
    "uncovered",
    "discontinuous",
)


@dataclass(frozen=True)
class Segment:
    """One piece of a seepage curve: ``q = constant + slope · V``."""

    volume: float
    slope: float
    constant: float


@dataclass(frozen=True)
class Finding:  # pylint: disable=too-many-instance-attributes
    """One finding of the seepage-line audit."""

    reservoir: str
    issue: str
    segment: int | None
    value: float
    limit: float
    slope: float = 0.0
    constant: float = 0.0
    stages: int = 1

    @property
    def is_error(self) -> bool:
        """``infeasible`` is an input error; the rest are warnings."""
        return self.issue == "infeasible"

    def describe(self) -> str:
        """Human-readable text with units."""
        where = "line" if self.segment is None else f"segment {self.segment}"
        line = f"q = {self.constant:.6g} + {self.slope:.6g}·V"
        text = {
            "hidden_vmin": f"{where} {line}: hidden floor efin ≥ {self.value:.6g}"
            f" hm³ while active (emin = {self.limit:.6g} hm³)",
            "hidden_vmax": f"{where} {line}: hidden ceiling efin ≤ "
            f"{self.value:.6g} hm³ while active (emax = {self.limit:.6g} hm³)",
            "infeasible": f"{where} {line}: no feasible volume (implied band "
            f"[{self.value:.6g}, {self.limit:.6g}] hm³ outside [emin, emax])",
            "negative_slope": f"{where} {line}: negative slope "
            f"{self.value:.6g} m³/s per hm³",
            "non_monotone": f"{where}: break-point {self.value:.6g} hm³ not "
            f"above the previous {self.limit:.6g} hm³",
            "uncovered": f"first break-point {self.value:.6g} hm³ above emin "
            f"= {self.limit:.6g} hm³",
            "discontinuous": f"{where}: jump of {self.value:.6g} m³/s at "
            f"{self.limit:.6g} hm³",
        }[self.issue]
        if self.stages > 1:
            text += f" [{self.stages} stages]"
        return f"{self.reservoir}: {text}"


# ── Pure checks (mirror reservoir_seepage_check.cpp) ─────────────────────


def implied_band(
    slope: float, constant: float, qmin: float = 0.0, qmax: float = INF
) -> tuple[float, float]:
    """Volume band ``(vmin, vmax)`` the row leaves to ``efin``.

    A zero slope gives ``(-inf, inf)`` when ``constant`` is within the
    flow bounds and an empty band ``(inf, -inf)`` otherwise.
    """
    if slope == 0.0:
        return (-INF, INF) if qmin <= constant <= qmax else (INF, -INF)
    a = (qmin - constant) / slope
    b = (qmax - constant) / slope
    return (a, b) if slope > 0.0 else (b, a)


def check_line(  # pylint: disable=too-many-arguments
    reservoir: str,
    slope: float,
    constant: float,
    *,
    qmin: float = 0.0,
    qmax: float = INF,
    emin: float = 0.0,
    emax: float = INF,
    tol: float = DEFAULT_TOLERANCE,
    segment: int | None = None,
    check_slope: bool = True,
) -> list[Finding]:
    """Band (and optionally slope) checks of one line."""

    def make(issue: str, value: float, limit: float) -> Finding:
        return Finding(reservoir, issue, segment, value, limit, slope, constant)

    out: list[Finding] = []
    if check_slope and slope < 0.0:
        out.append(make("negative_slope", slope, 0.0))
    vmin, vmax = implied_band(slope, constant, qmin, qmax)
    if vmin > vmax or vmin > emax + tol or vmax < emin - tol:
        out.append(make("infeasible", vmin, vmax))
        return out
    if vmin > emin + tol:
        out.append(make("hidden_vmin", vmin, emin))
    if vmax < emax - tol:
        out.append(make("hidden_vmax", vmax, emax))
    return out


def check_structure(
    reservoir: str, segments: Sequence[Segment], tol: float = DEFAULT_TOLERANCE
) -> list[Finding]:
    """Monotone break-points, continuity and non-negative slopes."""
    out: list[Finding] = []
    for k, seg in enumerate(segments):
        if seg.slope < 0.0:
            out.append(
                Finding(
                    reservoir,
                    "negative_slope",
                    k,
                    seg.slope,
                    0.0,
                    seg.slope,
                    seg.constant,
                )
            )
        if k == 0:
            continue
        prev = segments[k - 1]
        if seg.volume <= prev.volume:
            out.append(
                Finding(
                    reservoir,
                    "non_monotone",
                    k,
                    seg.volume,
                    prev.volume,
                    seg.slope,
                    seg.constant,
                )
            )
            continue
        jump = (seg.constant + seg.slope * seg.volume) - (
            prev.constant + prev.slope * seg.volume
        )
        if abs(jump) > tol:
            out.append(
                Finding(
                    reservoir,
                    "discontinuous",
                    k,
                    jump,
                    seg.volume,
                    seg.slope,
                    seg.constant,
                )
            )
    return out


def check_band(  # pylint: disable=too-many-arguments
    reservoir: str,
    segments: Sequence[Segment],
    *,
    qmin: float = 0.0,
    qmax: float = INF,
    emin: float = 0.0,
    emax: float = INF,
    tol: float = DEFAULT_TOLERANCE,
) -> list[Finding]:
    """Band checks of every segment selectable inside ``[emin, emax]``."""
    out: list[Finding] = []
    if not segments:
        return out
    first = segments[0]
    if first.volume > emin + tol:
        out.append(
            Finding(
                reservoir,
                "uncovered",
                0,
                first.volume,
                emin,
                first.slope,
                first.constant,
            )
        )
    for k, seg in enumerate(segments):
        sel_lo = -INF if k == 0 else seg.volume
        sel_hi = segments[k + 1].volume if k + 1 < len(segments) else INF
        if sel_lo > emax or sel_hi <= emin:
            continue
        out.extend(
            check_line(
                reservoir,
                seg.slope,
                seg.constant,
                qmin=qmin,
                qmax=qmax,
                emin=emin,
                emax=emax,
                tol=tol,
                segment=k,
                check_slope=False,
            )
        )
    return out


def select_segment(segments: Sequence[Segment], volume: float) -> int:
    """Index of the segment selected at *volume* (largest break ≤ V)."""
    active = 0
    for k, seg in enumerate(segments):
        if seg.volume <= volume:
            active = k
        else:
            break
    return active


def merge_findings(findings: Iterable[Finding]) -> list[Finding]:
    """Collapse per-stage repeats: one finding per (reservoir, issue,
    segment), keeping the first values and counting the stages."""
    merged: dict[tuple[str, str, int | None], Finding] = {}
    for f in findings:
        key = (f.reservoir, f.issue, f.segment)
        if key in merged:
            old = merged[key]
            merged[key] = Finding(
                old.reservoir,
                old.issue,
                old.segment,
                old.value,
                old.limit,
                old.slope,
                old.constant,
                old.stages + 1,
            )
        else:
            merged[key] = f
    return list(merged.values())


# ── PLP sources ──────────────────────────────────────────────────────────

_CENTRAL_RE = re.compile(r"^\s*\d+\s+'([^']+)'")


def read_plp_volumes(path: Path) -> dict[str, dict[str, float]]:
    """Reservoir volumes [hm³] from ``plpcnfce.dat`` / ``plpcnfce_embalses.dat``.

    Returns ``{name: {"vini", "vfin", "vmin", "vmax"}}`` for every central
    whose data row carries the 13 reservoir fields (``CosVar Rendi Barra
    Genera Vertim t<0 Afluen Inicial Final Minimo Maximo Escala EmbCFUE``).
    Volumes are ``value × Escala / 1e6``.
    """
    out: dict[str, dict[str, float]] = {}
    name: str | None = None
    with compressed_open(path) as fh:
        for raw in fh:
            if raw.lstrip().startswith("#"):
                continue
            m = _CENTRAL_RE.match(raw)
            if m:
                name = m.group(1).strip()
                continue
            parts = raw.split()
            if name is None or len(parts) != 13 or parts[-1] not in ("T", "F"):
                continue
            try:
                vals = [float(p) for p in parts[6:12]]
            except ValueError:
                continue
            scale = vals[5] / 1e6
            out[name] = {
                "vini": vals[1] * scale,
                "vfin": vals[2] * scale,
                "vmin": vals[3] * scale,
                "vmax": vals[4] * scale,
            }
            name = None
    return out


def read_filemb(path: Path) -> dict[str, list[Segment]]:
    """Seepage curves of ``plpfilemb.dat`` keyed by reservoir name."""
    parser = FilembParser(path)
    parser.parse()
    return {
        str(s["embalse"]): [
            Segment(float(g["volume"]), float(g["slope"]), float(g["constant"]))
            for g in s["segments"]
        ]
        for s in parser.seepages
    }


def _find_cnfce(directory: Path) -> Path | None:
    for stem in ("plpcnfce.dat", "plpcnfce_embalses.dat"):
        found = find_compressed_path(directory / stem)
        if found is not None:
            return found
    return None


def audit_curves(
    curves: dict[str, list[Segment]],
    volumes: dict[str, dict[str, float]],
    tol: float = DEFAULT_TOLERANCE,
) -> list[Finding]:
    """Structure + band audit of PLP curves against ``[vmin, vmax]``."""
    out: list[Finding] = []
    for name, segs in curves.items():
        vol = volumes.get(name, {})
        out.extend(check_structure(name, segs, tol))
        out.extend(
            check_band(
                name,
                segs,
                emin=vol.get("vmin", 0.0),
                emax=vol.get("vmax", INF),
                tol=tol,
            )
        )
    return out


def audit_plp_dir(directory: Path, tol: float = DEFAULT_TOLERANCE) -> list[Finding]:
    """Audit ``plpfilemb.dat`` of a PLP input directory."""
    filemb = find_compressed_path(directory / "plpfilemb.dat")
    if filemb is None:
        return []
    cnfce = _find_cnfce(directory)
    volumes = read_plp_volumes(cnfce) if cnfce is not None else {}
    return audit_curves(read_filemb(filemb), volumes, tol)


def history_exposure(
    curves: dict[str, list[Segment]],
    history_dirs: Iterable[Path],
) -> list[dict[str, Any]]:
    """For each monthly base, the segment selected at the initial volume
    and its implied floor (``−constant/slope`` when positive)."""
    rows: list[dict[str, Any]] = []
    for d in sorted(history_dirs):
        cnfce = _find_cnfce(d)
        if cnfce is None:
            continue
        volumes = read_plp_volumes(cnfce)
        for name, segs in curves.items():
            vol = volumes.get(name)
            if vol is None or not segs:
                continue
            k = select_segment(segs, vol["vini"])
            seg = segs[k]
            vmin, _ = implied_band(seg.slope, seg.constant)
            rows.append(
                {
                    "month": d.name,
                    "reservoir": name,
                    "vini": vol["vini"],
                    "vmin": vol["vmin"],
                    "segment": k,
                    "floor": vmin if math.isfinite(vmin) and vmin > 0.0 else None,
                }
            )
    return rows


# ── gtopt planning JSON ──────────────────────────────────────────────────


def _field_values(
    value: Any, base: Path, cls: str, uid: int, default: float
) -> list[float]:
    """Per-stage(-block) values of a scalar / array / file field."""
    if value is None:
        return [default]
    if isinstance(value, (int, float)):
        return [float(value)]
    if isinstance(value, list):
        flat: list[float] = []
        for v in value:
            flat.extend(_field_values(v, base, cls, uid, default))
        return flat or [default]
    import pandas as pd  # pylint: disable=import-outside-toplevel

    path = base / cls / f"{value}.parquet"
    if not path.exists():
        return [default]
    df = pd.read_parquet(path)
    if "uid" in df.columns and "value" in df.columns:
        return [float(v) for v in df.loc[df["uid"] == uid, "value"]] or [default]
    col = f"uid:{uid}"
    if col in df.columns:
        return [float(v) for v in df[col]]
    return [default]


def _by_ref(items: list[dict[str, Any]], ref: Any) -> dict[str, Any] | None:
    for it in items:
        if it.get("uid") == ref or it.get("name") == ref:
            return it
    return None


def audit_planning(json_path: Path, tol: float = DEFAULT_TOLERANCE) -> list[Finding]:
    """Audit the ``reservoir_seepage_array`` of a gtopt planning JSON.

    ``emin`` / ``emax`` / ``fmin`` / ``fmax`` may be scalars, arrays or
    Parquet schedules (resolved against ``options.input_directory`` or
    the JSON's directory); the band check uses the most permissive values
    (min ``emin``, max ``emax``, min ``fmin``, max ``fmax``).
    """
    with json_path.open(encoding="utf-8") as fh:
        planning = json.load(fh)
    system = planning.get("system", {})
    in_dir = planning.get("options", {}).get("input_directory") or "."
    base = (json_path.parent / in_dir).resolve()
    out: list[Finding] = []
    for seep in system.get("reservoir_seepage_array", []):
        rsv = _by_ref(system.get("reservoir_array", []), seep.get("reservoir"))
        ww = _by_ref(system.get("waterway_array", []), seep.get("waterway"))
        if rsv is None or ww is None:
            continue
        name = str(rsv.get("name", seep.get("name", "?")))
        emin = min(_field_values(rsv.get("emin"), base, "Reservoir", rsv["uid"], 0.0))
        emax = max(_field_values(rsv.get("emax"), base, "Reservoir", rsv["uid"], INF))
        qmin = min(_field_values(ww.get("fmin"), base, "Waterway", ww["uid"], 0.0))
        qmax = max(_field_values(ww.get("fmax"), base, "Waterway", ww["uid"], INF))
        segs = [
            Segment(
                float(s.get("volume", 0.0)),
                float(s.get("slope", 0.0)),
                float(s.get("constant", 0.0)),
            )
            for s in seep.get("segments", [])
        ]
        if segs:
            out.extend(check_structure(name, segs, tol))
            out.extend(
                check_band(
                    name, segs, qmin=qmin, qmax=qmax, emin=emin, emax=emax, tol=tol
                )
            )
            continue
        slopes = _field_values(
            seep.get("slope"), base, "ReservoirSeepage", seep["uid"], 0.0
        )
        consts = _field_values(
            seep.get("constant"), base, "ReservoirSeepage", seep["uid"], 0.0
        )
        per_stage: list[Finding] = []
        for i in range(max(len(slopes), len(consts))):
            per_stage.extend(
                check_line(
                    name,
                    slopes[min(i, len(slopes) - 1)],
                    consts[min(i, len(consts) - 1)],
                    qmin=qmin,
                    qmax=qmax,
                    emin=emin,
                    emax=emax,
                    tol=tol,
                )
            )
        out.extend(merge_findings(per_stage))
    return out


# ── CLI ──────────────────────────────────────────────────────────────────


def _print_findings(label: str, findings: list[Finding]) -> None:
    print(f"== {label}")
    if not findings:
        print("   (no findings)")
    for f in findings:
        print(f"   {'ERROR' if f.is_error else 'WARN '} {f.describe()}")


def main(argv: Sequence[str] | None = None) -> int:
    """CLI entry point; returns 1 when any input has an ``infeasible``
    finding, else 0."""
    ap = argparse.ArgumentParser(
        prog="python -m plp2gtopt.seepage_audit",
        description="Audit reservoir seepage lines for hidden vmin / vmax.",
    )
    ap.add_argument(
        "inputs",
        nargs="*",
        type=Path,
        help="PLP input directories (plpfilemb.dat + plpcnfce.dat) or gtopt "
        "planning JSON files",
    )
    ap.add_argument("--tolerance", type=float, default=DEFAULT_TOLERANCE)
    ap.add_argument(
        "--filemb",
        type=Path,
        help="plpfilemb.dat used with --history (history bases lack it)",
    )
    ap.add_argument(
        "--history",
        type=Path,
        help="directory of monthly bases (<YYYY-MM>/plpcnfce_embalses.dat)",
    )
    args = ap.parse_args(argv)

    any_error = False
    for path in args.inputs:
        if path.suffix == ".json":
            findings = audit_planning(path, args.tolerance)
        else:
            findings = audit_plp_dir(path, args.tolerance)
        any_error = any_error or any(f.is_error for f in findings)
        _print_findings(str(path), findings)

    if args.history is not None:
        if args.filemb is None:
            ap.error("--history needs --filemb")
        curves = read_filemb(args.filemb)
        rows = history_exposure(
            curves, (p for p in args.history.iterdir() if p.is_dir())
        )
        print(f"== history {args.history} (curves {args.filemb})")
        print("   month    reservoir   vini[hm3]  vmin[hm3] seg floor[hm3]")
        for r in rows:
            floor = "-" if r["floor"] is None else f"{r['floor']:.1f}"
            print(
                f"   {r['month']:<8} {r['reservoir']:<10} {r['vini']:10.1f} "
                f"{r['vmin']:10.1f} {r['segment']:3d} {floor:>10}"
            )
    return 1 if any_error else 0


if __name__ == "__main__":
    sys.exit(main())
