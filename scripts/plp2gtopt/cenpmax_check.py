# -*- coding: utf-8 -*-

"""Optional diagnostic of PLP's ``plpcenpmax.dat`` curves (``--cenpmax-check``).

PLP (CEN65) reads the curve in ``LeeCenPMax`` (``plp-leecenpmax.f:40-155``):
per central and reservoir, rows ``Volumen [hm3]  Pendiente [MW/hm3]
Coeficiente [MW]``, no stage index; the reader appends a copy of the last
row with border ``+inf`` (``:151``).  ``FPmaxvol`` (``plp-fpmaxvol.f:16-24``)
returns ``Coeficiente_i + Pendiente_i * V`` on ``Volumen_i <= V <
Volumen_{i+1}`` and 1000 MW (no cap) below the first row.  ``Rendim``
(``plp-rendim.f:89-112``) evaluates it at ``VolIni``, the stage-start
volume of the current forward pass (``plp-faseprim.f:529,800-806``;
stage 1 = the data ``VolEmbIni``, ``plp-progdin.f:252``), and caps the
turbine flow at ``min(FPmaxvol(VolIni), CenPMax) / CenRen``.

In PLP the curve recovers both the pmax and the efficiency so that the
pmax each plant sees is the one plpmance.dat defines; gtopt takes the
plpmance / base pmax directly, so the default conversion
(``--cenpmax-mode off``) does not use it.  This check
compares, per central and stage, (a) PLP's Pmax(V), (b) gtopt's
``pf(V) * qmax`` (plpcenre factor times ``PotMax / Rendi``) and (c) the
plpmance / base pmax, and lists where (a) is the binding minimum: where
the converted case differs from PLP.
"""

import logging
import math
from typing import Any, Dict, Iterable, List, Optional, Tuple


_logger = logging.getLogger(__name__)

#: A curve value is "binding" when it lies below ``min(pf(V)*qmax, pmax)``
#: by more than this many MW ...
BINDING_TOL_MW = 0.1
#: ... and by more than this fraction of that minimum.
BINDING_TOL_REL = 1e-3
#: Rows of the end-of-conversion summary listed per central.
_MAX_LISTED = 40


def eval_pf_envelope(segments: List[Dict[str, float]], volume: float) -> float:
    """Evaluate a production-factor curve the way gtopt's LP does.

    Mirrors C++ ``evaluate_production_factor``: point-slope segments
    (``constant`` is the value at the segment's own ``volume``) combined
    as a concave MIN envelope, clamped at 0.  Same as PLP's
    ``FRendimientos``.
    """
    if not segments:
        return 0.0
    value = min(
        float(seg.get("constant", 0.0))
        + float(seg.get("slope", 0.0)) * (volume - float(seg.get("volume", 0.0)))
        for seg in segments
    )
    return max(value, 0.0)


def _sorted_curve(curve: Iterable[Dict[str, Any]]) -> List[Tuple[float, float, float]]:
    """``(volume, slope, intercept)`` of each segment, by volume."""
    return sorted(
        (float(s["volume"]), float(s["slope"]), float(s["constant"])) for s in curve
    )


def plp_fpmaxvol(curve: Iterable[Dict[str, Any]], volume: float) -> Optional[float]:
    """PLP's ``FPmaxvol``: Pmax(V) [MW] of the range segment, None = no cap.

    Below the first breakpoint PLP applies no curve cap (its 1000 MW
    sentinel); the last segment holds up to ``+inf`` (the reader's
    appended border).
    """
    segs = _sorted_curve(curve)
    value: Optional[float] = None
    for vol, slope, intercept in segs:
        if vol <= volume:
            value = intercept + slope * volume
        else:
            break
    return value


def stage_pmax(
    base_pmax: float,
    mance: Optional[Dict[str, Any]],
    blocks: List[Dict[str, Any]],
) -> Dict[int, float]:
    """Largest plpmance / base pmax [MW] of each stage.

    A block without a plpmance entry keeps the base pmax (PLP's
    ``CenPMax``).  With no block table the result is ``{0: value}``.
    """
    by_block: Dict[int, float] = {}
    if mance is not None:
        for blk, val in zip(mance.get("block", []), mance.get("pmax", [])):
            fval = float(val)
            if math.isfinite(fval):
                by_block[int(blk)] = fval
    if not blocks:
        values = list(by_block.values()) or [base_pmax]
        return {0: max(values)}
    out: Dict[int, float] = {}
    for blk in blocks:
        stage = int(blk["stage"])
        val = by_block.get(int(blk["number"]), base_pmax)
        out[stage] = max(out.get(stage, -math.inf), val)
    return out


def three_way_rows(  # pylint: disable=too-many-arguments,too-many-locals
    central: str,
    curve: List[Dict[str, Any]],
    *,
    pf_segments: Optional[List[Dict[str, float]]],
    rendi: float,
    flow_ref: float,
    stage_cap: Dict[int, float],
    volumes: Iterable[float],
) -> List[Dict[str, Any]]:
    """Per (stage, volume): (a) Pmax(V), (b) pf(V)*qmax, (c) pmax; binding?

    ``qmax = flow_ref = PotMax / Rendi`` [m³/s]; ``pf`` is the plpcenre
    curve, else the constant ``Rendi``.  A row is ``binding`` when (a)
    lies below ``min(b, c)`` by more than ``BINDING_TOL_MW`` and
    ``BINDING_TOL_REL``.  ``gap_mw = min(b, c) - a`` and ``gap_pct`` is
    relative to ``min(b, c)``.  Volumes where PLP has no cap are skipped.
    """
    rows: List[Dict[str, Any]] = []
    for vol in sorted(set(volumes)):
        a = plp_fpmaxvol(curve, vol)
        if a is None:
            continue
        pf = eval_pf_envelope(pf_segments, vol) if pf_segments else rendi
        b = pf * flow_ref
        for stage, c in sorted(stage_cap.items()):
            other = min(b, c)
            gap = other - a
            binding = gap > max(BINDING_TOL_MW, BINDING_TOL_REL * abs(other))
            rows.append(
                {
                    "central": central,
                    "stage": stage,
                    "volume_hm3": vol,
                    "pmax_curve_mw": a,
                    "pf_qmax_mw": b,
                    "pmax_mance_mw": c,
                    "gap_mw": gap,
                    "gap_pct": 100.0 * gap / other if other > 0.0 else 0.0,
                    "binding": binding,
                }
            )
    return rows


def summarize_binding(rows: List[Dict[str, Any]]) -> List[Dict[str, Any]]:
    """One line per (central, stage): the binding volume with the largest gap."""
    best: Dict[Tuple[str, int], Dict[str, Any]] = {}
    for row in rows:
        if not row["binding"]:
            continue
        key = (str(row["central"]), int(row["stage"]))
        if key not in best or row["gap_mw"] > best[key]["gap_mw"]:
            best[key] = row
    return [best[k] for k in sorted(best)]


def _stage_ranges(stages: List[int]) -> str:
    """``[1, 2, 3, 7]`` -> ``"1-3,7"``."""
    parts: List[str] = []
    start = prev = None
    for stage in sorted(stages):
        if start is None:
            start = prev = stage
        elif prev is not None and stage == prev + 1:
            prev = stage
        else:
            parts.append(f"{start}" if start == prev else f"{start}-{prev}")
            start = prev = stage
    if start is not None:
        parts.append(f"{start}" if start == prev else f"{start}-{prev}")
    return ",".join(parts)


def binding_messages(summary: List[Dict[str, Any]], mode: str) -> List[str]:
    """One message per central with binding stages (worst gap first)."""
    by_central: Dict[str, List[Dict[str, Any]]] = {}
    for row in summary:
        by_central.setdefault(str(row["central"]), []).append(row)
    effect = {
        "discharge_limit": "kept as a turbine flow cap",
        "production_factor": "folded into the production factor",
        "off": "not used (default): the result differs from PLP there",
    }.get(mode, mode)
    msgs: List[str] = []
    for central, rows in sorted(by_central.items()):
        worst = max(rows, key=lambda r: r["gap_mw"])
        msgs.append(
            f"plpcenpmax binds {central} in {len(rows)} stage(s) "
            f"[{_stage_ranges([int(r['stage']) for r in rows])}]: worst "
            f"stage {worst['stage']} at V={worst['volume_hm3']:.2f} hm3, "
            f"Pmax(V) {worst['pmax_curve_mw']:.2f} MW vs pf(V)*qmax "
            f"{worst['pf_qmax_mw']:.2f} MW and plpmance/base pmax "
            f"{worst['pmax_mance_mw']:.2f} MW, "
            f"{worst['gap_mw']:.2f} MW ({worst['gap_pct']:.1f} %) tighter; "
            f"--cenpmax-mode {mode}: {effect}"
        )
    return msgs[:_MAX_LISTED]
