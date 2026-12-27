# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--contingency-mode`` / ``--plexos-sd-limits``: endogenous N-1.

gtopt can check the post-contingency DC flows itself
(``model_options.contingency_mode``, formulation §5.6 quater).  The PLEXOS
case carries the operator's precomputed N-1 transfer limits instead: the
``SD_*`` (and dated numeric) security user constraints, the ``security``
family of :mod:`plexos2gtopt.uc_families`.  Both together would count the
same contingency twice, so

* ``--contingency-mode {off,report,preventive}`` (default ``report``) sets
  ``model_options.contingency_mode``.  The PCP already carries the
  contingencies, explicitly (``SD_*`` rows) or implicitly (the operational
  line limits), so the default only CHECKS N-1 after the solve (no rows);
  without a ``--contingency-file`` it checks every AC branch
  (``contingency_auto = lines``).  ``preventive`` (lazy N-1 rows) stays
  available;
* ``--plexos-sd-limits {keep,replace,keep-cuts}`` (default: ``replace``
  under ``preventive``, else ``keep``) drops the
  ``security`` user constraints under ``replace`` (``report`` / ``off``);
  under ``preventive`` ``replace`` drops only the active rows whose
  (outage, monitored) pairs become native contingencies, as ``keep-cuts``
  does, so no PCP security row is lost.  ``keep-cuts`` (hybrid)
  drops only the pure LODF rows ``f_m + LODF*f_k <= limit`` whose limit
  equals the monitored line's rating (exactly what the native N-1 checks);
  corridor / cut sums, Gx, Gx + BESS, commitment and mixed rows stay as
  user constraints (their limits are operator cut limits, not ratings);
* ``--contingency-file PATH`` (a JSON list, or an object with a
  ``contingency_array``) becomes ``system.contingency_array``; under
  ``replace`` without a file the array is written empty, ready to fill
  (or use ``--set model_options.contingency_auto=lines``).

Mode ``off`` (no file) leaves the planning untouched.
"""

from __future__ import annotations

import csv
import json
import logging
import re
from collections.abc import Callable, Mapping
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

#: ``--contingency-mode`` choices (gtopt ``model_options.contingency_mode``).
CONTINGENCY_MODES = ("off", "report", "preventive")

#: ``--plexos-sd-limits`` choices.
SD_LIMIT_CHOICES = ("keep", "replace", "keep-cuts")

#: The UC family of the PLEXOS N-1 security rows (``uc_families``).
SECURITY_FAMILY = "security"


def resolve_sd_limits(mode: str | None, sd_limits: str | None) -> str:
    """``keep`` / ``replace``: the explicit choice, else by the mode."""
    mode = mode or "off"
    if mode not in CONTINGENCY_MODES:
        raise ValueError(
            f"--contingency-mode must be one of {', '.join(CONTINGENCY_MODES)} "
            f"(got {mode!r})"
        )
    if sd_limits:
        if sd_limits not in SD_LIMIT_CHOICES:
            raise ValueError(
                "--plexos-sd-limits must be one of "
                f"{', '.join(SD_LIMIT_CHOICES)} (got {sd_limits!r})"
            )
        if sd_limits != "keep" and mode == "off":
            logger.warning(
                "--plexos-sd-limits replace with --contingency-mode off: the "
                "SD_* security limits are dropped and nothing replaces them"
            )
        return sd_limits
    return "replace" if mode == "preventive" else "keep"


def load_contingency_file(path: str | Path) -> list[dict[str, Any]]:
    """Read a contingency list (JSON list or ``{"contingency_array": [...]}``)."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if isinstance(data, dict):
        data = data.get("contingency_array", [])
    if not isinstance(data, list) or not all(isinstance(c, dict) for c in data):
        raise ValueError(
            f"{path}: expected a JSON list of contingencies or an object "
            "with a 'contingency_array' list"
        )
    return data


def apply_contingency_options(
    planning: dict[str, Any],
    *,
    mode: str | None,
    sd_limits: str | None,
    contingency_file: str | Path | None = None,
) -> dict[str, Any]:
    """Set the contingency options on ``planning`` in place.

    Returns the provenance report (``mode``, ``sd_limits``,
    ``contingencies``).  The caller drops the ``security`` UC family when
    ``sd_limits == "replace"`` (see :func:`security_families_off`).
    """
    mode = mode or "off"
    resolved = resolve_sd_limits(mode, sd_limits)
    sys_d = planning.setdefault("system", {})
    if mode != "off":
        model_opts = planning.setdefault("options", {}).setdefault("model_options", {})
        model_opts["contingency_mode"] = mode
        if mode == "report" and contingency_file is None:
            # a post-solve check of nothing is a no-op: check every branch
            model_opts.setdefault("contingency_auto", "lines")
    if contingency_file is not None:
        sys_d["contingency_array"] = load_contingency_file(contingency_file)
    elif resolved != "keep":
        sys_d.setdefault("contingency_array", [])
    report = {
        "mode": mode,
        "sd_limits": resolved,
        "contingencies": len(sys_d.get("contingency_array", []) or []),
    }
    if mode != "off" or resolved != "keep":
        logger.info(
            "contingency: mode %s, SD_* security limits %s, %d contingenc%s",
            mode,
            {
                "replace": "dropped (replaced by the endogenous N-1)",
                "keep-cuts": "LODF-at-rating rows dropped, cuts kept",
            }.get(
                "keep-cuts" if replaces_rows_one_by_one(mode, resolved) else resolved,
                "kept",
            ),
            report["contingencies"],
            "y" if report["contingencies"] == 1 else "ies",
        )
    return report


#: ``--contingency-rating`` choices.  ``pcp``: the post-contingency limit
#: is the PCP line limit (the operator's rating, as the norm applies it;
#: gtopt ``contingency_rating = normal``).  ``infotecnica-ste``: the
#: short-term emergency rating of the CEN Infotécnica thermal-limit table
#: (``--ste-table``) on the lines it lists (gtopt ``ste``; unlisted lines
#: fall back to their normal limit).
CONTINGENCY_RATINGS = ("pcp", "infotecnica-ste")

#: ``--ste-season`` choices: which Infotécnica transient column is the
#: STE.  ``min`` (default) takes the lower of summer and winter, valid
#: in any season.
STE_SEASONS = ("min", "summer", "winter")

_STE_COLUMNS = {
    "summer": "trans50_summer_mva",
    "winter": "trans50_winter_mva",
}


def load_ste_table(path: str | Path, season: str = "min") -> dict[str, float]:
    """``{gtopt line name: STE [MW]}`` from an Infotécnica STE table.

    CSV columns: ``gtopt_line``, ``trans50_summer_mva``,
    ``trans50_winter_mva`` (Infotécnica "1.10 Límite térmico transitorio
    (carga 50%)", converted to MVA = sqrt(3) kV kA); other columns are
    provenance.  Several rows of one line keep the lowest value (the
    tightest section of the line).
    """
    if season not in STE_SEASONS:
        raise ValueError(f"--ste-season must be one of {STE_SEASONS} (got {season!r})")
    cols = list(_STE_COLUMNS.values()) if season == "min" else [_STE_COLUMNS[season]]
    out: dict[str, float] = {}
    with Path(path).open(encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh)
        missing = [
            c for c in ["gtopt_line", *cols] if c not in (reader.fieldnames or [])
        ]
        if missing:
            raise ValueError(f"{path}: STE table lacks column(s) {missing}")
        for row in reader:
            name = (row.get("gtopt_line") or "").strip()
            vals = [float(row[c]) for c in cols if (row.get(c) or "").strip()]
            if not name or not vals:
                continue
            ste = min(vals)
            if ste <= 0.0:
                raise ValueError(f"{path}: non-positive STE {ste} for line {name!r}")
            out[name] = min(ste, out.get(name, ste))
    return out


def apply_contingency_rating(
    planning: dict[str, Any],
    *,
    rating: str = "pcp",
    ste_table: str | Path | None = None,
    ste_season: str = "min",
) -> dict[str, Any]:
    """``--contingency-rating``: the post-contingency line limit.

    Only meaningful with a contingency mode other than ``off``; writes
    ``model_options.contingency_rating`` (``normal`` for ``pcp``, ``ste``
    for ``infotecnica-ste``) and, for the latter, ``Line.ste_rating_ab`` /
    ``ste_rating_ba`` of every table line found in ``line_array``.
    Returns the provenance report.
    """
    if rating not in CONTINGENCY_RATINGS:
        raise ValueError(
            f"--contingency-rating must be one of {', '.join(CONTINGENCY_RATINGS)} "
            f"(got {rating!r})"
        )
    model_opts = planning.setdefault("options", {}).setdefault("model_options", {})
    mode = str(model_opts.get("contingency_mode") or "off")
    report: dict[str, Any] = {"rating": rating}
    if rating == "pcp":
        if ste_table is not None:
            raise ValueError("--ste-table needs --contingency-rating infotecnica-ste")
        if mode != "off":
            model_opts["contingency_rating"] = "normal"
        return report
    if ste_table is None:
        raise ValueError("--contingency-rating infotecnica-ste needs --ste-table CSV")
    if mode == "off":
        logger.warning(
            "--contingency-rating infotecnica-ste with --contingency-mode off: "
            "the STE ratings are written but no N-1 check uses them"
        )
    table = load_ste_table(ste_table, ste_season)
    lines = {
        str(ln.get("name")): ln
        for ln in planning.get("system", {}).get("line_array", []) or []
    }
    applied: list[str] = []
    below_normal: list[str] = []
    for name, ste in sorted(table.items()):
        ln = lines.get(name)
        if ln is None:
            continue
        ln["ste_rating_ab"] = ste
        ln["ste_rating_ba"] = ste
        applied.append(name)
        normal = [
            abs(v)
            for key in ("tmax_ab", "tmax_ba")
            for v in _scalar_values(ln.get(key))
            if v
        ]
        if normal and ste < max(normal) * (1.0 - RATING_RTOL):
            below_normal.append(name)
    unmatched = sorted(set(table) - set(applied))
    model_opts["contingency_rating"] = "ste"
    for name in unmatched:
        logger.warning("STE table line %r not in the case: ignored", name)
    for name in below_normal:
        logger.warning(
            "line %r: Infotécnica STE below its normal limit (post-contingency "
            "limit tighter than the base case)",
            name,
        )
    report.update(
        {
            "ste_table": str(ste_table),
            "ste_season": ste_season,
            "lines_with_ste": len(applied),
            "lines_fallback_normal": len(lines) - len(applied),
            "unmatched_table_lines": unmatched,
            "ste_below_normal": below_normal,
        }
    )
    logger.info(
        "contingency rating: Infotécnica STE on %d line(s), %d at their normal "
        "limit, %d table line(s) unmatched",
        len(applied),
        len(lines) - len(applied),
        len(unmatched),
    )
    return report


def security_families_off(sd_limits: str, mode: str | None = None) -> frozenset[str]:
    """UC families to drop whole for a resolved ``--plexos-sd-limits``.

    Under ``--contingency-mode preventive`` nothing is dropped whole: the
    native N-1 replaces only the rows whose (outage, monitored) pairs it
    emits (:func:`drop_lodf_rating_rows`), every other SD_* row stays a
    user constraint (owner rule: replace, never add, never lose).
    """
    if mode == "preventive":
        return frozenset()
    return frozenset({SECURITY_FAMILY}) if sd_limits == "replace" else frozenset()


def replaces_rows_one_by_one(mode: str | None, sd_limits: str) -> bool:
    """Whether the security rows go through :func:`drop_lodf_rating_rows`:
    ``keep-cuts``, and ``replace`` under ``preventive``."""
    return sd_limits == "keep-cuts" or (mode == "preventive" and sd_limits != "keep")


#: Relative tolerance of "limit equals the monitored line's rating".
RATING_RTOL = 5.0e-3

#: |RHS| at or above this is an open (never-binding) bound: not a limit.
_OPEN_RHS = 1.0e5

_TERM_RE = re.compile(
    r"([+-])?\s*([0-9.]+(?:[eE][+-]?[0-9]+)?)\s*\*\s*(\w+)\(\"([^\"]+)\"\)\.(\w+)"
)
_SENSE_RE = re.compile(r"(<=|>=|=)\s*([+-]?[0-9.]+(?:[eE][+-]?[0-9]+)?)\s*;?\s*$")


def _scalar_values(value: Any) -> list[float]:
    """Flatten a scalar / nested-list schedule to floats (file refs: [])."""
    if isinstance(value, (int, float)):
        return [float(value)]
    if isinstance(value, list):
        return [x for v in value for x in _scalar_values(v)]
    return []


def line_ratings(line_array: list[Mapping[str, Any]]) -> dict[str, set[float]]:
    """``{line name: {rating values}}`` from ``tmax_ab`` / ``tmax_ba`` /
    ``tmax_normal_*`` (inline numbers only; file-backed ratings are skipped)."""
    out: dict[str, set[float]] = {}
    for ln in line_array:
        vals: set[float] = set()
        for key in ("tmax_ab", "tmax_ba", "tmax_normal_ab", "tmax_normal_ba"):
            vals.update(abs(v) for v in _scalar_values(ln.get(key)) if v)
        if vals:
            out[str(ln.get("name"))] = vals
    return out


def classify_security_row(
    uc: Mapping[str, Any], ratings: Mapping[str, set[float]]
) -> str:
    """Kind of one security UC for ``keep-cuts``.

    ``lodf_rating`` (dropped: one unit-coefficient monitored line, one
    fractional outaged line, every finite limit equal to the monitored
    line's rating), ``lodf_cut`` (LODF form at an operator limit), ``cut``
    (line sums), ``gx`` / ``gx_bess`` / ``commitment`` / ``mixed`` (any
    non-line term) or ``other``.
    """
    expr = str(uc.get("expression", ""))
    terms = [
        ((-1.0 if sign == "-" else 1.0) * float(coef), elem, name, attr)
        for sign, coef, elem, name, attr in _TERM_RE.findall(expr)
    ]
    if not terms or expr.count("*") != len(terms):
        return "other"
    elems = {e for _, e, _, _ in terms}
    if elems != {"line"}:
        if "commitment" in elems or any(a == "status" for *_, a in terms):
            return "commitment"
        if "line" in elems:
            return "mixed"
        if "battery" in elems:
            return "gx_bess"
        return "gx" if elems <= {"generator"} else "other"
    unit = [n for c, _, n, _ in terms if abs(abs(c) - 1.0) <= 1e-9]
    frac = [n for c, _, n, _ in terms if abs(abs(c) - 1.0) > 1e-9]
    if len(frac) != 1 or not unit:
        return "cut"
    if len(unit) != 1:
        return "lodf_cut"
    limits = _scalar_values(uc.get("rhs"))
    sense = _SENSE_RE.search(expr)
    if not limits and sense:
        limits = [float(sense.group(2))]
    finite = [abs(v) for v in limits if abs(v) < _OPEN_RHS]
    rated = ratings.get(unit[0], set())
    if (
        finite
        and rated
        and all(
            any(abs(v - r) <= RATING_RTOL * max(r, 1.0) for r in rated) for v in finite
        )
    ):
        return "lodf_rating"
    return "lodf_cut"


def is_scheduled_row(uc: Mapping[str, Any]) -> bool:
    """Whether a security row binds only in some periods: a non-boolean
    ``active`` (per-stage / per-block schedule or a file) or an ``rhs``
    profile with open (never-binding) entries.  An always-on native
    contingency would ADD N-1 rows where the PCP had none, so such rows
    are never replaced (kept as user constraints)."""
    active = uc.get("active", True)
    if not isinstance(active, bool):
        return True
    rhs = uc.get("rhs")
    if isinstance(rhs, str):
        return True
    return any(abs(v) >= _OPEN_RHS for v in _scalar_values(rhs))


def _replaceable(uc: Mapping[str, Any], kind: str) -> bool:
    """An always-active ``lodf_rating`` row: the native N-1 replaces it."""
    return (
        kind == "lodf_rating"
        and uc.get("active", True) is True
        and not is_scheduled_row(uc)
    )


def drop_lodf_rating_rows(
    uc_array: list[dict[str, Any]],
    line_array: list[Mapping[str, Any]],
    *,
    is_security: Callable[[Mapping[str, Any]], bool],
) -> tuple[list[dict[str, Any]], dict[str, int]]:
    """``keep-cuts`` (and ``replace`` under ``preventive``): drop the
    always-active security rows the native N-1 replaces exactly
    (``lodf_rating``, the rows :func:`sd_lodf_pairs` turns into
    contingencies); keep every other row: inactive ``lodf_rating`` rows,
    and scheduled ones (``active`` schedule or windowed ``rhs``, see
    :func:`is_scheduled_row`), since an always-on contingency would add rows in
    the periods the PCP left free.

    Returns the kept rows and the counts of the security rows: per kind
    (``active_<kind>`` counts the active ones), ``replaced`` (dropped),
    ``kept`` / ``active_kept`` (left as user constraints) and
    ``kept_scheduled`` (``lodf_rating`` rows kept for their schedule).
    """
    ratings = line_ratings(line_array)
    kept: list[dict[str, Any]] = []
    counts: dict[str, int] = {
        "replaced": 0,
        "kept": 0,
        "active_kept": 0,
        "kept_scheduled": 0,
    }
    for uc in uc_array:
        if not is_security(uc):
            kept.append(uc)
            continue
        kind = classify_security_row(uc, ratings)
        counts[kind] = counts.get(kind, 0) + 1
        active = uc.get("active", True) is not False
        if active:
            counts[f"active_{kind}"] = counts.get(f"active_{kind}", 0) + 1
        if _replaceable(uc, kind):
            counts["replaced"] += 1
            continue
        if kind == "lodf_rating" and active and is_scheduled_row(uc):
            counts["kept_scheduled"] += 1
        kept.append(uc)
        counts["kept"] += 1
        counts["active_kept"] += int(active)
    logger.info(
        "SD_* security rows: %d active LODF row(s) at the monitored line "
        "rating replaced by native N-1, %d kept as UCs (%d active, %d "
        "scheduled LODF-at-rating): %s",
        counts["replaced"],
        counts["kept"],
        counts["active_kept"],
        counts["kept_scheduled"],
        ", ".join(
            f"{k} {v}"
            for k, v in sorted(counts.items())
            if k not in ("lodf_rating", "replaced", "kept", "kept_scheduled")
            and not k.startswith("active_")
        )
        or "none",
    )
    return kept, counts


def sd_lodf_pairs(
    uc_array: list[dict[str, Any]],
    line_array: list[Mapping[str, Any]],
    *,
    is_security: Callable[[Mapping[str, Any]], bool],
) -> list[tuple[str, str]]:
    """``(outaged line, monitored line)`` of every always-active PCP
    security row the native N-1 replaces exactly (``lodf_rating``: ``f_m +
    LODF*f_k <= rating_m``; scheduled rows excluded), in row order,
    without duplicates."""
    ratings = line_ratings(line_array)
    out: list[tuple[str, str]] = []
    for uc in uc_array:
        if not is_security(uc) or not _replaceable(
            uc, classify_security_row(uc, ratings)
        ):
            continue
        terms = _TERM_RE.findall(str(uc.get("expression", "")))
        unit = [n for _, c, _, n, _ in terms if abs(float(c) - 1.0) <= 1e-9]
        frac = [n for _, c, _, n, _ in terms if abs(float(c) - 1.0) > 1e-9]
        pair = (frac[0], unit[0])
        if pair not in out:
            out.append(pair)
    return out


def restrict_to_pcp_pairs(
    planning: dict[str, Any],
    pairs: list[tuple[str, str]],
    *,
    contingency_file: str | Path | None = None,
) -> dict[str, Any]:
    """``preventive`` on a PCP case: never add N-1 beyond the PCP.

    The native preventive rows may only REPLACE the PCP's ``SD_*`` rows, so
    the active ``contingency_array`` becomes one contingency per outaged
    line of ``pairs`` (the replaced ``lodf_rating`` rows), each with the
    exact ``Contingency.monitored`` list of the lines the PCP checked for
    that outage.  The global ``Line.monitored`` flags are left untouched
    (``report`` screening still sees every line), and the native rows cover
    exactly the replaced pairs: ``extra_pairs`` (the emitted outage x
    monitored pairs not in the PCP set) is 0 by construction and stays in
    the provenance as a check.  A ``--contingency-file`` or
    ``contingency_auto = lines`` forced on top is kept, with a WARNING.
    """
    model_opts = planning.get("options", {}).get("model_options", {})
    sys_d = planning.setdefault("system", {})
    report: dict[str, Any] = {"pcp_pairs": len(pairs)}
    forced = contingency_file is not None or (
        str(model_opts.get("contingency_auto") or "none") != "none"
    )
    if forced:
        logger.warning(
            "--contingency-mode preventive with a forced contingency list "
            "(%s): native N-1 rows are added BEYOND the PCP's SD_* set; the "
            "PCP already carries its contingencies (owner rule: replace, "
            "never add)",
            "--contingency-file"
            if contingency_file is not None
            else "contingency_auto = lines",
        )
        report["forced_list"] = True
        return report
    # outage -> monitored lines, in PCP row order; an outaged line is never
    # monitored for its own outage (gtopt skips it anyway)
    by_outage: dict[str, list[str]] = {}
    for k, m in pairs:
        mon = by_outage.setdefault(k, [])
        if m != k and m not in mon:
            mon.append(m)
    sys_d["contingency_array"] = [
        {"uid": i, "name": f"SD N-1 {k}", "lines": [k], "monitored": mon}
        for i, (k, mon) in enumerate(by_outage.items(), start=1)
    ]
    pcp_set = {(k, m) for k, m in pairs if k != m}
    emitted = {(k, m) for k, mon in by_outage.items() for m in mon}
    extra = len(emitted - pcp_set)
    report.update(
        contingencies=len(by_outage),
        monitored=len({m for mon in by_outage.values() for m in mon}),
        native_pairs=len(emitted),
        extra_pairs=extra,
    )
    logger.info(
        "--contingency-mode preventive: %d native contingenc%s, %d "
        "(outage, monitored) pair(s) replacing the PCP SD_* pairs "
        "(Contingency.monitored), %d extra",
        len(by_outage),
        "y" if len(by_outage) == 1 else "ies",
        len(emitted),
        extra,
    )
    return report


__all__ = [
    "CONTINGENCY_MODES",
    "RATING_RTOL",
    "classify_security_row",
    "drop_lodf_rating_rows",
    "line_ratings",
    "SD_LIMIT_CHOICES",
    "SECURITY_FAMILY",
    "apply_contingency_options",
    "load_contingency_file",
    "resolve_sd_limits",
    "replaces_rows_one_by_one",
    "restrict_to_pcp_pairs",
    "sd_lodf_pairs",
    "security_families_off",
]
