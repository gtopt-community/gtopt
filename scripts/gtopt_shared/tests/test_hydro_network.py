# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared hydro network tables (:mod:`gtopt_shared.hydro_network`)."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pytest

from gtopt_shared import hydro_network as hn
from gtopt_shared.committed_csv import resolve_csv_path


def test_packaged_tables_exist_and_load() -> None:
    for path in (
        hn.DEFAULT_TRAVEL_TIME_TABLE,
        hn.DEFAULT_REGULATION_PONDS_TABLE,
        hn.DEFAULT_TOPOLOGY_OVERRIDE_TABLE,
        hn.DEFAULT_PLEXOS_HYDRO_MAP,
    ):
        # x.csv names the table; >= 4 KiB it is committed as x.csv.zst
        assert path.suffix == ".csv", path
        assert resolve_csv_path(path).is_file(), path
    assert hn.DATA_DIR.name == "hydro_network"
    ponds = hn.load_regulation_ponds(hn.DEFAULT_REGULATION_PONDS_TABLE)
    assert ponds["MACHICURA"].volume == pytest.approx(13.0)
    rows = hn.load_topology_override(hn.DEFAULT_TOPOLOGY_OVERRIDE_TABLE)
    assert any(r.plant == "ALFALFAL" and r.downstream == "LAS_LAJAS" for r in rows)


def test_resolve_table(tmp_path: Path) -> None:
    default = tmp_path / "d.csv"
    assert hn.resolve_table(None, default) == (default, False)
    assert hn.resolve_table(False, default) == (None, False)
    assert hn.resolve_table("none", default) == (None, False)
    assert hn.resolve_table("default", default) == (default, False)
    assert hn.resolve_table("x.csv", default) == (Path("x.csv"), True)


def test_override_loader_skips_blank_rows(tmp_path: Path) -> None:
    path = tmp_path / "o.csv"
    path.write_text(
        "kind,plant,downstream,subtract_inflow\n,,,\nseries,A,B,yes\n",
        encoding="utf-8",
    )
    rows = hn.load_topology_override(path)
    assert [(r.plant, r.downstream, r.subtract_inflow) for r in rows] == [
        ("A", "B", True)
    ]


def test_series_stats() -> None:
    up = np.array([1.0, 2.0, 0.0])
    assert hn.series_stats(None, up)["share_d_ge_u"] == 0.0
    stats = hn.series_stats(np.array([2.0, 1.0, 5.0]), up)
    assert stats["share_d_ge_u"] == pytest.approx(2.0 / 3.0)
    assert stats["ratio_median"] == pytest.approx(1.25)


def test_turbine_intake_and_pond_math() -> None:
    assert hn.turbine_intake({"junction_a": "J"}, {}) == "J"
    assert hn.turbine_intake({"waterway": 3}, {3: "K"}) == "K"
    assert hn.turbine_intake({}, {}) is None
    vol = hn.regulation_volume_of(4.0, 10.0)
    assert vol == pytest.approx(0.144)
    assert hn.regulation_hours(vol, 10.0) == pytest.approx(4.0)
    assert hn.assumed_regulation_volume(20.0, 2.0, 4.0, 0.1) == pytest.approx(0.1)
    with pytest.raises(ValueError, match="share the junction"):
        hn.pond_junctions(
            {
                "reservoir_array": [
                    {"name": "A", "junction": "J"},
                    {"name": "B", "junction": "J"},
                ]
            }
        )


def test_both_converters_read_the_same_network_rows() -> None:
    """One table source: plp2gtopt and plexos2gtopt load the same rows."""
    from plexos2gtopt import _hydro_network as plexos_hn  # noqa: PLC0415
    from plp2gtopt import hydro_tables, topology_override  # noqa: PLC0415

    assert hydro_tables.DEFAULT_REGULATION_PONDS_TABLE == (
        hn.DEFAULT_REGULATION_PONDS_TABLE
    )
    assert hydro_tables.DEFAULT_TRAVEL_TIME_TABLE == hn.DEFAULT_TRAVEL_TIME_TABLE
    assert hydro_tables.DEFAULT_TOPOLOGY_OVERRIDE_TABLE == (
        hn.DEFAULT_TOPOLOGY_OVERRIDE_TABLE
    )
    assert plexos_hn.DEFAULT_TOPOLOGY_OVERRIDE_TABLE == (
        hn.DEFAULT_TOPOLOGY_OVERRIDE_TABLE
    )
    assert plexos_hn.DEFAULT_REGULATION_PONDS_TABLE == (
        hn.DEFAULT_REGULATION_PONDS_TABLE
    )
    assert topology_override.load_topology_override is hn.load_topology_override
    assert plexos_hn.load_topology_override is hn.load_topology_override
    assert hydro_tables.load_regulation_ponds is hn.load_regulation_ponds
    assert plexos_hn.load_regulation_ponds is hn.load_regulation_ponds
    rows = hn.load_topology_override(hn.DEFAULT_TOPOLOGY_OVERRIDE_TABLE)
    by_pair = {(r.plant, r.downstream): r for r in rows if r.kind == "series"}
    # The CEN-meter validation (owner review 2026-12-08) reaches both.
    assert not by_pair[("CHACAYES", "COYA")].apply
    assert not by_pair[("CARILAFQUEN", "TRUFUL-TRUFUL")].apply
    assert not by_pair[("LAS_VERTIENTES", "EYZAGUIRRE")].subtract_inflow
    assert not by_pair[("LOS_BAJOS", "LOS_MORROS")].subtract_inflow
    ponds = hn.load_regulation_ponds(hn.DEFAULT_REGULATION_PONDS_TABLE)
    assert ponds["ABANICO"].applied_volume == pytest.approx(0.30)
    assert ponds["PULLINQUE"].applied_volume == pytest.approx(0.98)
    assert ponds["ISLA"].applied_volume is None  # candidate only
    for plant in ("COSAPILLA", "RIO_HUASCO", "CONVENTO_VIEJO"):
        assert ponds[plant].applied_volume is None
        assert ponds[plant].no_flexibility
