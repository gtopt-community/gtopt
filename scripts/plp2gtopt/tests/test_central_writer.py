#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""Unit tests for CentralWriter class."""

import typing
import json
import tempfile
from pathlib import Path
import pytest
from ..central_writer import CentralWriter
from ..central_parser import CentralParser
from .conftest import get_example_file


@pytest.fixture
def sample_central_file():
    """Fixture providing path to sample central file."""
    return get_example_file("plpcnfce.dat")


@pytest.fixture
def sample_central_writer(sample_central_file, tmp_path):
    """Fixture providing initialized CentralWriter with sample data."""
    parser = CentralParser(sample_central_file)
    parser.parse()
    options = {"output_dir": tmp_path}
    return CentralWriter(parser, options=options)


def test_central_writer_initialization(sample_central_file, tmp_path):  # pylint: disable=redefined-outer-name
    """Test CentralWriter initialization."""
    parser = CentralParser(sample_central_file)
    parser.parse()
    options = {"output_dir": tmp_path}
    writer = CentralWriter(parser, options=options)

    assert writer.parser == parser
    assert writer.items is not None and len(writer.items) == parser.num_centrals


def test_to_json_array(sample_central_writer):  # pylint: disable=redefined-outer-name
    """Test conversion of centrals to JSON array format."""
    json_centrals = sample_central_writer.to_json_array()

    # Verify basic structure
    assert isinstance(json_centrals, list)
    assert len(json_centrals) > 0

    # Verify each central has required fields
    for central in json_centrals:
        assert "uid" in central
        assert "name" in central
        assert "bus" in central
        assert "gcost" in central
        assert "capacity" in central
        assert isinstance(central["uid"], int)
        assert isinstance(central["name"], str)
        assert isinstance(central["bus"], int)
        assert isinstance(central["gcost"], float)
        assert isinstance(central["capacity"], float)


def test_write_to_file(sample_central_writer):  # pylint: disable=redefined-outer-name
    """Test writing central data to JSON file."""
    with tempfile.NamedTemporaryFile(suffix=".json") as tmp_file:
        output_path = Path(tmp_file.name)
        sample_central_writer.write_to_file(output_path)

        # Verify file was created and contains valid JSON
        assert output_path.exists()
        with open(output_path, "r", encoding="utf-8") as f:
            data = json.load(f)
            assert isinstance(data, list)
            assert len(data) > 0


def test_write_empty_centrals(tmp_path):
    """Test handling of empty central list."""

    # Create parser with no centrals
    # Create a mock parser with empty centrals list
    class MockCentralParser:
        def __init__(self):
            self._centrals = []
            self._num_centrals = 0

        @property
        def centrals(self):
            return self._centrals

        @property
        def num_centrals(self):
            return self._num_centrals

        def get_centrals(self):
            return self._centrals

        def get_all(self):
            return self._centrals

    mock_parser: typing.Any = MockCentralParser()

    options = {"output_dir": tmp_path}
    writer = CentralWriter(mock_parser, options=options)
    json_centrals = writer.to_json_array()
    assert not json_centrals

    # Test writing empty list
    with tempfile.NamedTemporaryFile(suffix=".json") as tmp_file:
        output_path = Path(tmp_file.name)
        writer.write_to_file(output_path)

        with open(output_path, "r", encoding="utf-8") as f:
            data = json.load(f)
            assert data == []


def _make_central_parser_from_list(centrals):
    """Build a mock CentralParser from a list of central dicts."""

    class _Mock:
        def __init__(self, items):
            self._centrals = items
            self._num_centrals = len(items)

        @property
        def centrals(self):
            return self._centrals

        @property
        def num_centrals(self):
            return self._num_centrals

        def get_centrals(self):
            return self._centrals

        def get_all(self):
            return self._centrals

    return _Mock(centrals)


def test_suspected_solar_description_when_no_tech_detect(tmp_path):
    """When auto_detect_tech=False, suspected solar adds description note."""
    centrals = [
        {
            "name": "SolarAlmeyda",
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 100.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": False}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()

    assert len(result) == 1
    gen = result[0]
    assert gen["type"] == "thermal"  # type NOT changed
    assert gen["description"] == "suspected solar"


def test_suspected_wind_description_when_no_tech_detect(tmp_path):
    """When auto_detect_tech=False, suspected wind adds description note."""
    centrals = [
        {
            "name": "EolicaCanela",
            "number": 2,
            "bus": 1,
            "type": "pasada",
            "pmax": 50.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": False}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()

    assert len(result) == 1
    gen = result[0]
    assert gen["type"] == "hydro_ror"  # type NOT changed
    assert gen["description"] == "suspected wind"


def test_no_description_when_tech_detect_enabled(tmp_path):
    """When auto_detect_tech=True, no description note — type is changed."""
    centrals = [
        {
            "name": "SolarAlmeyda",
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 100.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": True}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()

    assert len(result) == 1
    gen = result[0]
    assert gen["type"] == "solar"  # type IS changed
    assert "description" not in gen


def test_no_description_for_non_suspect_name(tmp_path):
    """Generic termica name gets no description note."""
    centrals = [
        {
            "name": "GenericPlant",
            "number": 3,
            "bus": 1,
            "type": "termica",
            "pmax": 200.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": False}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()

    assert len(result) == 1
    gen = result[0]
    assert gen["type"] == "thermal"
    assert "description" not in gen


# ---------------------------------------------------------------------------
# Issue #524 — last-resort renewable:hydro fallback for PLP-only thermals
# that have no fuel-cost signal and auto-detect didn't find a name match.
# ---------------------------------------------------------------------------


def test_524_fallback_hr0_no_pattern_with_autodetect(tmp_path):
    """PLP termica + gcost=0 + no pattern match + auto-detect ON
    → fallback to renewable:hydro (small distributed unit).
    """
    centrals = [
        {
            "name": "ALTO_HOSPICIO",  # not in CEN _FV / _EO suffix patterns
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 5.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": True}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()
    assert result[0]["type"] == "renewable:hydro"


def test_524_no_fallback_when_autodetect_off(tmp_path):
    """Same input but auto-detect OFF → legacy behaviour preserved
    (type stays "thermal", description gets the suspected note).
    """
    centrals = [
        {
            "name": "ALTO_HOSPICIO",
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 5.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": False}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()
    assert result[0]["type"] == "thermal"  # unchanged
    assert "description" not in result[0]  # no suspected pattern match


def test_524_no_fallback_when_gcost_nonzero(tmp_path):
    """Real thermal with gcost>0 keeps type=thermal even with
    auto-detect on (fuel-cost signal indicates real combustion)."""
    centrals = [
        {
            "name": "DIESEL_PEAKER",
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 50.0,
            "pmin": 0.0,
            "gcost": 200.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": True}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()
    # detect_technology may refine via name (none here) but bare
    # "thermal" + gcost>0 must NOT trigger the renewable fallback
    assert result[0]["type"] in ("thermal", "diesel")  # tolerant on pattern hit


def test_524_no_fallback_when_gcost_is_schedule(tmp_path, monkeypatch):
    """A thermal whose ``gcost`` is a time-varying cost SCHEDULE (the
    string ``"gcost"`` referencing a parquet column) DOES burn fuel and
    must stay ``thermal`` — never reclassified to ``renewable:hydro``.

    Regression for the coal-as-hydro bug: the old check treated a string
    gcost as "no fuel cost" (it is not an int/float), so real coal / gas /
    diesel plants (Guacolda, Angamos, Kelar, …) with scheduled fuel costs
    were mislabeled as hydro, hiding coal from the technology breakdown and
    mis-attributing their fuel cost to "hydro".
    """
    centrals = [
        {
            "name": "GUACOLDA_1",  # coal, no _FV/_EO pattern → bare "thermal"
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 128.3,
            "pmin": 0.0,
            "gcost": 0.0,  # scalar in the .dat, but overridden by the schedule
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": True}
    writer = CentralWriter(parser, options=options)
    # Force the time-varying-cost path: the central's parquet column is in
    # the "gcost" set → gcost becomes the string "gcost" inside to_json_array.
    pcol = writer.pcol_name("GUACOLDA_1", 1)
    monkeypatch.setattr(
        writer,
        "_write_parquet_files",
        lambda: {"gcost": [pcol], "pmin": [], "pmax": []},
    )
    result = writer.to_json_array()
    assert result[0]["gcost"] == "gcost"  # schedule reference, not a scalar
    assert result[0]["type"] == "thermal"  # NOT renewable:hydro


def test_524_no_fallback_for_large_zero_cost_unit(tmp_path):
    """A LARGE zero-cost thermal that name-detection missed and that is not
    in centipo.csv must NOT default to renewable:hydro — a 334 MW unit is
    not a "small distributed" mini-hydro.  Capacity gate (#524)."""
    centrals = [
        {
            # 334 MW unit, scalar zero cost, no fuel token in the name (a
            # ``_GN_`` token would make it ``gas`` before the gate).
            "name": "IE_MEJILLONES_B",
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 334.3,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": True}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()
    assert result[0]["type"] == "thermal"  # NOT renewable:hydro


def test_524_pattern_match_beats_fallback(tmp_path):
    """When auto-detect catches the name (_FV → solar), the
    fallback never runs."""
    centrals = [
        {
            "name": "CAPRICORNIO_FV",
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 100.0,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": True}
    writer = CentralWriter(parser, options=options)
    result = writer.to_json_array()
    assert result[0]["type"] == "solar"  # _FV suffix detection wins


def test_mance_split_outage_reference(tmp_path, monkeypatch):
    """``--mance-split``: a central with an outage column references the
    ``outage_fraction`` schedule; the others carry no such field."""
    centrals = [
        {
            "name": f"GAS_{k}",
            "number": k,
            "bus": 1,
            "type": "termica",
            "pmax": 100.0,
            "pmin": 0.0,
            "gcost": 50.0,
        }
        for k in (1, 2)
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    writer = CentralWriter(parser, options={"output_dir": tmp_path})
    pcol = writer.pcol_name("GAS_1", 1)
    monkeypatch.setattr(
        writer,
        "_write_parquet_files",
        lambda: {"gcost": [], "pmin": [], "pmax": [], "outage_fraction": [pcol]},
    )
    result = {g["name"]: g for g in writer.to_json_array()}
    assert result["GAS_1"]["outage_fraction"] == "outage_fraction"
    assert result["GAS_1"]["pmax"] == 100.0
    assert "outage_fraction" not in result["GAS_2"]


# ---------------------------------------------------------------------------
# CEN fuel tokens (``_GN_``, ``_DIE``) are never mini-hydro
# ---------------------------------------------------------------------------


def _one_zero_cost_unit(tmp_path, name: str, *, auto: bool = True) -> dict:
    """Convert one small zero-cost ``termica`` unit and return its JSON."""
    centrals = [
        {
            "name": name,
            "number": 1,
            "bus": 1,
            "type": "termica",
            "pmax": 7.4,
            "pmin": 0.0,
            "gcost": 0.0,
        },
    ]
    parser: typing.Any = _make_central_parser_from_list(centrals)
    options: dict = {"output_dir": tmp_path, "auto_detect_tech": auto}
    return CentralWriter(parser, options=options).to_json_array()[0]


def test_677_gn_tranche_with_zero_cost_is_gas(tmp_path):
    """``NEHUENCO_1-FA_GN_C``: 7.4 MW, ``CosVar = 0`` placeholder in PLP.

    It used to fall through name detection (``GN`` is no substring
    pattern) and land in the small zero-cost mini-hydro fallback.
    """
    gen = _one_zero_cost_unit(tmp_path, "NEHUENCO_1-FA_GN_C")
    assert gen["type"] == "gas"


def test_677_siblings_classify_alike(tmp_path):
    """All tranches of one unit get the same type, costed or not."""
    types = {
        _one_zero_cost_unit(tmp_path, f"NEHUENCO_1-FA_GN_{t}")["type"] for t in "ABCD"
    }
    assert types == {"gas"}


def test_677_diesel_token_is_diesel(tmp_path):
    gen = _one_zero_cost_unit(tmp_path, "NEHUENCO_1-TG+TV_DIE")
    assert gen["type"] == "diesel"


def test_677_fossil_only_token_blocks_hydro_fallback(tmp_path):
    """A fossil token with no dedicated tech stays ``thermal``, not hydro."""
    gen = _one_zero_cost_unit(tmp_path, "REFINERIA_PETCOKE")
    assert gen["type"] == "thermal"


def test_677_no_token_keeps_mini_hydro_fallback(tmp_path):
    """Without a fuel token the mini-hydro fallback is unchanged."""
    gen = _one_zero_cost_unit(tmp_path, "ALTO_HOSPICIO")
    assert gen["type"] == "renewable:hydro"


def test_677_autodetect_off_keeps_thermal(tmp_path):
    gen = _one_zero_cost_unit(tmp_path, "NEHUENCO_1-FA_GN_C", auto=False)
    assert gen["type"] == "thermal"


# ── capacity vs plpmance.dat pmax (CEN ANGAMOS_2) ──────────────────────


def test_max_mance_capacity_raises_rounded_nominal():
    """plpcnfce PotMax 234.3 MW vs plpmance 234.33 MW per block: the
    capacity must cover every block pmax."""
    # pylint: disable=import-outside-toplevel
    import numpy as np

    from ..central_writer import max_mance_capacity

    mance = {"name": "ANGAMOS_2", "pmax": np.array([234.33, 234.33, 200.0])}
    assert max_mance_capacity(234.3, mance) == pytest.approx(234.33)
    # Block pmax below the nominal: capacity unchanged (same object).
    low = {"pmax": np.array([100.0, np.nan, 0.0])}
    assert max_mance_capacity(234.3, low) == 234.3
    # No maintenance entry / schedule nominal / empty pmax: unchanged.
    assert max_mance_capacity(234.3, None) == 234.3
    assert max_mance_capacity("pmax", mance) == "pmax"
    assert max_mance_capacity(50.0, {"pmax": None}) == 50.0
    assert max_mance_capacity(50.0, {"pmax": [float("inf"), 60.0]}) == 60.0


def test_capacity_of_uses_mance_parser():
    """``CentralWriter.capacity_of`` >= max block pmax of plpmance.dat."""

    class _Mance:
        def get_mance_by_name(self, name):
            return {"pmax": [234.33, 234.33]} if name == "ANGAMOS_2" else None

    parser: typing.Any = _make_central_parser_from_list([])
    mance: typing.Any = _Mance()
    writer = CentralWriter(parser, mance_parser=mance, options={})
    assert writer.capacity_of("ANGAMOS_2", 234.3) == pytest.approx(234.33)
    assert writer.capacity_of("OTHER", 100.0) == 100.0
    no_mance = CentralWriter(parser, options={})
    assert no_mance.capacity_of("ANGAMOS_2", 234.3) == 234.3


def test_generator_capacity_covers_mance_pmax_e2e(tmp_path):
    """End to end: plp_min_mance with block 1 PotMax 100.03 MW in
    plpmance.dat above the 100 MW plpcnfce.dat PotMax (the ANGAMOS_2
    rounding pattern): capacity = 100.03 MW >= every written pmax."""
    # pylint: disable=import-outside-toplevel
    import shutil

    import pandas as pd

    from ..plp2gtopt import convert_plp_case

    src = tmp_path / "plp"
    shutil.copytree(
        Path(__file__).resolve().parents[2] / "cases" / "plp_min_mance", src
    )
    mance = src / "plpmance.dat"
    text = mance.read_text(encoding="latin-1")
    assert "10.00    90.00" in text
    mance.write_text(text.replace("10.00    90.00", "10.00   100.03"), "latin-1")
    out = tmp_path / "out"
    out.mkdir()
    convert_plp_case(
        {
            "input_dir": src,
            "output_dir": out,
            "output_file": out / "case.json",
            "hydrologies": "1",
            "last_stage": -1,
            "last_time": -1,
            "compression": "snappy",
            "probability_factors": None,
            "discount_rate": 0.0,
            "management_factor": 0.0,
            "method": "monolithic",
            "output_format": "csv",
        }
    )
    planning = json.loads((out / "case.json").read_text(encoding="utf-8"))
    [gen] = planning["system"]["generator_array"]
    assert gen["pmax"] == "pmax"
    assert gen["capacity"] == pytest.approx(100.03)
    df = pd.read_csv(out / "Generator" / "pmax.csv")
    block_pmax = df.loc[df["uid"] == gen["uid"], "value"]
    assert not block_pmax.empty
    assert float(gen["capacity"]) >= float(block_pmax.max())
