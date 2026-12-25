# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS ``Rough Running Point`` / ``Range`` -> ``Commitment.prohibited_zones``.

CEN PCP data (2026-11-09 bundle): ANTUCO_U1 60.4 + 19.5 MW, ANTUCO_U2
60.4 + 9.5 MW (tagged ``ForbiddenZonesActivation``), PANGUE_U1 / U2
21 + 59 MW (tagged ``Escenario_Desactivador``).  The synthetic db below
reproduces that tagging.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt._prohibited_zones import (
    PROHIBITED_ZONE_MODES,
    extract_prohibited_zones,
    zones_to_json,
)
from plexos2gtopt.entities import CommitmentSpec, GeneratorSpec
from plexos2gtopt.gtopt_writer import build_commitment_array
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle


def _kit() -> tuple[DbKit, dict[str, int]]:
    """Two units with zones, one tagged with an inactive Scenario, one plain."""
    kit = DbKit()
    scen = kit.obj("Scenario", "ForbiddenZonesActivation")
    ids = {n: kit.obj("Generator", n) for n in ("ANTUCO_U1", "PANGUE_U1", "PLAIN")}
    kit.sysprop("Generator", ids["ANTUCO_U1"], "Rough Running Point", 60.4, tags=[scen])
    kit.sysprop("Generator", ids["ANTUCO_U1"], "Rough Running Range", 19.5, tags=[scen])
    kit.sysprop("Generator", ids["PANGUE_U1"], "Rough Running Point", 21.0)
    kit.sysprop("Generator", ids["PANGUE_U1"], "Rough Running Range", 59.0)
    # A second band: zone 150 + 10 MW.
    kit.sysprop("Generator", ids["PANGUE_U1"], "Rough Running Point", 150.0, band=2)
    kit.sysprop("Generator", ids["PANGUE_U1"], "Rough Running Range", 10.0, band=2)
    kit.sysprop("Generator", ids["PLAIN"], "Min Stable Level", 10.0)
    kit.reset_indexes()
    return kit, ids


def test_modes_select_tagged_zones() -> None:
    kit, ids = _kit()
    db = kit.db
    assert PROHIBITED_ZONE_MODES[0] == "all"
    assert extract_prohibited_zones(db, ids["ANTUCO_U1"]) == ((60.4, 79.9),)
    # No Model activates the Scenario: PLEXOS-faithful mode drops it.
    assert not extract_prohibited_zones(db, ids["ANTUCO_U1"], "model")
    assert not extract_prohibited_zones(db, ids["ANTUCO_U1"], "off")
    both = ((21.0, 80.0), (150.0, 160.0))
    assert extract_prohibited_zones(db, ids["PANGUE_U1"], "all") == both
    assert extract_prohibited_zones(db, ids["PANGUE_U1"], "model") == both
    assert not extract_prohibited_zones(db, ids["PLAIN"])


def test_point_without_range_and_bad_mode() -> None:
    kit = DbKit()
    gid = kit.obj("Generator", "TOCOPILLA_U15")
    kit.sysprop("Generator", gid, "Rough Running Point", 41.66)
    kit.reset_indexes()
    # A point without a range is no zone.
    assert not extract_prohibited_zones(kit.db, gid)
    with pytest.raises(ValueError, match="prohibited zones mode"):
        extract_prohibited_zones(kit.db, gid, "bogus")


def test_no_rough_running_property_or_generator_class() -> None:
    kit = DbKit()
    gid = kit.obj("Generator", "G")
    kit.sysprop("Generator", gid, "Max Capacity", 10.0)
    kit.reset_indexes()
    assert not extract_prohibited_zones(kit.db, gid)
    # No System -> Generator collection at all.
    assert not extract_prohibited_zones(DbKit().db, 1)


def test_zones_to_json() -> None:
    assert zones_to_json(((21.0, 80.0),)) == [{"lower": 21.0, "upper": 80.0}]
    assert not zones_to_json(())


def test_extract_commitments_carries_zones(tmp_path: Path) -> None:
    """A unit with zones gets a Commitment even without other UC data."""
    kit, ids = _kit()
    gens = tuple(
        GeneratorSpec(object_id=oid, name=n, bus_name="n1", pmax=225.0)
        for n, oid in ids.items()
    )
    b = bundle(tmp_path, {})
    by_name = {c.generator_name: c for c in P.extract_commitments(kit.db, b, gens)}
    assert by_name["ANTUCO_U1"].prohibited_zones == ((60.4, 79.9),)
    assert by_name["PANGUE_U1"].prohibited_zones == ((21.0, 80.0), (150.0, 160.0))
    assert not by_name["PLAIN"].prohibited_zones

    model = {
        c.generator_name: c
        for c in P.extract_commitments(kit.db, b, gens, prohibited_zones="model")
    }
    # ANTUCO_U1 has nothing else: no Commitment without its zone.
    assert "ANTUCO_U1" not in model
    off = {
        c.generator_name: c
        for c in P.extract_commitments(kit.db, b, gens, prohibited_zones="off")
    }
    assert "PANGUE_U1" not in off


def test_writer_emits_prohibited_zones() -> None:
    specs = (
        CommitmentSpec(
            generator_name="PANGUE_U1",
            pmin=18.4,
            prohibited_zones=((21.0, 80.0),),
        ),
        CommitmentSpec(generator_name="PLAIN", pmin=10.0),
    )
    out = {e["generator"]: e for e in build_commitment_array(specs)}
    assert out["PANGUE_U1"]["prohibited_zones"] == [{"lower": 21.0, "upper": 80.0}]
    assert "prohibited_zones" not in out["PLAIN"]
