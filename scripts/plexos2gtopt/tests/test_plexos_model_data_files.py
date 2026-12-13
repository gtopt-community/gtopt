# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS Data File layouts read by ``--plexos-model`` (materialiser).

Regression tests from converting the CEN "Plan de Obras 2026" long-term
database. Every layout below is standard PLEXOS and
crashed or was silently ignored before:

* names in columns (``Year,Month,Day,Period,<object>...``): the column
  of the object that refers to the file (crashed: only sample columns
  were understood);
* dated rows hold until the next row (crashed on a monthly fuel price
  file: an exact ``(year, month, day, period)`` row was required);
* one object per row (``NAME,BAND,YEAR,...,VALUE`` and
  ``NAME,YEAR,...,<sample>...``), names case-insensitive;
* timeslice patterns (``Pattern,Band,<object>...``);
* a Data File named directly on a property row (``t_text`` of class
  Data File), which was ignored: the row kept its placeholder value
  (e.g. a hydro ``Rating`` of 0) and the file name leaked into the
  materialised XML, where it was read as a timeslice.
"""

from __future__ import annotations

import xml.etree.ElementTree as ET
from datetime import datetime
from pathlib import Path

import pytest

from plexos2gtopt import plexos_model as pm
from plexos2gtopt.plexos_model import materialise_model
from plexos2gtopt.plexos_xml import NS
from plexos2gtopt.tests.test_cov_plexos_model import _Flex, _long, _opts


def _df(tmp_path: Path, name: str, body: str) -> pm._DataFile:
    path = tmp_path / name
    path.write_text(body, encoding="utf-8")
    return pm._DataFile(path)


def test_names_in_columns_step_semantics(tmp_path: Path) -> None:
    """Monthly rows: the owner's column, held until the next row."""
    df = _df(
        tmp_path,
        "price.csv",
        "YEAR,MONTH,DAY,PERIOD,Coal A,GNL B\n"
        "2026,3,1,1,100,10\n"
        "2026,4,1,1,110,11\n"
        "2026,5,1,1,120,12\n",
    )
    assert df.value(datetime(2026, 4, 17), 13, "1", owner="GNL B") == 11.0
    # Object names are case-insensitive.
    assert df.value(datetime(2026, 5, 31), 24, "1", owner="coal a") == 120.0
    assert df.value(datetime(2030, 1, 1), 1, "1", owner="Coal A") == 120.0
    with pytest.raises(KeyError, match="no row"):
        df.value(datetime(2026, 2, 28), 1, "1", owner="Coal A")
    with pytest.raises(KeyError, match="no column"):
        df.value(datetime(2026, 4, 1), 1, "1", owner="Other")


def test_sample_columns_still_selected(tmp_path: Path) -> None:
    """A multi-sample file keeps selecting the sample column."""
    df = _df(tmp_path, "wind.csv", "Year,Month,Day,Period,1,2\n2025,1,1,1,3,4\n")
    assert df.value(datetime(2025, 1, 1, 5), 6, "2", owner="WindFarm") == 4.0


def test_names_in_rows_long_layout(tmp_path: Path) -> None:
    """``NAME,BAND,YEAR,MONTH,DAY,PERIOD,VALUE``: unsorted dated rows."""
    df = _df(
        tmp_path,
        "maint.csv",
        "NAME,BAND,YEAR,MONTH,DAY,PERIOD,VALUE\n"
        "Cochrane 1,1,2015,3,31,1,0\n"
        "Cochrane 1,1,2015,1,1,1,0\n"
        "Cochrane 1,1,2015,3,1,1,1\n"
        "Cochrane 1,2,2015,1,1,1,7\n",
    )
    assert df.value(datetime(2015, 3, 15), 1, "1", owner="COCHRANE 1") == 1.0
    assert df.value(datetime(2015, 4, 1), 1, "1", owner="Cochrane 1") == 0.0
    assert df.value(datetime(2015, 4, 1), 1, "1", owner="Cochrane 1", band=2) == 7.0
    with pytest.raises(KeyError, match="no rows for 'Cochrane 2'"):
        df.value(datetime(2015, 4, 1), 1, "1", owner="Cochrane 2")


def test_names_in_rows_sample_columns_and_blanks(tmp_path: Path) -> None:
    """``NAME,YEAR,...,<sample>``: weekly rows, blank rows / cells."""
    df = _df(
        tmp_path,
        "inflow.csv",
        "NAME,YEAR,MONTH,DAY,PERIOD,1,2\n"
        "Colbun,2025,4,1,1,10,20\n"
        "Colbun,2025,4,8,1,11,\n"
        "Colbun,2053,1,1,1,,\n",
    )
    assert df.value(datetime(2025, 4, 5), 3, "2", owner="Colbun") == 20.0
    assert df.value(datetime(2025, 4, 9), 3, "1", owner="Colbun") == 11.0
    # The all-blank 2053 row is no data: the April 8 row still holds.
    assert df.value(datetime(2060, 1, 1), 1, "1", owner="Colbun") == 11.0
    with pytest.raises(KeyError, match="blank value"):
        df.value(datetime(2025, 4, 9), 3, "2", owner="Colbun")


def test_trailing_comma_header(tmp_path: Path) -> None:
    """An unnamed empty trailing column is not data."""
    df = _df(tmp_path, "csf.csv", "YEAR,MONTH,DAY,PERIOD,VALUE,\n2018,1,1,1,194.6,\n")
    assert df.columns == ["VALUE"]
    assert df.value(datetime(2019, 1, 1), 1, "1", owner="X") == 194.6


def test_pattern_layout(tmp_path: Path) -> None:
    """``Pattern,Band,<object>...``: the first matching pattern wins."""
    df = _df(
        tmp_path,
        "profile.csv",
        'Pattern,Band,SOLAR_A,WIND_B\n"M1,D1",1,0,5\n"M1,D2",1,40,6\nM2,1,50,7\n',
    )
    assert df.value(datetime(2026, 1, 2), 9, "1", owner="SOLAR_A") == 40.0
    assert df.value(datetime(2026, 2, 20), 1, "1", owner="WIND_B") == 7.0
    with pytest.raises(KeyError, match="no pattern matches"):
        df.value(datetime(2026, 3, 1), 1, "1", owner="WIND_B")
    with pytest.raises(ValueError, match="unparsed timeslice pattern"):
        _df(tmp_path, "bad.csv", "Pattern,Value\nQ7,1\n")


def test_unreadable_data_file_is_warned(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """A file in no known layout is a WARNING, not only a report note."""
    b = _Flex()
    b.add("Model", "M")
    b.add("Fuel", "F")
    b.add("Data File", "Bad")
    b.sd("Data File", "Bad", "Filename", 0.0, text="bad.csv")
    b.sd("Fuel", "F", "Price", 3.0, tags=(("Bad", None),))
    (tmp_path / "bad.csv").write_text("Name,Value\nF,1\n", encoding="utf-8")
    with caplog.at_level("WARNING", logger=pm.__name__):
        materialise_model(
            b.write(tmp_path / "x.xml"), _opts(data_dirs=(tmp_path,)), tmp_path / "o"
        )
    assert any("Data File 'Bad' not read" in r.message for r in caplog.records)
    assert _long(tmp_path / "o" / "Fuel_Price.csv")["F"][0] == 3.0


def test_materialise_names_in_columns_and_inline_files(tmp_path: Path) -> None:
    """End to end: a fuel price file (one column per fuel, monthly rows)
    and a generator Rating that names its Data File on the row itself."""
    b = _Flex()
    b.add("Model", "M")
    b.add("Node", "N")
    b.add("Fuel", "Coal")
    b.add("Fuel", "Gas")
    b.add("Generator", "Hydro1")
    b.add("Data File", "Prices")
    b.sd("Data File", "Prices", "Filename", 0.0, text="data\\prices.csv")
    b.sd("Fuel", "Coal", "Price", 0.0, tags=(("Prices", None),))
    b.sd("Fuel", "Gas", "Price", 0.0, tags=(("Prices", None),))
    b.sd("Generator", "Hydro1", "Max Capacity", 100.0)
    rating = b.sd("Generator", "Hydro1", "Rating", 0.0, text="data\\rating.csv")
    data = tmp_path / "data"
    data.mkdir()
    (data / "prices.csv").write_text(
        "YEAR,MONTH,DAY,PERIOD,Coal,Gas\n2024,12,1,1,90,8\n2025,1,1,1,100,9\n",
        encoding="utf-8",
    )
    (data / "rating.csv").write_text(
        "NAME,YEAR,MONTH,DAY,PERIOD,VALUE\n"
        "HYDRO1,2024,1,1,1,80\n"
        "HYDRO1,2025,1,1,13,60\n",
        encoding="utf-8",
    )
    xml = b.write(tmp_path / "x.xml")
    report = materialise_model(xml, _opts(data_dirs=(data,)), tmp_path / "o")
    prices = _long(tmp_path / "o" / "Fuel_Price.csv")
    assert prices["Coal"] == [100.0] * 24
    assert prices["Gas"] == [9.0] * 24
    gen = _long(tmp_path / "o" / "Gen_Rating.csv")["Hydro1"]
    assert gen[:12] == [80.0] * 12 and gen[12:] == [60.0] * 12
    assert report.object_data_files["Generator"]["Hydro1"] == ["rating.csv"]
    # The resolved row keeps no Data File reference in the static XML.
    out = ET.parse(tmp_path / "o" / "x.xml").getroot()
    texts = {
        (e.findtext(f"{NS}data_id"), e.findtext(f"{NS}value"))
        for e in out.findall(f"{NS}t_text")
    }
    assert (str(rating), "data\\rating.csv") not in texts
    # A Data File object's own Filename row is kept.
    assert any(v == "data\\prices.csv" for _, v in texts)


def test_cells_and_repeated_pattern_lookups(tmp_path: Path) -> None:
    """Blank-padded cells parse, text cells fail the file; pattern hits
    are cached per instant without mixing objects."""
    df = _df(tmp_path, "pad.csv", "YEAR,MONTH,DAY,PERIOD,A,B\n2025,1,1,1, 2 ,  \n")
    assert df.value(datetime(2025, 1, 1), 1, "1", owner="A") == 2.0
    with pytest.raises(KeyError, match="blank value"):
        df.value(datetime(2025, 1, 1), 1, "1", owner="B")
    with pytest.raises(ValueError, match="could not convert"):
        _df(tmp_path, "nd.csv", "YEAR,MONTH,DAY,PERIOD,A\n2025,1,1,1,#N/D\n")
    pat = _df(tmp_path, "p.csv", 'Pattern,X,Y\n"M1,D1",1,2\nM1,3,4\n')
    for _ in range(2):
        assert pat.value(datetime(2025, 1, 1), 1, "1", owner="Y") == 2.0
        assert pat.value(datetime(2025, 1, 1), 1, "1", owner="x") == 1.0
        assert pat.value(datetime(2025, 1, 2), 1, "1", owner="X") == 3.0
