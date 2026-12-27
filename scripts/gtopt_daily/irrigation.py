# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Irrigation agreements (Laja, Maule) of the PLP base in a daily case.

``plp2gtopt --expand-water-rights`` writes the agreements for the PLP
stages and the PLP start date.  A daily case has other stages and starts
later, so two things have to be carried over:

* **stage sets**: a PAMPL constraint may name PLP stages
  (``for(stage in {30, 31})``, the irrigation-season rules of La
  Invernada).  :func:`remap_stage_sets` rewrites them to the new stages that
  hold most of their hours in those PLP stages.
* **ledgers**: the volume rights are accounts that PLP opens at its first
  stage.  :func:`ledger_states` reads their value at the daily start from
  the published PLP results (``plplajam.csv`` / ``plpmaule.csv`` of
  ``OPLP.zip``), where the inflows of the first month are known and every
  simulation agrees.
"""

from __future__ import annotations

import csv
import io
import re
import zipfile
from collections.abc import Collection, Iterator, Mapping, Sequence
from dataclasses import replace
from pathlib import Path
from typing import Any

import numpy as np

from gtopt_shared.agreement_files import MONTH_END_LIST, AgreementFile

#: Laja ledger (``plplajam.csv``, hm3): gtopt right -> remaining volume.
LAJA_LEDGERS = {
    "laja_vol_der_riego": "vdrf",
    "laja_vol_der_electrico": "vdef",
    "laja_vol_der_mixto": "vdmf",
    "laja_vol_gasto_anticipado": "vgaf",
}
#: Maule ledger (``plpmaule.csv``, 1e3 hm3): gtopt right -> (column, whether
#: PLP accumulates the use, so the remaining volume is ``emax`` minus it).
MAULE_LEDGERS = {
    "maule_vol_gasto_elec_mensual": ("vmgemf", True),
    "maule_vol_gasto_elec_anual": ("vmgeaf", True),
    "maule_vol_gasto_riego_temp": ("vmgrtf", True),
    "maule_vol_compensacion_elec": ("vmdcef", False),
    "invernada_vol_econ": ("vmdeif", False),
}
#: Ordinary-reserve rights (``plpmaule.csv``): granted and used volume.
RESERVE_LEDGERS = {
    "maule_vol_reserva_ord_elec": ("vmdoef", "vmgoef"),
    "maule_vol_reserva_ord_riego": ("vmdorf", "vmgorf"),
}
#: Flow that uses each Laja right in the stage [m3/s].
_LAJA_USE = {
    "laja_vol_der_riego": "qdr",
    "laja_vol_der_electrico": "qde",
    "laja_vol_der_mixto": "qdm",
}
#: PLP stage types (``plpmod.f``) that renew an account when a stage opens.
_MAULE_RENEWALS = {
    "maule_vol_gasto_elec_mensual": ("TipoEtaDE", (1, 2)),
    "maule_vol_gasto_elec_anual": ("TipoEtaDE", (2,)),
    "maule_vol_gasto_riego_temp": ("TipoEtaDR", (2,)),
}
#: Ralco above 710 m: mean level drop of 7 days over the drop of one day.
_WEEK_DROP = (2.8 / 7.0) / 0.6
#: Largest daily mean of the electric extraction [m3/s] (1947 agreement,
#: art. 4); a case in the form of rules carries its own value.
MAULE_ELECTRIC_DAY_MAX = 30.0
#: Daily limit of the Maule electric extraction in the chronological week.
DAILY_ELECTRIC_ROW = "maule_tope_elec_diario"
_DAY_LIMIT = re.compile(r"^param\s+gasto_elec_dia_max\s*=\s*([0-9.eE+-]+)\s*;", re.M)
_MONTH_COUNTER = re.compile(
    r"^constraint\s+maule_ledger_elec_mensual\b[^;]*?\.extraction\s*=\s*([^;]+);",
    re.M,
)
_STAGE_SET = re.compile(r"stage in \{([0-9,\s]+)\}")
_STAGE_PARAM = re.compile(r"within\s+stage\s*:=")


def stage_map(base_stage_of_hour: np.ndarray, stages: Sequence[Any]) -> np.ndarray:
    """``[new stage][base stage]`` hours shared by both layouts."""
    out = np.zeros((len(stages), int(base_stage_of_hour.max()) + 1))
    for i, st in enumerate(stages):
        for block in st.blocks:
            idx, n = np.unique(base_stage_of_hour[list(block)], return_counts=True)
            out[i, idx] += n
    return out


def remap_stage_sets(
    text: str, shared: np.ndarray, base_uids: Sequence[int]
) -> tuple[str, int]:
    """*text* with every ``stage in {...}`` on the new stages; sets changed.

    A new stage belongs to a set when at least half its hours do.  A set
    without any new stage becomes ``{0}`` (no stage has that uid).  Raises
    ``ValueError`` for a stage-indexed parameter table, which would need new
    values.
    """
    if any(_STAGE_PARAM.search(ln.split("#", 1)[0]) for ln in text.splitlines()):
        raise ValueError("PAMPL parameter indexed by PLP stage: not supported")
    column = {int(u): k for k, u in enumerate(base_uids)}
    total = shared.sum(axis=1)

    def swap(m: re.Match[str]) -> str:
        cols = [column[int(x)] for x in m.group(1).split(",") if int(x) in column]
        inside = shared[:, cols].sum(axis=1) if cols else np.zeros(len(total))
        new = [i + 1 for i in np.flatnonzero(2 * inside >= total) if inside[i] > 0]
        return "stage in {" + ", ".join(str(u) for u in new or [0]) + "}"

    return _STAGE_SET.subn(swap, text)


def remap_table_stages(tables: Sequence[dict[str, Any]], shared: np.ndarray) -> int:
    """Move the ``per_stage`` lists of operation tables to the new stages.

    A new stage takes the value of the base stage it shares most hours with.
    Returns the number of lists changed.
    """
    source = shared.argmax(axis=1)
    lists = 0
    for table in tables:
        for name, values in table.get("per_stage", {}).items():
            table["per_stage"][name] = [values[int(k)] for k in source]
            lists += 1
    return lists


def mark_month_ends(tables: Sequence[dict[str, Any]], closes: Sequence[bool]) -> None:
    """Write the month closings of the new stages in the tables that use them.

    The week solved alone keeps the list: a week that ends inside a month is
    not a month end there either.
    """
    for table in tables:
        if MONTH_END_LIST in table.get("per_stage", {}):
            table["per_stage"][MONTH_END_LIST] = [float(c) for c in closes]


def stage_month_ends(stages: Sequence[Any]) -> list[bool]:
    """Whether a calendar month ends in each stage; the last one closes."""
    out = [
        (st.start.year, st.start.month) != (st.end.year, st.end.month) for st in stages
    ]
    return [*out[:-1], True] if out else out


def open_reserve_zone(
    tables: Sequence[dict[str, Any]], states: Mapping[str, float]
) -> bool:
    """Start in the ordinary zone when PLP holds reserve rights that day.

    Else the first stage would grant them again.  False without rights.
    """
    if not RESERVE_LEDGERS.keys() & states.keys():
        return False
    initial = {"normal_prev": 0.0, "elec_dada_prev": 1.0}
    found = False
    for table in tables:
        if table["name"] != "maule_regimen":
            continue
        for item in table.get("inputs", []):
            if item["name"] in initial:
                item["initial"] = initial[item["name"]]
                found = True
    return found


def add_daily_electric_limit(
    system: dict[str, Any],
    files: Sequence[AgreementFile],
    case_dir: Path,
    chronological: Sequence[bool],
) -> tuple[tuple[AgreementFile, ...], float | None]:
    """Maule electric extraction <= its daily maximum, one row per day.

    1947 agreement, art. 4: 30 m3/s as a daily mean, over the extractions of
    the monthly counter.  PLP has no days inside a stage; the chronological
    stages (the PCP week) do.  The row goes to the file of the agreement, so
    the levels without agreements leave it out too.  Returns the files and
    the limit [m3/s]; ``None`` when the case has no Maule agreement or no
    chronological stage.
    """
    out = list(files)
    if not any(chronological):
        return tuple(out), None
    # An older case keeps the agreements in its main JSON: no file of theirs,
    # the rows are in the PAMPL files of the system.
    owned = [(k, name) for k, item in enumerate(out) for name in item.pampl]
    loose = [(None, str(n)) for n in system.get("user_constraint_files") or []]
    for k, name in [*owned, *(loose if not owned else [])]:
        if (path := case_dir / name).is_file():
            text = path.read_text(encoding="utf-8")
            limit, counter = _DAY_LIMIT.search(text), _MONTH_COUNTER.search(text)
            if counter is None:
                continue
            value = float(limit[1]) if limit else MAULE_ELECTRIC_DAY_MAX
            rows = system.setdefault("user_constraint_array", [])
            rows.append(
                {
                    "uid": 1 + max((int(r.get("uid", 0)) for r in rows), default=0),
                    "name": DAILY_ELECTRIC_ROW,
                    "description": "Maule: electric extraction of each day <= "
                    f"{value:g} m3/s, daily mean (1947 agreement, art. 4)",
                    "expression": f"{' '.join(counter[1].split())} <= {24 * value:g}",
                    "constraint_type": "energy",
                    "daily_sum": True,
                    "active_stages": [int(c) for c in chronological],
                }
            )
            if k is None:
                return tuple(out), value
            item = out[k]
            own = {key: frozenset(names) for key, names in item.elements.items()}
            own["user_constraint_array"] = own.get(
                "user_constraint_array", frozenset()
            ) | {DAILY_ELECTRIC_ROW}
            out[k] = replace(item, elements=own)
            return tuple(out), value
    return tuple(out), None


def _segment_at(segments: Sequence[Mapping[str, float]], volume: float) -> int:
    """The segment that holds at *volume*: the last one that starts below."""
    return max(k for k, s in enumerate(segments) if k == 0 or s["volume"] <= volume)


def add_daily_drawdown_limits(
    system: dict[str, Any], chronological: Sequence[bool]
) -> list[dict[str, Any]]:
    """Net drawdown of each day <= the discharge limit at the week start.

    Operation order B-06 of Ralco (slope stability): the lake falls at most
    25 cm per day below 710 m, and 60 cm per day above it with a mean of 2.8 m
    in 7 days.  ``plpralco.dat`` holds the two DAILY values as a flow (its
    segments stand in the ratio 0.60 / 0.25 at their common volume), but PLP
    and ``ReservoirDischargeLimit`` apply them to the mean of the stage.  The
    chronological stages get one row per day and, above the first segment, the
    mean of the week.  Returns one report entry per reservoir.
    """
    out: list[dict[str, Any]] = []
    if not any(chronological):
        return out
    lakes = {r["name"]: r for r in system.get("reservoir_array", [])}
    rows = system.setdefault("user_constraint_array", [])
    active = [int(c) for c in chronological]
    for item in system.get("reservoir_discharge_limit_array", []):
        segments = item.get("segments")
        lake = lakes.get(item.get("reservoir"), {})
        if (
            item.get("applies_to") != "net_drawdown"
            or not segments
            or not isinstance(lake.get("eini"), (int, float))
        ):
            continue
        name, volume = str(lake["name"]), float(lake["eini"])
        k = _segment_at(segments, volume)
        limit = segments[k]["intercept"] + segments[k]["slope"] * volume
        out.append({"reservoir": name, "volume": volume, "m3s": limit})
        # plexos2gtopt has the same rule from the PCP rows: the order replaces it
        rows[:] = [r for r in rows if r.get("name") != f"{name}_descenso_diario"]
        terms = (f"reservoir('{name}').extraction", f"reservoir('{name}').drain")
        uid = 1 + max((int(r.get("uid", 0)) for r in rows), default=0)
        rows.append(
            {
                "uid": uid,
                "name": f"{name}_descenso_diario",
                "description": f"{name}: net drawdown of each day <= {limit:.2f} "
                "m3/s, daily mean (maximum level drop per day)",
                "expression": f"{' + '.join(terms)} <= {24 * limit:.6f}",
                "constraint_type": "energy",
                "daily_sum": True,
                "active_stages": active,
            }
        )
        if k == 0:
            continue
        week = _WEEK_DROP * limit
        out[-1]["week_m3s"] = week
        total = " + ".join(f"sum{{b in stage}} dur[b] * {t}" for t in terms)
        rows.append(
            {
                "uid": uid + 1,
                "name": f"{name}_descenso_semanal",
                "description": f"{name}: mean net drawdown <= {week:.2f} m3/s "
                "(2.8 m in 7 days against 0.6 m in one)",
                "expression": f"{total} <= {week:.6f} * stage.duration",
                "scope": "stage",
                "active_stages": active,
            }
        )
    return out


def _open_result(source: Path, name: str) -> Iterator[list[str]]:
    """Rows of the PLP result *name* in a directory or an ``OPLP.zip``."""
    if source.is_dir():
        with (source / name).open(encoding="latin-1", newline="") as fh:
            yield from csv.reader(fh, skipinitialspace=True)
        return
    with zipfile.ZipFile(source) as zf, zf.open(name) as raw:
        yield from csv.reader(
            io.TextIOWrapper(raw, encoding="latin-1"), skipinitialspace=True
        )


def _stage_ends(
    source: Path, name: str, columns: Collection[str], stages: Collection[int]
) -> dict[tuple[int, str], float]:
    """Stage-end value of the *columns* the file has.

    Raises when the simulations differ.
    """
    rows = _open_result(source, name)
    head = [h.strip() for h in next(rows)]
    at = {c: head.index(c) for c in columns if c in head}
    stage = head.index("Etapa")
    out: dict[tuple[int, str], float] = {}
    for row in rows:
        s = int(row[stage])
        if s not in stages:
            continue
        for c, k in at.items():
            v = float(row[k])
            if abs(out.setdefault((s, c), v) - v) > 1e-9 * max(1.0, abs(v)):
                raise ValueError(
                    f"{name}: {c} of stage {s} differs between simulations: the "
                    "daily start is after the known weeks of this PLP"
                )
    return out


def ledger_states(
    source: Path,
    rights: Sequence[Mapping[str, Any]],
    stage: int,
    fraction: float,
    hours: float = 0.0,
) -> dict[str, float]:
    """``{right: volume}`` at *fraction* of the PLP stage *stage* (1-based).

    Linear between the stage-end values of the PLP results; the start of
    the first stage is the right's own ``eini``.  An account that PLP renews
    when the stage opens (month, year, irrigation season) starts it renewed:
    full, or the balance at its end plus the use of its *hours*.  The
    ordinary-reserve rights are there only while PLP holds some.
    """
    ends = {stage - 1, stage}
    laja = _stage_ends(
        source,
        "plplajam.csv",
        {*LAJA_LEDGERS.values(), "TipoEtaGM"},
        ends,
    )
    maule = _stage_ends(
        source,
        "plpmaule.csv",
        {c for c, _ in MAULE_LEDGERS.values()}
        | {c for pair in RESERVE_LEDGERS.values() for c in pair}
        | {c for c, _ in _MAULE_RENEWALS.values()},
        ends,
    )
    laja_type = laja.get((stage, "TipoEtaGM")) if stage > 1 else None
    if laja_type == 3:
        # Only the stage that opens the season needs the flows: they may
        # differ between simulations where the balances do not.
        laja |= _stage_ends(source, "plplajam.csv", set(_LAJA_USE.values()), {stage})

    def renewed(name: str) -> bool:
        column, kinds = _MAULE_RENEWALS.get(name, ("", ()))
        return stage > 1 and maule.get((stage, column)) in kinds

    out: dict[str, float] = {}
    for right in rights:
        name = str(right["name"])
        if name in LAJA_LEDGERS:
            values = [laja.get((s, LAJA_LEDGERS[name])) for s in (stage - 1, stage)]
            if name in _LAJA_USE and laja_type == 3 and values[1] is not None:
                use = laja.get((stage, _LAJA_USE[name]), 0.0)
                values[0] = values[1] + use * 0.0036 * hours
            elif name not in _LAJA_USE and laja_type == 4:
                values[0] = 0.0
        elif name in MAULE_LEDGERS:
            col, spent = MAULE_LEDGERS[name]
            values = []
            for s in (stage - 1, stage):
                v = maule.get((s, col))
                if v is not None:
                    v = 1000.0 * v
                    if spent:
                        v = _first(right["emax"]) - v
                values.append(v)
            if renewed(name):
                values[0] = _first(right["emax"])
        elif name in RESERVE_LEDGERS:
            granted, used = RESERVE_LEDGERS[name]
            if maule.get((stage, granted), 0.0) <= 0.0:
                continue
            values = [
                1000.0 * (maule[s, granted] - maule[s, used])
                if maule.get((s, granted), 0.0) > 0.0
                else None
                for s in (stage - 1, stage)
            ]
            if values[0] is None or maule.get((stage, "TipoEtaDE")) == 2:
                values[0] = values[1]  # granted in this stage
        else:
            continue
        before, after = values
        if after is None:
            raise ValueError(f"no PLP stage {stage} in the results of {source}")
        if before is None:
            before = float(right.get("eini", 0.0))
        out[name] = max(0.0, before + fraction * (after - before))
    return out


def _first(value: Any) -> float:
    """First number of a scalar or nested schedule."""
    while isinstance(value, list):
        value = value[0]
    return float(value)
