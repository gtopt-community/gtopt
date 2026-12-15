"""Tests for the reservoir spill destination / mode converter options.

* ``--spill-destination`` (default ``sink``): reservoir spill leaves the
  system at zero cost; ``downstream`` restores PLP's ``ser_ver`` routing.
* ``--spill-downstream NAMES``: per-reservoir downstream exceptions.
* ``--spill-mode {free,overflow,overflow_mip}``: ``Reservoir.spill_mode``;
  overflow modes map plpvrebemb ``VolReb`` to ``spill_crest``.
* ``--ralco-net-drawdown``: plpralco limits with ``applies_to =
  net_drawdown``.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any, Dict, List, Optional

import pandas as pd
import pytest

from ..junction_writer import (
    _SPILLWAY_TABLE,
    SPILLWAY_CAPACITY_FALLBACK,
    JunctionWriter,
    _outlet_capacity_table,
    _spillway_capacity_table,
    _spillway_key,
)
from ..main import make_parser
from .test_junction_writer import MockCentralParser
from .test_vrebemb_as_sink import _embalse_in_network


class _MockVrebemb:  # pylint: disable=too-few-public-methods
    """plpvrebemb stand-in: ``get_item_by_name`` / ``get_cost`` from dicts."""

    def __init__(self, volumes: Dict[str, float]):
        """Initialise with central name -> VolReb (raw 10^3 m3)."""
        self._volumes = volumes

    def get_item_by_name(self, name: str) -> Optional[Dict[str, Any]]:
        """Return the vrebemb item of ``name`` (or None)."""
        if name not in self._volumes:
            return None
        return {"name": name, "volume": self._volumes[name], "cost": 50.0}

    def get_cost(self, name: str) -> Optional[float]:
        """Return the Costo de Rebalse of ``name`` (or None)."""
        return 50.0 if name in self._volumes else None


class _MockRalco:  # pylint: disable=too-few-public-methods
    """plpralco stand-in exposing ``reservoir_discharge_limits``."""

    def __init__(self, entries: List[Dict[str, Any]]):
        """Initialise with the parsed discharge-limit entries."""
        self.reservoir_discharge_limits = entries


def _cascade() -> List[Dict[str, Any]]:
    """Two-reservoir cascade: Up spills (ser_ver) into Down; Down to sea."""
    up = _embalse_in_network("Up", 1, ser_hid=2, ser_ver=2)
    up["energy_scale"] = 0.001  # raw 10^3 m3 -> hm3
    down = _embalse_in_network("Down", 2, ser_hid=0, ser_ver=0)
    return [up, down]


def _run(
    centrals: List[Dict[str, Any]],
    options: Optional[Dict[str, Any]] = None,
    **parsers: Any,
) -> Dict[str, Any]:
    """Run JunctionWriter with ``options``; return the system dict."""
    base: Dict[str, Any] = {"drop_spillway_waterway": False}
    base.update(options or {})
    writer = JunctionWriter(
        central_parser=MockCentralParser(centrals), options=base, **parsers
    )
    result = writer.to_json_array()
    assert result
    return result[0]


def _rsv(system: Dict[str, Any], name: str) -> Dict[str, Any]:
    """Return the reservoir named ``name``."""
    return next(r for r in system["reservoir_array"] if r["name"] == name)


def test_default_spill_goes_to_sink() -> None:
    """Default: free drain, no spill_junction (water leaves the system)."""
    system = _run(_cascade())
    up = _rsv(system, "Up")
    assert up["spillway_cost"] == 0.0
    assert "spill_junction" not in up
    assert "spill_mode" not in up


def test_downstream_destination_routes_to_ser_ver() -> None:
    """``spill_destination = downstream``: PLP ``qv`` chain restored."""
    system = _run(_cascade(), {"spill_destination": "downstream"})
    assert _rsv(system, "Up")["spill_junction"] == "Down"


def test_spill_downstream_matches_cl_prefixed_names() -> None:
    """``CL_PEHUENCHE`` in the list matches the PLP central ``PEHUENCHE``."""
    writer = JunctionWriter(
        central_parser=MockCentralParser([]),
        options={"spill_downstream": "cl_up"},
    )
    assert writer._spill_routed_downstream("UP")  # noqa: SLF001
    assert not writer._spill_routed_downstream("RALCO")  # noqa: SLF001


def test_spill_downstream_exception_list() -> None:
    """``spill_downstream`` routes only the listed reservoirs (any case)."""
    system = _run(_cascade(), {"spill_downstream": " up ,Other"})
    assert _rsv(system, "Up")["spill_junction"] == "Down"
    system = _run(_cascade(), {"spill_downstream": "Other"})
    assert "spill_junction" not in _rsv(system, "Up")


def test_vertmax_reservoir_spills_on_drain_under_sink() -> None:
    """VertMax>0: sink mode drops the ``_ver`` arc, drain capped at VertMax."""
    up = _embalse_in_network("Up", 1, ser_hid=2, ser_ver=2, vert_max=300.0)
    down = _embalse_in_network("Down", 2, ser_hid=0, ser_ver=0)
    system = _run([up, down])
    res = _rsv(system, "Up")
    assert res["spillway_cost"] == 0.0
    assert res["spillway_capacity"] == 300.0
    assert "spill_junction" not in res
    assert not [w for w in system["waterway_array"] if "_ver" in w["name"]]

    legacy = _run([up, down], {"spill_destination": "downstream"})
    assert "spillway_cost" not in _rsv(legacy, "Up")
    assert [w for w in legacy["waterway_array"] if w["name"].startswith("Up_ver")]


def test_plp_no_limit_vertmax_uses_fallback_capacity() -> None:
    """A PLP "no limit" VertMax sentinel is not a capacity: the fallback is."""
    up = _embalse_in_network("Up", 1, ser_hid=0, ser_ver=0, vert_max=99999.0)
    res = _rsv(_run([up]), "Up")
    assert res["spillway_cost"] == 0.0
    assert res["spillway_capacity"] == SPILLWAY_CAPACITY_FALLBACK


def test_spillway_capacity_from_cited_table() -> None:
    """A reservoir in data/cl_spillway_capacity.csv takes the cited value."""
    table = _spillway_capacity_table()
    assert table["RALCO"] == pytest.approx(6700.0)
    ralco = _embalse_in_network("RALCO", 1, ser_hid=0, ser_ver=0, vert_max=0.0)
    res = _rsv(_run([ralco]), "RALCO")
    assert res["spillway_capacity"] == pytest.approx(6700.0)
    assert _spillway_key("CL_Ralco") == "RALCO"


def test_spillway_capacity_table_rows_are_cited() -> None:
    """Every table row carries a positive capacity, a source URL and a date."""
    table = pd.read_csv(_SPILLWAY_TABLE)
    assert list(table.columns[:4]) == ["name", "capacity_m3s", "source_url", "date"]
    assert (table["capacity_m3s"] > 0).all()
    assert table["source_url"].str.startswith("https://").all()
    assert table["date"].notna().all()


def test_spillway_capacity_missing_table(tmp_path: Path) -> None:
    """A missing table reads as empty (every drain then uses the fallback)."""
    assert not _spillway_capacity_table(tmp_path / "absent.csv")


@pytest.mark.parametrize(
    ("mode", "vert_max", "expected"),
    [
        ("source", 250.0, 250.0),  # PLP VertMax first
        ("legal", 250.0, SPILLWAY_CAPACITY_FALLBACK),  # 6000 everywhere
        ("legal", 0.0, SPILLWAY_CAPACITY_FALLBACK),
        ("none", 250.0, 250.0),  # legacy: VertMax only
        ("none", 0.0, None),  # legacy: C++ default (field omitted)
    ],
)
def test_spillway_capacity_modes(
    mode: str, vert_max: float, expected: float | None
) -> None:
    """--spillway-capacity source|legal|none picks the drain capacity."""
    ralco = _embalse_in_network("RALCO", 1, ser_hid=0, ser_ver=0, vert_max=vert_max)
    res = _rsv(_run([ralco], {"spillway_capacity": mode}), "RALCO")
    assert res.get("spillway_capacity") == expected


@pytest.mark.parametrize("mode", ["overflow", "overflow_mip"])
def test_overflow_mode_maps_volreb_to_crest(mode: str) -> None:
    """Overflow modes write spill_mode and VolReb (scaled) as spill_crest."""
    system = _run(
        _cascade(),
        {"spill_mode": mode},
        vrebemb_parser=_MockVrebemb({"Up": 400_000.0}),
    )
    up = _rsv(system, "Up")
    assert up["spill_mode"] == mode
    assert up["spill_crest"] == pytest.approx(400.0)
    down = _rsv(system, "Down")
    assert down["spill_mode"] == mode
    assert "spill_crest" not in down  # not in plpvrebemb: crest = emax


def test_overflow_crest_at_or_above_emax_is_omitted() -> None:
    """A VolReb at/above emax adds nothing (the crest defaults to emax)."""
    system = _run(
        _cascade(),
        {"spill_mode": "overflow"},
        vrebemb_parser=_MockVrebemb({"Up": 900_000.0}),
    )
    assert "spill_crest" not in _rsv(system, "Up")


def test_overflow_mode_without_vrebemb() -> None:
    """No plpvrebemb at all: spill_mode only."""
    up = _rsv(_run(_cascade(), {"spill_mode": "overflow"}), "Up")
    assert up["spill_mode"] == "overflow"
    assert "spill_crest" not in up


def test_overflow_mode_vertmax_reservoir_uses_drain() -> None:
    """Under an overflow mode a VertMax>0 reservoir spills on its drain,
    routed downstream when asked (the drain is what spill_mode governs)."""
    up = _embalse_in_network("Up", 1, ser_hid=2, ser_ver=2, vert_max=300.0)
    down = _embalse_in_network("Down", 2, ser_hid=0, ser_ver=0)
    system = _run(
        [up, down], {"spill_mode": "overflow", "spill_destination": "downstream"}
    )
    res = _rsv(system, "Up")
    assert res["spill_mode"] == "overflow"
    assert res["spillway_capacity"] == 300.0
    assert res["spill_junction"] == "Down"


def _ralco_system(options: Dict[str, Any]) -> Dict[str, Any]:
    """RALCO-like reservoir with a plpralco discharge limit."""
    rsv = _embalse_in_network("RALCO", 1, ser_hid=0, ser_ver=0)
    ralco = _MockRalco(
        [
            {
                "reservoir": "RALCO",
                "segments": [{"volume": 0.0, "slope": 0.0699, "intercept": 15.8}],
            }
        ]
    )
    return _run([rsv], options, ralco_parser=ralco)


def _ddls(system: Dict[str, Any]) -> List[Dict[str, Any]]:
    """All discharge limits, top-level or embedded in reservoirs."""
    out = list(system.get("reservoir_discharge_limit_array", []))
    for res in system["reservoir_array"]:
        out.extend(res.get("discharge_limit", []))
    return out


def test_ralco_net_drawdown_flag() -> None:
    """``ralco_net_drawdown``: applies_to = net_drawdown, no flow ref."""
    ddls = _ddls(_ralco_system({"ralco_net_drawdown": True}))
    assert len(ddls) == 1
    assert ddls[0]["applies_to"] == "net_drawdown"
    assert "waterway" not in ddls[0] and "turbine" not in ddls[0]
    assert ddls[0]["segments"][0]["intercept"] == 15.8


def test_ralco_default_needs_a_turbine_flow_source() -> None:
    """Default (turbine scope): without a turbine flow source the limit is
    skipped — only net_drawdown can cap a reservoir with no turbine ref."""
    assert not _ddls(_ralco_system({}))


def test_cli_defaults_and_flags() -> None:
    """CLI: sink / free / turbine defaults; the flags parse."""
    parser = make_parser()
    args = parser.parse_args(["-i", "x"])
    assert args.spill_destination == "sink"
    assert args.spill_downstream == "PEHUENCHE,PANGUE,PILMAIQUEN,CIPRESES"
    assert (
        parser.parse_args(["-i", "x", "--spill-downstream", ""]).spill_downstream == []
    )
    # Repeatable, comma lists accumulate; the first occurrence drops the default.
    assert parser.parse_args(
        ["-i", "x", "--spill-downstream", "A,B", "--spill-downstream", "C"]
    ).spill_downstream == ["A", "B", "C"]
    assert args.spill_mode == "free"
    assert args.spillway_capacity == "source"
    assert args.ralco_net_drawdown is False
    assert args.plp_spill_costs is False
    args = parser.parse_args(
        [
            "-i",
            "x",
            "--spill-destination",
            "downstream",
            "--spill-downstream",
            "RALCO,PEHUENCHE",
            "--spill-mode",
            "overflow",
            "--ralco-net-drawdown",
        ]
    )
    assert args.spill_destination == "downstream"
    assert args.spill_downstream == ["RALCO", "PEHUENCHE"]
    assert args.spill_mode == "overflow"
    assert args.ralco_net_drawdown is True


def test_build_options_plumbs_the_flags() -> None:
    """``build_options`` forwards the four options to the writers."""
    from ..main import build_options  # noqa: PLC0415

    parser = make_parser()
    args = parser.parse_args(
        [
            "-i",
            "x",
            "--spill-mode",
            "overflow",
            "--spill-downstream",
            "A",
            "--spillway-capacity",
            "legal",
        ]
    )
    opts = build_options(args)
    assert opts["spill_destination"] == "sink"
    assert opts["spill_downstream"] == "A"
    assert opts["spill_mode"] == "overflow"
    assert opts["ralco_net_drawdown"] is False
    assert opts["spillway_capacity"] == "legal"


def test_overflow_mode_is_cost_free_even_with_plp_spill_costs() -> None:
    """spill_mode=overflow never carries the Costo de Rebalse."""
    system = _run(
        _cascade(),
        {"spill_mode": "overflow", "plp_spill_costs": True},
        vrebemb_parser=_MockVrebemb({"Up": 400_000.0}),
    )
    for name in ("Up", "Down"):
        assert _rsv(system, name)["spillway_cost"] == 0.0


def test_default_emits_no_penalised_rebalse() -> None:
    """Default: zero-cost drain, no crest / spill_mode, no rebalse slack."""
    system = _run(_cascade(), vrebemb_parser=_MockVrebemb({"Up": 400_000.0}))
    up = _rsv(system, "Up")
    assert up["spillway_cost"] == 0.0
    assert "spill_mode" not in up
    assert "spill_crest" not in up
    assert "soft_emax" not in up


def _maule() -> List[Dict[str, Any]]:
    """PEHUENCHE spills (SerVer) to CMNTronco; COLBUN is downstream."""
    peh = _embalse_in_network("PEHUENCHE", 21, ser_hid=28, ser_ver=22)
    cmn = _embalse_in_network("CMNTronco", 22, ser_hid=28, ser_ver=28)
    col = _embalse_in_network("COLBUN", 28, ser_hid=0, ser_ver=0)
    return [peh, cmn, col]


@pytest.mark.parametrize(
    ("route", "target"), [("direct", "COLBUN"), ("plp", "CMNTronco")]
)
def test_pehuenche_spill_route(route: str, target: str) -> None:
    """--pehuenche-spill-route: direct to COLBUN, or PLP SerVer CMNTronco."""
    system = _run(
        _maule(),
        {"spill_downstream": "PEHUENCHE", "pehuenche_spill_route": route},
    )
    assert _rsv(system, "PEHUENCHE")["spill_junction"] == target


def test_pehuenche_direct_without_colbun_keeps_plp_target() -> None:
    """No COLBUN junction in the case: the PLP SerVer target stays."""
    peh = _embalse_in_network("PEHUENCHE", 21, ser_hid=0, ser_ver=22)
    cmn = _embalse_in_network("CMNTronco", 22, ser_hid=0, ser_ver=0)
    system = _run([peh, cmn], {"spill_downstream": "PEHUENCHE"})
    assert _rsv(system, "PEHUENCHE")["spill_junction"] == "CMNTronco"


def _cipreses() -> List[Dict[str, Any]]:
    """CIPRESES spills (SerVer) to B_C_Isla."""
    cip = _embalse_in_network("CIPRESES", 6, ser_hid=9, ser_ver=9)
    isla = _embalse_in_network("B_C_Isla", 9, ser_hid=0, ser_ver=0)
    return [cip, isla]


def test_cipreses_outlet_plp_default_has_no_outlet() -> None:
    """Default 'plp': no outlet waterway; the drain carries the release."""
    system = _run(_cipreses())
    assert not any(w["name"] == "CIPRESES_outlet" for w in system["waterway_array"])
    assert _rsv(system, "CIPRESES")["spillway_capacity"] == pytest.approx(400.0)


def test_cipreses_outlet_capped_needs_a_cited_capacity() -> None:
    """'capped' without a cited outlet capacity is an error (table empty)."""
    assert not _outlet_capacity_table()
    with pytest.raises(ValueError, match="cited CIPRESES outlet"):
        _run(_cipreses(), {"cipreses_outlet": "capped"})


def test_cipreses_outlet_capped(monkeypatch: pytest.MonkeyPatch) -> None:
    """'capped': cost-free outlet waterway at the cited capacity + overflow."""
    from .. import junction_writer as jw  # noqa: PLC0415

    monkeypatch.setattr(jw, "_outlet_capacity_table", lambda: {"CIPRESES": 75.0})
    system = _run(_cipreses(), {"cipreses_outlet": "capped"})
    outlet = next(w for w in system["waterway_array"] if w["name"] == "CIPRESES_outlet")
    assert outlet["junction_a"] == "CIPRESES"
    assert outlet["junction_b"] == "B_C_Isla"
    assert outlet["fmax"] == pytest.approx(75.0)
    assert "fcost" not in outlet
    cip = _rsv(system, "CIPRESES")
    assert cip["spill_mode"] == "overflow"
    assert cip["spillway_cost"] == 0.0


def test_cipreses_outlet_capped_needs_a_target(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """'capped' with no SerVer junction is an error."""
    from .. import junction_writer as jw  # noqa: PLC0415

    monkeypatch.setattr(jw, "_outlet_capacity_table", lambda: {"CIPRESES": 75.0})
    cip = _embalse_in_network("CIPRESES", 6, ser_hid=0, ser_ver=0)
    with pytest.raises(ValueError, match="SerVer junction"):
        _run([cip], {"cipreses_outlet": "capped"})


def test_new_route_flags_parse() -> None:
    """CLI defaults: direct Pehuenche route, PLP Cipreses outlet."""
    from ..main import build_options  # noqa: PLC0415

    args = make_parser().parse_args(["-i", "x"])
    assert args.pehuenche_spill_route == "direct"
    assert args.cipreses_outlet == "plp"
    opts = build_options(
        make_parser().parse_args(
            ["-i", "x", "--pehuenche-spill-route", "plp", "--cipreses-outlet", "capped"]
        )
    )
    assert opts["pehuenche_spill_route"] == "plp"
    assert opts["cipreses_outlet"] == "capped"
