# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reader and time-grid tests."""

from __future__ import annotations

import io
import zipfile
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from ameba2gtopt.reader import (
    clean_name,
    find_prefix,
    parse_times,
    read_csv_file,
    read_package,
    to_long,
)
from ameba2gtopt.tests.conftest import PREFIX
from ameba2gtopt.timegrid import build_time_grid, crf, represented_years


def test_clean_name_drops_replacement_characters() -> None:
    assert clean_name("Ampliaci�n PMGD El Boco ") == "Ampliacin PMGD El Boco"


def test_parse_times_open_end_and_errors() -> None:
    got = parse_times(["2020-01-01-00:00", "3000-01-01-00:00", "2021-02-01"])
    assert str(got[1]).startswith("3000-01-01")
    assert str(got[2]).startswith("2021-02-01")
    with pytest.raises(ValueError, match="bad AMEBA timestamp"):
        parse_times(["2020-13-45-00:00"])


def test_package_tables_and_names(package_dir: Path) -> None:
    pkg = read_package(package_dir)
    assert pkg.prefix == PREFIX
    thermal = pkg.table("ThermalGenerator")
    assert "Coal1" in set(thermal["name"])
    assert pkg.table("Missing").empty
    assert not pkg.has_table("Missing")
    assert pkg.has_table("Busbar")
    assert pkg.raw_series("nothing") is None
    assert pkg.series("nothing") is None


def test_time_config(package_dir: Path) -> None:
    cfg = read_package(package_dir).time_config()
    assert len(cfg.stages) == 24
    assert list(cfg.blocks.columns) == ["stage", "block", "duration"]
    assert list(cfg.tuples["name"]) == ["H1", "H2"]


def test_series_layouts(package_dir: Path) -> None:
    pkg = read_package(package_dir)
    demand = pkg.series("demand", "high")
    assert demand is not None
    assert demand.names == ["L_North", "L_South"]
    stamp = np.array(["2020-01-01T05:00"], dtype="datetime64[m]")
    assert demand.at("L_North", stamp)[0] == pytest.approx(115.0)
    with pytest.raises(ValueError, match="several scenarios"):
        pkg.series("demand")
    with pytest.raises(ValueError, match="not in"):
        pkg.series("demand", "nope")
    tax = pkg.series("co2_emission_tax")
    assert tax is not None and "SEN" in tax
    early = np.array(["2019-06-01T00:00"], dtype="datetime64[m]")
    assert tax.at("SEN", early, default=-1.0)[0] == -1.0
    assert tax.at("SEN", early)[0] == 0.0
    with pytest.raises(KeyError, match="no series"):
        tax.at("Other", early)
    irr = pkg.series("irrigations_qm3", cyclic=True)
    assert irr is not None
    later = np.array(["2033-03-01T00:00"], dtype="datetime64[m]")
    assert irr.at("Irr_Canal", later)[0] == pytest.approx(2.0)


def test_cyclic_series_moves_to_its_year(package_dir: Path) -> None:
    power = read_package(package_dir).series("power", cyclic=True)
    assert power is not None
    noon = np.array(["2041-07-01T12:00", "2041-07-01T02:00"], dtype="datetime64[m]")
    assert list(power.at("Profile_Sun", noon)) == [0.5, 0.0]


def test_to_long_and_csv_errors(tmp_path: Path) -> None:
    raw = pd.DataFrame({"time": ["2020-01-01-00:00"], "a�": [1.0]})
    assert list(to_long(raw, "p", None)["name"]) == ["a"]
    bad = tmp_path / "bad.csv"
    bad.write_text('a,b\n"x,1\n', encoding="utf-8")
    with pytest.raises(ValueError, match="cannot parse"):
        read_csv_file(bad)
    semi = tmp_path / "semi.csv"
    semi.write_text("a;b\n1;TRUE\n", encoding="utf-8")
    assert bool(read_csv_file(semi)["b"].iloc[0]) is True


def test_zip_without_csv(tmp_path: Path) -> None:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr("readme.txt", "no data")
    (tmp_path / "x_param.zip").write_bytes(buf.getvalue())
    (tmp_path / "x_System.csv").write_text("name\nGENERAL\n", encoding="utf-8")
    pkg = read_package(tmp_path)
    with pytest.raises(ValueError, match="no CSV member"):
        pkg.raw_series("param")
    with pytest.raises(ValueError, match="no CSV member"):
        read_csv_file(tmp_path / "x_param.zip")
    with pytest.raises(FileNotFoundError, match="Time_config"):
        pkg.time_config()


def test_time_config_missing_member(tmp_path: Path) -> None:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr("x_blocksTable.csv", "stage,block,duration\n1,1,1\n")
    (tmp_path / "x_Time_config.zip").write_bytes(buf.getvalue())
    (tmp_path / "x_System.csv").write_text("name\nGENERAL\n", encoding="utf-8")
    with pytest.raises(FileNotFoundError, match="stages.csv"):
        read_package(tmp_path).time_config()


def test_find_prefix_errors(tmp_path: Path) -> None:
    with pytest.raises(FileNotFoundError, match="not an AMEBA package"):
        find_prefix(tmp_path)
    (tmp_path / "a_System.csv").write_text("name\n", encoding="utf-8")
    (tmp_path / "b_System.csv").write_text("name\n", encoding="utf-8")
    with pytest.raises(ValueError, match="several cases"):
        find_prefix(tmp_path)
    with pytest.raises(FileNotFoundError, match="not a directory"):
        read_package(tmp_path / "nope")


def test_time_grid_weights() -> None:
    grid = build_time_grid(
        [2020, 2021, 2025], months=[1, 7], hours_per_block=6, discount_rate=0.0
    )
    assert grid.blocks_per_stage == 4
    first = grid.stages[0]
    assert first.months == (1, 2, 3, 4, 5, 6)
    assert first.days == 181
    assert grid.block_durations(first) == [181.0 * 6] * 4
    # 2021 stands for 2021..2024 at a zero rate
    s2021 = grid.first_stage_of_year(2021)
    assert s2021.discount_factor == pytest.approx(4.0)
    assert grid.stamps(first).shape == (4, 6)
    with pytest.raises(KeyError):
        grid.first_stage_of_year(1999)


def test_time_grid_errors_and_modes() -> None:
    with pytest.raises(ValueError, match="divide 24"):
        build_time_grid([2020], hours_per_block=5)
    with pytest.raises(ValueError, match="not modeled"):
        build_time_grid([2020], years=[2030])
    with pytest.raises(ValueError, match="1..12"):
        build_time_grid([2020], months=[13])
    with pytest.raises(ValueError, match=">= 1"):
        represented_years((2020,), "fill", 0)
    assert represented_years((2020, 2030), "modeled", 1) == {
        2020: (2020,),
        2030: (2030,),
    }
    grid = build_time_grid(
        [2020, 2030], weighting="fill", last_year_span=3, discount_rate=0.1
    )
    assert grid.rep_years[2030] == (2030, 2031, 2032)
    assert 6.0 < grid.stages[0].discount_factor < 10.0


def test_crf() -> None:
    assert crf(0.0, 20) == pytest.approx(0.05)
    assert crf(0.06, 30) == pytest.approx(0.0726489, rel=1e-6)
    with pytest.raises(ValueError, match="economic life"):
        crf(0.06, 0)


# ── 1.5.0 review: malformed packages and options ([regresión]) ────────────


def test_latin1_table_keeps_accents(tmp_path: Path) -> None:
    """A Latin-1 table was decoded with ``errors="replace"`` and the
    accents dropped (``José`` -> ``Jos``)."""
    path = tmp_path / "t.csv"
    path.write_bytes("name,value\nJosé,1\nPeñuelas,2\n".encode("latin-1"))
    assert list(read_csv_file(path)["name"]) == ["José", "Peñuelas"]
    path.write_bytes("name,value\nJosé,1\n".encode("utf-8-sig"))
    assert list(read_csv_file(path)["name"]) == ["José"]


def test_cleaned_name_collision_is_an_error(tmp_path: Path) -> None:
    raw = pd.DataFrame({"time": ["2020-01-01-00:00"], "a�": [1.0], "a": [2.0]})
    with pytest.raises(ValueError, match="both 'a'"):
        to_long(raw, "p", None)
    (tmp_path / "x_System.csv").write_text("name\nGENERAL\n", encoding="utf-8")
    (tmp_path / "x_Busbar.csv").write_text("name\nB�\nB\n", encoding="utf-8")
    with pytest.raises(ValueError, match="both 'B'"):
        read_package(tmp_path).table("Busbar")


@pytest.mark.parametrize("value", [np.nan, np.inf, -np.inf])
def test_series_rejects_empty_and_non_finite(value: float) -> None:
    """An empty cell (read as NaN) or an ``inf`` reached the Parquet
    tables and the JSON."""
    raw = pd.DataFrame(
        {"time": ["2020-01-01-00:00", "2020-02-01-00:00"], "g": [1.0, value]}
    )
    with pytest.raises(ValueError, match="non-finite"):
        to_long(raw, "p", None)


def test_bad_zip_is_a_clean_error(tmp_path: Path) -> None:
    (tmp_path / "x_System.csv").write_text("name\nGENERAL\n", encoding="utf-8")
    (tmp_path / "x_Time_config.zip").write_bytes(b"PK\x03\x04 not a zip")
    (tmp_path / "x_demand.zip").write_bytes(b"garbage")
    pkg = read_package(tmp_path)
    with pytest.raises(ValueError, match="not a readable zip"):
        pkg.time_config()
    with pytest.raises(ValueError, match="not a readable zip"):
        pkg.raw_series("demand")


def test_empty_stages_table(tmp_path: Path) -> None:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr("stages.csv", "s_id,start_time,end_time,num_blocks\n")
        zf.writestr("x_blocksTable.csv", "stage,block,duration\n")
        zf.writestr("x_scenario_tuples.csv", "name,iid\n")
    (tmp_path / "x_Time_config.zip").write_bytes(buf.getvalue())
    (tmp_path / "x_System.csv").write_text("name\nGENERAL\n", encoding="utf-8")
    with pytest.raises(ValueError, match="no stage"):
        read_package(tmp_path).time_config()
    with pytest.raises(ValueError, match="no modeled year"):
        build_time_grid([])


@pytest.mark.parametrize("rate", [-1.0, -2.5, float("nan"), float("inf")])
def test_discount_rate_must_exceed_minus_one(rate: float) -> None:
    """``(1 + r) ** -t`` divides by zero at -1 and is complex below it."""
    for weighting in ("fill", "ameba"):
        with pytest.raises(ValueError, match="discount rate"):
            build_time_grid([2020, 2025], discount_rate=rate, weighting=weighting)


def test_writer_refuses_non_finite(tmp_path: Path) -> None:
    from ameba2gtopt.writer import write_case  # pylint: disable=import-outside-toplevel

    class _Result:  # pylint: disable=too-few-public-methods
        planning = {"system": {"name": "x", "demand_array": [{"lmax": np.nan}]}}
        tables: dict = {}
        technology = pd.DataFrame()

    with pytest.raises(ValueError, match="non-finite number in the planning"):
        write_case(_Result(), tmp_path, "x")  # type: ignore[arg-type]
    ok = _Result()
    ok.planning = {"system": {"name": "x"}}
    ok.tables = {
        ("Demand", "lmax"): pd.DataFrame(
            {"uid": [1], "stage": [1], "block": [1], "value": [np.inf]}
        )
    }
    with pytest.raises(ValueError, match="Demand/lmax: 1 non-finite"):
        write_case(ok, tmp_path, "x")
    assert not (tmp_path / "x.json").exists()
