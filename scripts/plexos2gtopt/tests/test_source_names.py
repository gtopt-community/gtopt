"""Real input file names in descriptions and provenance (``SourceNames``).

CEN PCP bundles keep their historical ``DBSEN_PRGDIARIO.xml + Gen_*.csv``
strings; a plain PLEXOS XML or a materialised ``--plexos-model`` database
(SEM) names its own XML and the Data Files each object was read from.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from types import SimpleNamespace

import pytest

from plexos2gtopt.entities import (
    CEN_XML_NAME,
    BundleSpec,
    FuelSpec,
    GeneratorSpec,
    SourceNames,
)
from plexos2gtopt.gtopt_writer import (
    _annotate_element_descriptions,
    build_generator_array,
    build_provenance,
)
from plexos2gtopt.entities import PlexosCase
from plexos2gtopt.parsers import _build_plant_cap_ucs, bundle_source_names
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle
from plexos2gtopt.tests.test_plexos_model import _sem_like

_SEM = SourceNames(
    xml="SEM.xml",
    materialised=True,
    object_data_files=(
        ("Generator", "Wind", ("wind.csv",)),
        ("Generator", "Solar", ("solar.csv", "solar2.csv")),
        ("Node", "N1", ("demand.csv",)),
    ),
)


def test_cen_default_keeps_listed_files() -> None:
    src = SourceNames()
    assert src.is_cen_default
    listed = [CEN_XML_NAME, "Gen_Rating.csv"]
    assert src.files(listed, "Generator", "X") == listed
    assert BundleSpec().sources == src


def test_materialised_names_xml_and_data_files() -> None:
    assert not _SEM.is_cen_default
    listed = [CEN_XML_NAME, "Gen_Rating.csv"]
    assert _SEM.files(listed, "Generator", "Wind") == ["SEM.xml", "wind.csv"]
    assert _SEM.files(listed, "Generator", "Gas") == ["SEM.xml"]
    assert _SEM.files(listed, "Generator") == [
        "SEM.xml",
        "solar.csv",
        "solar2.csv",
        "wind.csv",
    ]
    assert _SEM.files(listed, "Line") == ["SEM.xml"]


def test_plain_xml_keeps_only_shipped_csvs() -> None:
    src = SourceNames(xml="118.xml", bundle_csvs=frozenset({"Gen_Rating.csv"}))
    listed = [CEN_XML_NAME, "Gen_Rating.csv", "Gen_HeatRate.csv"]
    assert src.files(listed) == ["118.xml", "Gen_Rating.csv"]
    assert src.files([CEN_XML_NAME, "Gen_*.csv"]) == ["118.xml", "Gen_*.csv"]
    assert SourceNames(xml="118.xml", bundle_csvs=frozenset()).files(
        [CEN_XML_NAME, "Gen_*.csv"]
    ) == ["118.xml"]
    # Not inspected: every listed file is kept, the XML renamed.
    assert SourceNames(xml="a.xml").files(listed) == ["a.xml", *listed[1:]]


def test_bundle_source_names(tmp_path: Path) -> None:
    cen = SimpleNamespace(xml_name=CEN_XML_NAME, materialised_model=None)
    assert bundle_source_names(cen) == SourceNames()  # type: ignore[arg-type]
    (tmp_path / "Gen_Rating.csv").write_text("x\n")
    plain = SimpleNamespace(
        xml_name="m.xml",
        materialised_model=None,
        csv_paths=lambda: sorted(tmp_path.glob("*.csv")),
    )
    got = bundle_source_names(plain)  # type: ignore[arg-type]
    assert got.xml == "m.xml"
    assert got.bundle_csvs == frozenset({"Gen_Rating.csv"})
    # A bundle stub without csv_paths: CSVs not inspected.
    stub = SimpleNamespace(xml_name="m.xml", materialised_model=None)
    assert bundle_source_names(stub).bundle_csvs is None  # type: ignore[arg-type]
    model = SimpleNamespace(
        xml_name="SEM.xml",
        materialised_model="M1",
        model_object_data_files={"Generator": {"Wind": ["w.csv"], "A": ["a.csv"]}},
    )
    got = bundle_source_names(model)  # type: ignore[arg-type]
    assert got.materialised
    assert got.bundle_csvs is None
    assert got.object_data_files == (
        ("Generator", "A", ("a.csv",)),
        ("Generator", "Wind", ("w.csv",)),
    )


def test_generator_description_names_sources() -> None:
    gens = (
        GeneratorSpec(object_id=1, name="Wind", bus_name="N1", pmax=10.0),
        GeneratorSpec(object_id=2, name="Gas", bus_name="N1", pmax=10.0),
    )
    cen = build_generator_array(gens)
    assert cen[0]["description"].endswith("(File: DBSEN_PRGDIARIO.xml + Gen_*.csv)")
    sem = build_generator_array(gens, sources=_SEM)
    assert sem[0]["description"].endswith("(File: SEM.xml + wind.csv)")
    assert sem[1]["description"].endswith("(File: SEM.xml)")


def test_annotated_descriptions_name_sources() -> None:
    system = {
        "commitment_array": [{"name": "uc_Wind", "generator": "Wind"}],
        "demand_array": [{"name": "load_N1", "bus": "N1"}],
        "line_array": [{"name": "L1"}],
    }
    _annotate_element_descriptions(system, _SEM)
    assert system["commitment_array"][0]["description"].endswith(
        "(File: SEM.xml + wind.csv)"
    )
    assert system["demand_array"][0]["description"].endswith(
        "(File: SEM.xml + demand.csv)"
    )
    assert system["line_array"][0]["description"].endswith("(File: SEM.xml)")
    cen = {"line_array": [{"name": "L1"}]}
    _annotate_element_descriptions(cen)
    assert cen["line_array"][0]["description"].endswith(
        "(File: DBSEN_PRGDIARIO.xml + Lin_MaxRating.csv + Lin_MinRating.csv)"
    )


def test_provenance_names_sources() -> None:
    planning = {"system": {"generator_array": [{"name": "Wind"}]}}
    cen = build_provenance(planning)
    assert "source_xml" not in cen
    assert cen["elements"]["Generator"]["source_files"][0] == CEN_XML_NAME
    sem = build_provenance(planning, sources=_SEM)
    assert sem["source_xml"] == "SEM.xml"
    assert sem["data_files"] == ["demand.csv", "solar.csv", "solar2.csv", "wind.csv"]
    assert sem["elements"]["Generator"]["source_files"] == [
        "SEM.xml",
        "solar.csv",
        "solar2.csv",
        "wind.csv",
    ]
    assert sem["elements"]["Line"]["source_files"] == ["SEM.xml"]
    plain = build_provenance(planning, sources=SourceNames(xml="p.xml"))
    assert plain["source_xml"] == "p.xml"
    assert "data_files" not in plain


def test_fuel_without_heat_rate_is_reported(caplog: pytest.LogCaptureFixture) -> None:
    """A fuelled unit without a heat rate keeps fuel cost 0, as in PLEXOS."""
    fuels = (FuelSpec(object_id=9, name="Waste", price=0.0),)
    gens = (
        GeneratorSpec(
            object_id=1, name="Dublin", bus_name="N1", pmax=61.0, fuel_names=("Waste",)
        ),
        GeneratorSpec(
            object_id=2,
            name="Lisahally",
            bus_name="N1",
            pmax=17.6,
            fuel_names=("Waste",),
            heat_rate=9.0,
        ),
    )
    with caplog.at_level(logging.INFO, logger="plexos2gtopt.gtopt_writer"):
        out = build_generator_array(gens, fuels)
    assert out[0]["fuel"] == "Waste"
    assert "heat_rate" not in out[0]
    assert out[0]["gcost"] == pytest.approx(0.0)
    assert out[1]["heat_rate"] == pytest.approx(9.0)
    msgs = [r.getMessage() for r in caplog.records if "no Heat Rate" in r.message]
    assert len(msgs) == 1
    assert msgs[0].startswith("1 generator(s)")
    assert msgs[0].endswith(": Dublin")


def test_materialised_model_end_to_end(tmp_path: Path) -> None:
    """``--plexos-model``: no CEN file names, the real XML / Data Files."""
    xml = _sem_like(tmp_path)
    out = tmp_path / "out"
    rc = convert_plexos_bundle(
        {
            "input_bundle": xml,
            "plexos_model": "M1",
            "plexos_start_date": "2025-01-01",
            "plexos_data_dirs": [tmp_path / "data"],
            "horizon_mode": "hourly",
            "horizon_days": 1,
            "output_dir": out,
            "run_check": False,
        }
    )
    assert rc == 0
    text = (out / "model.json").read_text()
    assert CEN_XML_NAME not in text
    assert "Gen_*.csv" not in text
    gens = {g["name"]: g for g in json.loads(text)["system"]["generator_array"]}
    assert gens["Wind"]["description"].endswith("(File: model.xml + wind.csv)")
    assert gens["CCGT"]["description"].endswith("(File: model.xml)")
    prov = json.loads((out / "model.provenance.json").read_text())
    assert prov["source_xml"] == "model.xml"
    assert prov["data_files"] == ["wind.csv"]
    report = json.loads((out / "model.plexos_model.json").read_text())
    assert report["object_data_files"]["Generator"] == {"Wind": ["wind.csv"]}


def test_plant_caps_name_the_real_xml() -> None:
    gens = (
        GeneratorSpec(object_id=1, name="Q_GN_A", bus_name="b", pmax=50.0),
        GeneratorSpec(object_id=2, name="Q_GN_B", bus_name="b", pmax=50.0),
    )
    bundle = BundleSpec(sources=SourceNames(xml="SEM.xml", materialised=True))
    ucs = _build_plant_cap_ucs(PlexosCase(bundle=bundle, generators=gens))
    assert ucs
    assert all(u.description.endswith("(File: SEM.xml)") for u in ucs)
