# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Table catalogue, time frame, hydrologies and inflows."""

from __future__ import annotations

from pathlib import Path

import pytest

from ose2gtopt.catalog import Catalog, CatalogError, list_cases
from ose2gtopt.database import OseDatabase, Params, horizon


def test_flat_catalog(flat_dir: Path) -> None:
    cat = Catalog.open(flat_dir)
    assert cat.layout == "flat" and cat.case == "flat-ope"
    assert [p.name for p in cat.files["bars"]] == ["BarDatParOpe.csv"]
    assert len(cat.files["inflows"]) == 4
    assert list_cases(flat_dir) == []
    # Opt variant: missing Opt files fall back to the shared file stem, if any
    opt = Catalog.open(flat_dir, variant="opt")
    assert "bars" not in opt.files and "reservoirs" in opt.files
    with pytest.raises(CatalogError):
        Catalog.open(flat_dir, variant="xyz")


def test_not_a_database(tmp_path: Path) -> None:
    (tmp_path / "x").mkdir()
    with pytest.raises(CatalogError):
        Catalog.open(tmp_path)


def test_case_map_catalog(case_map_dir: Path) -> None:
    assert list_cases(case_map_dir) == ["Case Full", "Case Reduced"]
    cat = Catalog.open(case_map_dir)  # default: last case
    assert cat.case == "Case Reduced"
    assert cat.missing == ["Sal\\Case Reduced\\LinManOpt.csv"]
    full = Catalog.open(case_map_dir, case="1")
    assert full.case == "Case Full" and not full.missing
    assert len(full.files["thermal_profiles"]) == 2
    assert Catalog.open(case_map_dir, case="case full").case == "Case Full"
    with pytest.raises(CatalogError, match="Case Full"):
        Catalog.open(case_map_dir, case="nope")
    # the root may be one level down
    assert Catalog.open(case_map_dir.parent, case="1").root == case_map_dir


def test_empty_case_map(tmp_path: Path) -> None:
    (tmp_path / "OseCasDat.csv").write_text("CasINum,CasNom\n", encoding="utf-8")
    with pytest.raises(CatalogError):
        Catalog.open(tmp_path)


def test_params_and_horizon(flat_dir: Path, case_map_dir: Path) -> None:
    params = Params.from_catalog(Catalog.open(flat_dir))
    assert params.text("EtaIni", 0) == "MesFeb"
    assert params.number("CalNSim") == 2
    assert params.number("missing", default=7.0) == 7.0
    assert params.flag("LinFMax", 1) and not params.flag("LinFMax", 0)
    assert params.flag("missing", default=True)
    assert horizon(params) == ((2007, 2), (2007, 3))
    cm = Params.from_catalog(Catalog.open(case_map_dir, case="1"))
    assert horizon(cm) == ((2007, 2), (2007, 3))
    with pytest.raises(ValueError, match="horizon"):
        horizon(Params({}))
    with pytest.raises(ValueError):
        horizon(Params({"fecdatope": ["T", "*", "*", "0"]}))
    with pytest.raises(ValueError):
        horizon(Params({"etaini": ["MesFeb", ""]}))


def test_database_time_frame(flat_dir: Path) -> None:
    db = OseDatabase.load(Catalog.open(flat_dir))
    assert [(s.year, s.month) for s in db.stages] == [(2007, 2), (2007, 3)]
    assert db.block_shares == [[0.75, 0.25], [0.8, 0.2]]
    assert db.n_sim == 2
    assert db.hydrology(db.stages[0], 2) == 2
    assert db.hydrology(db.stages[0], 9) == 9  # no sequence row: identity
    assert db.discount_factor(db.stages[0]) == 1.0
    assert db.discount_factor(db.stages[1]) == pytest.approx(1.1 ** (-672 / 8760))
    cut = OseDatabase.load(Catalog.open(flat_dir), last=(2007, 2), n_sim=1)
    assert len(cut.stages) == 1 and cut.n_sim == 1
    with pytest.raises(ValueError, match="empty"):
        OseDatabase.load(Catalog.open(flat_dir), last=(2006, 1))


def test_inflows(flat_dir: Path) -> None:
    db = OseDatabase.load(Catalog.open(flat_dir))
    feb, mar = db.stages
    inf = db.inflows
    assert "lago" in inf.names() and inf.kind("Lago") == "datcau"
    assert inf.kind("Pasada Rio") == "datene" and inf.kind("nothing") == ""
    # weekly mean: record 1 Feb = mean(20, 24, 28, 32)
    assert inf.value("Lago", feb, 1) == pytest.approx(26.0)
    assert inf.value("Lago", mar, 1) == pytest.approx(40.0)
    # hydrology 2 reads record 2 except in March (index table) -> record 1
    assert inf.value("Lago", feb, 2) == pytest.approx(46.0)
    assert inf.value("Lago", mar, 2) == pytest.approx(40.0)
    assert inf.value("Pasada Rio", feb, 2) == pytest.approx(13.44)
    assert inf.has_blocks("Solar Norte") and not inf.has_blocks("Lago")
    assert inf.value("Solar Norte", feb, 1, 1) == pytest.approx(0.4)
    assert inf.value("Solar Norte", feb, 1, 2) == pytest.approx(0.0)
    assert inf.value("nothing", feb, 1) is None
    assert inf.value("Lago", feb, 99) is None


def test_missing_blocks_and_bad_inflow_table(tmp_path: Path, flat_dir: Path) -> None:
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "db"
    shutil.copytree(flat_dir, base)
    (base / "Eta" / "EtaBloDatMen.csv").write_text(
        "EtaBloINum,IAnoIni,IAnoFin,EtaNom,NBlo,Blo01\n1,1,*,MesAbr,1,1\n"
    )
    (base / "Afl" / "Bad.csv").write_text("AflNom,X\nLago,1\n")
    db = OseDatabase.load(Catalog.open(base))
    assert db.block_shares == [[1.0], [1.0]]
    assert "lago" in db.inflows.names()


def _blocks_copy(
    tmp_path: Path, flat_dir: Path, rows: str, name: str = "db"
) -> Catalog:
    """The mini database with its block-share table replaced by ``rows``."""
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / name
    shutil.copytree(flat_dir, base)
    (base / "Eta" / "EtaBloDatMen.csv").write_text(
        "EtaBloINum,IAnoIni,IAnoFin,EtaNom,NBlo,Blo01,Blo02\n" + rows
    )
    return Catalog.open(base)


def test_block_shares_reject_non_positive(tmp_path: Path, flat_dir: Path) -> None:
    """A zero or negative share would give the block a non-positive duration."""
    cat = _blocks_copy(tmp_path, flat_dir, "1,1,*,MesFeb,2,-0.75,0.25\n", "neg")
    with pytest.raises(ValueError, match="non-positive block share"):
        OseDatabase.load(cat)
    cat = _blocks_copy(tmp_path, flat_dir, "1,1,*,MesFeb,2,0,1\n", "zero")
    with pytest.raises(ValueError, match="non-positive block share"):
        OseDatabase.load(cat)


def test_block_shares_not_fractions_warn_and_normalize(
    tmp_path: Path, flat_dir: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """Percentages (75, 25) still read, but with a WARNING naming them."""
    cat = _blocks_copy(
        tmp_path,
        flat_dir,
        "1,1,*,MesFeb,2,75,25\n2,1,*,MesMar,2,0.8,0.2\n",
    )
    with caplog.at_level("WARNING"):
        db = OseDatabase.load(cat)
    assert db.block_shares[0] == [0.75, 0.25]
    assert "not fractions" in caplog.text


def test_block_shares_decimal_comma(tmp_path: Path, flat_dir: Path) -> None:
    """A regional decimal comma in a quoted cell parses through num()."""
    cat = _blocks_copy(
        tmp_path,
        flat_dir,
        '1,1,*,MesFeb,2,"0,75","0,25"\n2,1,*,MesMar,2,0.8,0.2\n',
    )
    db = OseDatabase.load(cat)
    assert db.block_shares == [[0.75, 0.25], [0.8, 0.2]]


def test_sen_layout_assembles_full_network(
    sen_dir: Path, case_map_dir: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level("WARNING"):
        cat = Catalog.open(sen_dir, case="Case SEN")
    assert sorted(cat.assembled) == ["bars", "lines", "ror", "thermal"]
    assert [p.parent.parent.name for p in cat.files["bars"]] == ["SIC", "SING", "SIX"]
    assert (
        sum("assembled from the full-network" in r.message for r in caplog.records) == 4
    )
    assert any("sisrdc" in m for m in cat.missing)
    bars = [r["barnom"] for r in cat.rows("bars")]
    assert bars == ["Norte 220", "Centro 220", "Sur 154", "Futura 220"]
    # the SIC row of the duplicate is kept
    sur = next(r for r in cat.rows("bars") if r["barnom"] == "Sur 154")
    assert sur["barsis"] == "SIC Sur"
    assert cat.duplicates == [("bars", "Sur 154")]
    # a complete case is not assembled
    assert not Catalog.open(case_map_dir, case="Case Full").assembled
