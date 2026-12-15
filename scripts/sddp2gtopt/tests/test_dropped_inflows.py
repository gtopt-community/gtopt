"""Inflow stations of plants never built in the horizon.

A dropped plant's natural inflow still reaches the river.  Its station is
routed to the next in-service plant downstream only when that plant's own
station carries no flow in ``hinflw``: a dead downstream gauge cannot
already contain the lateral series (COES' Machupicchu, own station all
zero, receives the Vilcanota flow recorded at the never-built upstream
plants' stations), while a downstream plant with its own record may
already include it (UPME's EXPHid3A inside PESCADERO) and is never
double-counted.  With no in-service plant downstream the station is not
modelled and listed in the conversion notes.
"""

from __future__ import annotations

import re
import shutil
from pathlib import Path
from typing import Any

from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"

_HEADER = (
    "!NUM ...Nombre... .PV. .VAA .TAA #Uni Tipo ....Pot .FPMed. .QMin.. "
    ".QMax.. .VMin.. .VMax.. .VInic. Min.V+T ..VNC.. ..ICP.. ...IH.."
)

# code, name, station, VAA, TAA, tipo, pot, fp, qmax, vmin, vmax
# Embalse (existing) <- Futura (never built, Tipo 1) <- Futura2 (never
# built, VAA -> Futura: the downstream chain crosses another dropped
# plant).  Barren (never built, no downstream) has nowhere to route.
_PLANTS = [
    (9101, "Embalse", 701, "", "", 0, "50.", "1.0", "50.", "10.", "110."),
    (9102, "Pasada", 702, "", "", 0, "30.", "0.8", "40.", "0.", "0."),
    (9103, "Futura", 703, 9101, 9101, 1, "20.", "1.0", "20.", "0.", "0."),
    (9104, "Futura2", 704, 9103, 9103, 1, "10.", "1.0", "10.", "0.", "0."),
    (9105, "Barren", 705, "", "", 1, "10.", "1.0", "10.", "0.", "0."),
]

# station -> yearly base [m³/s] for the fixture hinflw.dat (2000-2004)
_SERIES = {
    701: [10.50, 12.50, 14.50, 16.50, 18.50],  # live gauge
    702: [5.25, 6.25, 7.25, 8.25, 9.25],
    703: [3.00, 4.00, 4.50, 5.00, 5.50],
    704: [2.00, 2.50, 2.75, 3.00, 3.25],
    705: [1.00, 1.00, 1.00, 1.00, 1.00],
}


def _row(values: list[object]) -> str:
    """Right-align each value at the end column of its header token."""
    ends = [m.end() for m in re.finditer(r"\S+", _HEADER)]
    buf = [" "] * (ends[-1] + 1)
    for i, v in enumerate(values):
        s = str(v)
        if i == 1:  # name: left-justified after NUM
            buf[5 : 5 + len(s)] = list(s)
            continue
        buf[ends[i] - len(s) : ends[i]] = list(s)
    return "".join(buf).rstrip()


def _hinflw(zero: set[int]) -> str:
    stations = sorted(_SERIES)
    years = range(2000, 2005)
    lines = [" 1/2000" + "".join(f"{s:>7d}" for s in stations)]
    for month in range(1, 13):
        for y_i, year in enumerate(years):
            row = [f"{month:2d}/{year}"]
            for s in stations:
                v = 0.0 if s in zero else _SERIES[s][y_i]
                row.append(f"{v:7.2f}")
            lines.append("".join(row))
    return "\n".join(lines) + "\n"


def _case_dir(tmp_path: Path, zero: set[int] | None = None) -> Path:
    d = tmp_path / "case"
    shutil.copytree(CASE, d)
    rows = [_HEADER]
    for code, name, pv, vaa, taa, tipo, pot, fp, qmax, vmin, vmax in _PLANTS:
        rows.append(
            _row(
                [
                    code,
                    name,
                    pv or "",
                    vaa,
                    taa,
                    1,
                    tipo,
                    pot,
                    fp,
                    "0.",
                    qmax,
                    vmin,
                    vmax,
                    "0.",
                    "0.",
                    0,
                    "0.",
                    "0.",
                ]
            )
        )
    (d / "chidrott.dat").write_text("\n".join(rows) + "\n", encoding="latin-1")
    (d / "hinflw.dat").write_text(_hinflw(zero or set()), encoding="latin-1")
    return d


def _by_name(planning: dict[str, Any], arr: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in planning["system"].get(arr, [])}


def test_station_not_routed_when_target_has_own_inflow(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path))
    by = {h.name: h for h in case.hydros}
    # Embalse's gauge 701 is live: Futura's station stays unmodelled.
    assert by["Embalse"].extra_stations == []
    assert sorted(case.inflows) == [701, 702]
    planning, _sink = build_sddp_planning(case, name="gate")
    flows = _by_name(planning, "flow_array")
    assert set(flows) == {"in_Embalse", "in_Pasada"}
    assert any(
        "Futura (station 703" in note and "Embalse has its own inflow" in note
        for note in case.skipped
    )


def test_station_routed_to_dead_gauge(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path, zero={701}))
    by = {h.name: h for h in case.hydros}
    # Embalse's gauge is dead: Futura and Futura2 (chain through Futura)
    # are routed down; Barren has no in-service downstream and is noted.
    assert sorted(by["Embalse"].extra_stations) == [703, 704]
    assert sorted(case.inflows) == [701, 702, 703, 704]
    planning, sink = build_sddp_planning(case, name="route")
    flows = _by_name(planning, "flow_array")
    assert set(flows) == {"in_Embalse", "in_Pasada"}
    tab = sink.rows[("Flow", "discharge")]
    uid = flows["in_Embalse"]["uid"]
    values = [v for u, v in zip(tab["uid"], tab["value"]) if u == uid]
    # 703 (4-5 m³/s) + 704 (2.5-3 m³/s) over the 2001-2003 replay years;
    # own gauge 701 contributes nothing.
    assert min(values) > 6.0
    assert max(values) < 8.5
    assert any(
        "routed" in note and "Futura (station 703)" in note for note in case.skipped
    )
    assert any("Barren (station 705)" in note for note in case.skipped)
