# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integration: the shipped relocation table on the CEN PLP 2026-10 base.

The PLP input set IPLP20261006 (the base of the audit) is
not redistributed here.  Point ``GTOPT_CEN_PLP_2026_10`` at its
directory, or provide it in the case repository as
``$GTOPT_CASES_DIR/chile/medium_long_term/plp_2026-10/source``; the test
skips otherwise.

Checks, on the parsed data (no conversion, no solve): the clean default
applies the 17 ``high`` corrections and the crossed-charge swap; only
the bars of the applied moves change their installed MW, by exactly the
moved MW; total MW is conserved; a second pass changes nothing.
"""

from __future__ import annotations

import os
from collections import defaultdict
from pathlib import Path
from typing import Any

import pytest

from ..central_relocation import apply_central_relocation
from ..plp_parser import PLPParser

_CLEAN = {
    "relocate_centrals": "default",
    "relocate_min_confidence": "high",
    "fix_battery_bus": "cnfce",
    "fix_battery_charge": "on",
}


def _case_dir() -> Path:
    env = os.environ.get("GTOPT_CEN_PLP_2026_10")
    candidates = [Path(env)] if env else []
    cases = os.environ.get("GTOPT_CASES_DIR")
    if cases:
        candidates.append(
            Path(cases) / "chile" / "medium_long_term" / "plp_2026-10" / "source"
        )
    found = next(
        (
            cand
            for cand in candidates
            if (cand / "plpcnfce.dat").exists() or (cand / "plpcnfce.dat.xz").exists()
        ),
        None,
    )
    if found is None:
        pytest.skip("CEN PLP 2026-10 not available (GTOPT_CEN_PLP_2026_10)")
    return found


def _mw_by_bar(parsed: dict[str, Any]) -> dict[int, float]:
    """Installed MW per bar as the converter emits it."""
    cenbat = {
        b["name"]: b for b in getattr(parsed.get("battery_parser"), "batteries", [])
    }
    out: dict[int, float] = defaultdict(float)
    for central in parsed["central_parser"].centrals:
        name = central["name"]
        if central.get("type") == "falla" or name.endswith("_LOAD"):
            continue
        bus = int(cenbat[name]["bus"]) if name in cenbat else int(central["bus"])
        if bus > 0:
            out[bus] += float(central.get("pmax", 0.0) or 0.0)
    return dict(out)


@pytest.mark.integration
def test_cen_2026_10_only_listed_bars_change() -> None:
    parser = PLPParser({"input_dir": _case_dir()})
    parser.parse_all()
    parsed = parser.parsed_data
    names = {b["number"]: b["name"] for b in parsed["bus_parser"].buses}
    before = _mw_by_bar(parsed)

    report = apply_central_relocation(parsed, _CLEAN)
    assert report is not None
    after = _mw_by_bar(parsed)

    primaries = [m for m in report["moves"] if not m.get("follows")]
    assert len(primaries) == 17
    assert report["summary"]["battery_bus_defect"]["count"] == 3
    assert isinstance(report["stale"], list) and not report["stale"]
    assert {s["battery"] for s in report["charge_swaps"]} == {
        "BAT_PLANCHON_FV",
        "BAT_ISIDORA_SOLAR_FV",
    }

    expected: dict[str, float] = defaultdict(float)
    for move in report["moves"]:
        if move["central"].endswith("_LOAD"):
            continue
        expected[move["from_bar"]] -= move["mw"]
        expected[move["to_bar"]] += move["mw"]
    changed = {
        names[bus]: after.get(bus, 0.0) - before.get(bus, 0.0)
        for bus in set(before) | set(after)
        if abs(after.get(bus, 0.0) - before.get(bus, 0.0)) > 1e-9
    }
    listed = {name for name, delta in expected.items() if abs(delta) > 1e-9}
    assert set(changed) == listed
    for name, delta in changed.items():
        assert delta == pytest.approx(expected[name]), name
    assert sum(after.values()) == pytest.approx(sum(before.values()))

    again = apply_central_relocation(parsed, _CLEAN)
    assert again is not None
    assert (
        isinstance(again["moves"], list)
        and not again["moves"]
        and isinstance(again["charge_swaps"], list)
        and not again["charge_swaps"]
    )
    assert _mw_by_bar(parsed) == after
