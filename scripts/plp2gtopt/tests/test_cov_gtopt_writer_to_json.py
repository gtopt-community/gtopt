"""Optional post-steps of :meth:`GTOptWriter.to_json` / ``write``.

PLEXOS overlay with default report path, emissions defaults (including
the ``--only-emissions`` synthetic boundary-cut ray), disabling the
reservoir flow estimate and the cascade-reduced L1/L2 toggles.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt.plp2gtopt import convert_plp_case

_CASES = Path(__file__).resolve().parents[2] / "cases"


def _convert(tmp_path: Path, case: str = "plp_hydro_4b", **extra: Any) -> Path:
    out = tmp_path / "out"
    out.mkdir()
    opts: dict[str, Any] = {
        "input_dir": _CASES / case,
        "output_dir": out,
        "output_file": out / "case.json",
        "hydrologies": "1",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
    }
    opts.update(extra)
    convert_plp_case(opts)
    return out


def test_overlay_and_only_emissions(tmp_path: Path) -> None:
    src = tmp_path / "plexos.json"
    src.write_text(
        json.dumps(
            {
                "system": {
                    "generator_array": [
                        {"name": "Thermal1", "heat_rate": 9.0, "fuel": "gas"}
                    ],
                    "fuel_array": [{"uid": 1, "name": "gas", "price": 4.0}],
                }
            }
        ),
        encoding="utf-8",
    )
    out = _convert(
        tmp_path,
        plexos_overlay=src,
        emissions=True,
        only_emissions=True,
        emissions_discount_rate=0.05,
    )
    assert (out / "plexos_overlay_report.json").exists()
    assert (out / "plexos_emissions_report.json").exists()
    data = json.loads((out / "case.json").read_text(encoding="utf-8"))
    gen = next(g for g in data["system"]["generator_array"] if g["name"] == "Thermal1")
    assert gen["heat_rate"] == pytest.approx(9.0)


def test_emissions_without_output_dir_reports(tmp_path: Path) -> None:
    out = _convert(
        tmp_path,
        emissions=True,
        emissions_report=tmp_path / "er.json",
        reservoir_flow_estimate=False,
    )
    assert (tmp_path / "er.json").exists()
    assert (out / "case.json").exists()


@pytest.mark.parametrize(
    ("opts", "levels"),
    [
        ({"disable_l1": True, "disable_l2": True}, set()),
        ({"disable_l1": True}, {"L2"}),
        ({"disable_l2": True}, {"L1"}),
    ],
)
def test_cascade_reduced_toggles(
    tmp_path: Path, opts: dict[str, Any], levels: set[str]
) -> None:
    out = _convert(
        tmp_path,
        "plp_min_2bus",
        method="cascade-reduced",
        cascade_reduced_opts=opts,
    )
    written = {tag for tag in ("L1", "L2") if any(out.glob(f"*.{tag}.json"))}
    assert written == levels


@pytest.mark.parametrize(("mode", "ch4"), [(None, 27.9), ("unit", 1.0)])
def test_overlay_carried_ghg_zone_reweighted_in_cost_mode(
    tmp_path: Path, mode: str | None, ch4: float
) -> None:
    """a unit-weight global_ghg zone carried by the PLEXOS overlay
    gets GWP-100 weights in cost mode too (the emission-defaults pass
    does not run there); --ghg-weights unit keeps it."""
    src = tmp_path / "plexos.json"
    src.write_text(
        json.dumps(
            {
                "system": {
                    "emission_zone_array": [
                        {
                            "uid": 1,
                            "name": "global_ghg",
                            "emissions": [
                                {"emission": "co2", "weight": 1.0},
                                {"emission": "ch4", "weight": 1.0},
                            ],
                        }
                    ],
                }
            }
        ),
        encoding="utf-8",
    )
    extra: dict[str, Any] = {"plexos_overlay": src}
    if mode is not None:
        extra["ghg_weights"] = mode
    out = _convert(tmp_path, **extra)
    data = json.loads((out / "case.json").read_text(encoding="utf-8"))
    zone = next(
        z for z in data["system"]["emission_zone_array"] if z["name"] == "global_ghg"
    )
    weights = {e["emission"]: e["weight"] for e in zone["emissions"]}
    assert weights == {"co2": 1.0, "ch4": pytest.approx(ch4)}


def test_social_costs_options(tmp_path: Path) -> None:
    """--carbon-price-schedule / --local-pollutants in the writer."""
    src = tmp_path / "plexos.json"
    src.write_text(
        json.dumps(
            {
                "system": {
                    "generator_array": [
                        {"name": "Thermal1", "heat_rate": 9.0, "fuel": "gas"}
                    ],
                    "fuel_array": [{"uid": 1, "name": "gas", "price": 4.0}],
                }
            }
        ),
        encoding="utf-8",
    )
    cmap = tmp_path / "communes.csv"
    cmap.write_text("generator,commune\nThermal1,Mejillones\n", encoding="utf-8")
    out = _convert(
        tmp_path,
        plexos_overlay=src,
        emissions=True,
        carbon_price_schedule="psc-cl",
        local_pollutants="green-tax",
        commune_map=cmap,
        price_start_year=2025,
    )
    data = json.loads((out / "case.json").read_text(encoding="utf-8"))
    zones = {z["name"]: z for z in data["system"]["emission_zone_array"]}
    price = zones["global_ghg"]["price"]
    first = price[0] if isinstance(price, list) else price
    assert first == pytest.approx(71.1)
    assert "local_nox_mejillones" in zones
    report = json.loads((out / "social_costs_report.json").read_text(encoding="utf-8"))
    assert report["generators_priced"] == 1


def test_social_costs_off_by_default(tmp_path: Path) -> None:
    out = _convert(tmp_path, emissions=True)
    assert not (out / "social_costs_report.json").exists()
