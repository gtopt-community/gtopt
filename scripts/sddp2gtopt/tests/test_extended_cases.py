"""Smoke + scope tests for the upstream PSR sample cases.

`case1`, `case2`, `case3` come from `psrenergy/PSRClassesInterface.jl`
under MPL-2.0.  They are larger and more diverse than `case0` and
exercise PSR collections that v0 deliberately does not handle yet
(``PSRBus`` topology, multi-system, ``PSRBattery``, ``PSRGenerator``,
``PSRSerie`` transmission lines).  These tests therefore verify two
things only:

1. The loader can ingest the JSON without raising — proving the
   schema-agnostic design holds against real-world cases.
2. The converter recognises that the case is out of v0 scope and
   either rejects with a clear ``ValueError`` (multi-system) or runs
   without error when v0 happens to be sufficient.

Once v1+ implementations land, these tests will be lifted to cover
end-to-end conversion.
"""

from __future__ import annotations

from collections.abc import Iterator
from pathlib import Path

import pytest

from sddp2gtopt.parsers import (
    parse_demands,
    parse_hydro_plants,
    parse_study,
    parse_systems,
    parse_thermal_plants,
)
from sddp2gtopt.psrclasses_loader import PsrClassesLoader
from sddp2gtopt.sddp2gtopt import convert_sddp_case, validate_sddp_case


def _plan_jsons(out_dir: Path) -> Iterator[Path]:
    """Planning JSONs in *out_dir*, without the gtopt_case.cred.json sidecar."""
    return (p for p in out_dir.glob("*.json") if not p.name.endswith(".cred.json"))


# --- case1 (IEEE-123) -------------------------------------------------


def test_case1_loader_smoke(psri_case1_dir: Path) -> None:
    """The IEEE-123 case parses without raising."""
    loader = PsrClassesLoader.from_case_dir(psri_case1_dir)
    # Sanity: collection cardinalities documented in the upstream README.
    assert loader.count("PSRBus") == 129
    assert loader.count("PSRSerie") == 130  # transmission lines
    assert loader.count("PSRTransformer") == 4
    assert loader.count("PSRBattery") == 3
    assert loader.count("PSRGenerator") == 9
    assert loader.count("PSRSystem") == 1


def test_case1_validate_passes(psri_case1_dir: Path) -> None:
    """v0's ``--validate`` only checks Study + System presence."""
    assert validate_sddp_case({"input_dir": psri_case1_dir}) is True


def test_case1_thermal_only_subset_parses(psri_case1_dir: Path) -> None:
    """Even though we cannot convert IEEE-123 yet, our parsers must
    not blow up on its data — they should ignore unknown collections
    and surface what they understand.
    """
    loader = PsrClassesLoader.from_case_dir(psri_case1_dir)
    study = parse_study(loader)
    assert study.num_systems == 1
    systems = parse_systems(loader)
    assert len(systems) == 1
    # case1 puts thermals in PSRThermalPlant *and* the renewable mix
    # in PSRGenerator (which v0 doesn't yet read), so the thermal
    # parser sees only the PSRThermalPlant subset.
    thermals = parse_thermal_plants(loader)
    assert len(thermals) == 5


def test_case1_demand_parser_handles_85_loads(psri_case1_dir: Path) -> None:
    """case1 has both ``PSRDemand`` (1 entity) and 85 ``PSRLoad``
    rows — the latter is per-bus disaggregation.  v0 reads only
    ``PSRDemand`` and its segment.
    """
    loader = PsrClassesLoader.from_case_dir(psri_case1_dir)
    demands = parse_demands(loader)
    assert len(demands) == 1
    assert demands[0].name == "LOAD"


# --- case2 / case3 (multi-system hydrothermal) -----------------------


@pytest.mark.parametrize("fixture_name", ["psri_case2_dir", "psri_case3_dir"])
def test_multi_system_cases_convert_to_multi_bus(
    fixture_name: str, request: pytest.FixtureRequest, tmp_path: Path
) -> None:
    """Post-2026-05-16: multi-system cases are accepted and produce a
    multi-bus planning (one ``Bus`` per ``PSRSystem``, ``use_single_bus
    = false``).  Interconnection lines between systems remain a v4+
    item — for now the converted LP is a set of disjoint subproblems,
    which solves correctly when every system has its own balance of
    generation and demand.
    """
    import json

    case_dir: Path = request.getfixturevalue(fixture_name)
    assert validate_sddp_case({"input_dir": case_dir}) is True
    out_dir = tmp_path / "multi_sys"
    rc = convert_sddp_case({"input_dir": case_dir, "output_dir": out_dir})
    assert rc == 0
    plan = json.loads(next(_plan_jsons(out_dir)).read_text(encoding="utf-8"))
    assert plan["options"]["model_options"]["use_single_bus"] is False
    # Both PSRSystems materialise as buses.
    assert len(plan["system"]["bus_array"]) >= 2


def test_case2_collections_present(psri_case2_dir: Path) -> None:
    """Confirm the v1+ feature surface we need to support."""
    loader = PsrClassesLoader.from_case_dir(psri_case2_dir)
    assert loader.count("PSRSystem") == 2
    assert loader.count("PSRThermalPlant") == 3
    assert loader.count("PSRHydroPlant") == 2
    assert loader.count("PSRGaugingStation") == 2
    # Constraints + interconnection + reservoir-set features for v1+
    assert loader.count("PSRInterconnection") >= 1
    assert loader.count("PSRGenerationConstraintData") >= 1
    assert loader.count("PSRReserveGenerationConstraintData") >= 1
    assert loader.count("PSRReservoirSet") >= 1


def test_case2_systems_have_distinct_names(psri_case2_dir: Path) -> None:
    systems = parse_systems(PsrClassesLoader.from_case_dir(psri_case2_dir))
    assert {s.name for s in systems} == {"System 1", "System 2"}


def test_case2_hydro_plants_named(psri_case2_dir: Path) -> None:
    hydros = parse_hydro_plants(PsrClassesLoader.from_case_dir(psri_case2_dir))
    assert {h.name for h in hydros} == {"Hydro 1", "Hydro 2"}


@pytest.mark.parametrize("fixture_name", ["psri_case2_dir", "psri_case3_dir"])
def test_thermal_costs_from_fuel_consumption(
    fixture_name: str, request: pytest.FixtureRequest, tmp_path: Path
) -> None:
    """The newer PSR schema keeps ``G`` / ``CEsp`` / ``O&MCost`` on
    ``PSRFuelConsumption`` (linked by ``plant`` + ``fuel``), not on the
    plant.  They used to be dropped, so every thermal had
    gcost 0.  Hand values: CEsp(1,1) x fuel ``Custo`` (O&M is 0 here).
    """
    import json

    case_dir: Path = request.getfixturevalue(fixture_name)
    thermals = parse_thermal_plants(PsrClassesLoader.from_case_dir(case_dir))
    assert {t.name: t.g_segments for t in thermals} == {
        "Thermal 1": [(100.0, 10.0 * 0.8)],
        "Thermal 2": [(100.0, 15.0 * 0.8)],
        "Thermal 3": [(100.0, 12.5 * 1.2)],
    }
    out_dir = tmp_path / "costs"
    assert convert_sddp_case({"input_dir": case_dir, "output_dir": out_dir}) == 0
    plan = json.loads(next(_plan_jsons(out_dir)).read_text(encoding="utf-8"))
    gcost = {g["name"]: g["gcost"] for g in plan["system"]["generator_array"]}
    assert gcost["Thermal 1"] == pytest.approx(8.0)
    assert gcost["Thermal 2"] == pytest.approx(12.0)
    assert gcost["Thermal 3"] == pytest.approx(15.0)


def test_fuel_consumption_o_and_m_and_fallback_price() -> None:
    """``O&MCost`` adds to every segment; a consumption entity without a
    usable ``fuel`` is priced at the plant's first fuel."""

    class _Loader:
        def __init__(self, data: dict) -> None:
            self._data = data

        def entities(self, cls: str) -> list[dict]:
            return self._data.get(cls, [])

    loader = _Loader(
        {
            "PSRFuel": [{"reference_id": 7, "Custo": [2.0]}],
            "PSRThermalPlant": [
                {"reference_id": 1, "name": "A", "fuels": [7]},
                {"reference_id": 2, "name": "B", "fuels": [7]},
            ],
            "PSRFuelConsumption": [
                {"plant": 1, "fuel": 7, "G(1)": [50.0], "CEsp(1,1)": [3.0],
                 "O&MCost": [1.5]},
                {"plant": 2, "fuel": None, "G(1)": [100.0], "CEsp(1,1)": [4.0]},
                {"plant": None},
            ],
        }
    )  # fmt: skip
    thermals = parse_thermal_plants(loader)  # type: ignore[arg-type]
    assert [t.g_segments for t in thermals] == [[(50.0, 7.5)], [(100.0, 8.0)]]
