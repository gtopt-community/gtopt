# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-field deviations of the case from Infotécnica, warning thresholds
and their calibration.

Every audited value gets a relative deviation ``(case - ref) / ref`` and
an absolute one (Ω, MW, MWh, MW/(m³/s), p.u., km), so a small element is
never flagged on a percentage alone: an element warns when BOTH exceed
the field threshold (``abs`` only for fields without a relative form).
The default thresholds come from the benign rows (class ``OK`` or
``DIFF_AUX``) of the CEN PLP 2026-10 and PCP 2026-11-09 cases: the p95 of
|relative| and the p75 of |absolute| deviation, rounded up to a clean
number (``calibrate`` reproduces them; docs/scripts/gtopt_check_system.md
has the quantile tables)."""

from __future__ import annotations

import logging
import math
from collections import defaultdict
from dataclasses import dataclass
from typing import Any

logger = logging.getLogger("gtopt_check_system")


@dataclass(frozen=True)
class Field:
    """One audited field: name, audit, absolute unit, default thresholds."""

    name: str
    audit: str
    unit: str
    rel: float | None  # None: absolute only; over-side when asymmetric
    abs: float
    help: str
    #: asymmetric fields: the (loose) threshold of a case value BELOW the
    #: reference (derating, declared or operating limits are legitimate);
    #: the case ABOVE the reference uses the tight ``rel``.
    rel_under: float | None = None


FIELDS: tuple[Field, ...] = (
    # calibration: benign rows of CEN PLP 2026-10 + PCP 2026-11-09 (see
    # docs/scripts/gtopt_check_system.md); n < 20 -> engineering default
    Field("x", "lines", "ohm", 0.25, 2.5, "line/transformer reactance"),
    Field("r", "lines", "ohm", 0.4, 0.3, "line/transformer resistance"),
    Field("cap", "lines", "MW", 0.1, 20.0, "thermal capacity", 0.25),
    Field("pmax", "units", "MW", 0.04, 2.0, "nameplate vs net capacity", 0.5),
    Field("pmin", "units", "MW", 1.0, 20.0, "technical minimum"),
    Field("pf", "units", "MW/(m3/s)", 0.15, 0.1, "hydro production factor"),
    Field("bat_p", "units", "MW", 0.05, 1.0, "battery power", 0.25),
    Field("bat_e", "units", "MWh", 0.05, 4.0, "battery energy", 0.25),
    Field("bat_eff", "units", "p.u.", None, 0.1, "battery efficiency"),
    Field("dist", "location", "km", None, 75.0, "unit to case bar distance"),
)
FIELD = {f.name: f for f in FIELDS}
BENIGN = {"OK", "DIFF_AUX"}


def _f(v: Any) -> float | None:
    if v in (None, ""):
        return None
    try:
        x = float(v)
    except (TypeError, ValueError):
        return None
    return x if math.isfinite(x) else None


def kv_class(kv: float | None, kind: str = "") -> str:
    """Voltage class of a line (transformers apart)."""
    if kind == "transformer":
        return "transformer"
    if kv is None:
        return "?"
    for top, name in ((70, "<=66"), (115, "110"), (160, "154"), (240, "220")):
        if kv <= top:
            return name
    return "345" if kv <= 400 else "500"


def _dev(
    out: list[dict[str, Any]],
    row: dict[str, Any],
    field: str,
    element: str,
    cls: str,
    case: float | None,
    ref: float | None,
    scale: float = 1.0,
) -> None:
    """Append a deviation (absolute in ``scale`` x the value unit)."""
    if case is None or ref is None:
        return
    rel = (case - ref) / ref if FIELD[field].rel is not None and ref else None
    klass = str(row.get("class") or "")
    out.append({
        "audit": FIELD[field].audit,
        "element": element,
        "field": field,
        "class_key": cls,
        "case_value": round(case, 6),
        "ref_value": round(ref, 6),
        "dev_rel": round(rel, 6) if rel is not None else "",
        "dev_abs": round((case - ref) * scale, 6),
        "direction": "over" if case > ref else ("under" if case < ref else ""),
        "unit": FIELD[field].unit,
        "row_class": klass,
        "verdict": str(row.get("verdict") or ""),
        "benign": bool(klass) and set(klass.split(";")) <= BENIGN,
    })  # fmt: skip


def line_deviations(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """X, R (Ω on the line kV) and capacity (MW) of matched lines."""
    out: list[dict[str, Any]] = []
    for r in rows:
        if r.get("class") in ("NO_MATCH", None, ""):
            continue
        kv = _f(r.get("kv"))
        zb = kv * kv / 100.0 if kv else 1.0  # Ω per p.u. on 100 MVA
        cls = kv_class(kv, str(r.get("ref_kind") or ""))
        name = str(r.get("line"))
        for fld in ("x", "r"):
            case = _f(r.get(f"group_{fld}_pu"))
            if fld == "r" and not case:
                continue  # lossless line (R0): no resistance modelled
            _dev(out, r, fld, name, cls, case, _f(r.get(f"ref_{fld}_pu")), zb)
        cap, err = _f(r.get("group_tmax")), _f(r.get("err_cap"))
        soft = "SOFT_CAP" in str(r.get("flags"))  # penalised envelope, not a limit
        if cap is not None and err is not None and err > -1.0 and not soft:
            _dev(out, r, "cap", name, cls, cap, cap / (1.0 + err))
    return out


def unit_deviations(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """pmax, pmin, production factor (lead generators) and battery P, E,
    efficiency of matched units."""
    out: list[dict[str, Any]] = []
    for r in rows:
        klass = str(r.get("class") or "")
        if klass in ("NO_MATCH", "GROUPED", ""):
            continue
        name = str(r.get("element"))
        if r.get("element_class") == "Battery":
            p = _f(r.get("pmax"))
            _dev(out, r, "bat_p", name, "battery", p,
                 _f(r.get("ref_p_mw")) or _f(r.get("cne_mw")))  # fmt: skip
            _dev(out, r, "bat_e", name, "battery", _f(r.get("emax")),
                 _f(r.get("ref_e_mwh")) or _f(r.get("cne_mwh")))  # fmt: skip
            _dev(out, r, "bat_eff", name, "battery", _f(r.get("efficiency")),
                 _f(r.get("ref_eff_discharge")))  # fmt: skip
            continue
        if r.get("element_class") != "Generator":
            continue
        cls = str(r.get("aux_class") or r.get("tech") or "?")
        lf = _f(r.get("case_lossfactor")) or 0.0
        cap = _f(r.get("group_capacity")) or _f(r.get("group_pmax"))
        ref = _f(r.get("ref_pmax_net")) or _f(r.get("ref_pmax_gross"))
        if r.get("case_definition") == "gross":  # DIFF_AUX: explained, gross
            ref = _f(r.get("ref_pmax_gross")) or ref
        if "INFOTEC_PER_MACHINE_VALUE" in str(r.get("flags")):
            ref = _f(r.get("ref_pmax_grouped")) or ref
        _dev(out, r, "pmax", name, cls, cap * (1.0 - lf) if cap else None, ref)
        pmin = _f(r.get("commitment_pmin")) or _f(r.get("pmin"))
        if pmin:  # a case without a minimum has nothing to compare
            _dev(out, r, "pmin", name, cls, pmin, _f(r.get("ref_pmin_sum")) or None)
        if "PF_UNIT_CONVENTION" not in str(r.get("flags")):
            _dev(out, r, "pf", name, cls, _f(r.get("production_factor")),
                 _f(r.get("ref_pf")))  # fmt: skip
    return out


def location_deviations(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Distance (km) from the unit to its case bar (ref: to the expected
    bar)."""
    out: list[dict[str, Any]] = []
    for r in rows:
        d = _f(r.get("dist_km_to_case_bar"))
        if d is None:
            continue
        ref = _f(r.get("dist_km_to_expected_bar"))
        _dev(out, r, "dist", str(r.get("element")), str(r.get("tech") or "?"),
             d, ref if ref is not None else 0.0)  # fmt: skip
        out[-1]["dev_abs"] = round(d, 6)  # the distance itself
    return out


def deviations(results: dict[str, list[dict[str, Any]]]) -> list[dict[str, Any]]:
    """All deviations of the audits present in ``results``."""
    fn = {"lines": line_deviations, "units": unit_deviations,
          "location": location_deviations}  # fmt: skip
    return [d for k, rows in results.items() if k in fn for d in fn[k](rows)]


#: ``{field: (rel over, rel under, abs)}``
Thresholds = dict[str, tuple[float | None, float | None, float]]


def default_thresholds() -> Thresholds:
    return {f.name: (f.rel, f.rel_under if f.rel_under is not None else f.rel, f.abs)
            for f in FIELDS}  # fmt: skip


def opt_names(f: Field) -> list[tuple[str, str, float]]:
    """(option dest, flag, default) of the thresholds of one field."""
    out = []
    if f.rel is not None and f.rel_under is not None:
        out += [(f"warn_{f.name}_over_rel", f"--warn-{f.name.replace('_', '-')}-over-rel", f.rel),
                (f"warn_{f.name}_under_rel", f"--warn-{f.name.replace('_', '-')}-under-rel",
                 f.rel_under)]  # fmt: skip
    elif f.rel is not None:
        out.append(
            (f"warn_{f.name}_rel", f"--warn-{f.name.replace('_', '-')}-rel", f.rel)
        )
    out.append((f"warn_{f.name}_abs", f"--warn-{f.name.replace('_', '-')}-abs", f.abs))
    return out


def thresholds_from_args(a: Any) -> Thresholds:
    """Thresholds from the ``--warn-<field>-[over-|under-]rel/-abs``
    options (defaults for the absent ones)."""
    out = default_thresholds()
    for f in FIELDS:
        over, under, ab = out[f.name]
        if f.rel_under is not None:
            over = getattr(a, f"warn_{f.name}_over_rel", over)
            under = getattr(a, f"warn_{f.name}_under_rel", under)
        elif f.rel is not None:
            over = under = getattr(a, f"warn_{f.name}_rel", over)
        out[f.name] = (over, under, getattr(a, f"warn_{f.name}_abs", ab))
    return out


def classify(d: dict[str, Any], thr: Thresholds) -> str:
    """``WARNING``, ``INFO`` (asymmetric field: below the reference,
    beyond the tight but within the loose threshold) or ``""``."""
    over, under, abs_t = thr[d["field"]]
    if abs(float(d["dev_abs"])) <= abs_t:
        return ""
    if over is None:  # absolute only
        return "WARNING"
    rel = d["dev_rel"]
    if rel == "":
        return ""
    rel = float(rel)
    if rel > over:
        return "WARNING"
    if rel < -(under if under is not None else over):
        return "WARNING"
    if rel < -over:
        return "INFO"
    return ""


def warnings(devs: list[dict[str, Any]], thr: Thresholds) -> list[dict[str, Any]]:
    """Deviations above their field threshold (|rel| AND |abs|); one log
    line each (WARNING, or INFO for a benign-side asymmetric deviation)."""
    out = []
    for d in devs:
        level = classify(d, thr)
        if not level:
            continue
        out.append({**d, "level": level})
        rel = f" ({100 * float(d['dev_rel']):+.1f} %)" if d["dev_rel"] != "" else ""
        logger.log(
            logging.WARNING if level == "WARNING" else logging.INFO,
            "%s %s: case %g vs Infotécnica %g %s, deviation %+g %s%s [%s] %s",
            d["element"], d["field"], d["case_value"], d["ref_value"], d["unit"],
            d["dev_abs"], d["unit"], rel, d["row_class"], d["verdict"] or "-",
        )  # fmt: skip
    return out


def clean_ceil(x: float) -> float:
    """Round up to 1, 1.5, 2, 2.5, 3, 4, 5 or 7.5 x 10^k."""
    if x <= 0:
        return 0.0
    k = math.floor(math.log10(x))
    for m in (1.0, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 7.5, 10.0):
        if m * 10**k >= x * (1 - 1e-12):
            return float(round(m * 10**k, 12))
    return float(10 ** (k + 1))  # pragma: no cover - loop always returns


def _q(vals: list[float], q: float) -> float:
    s = sorted(vals)
    return s[min(len(s) - 1, int(q * len(s)))] if s else float("nan")


def calibrate(
    devs: list[dict[str, Any]], qs: tuple[float, ...] = (0.5, 0.75, 0.9, 0.95, 0.99)
) -> tuple[list[str], Thresholds]:
    """Quantile tables of |deviation| (benign rows, by field and class)
    and the suggested thresholds: clean p95 |rel|, clean p75 |abs|."""
    by: dict[tuple[str, str], list[dict[str, Any]]] = defaultdict(list)
    for d in devs:
        if d["benign"] in (True, "True"):
            by[(d["field"], d["class_key"])].append(d)
            by[(d["field"], "all")].append(d)
    md = ["| field | class | side | n | "
          + " | ".join(f"rel p{round(100 * q)}" for q in qs) + " | "
          + " | ".join(f"abs p{round(100 * q)}" for q in qs) + " |",
          "|---|---|---|---|" + "---|" * (2 * len(qs))]  # fmt: skip
    sugg: Thresholds = {}
    for f in FIELDS:
        keys = sorted(k for k in by if k[0] == f.name)
        for key in sorted(keys, key=lambda k: (k[1] != "all", k[1])):
            sides = ("over", "under") if f.rel_under is not None else ("both",)
            q95: dict[str, float | None] = {}
            for side in sides:
                rows = [d for d in by[key] if side in ("both", d["direction"])]
                rel = [abs(float(d["dev_rel"])) for d in rows if d["dev_rel"] != ""]
                ab = [abs(float(d["dev_abs"])) for d in rows]
                q95[side] = _q(rel, 0.95) if rel else None
                md.append(
                    f"| {f.name} | {key[1]} | {side} | {len(rows)} | "
                    + " | ".join(f"{_q(rel, q):.3g}" if rel else "-" for q in qs)
                    + " | " + " | ".join(f"{_q(ab, q):.3g}" if ab else "-" for q in qs)
                    + f" {f.unit} |"
                )  # fmt: skip
            if key[1] == "all":
                ab = [abs(float(d["dev_abs"])) for d in by[key]]
                over = q95.get("over", q95.get("both"))
                under = q95.get("under", q95.get("both"))
                sugg[f.name] = (
                    clean_ceil(over) if over and f.rel is not None else None,
                    clean_ceil(under) if under and f.rel is not None else None,
                    clean_ceil(_q(ab, 0.75 if f.rel is not None else 0.95)),
                )
    return md, sugg


def warning_summary(
    warns: list[dict[str, Any]], devs: list[dict[str, Any]]
) -> list[str]:
    """Markdown: deviations and warnings per field."""
    if not devs:
        return []
    n: dict[str, int] = defaultdict(int)
    w: dict[tuple[str, str, str], int] = defaultdict(int)
    for d in devs:
        n[d["field"]] += 1
    for d in warns:
        w[(d["field"], d["level"], d["direction"])] += 1
    out = ["## Warnings (deviation above threshold)", "",
           "| field | compared | WARNING over | WARNING under | INFO under |",
           "|---|---|---|---|---|"]  # fmt: skip
    out += [
        f"| {f.name} | {n[f.name]} | {w[(f.name, 'WARNING', 'over')]} "
        f"| {w[(f.name, 'WARNING', 'under')]} | {w[(f.name, 'INFO', 'under')]} |"
        for f in FIELDS if n[f.name]
    ]  # fmt: skip
    return out + [""]
