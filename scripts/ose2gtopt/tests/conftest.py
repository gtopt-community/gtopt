# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures: the synthetic OSE2000 database in both layouts.

``data/mini_ose`` is a flat-layout database (``Ope`` file variants) of
three bars, two lines, three thermal units, a reservoir with its plant, a
series plant, an intake and an irrigation demand, two run-of-river units
(monthly energy, regulated; a solar per-block profile), industrial and
vegetative demand, two simulations and February-March 2007.  The
case-map variant copies it under ``Dat/`` and adds an ``OseCasDat.csv``.
"""

from __future__ import annotations

import csv
import shutil
from pathlib import Path

import pytest

MINI = Path(__file__).parent / "data" / "mini_ose"

#: OseCasDat column -> file under Dat/ (Windows separators, as CNE writes).
_CASE_COLUMNS: list[tuple[str, str]] = [
    ("CalParDat", "Dat\\Par\\CalParDat.csv"),
    ("SisBloDat", "Dat\\Eta\\EtaBloDatMen.csv"),
    ("SisSecSimHid", "Dat\\Eta\\SecSimHidMen.csv"),
    ("SisEleDat", "Dat\\Sis\\SisEleDat.csv"),
    ("SisBarDat", "Dat\\Bar\\BarDatParOpe.csv"),
    ("SisDemInd", "Dat\\Dem\\Industrial\\DemIndDatOpe.csv"),
    ("SisBloInd", "Dat\\Dem\\Industrial\\DemIndBloOpe.csv"),
    ("SisDemVeg", "Dat\\Dem\\Vegetativa\\DemVegDatOpe.csv"),
    ("SisBarVeg", "Dat\\Dem\\Vegetativa\\DemVegBarOpe.csv"),
    ("SisBloVeg", "Dat\\Dem\\Vegetativa\\DemVegBloOpe.csv"),
    ("SisLinDat", "Dat\\Lin\\LinDatParOpe.csv"),
    ("SisLinMan", "Dat\\Lin\\LinDatManOpe.csv"),
    ("SisCenTerPar", "Dat\\Cen\\Termica\\CenTerParOpe.csv"),
    ("SisCenTerMan", "Dat\\Cen\\Termica\\CenTerMan.csv"),
    ("SisCenTerEta", "Dat\\Cen\\Termica\\CenTerEta.csv"),
    ("SisCenTerEta", "Dat\\Cen\\Termica\\CenTerEtaSem.csv"),
    ("SisCenPasPar", "Dat\\Cen\\Pasada\\CenPasParOpe.csv"),
    ("SisCenEmbPar", "Dat\\Cen\\Embalse\\CenEmbParOpe.csv"),
    ("SisCenSerPar", "Dat\\Cen\\Serie\\CenSerParOpe.csv"),
    ("SisCenVirPar", "Dat\\Cen\\Virtual\\CenVirPar.csv"),
    ("SisCenVirEta", "Dat\\Cen\\Virtual\\CenVirEta.csv"),
    ("SisCenFal", "Dat\\Cen\\Falla\\CenFalPar.csv"),
    ("SisEmbDat", "Dat\\Emb\\EmbDatPar.csv"),
    ("SisEmbEta", "Dat\\Emb\\EmbDatEta.csv"),
    ("SisEmbCnv", "Dat\\Emb\\EmbDatCnv.csv"),
    ("SisAflDat", "Dat\\Afl\\AflLagoEtaSem.csv"),
    ("SisAflDat", "Dat\\Afl\\IndLagoEtaSem.csv"),
    ("SisAflDat", "Dat\\Afl\\EnePasEtaMen.csv"),
    ("SisAflDat", "Dat\\Afl\\AflSol.csv"),
    ("SisAflDat", "*"),
    ("SalArcPrt", "Dat\\Par\\SalArcPrt.csv"),
]


@pytest.fixture(scope="session")
def flat_dir() -> Path:
    """The flat-layout database shipped with the tests."""
    return MINI


def write_case_map(root: Path) -> Path:
    """Copy the mini database under ``root/Dat`` and write ``OseCasDat.csv``."""
    shutil.copytree(MINI, root / "Dat")
    (root / "Dat" / "Par" / "CalParDat.csv").write_text(
        "ParInd,ParNom,ParCam01,ParCam02,ParCam03,ParCam04\n"
        "1,#Rem,Flag,FecDatIni,FecDatFin,NAnoRel\n"
        "2,FecDatOpe,T,MesFeb-2007,MesMar-2006,1\n"
        "3,CalNSim,2,,,\n"
        "4,TasDesOpt,0.1,,,\n"
        "5,LinFMax,T,T,,\n"
        "6,LinFN-1,F,,,\n",
        encoding="utf-8",
    )
    weeks = ",".join(f"Sem{m}{w:02d}" for m in _MONTHS for w in range(1, 5))
    vals = ",".join(["50"] * 44 + ["10", "20", "30", "40"])  # March weeks
    (root / "Dat" / "Cen" / "Termica" / "CenTerEtaSem.csv").write_text(
        "CenINum,CenAñoFRlt,CenAñoIni,CenAñoFin,CenIBlo,CenNom,CenDatTip,CenEtaTip,"
        f"{weeks}\n1,F,2006,*,*,Gas Futuro,CenPotMax,EtaSem,{vals}\n",
        encoding="utf-8",
    )
    header = ["CasINum", "CasNom", *[c for c, _ in _CASE_COLUMNS]]
    full = ["1", "Case Full", *[f for _, f in _CASE_COLUMNS]]
    reduced = list(full)
    reduced[0], reduced[1] = "2", "Case Reduced"
    reduced[header.index("SisLinMan")] = "Sal\\Case Reduced\\LinManOpt.csv"
    with (root / "OseCasDat.csv").open("w", newline="", encoding="latin-1") as fh:
        writer = csv.writer(fh)
        writer.writerows([header, full, reduced])
    return root


_MONTHS = (
    "Abr",
    "May",
    "Jun",
    "Jul",
    "Ago",
    "Sep",
    "Oct",
    "Nov",
    "Dic",
    "Ene",
    "Feb",
    "Mar",
)


@pytest.fixture()
def case_map_dir(tmp_path: Path) -> Path:
    """A case-map database (``OseCasDat.csv`` + ``Dat/``) in a temp dir."""
    return write_case_map(tmp_path / "base")


def write_sen_case_map(root: Path) -> Path:
    """A 2024-1-shaped (SEN layout) database built from the mini one.

    The network tables live in ``Dat/{SIC,SING,SIX}/`` and the case map
    of ``Case SEN`` points bars, lines and thermal units to network-reduction
    outputs (``Sal\\Case SEN\\sisrdc\\...``) that are not in the database.
    ``Sur 154`` is listed in both SIC and SING (a duplicate); the SIX bar
    file has a header only, as in the published 2024-1 base.
    """
    write_case_map(root)
    dat = root / "Dat"
    moves = {
        "Bar/BarDatParOpe.csv": "SIC/Bar/BarDatParOpe_PNCP SIC.csv",
        "Lin/LinDatParOpe.csv": "SIC/Lin/LinDatParOpe_PNCP SIC.csv",
        "Cen/Termica/CenTerParOpe.csv": "SIC/Cen/Termica/CenTerParOpe_PNCP SIC.csv",
        "Cen/Pasada/CenPasParOpe.csv": "SIC/Cen/Pasada/Comun/CenPasPar_SIC.csv",
    }
    for src, dst in moves.items():
        (dat / dst).parent.mkdir(parents=True, exist_ok=True)
        (dat / src).rename(dat / dst)
    sic = dat / "SIC" / "Bar" / "BarDatParOpe_PNCP SIC.csv"
    header, *rows = sic.read_text(encoding="latin-1").splitlines()
    futura = [r for r in rows if ",Futura 220," in r]
    sur = [r for r in rows if ",Sur 154," in r]
    sic.write_text(
        "\n".join([header, *[r for r in rows if r not in futura]]) + "\n",
        encoding="latin-1",
    )
    sing = dat / "SING" / "Bar" / "BarDatParSING.csv"
    sing.parent.mkdir(parents=True)
    dup = sur[0].replace("SIC Sur", "SING Dup")
    sing.write_text("\n".join([header, *futura, dup]) + "\n", encoding="latin-1")
    six = dat / "SIX" / "Bar" / "BarDatParSIX.csv"
    six.parent.mkdir(parents=True)
    six.write_text(header + "\n", encoding="latin-1")
    _write_bess(dat / "SIC")
    with (root / "OseCasDat.csv").open(encoding="latin-1", newline="") as fh:
        table = list(csv.reader(fh))
    head = table[0]
    sen = list(table[1])
    sen[0], sen[1] = "3", "Case SEN"
    for col, out in (
        ("SisBarDat", "Bar.csv"),
        ("SisLinDat", "Lin.csv"),
        ("SisCenTerPar", "CenTer.csv"),
        ("SisCenPasPar", "CenPas.csv"),
    ):
        sen[head.index(col)] = f"Sal\\Case SEN\\sisrdc\\{out}"
    with (root / "OseCasDat.csv").open("w", newline="", encoding="latin-1") as fh:
        csv.writer(fh).writerows([*table, sen])
    return root


@pytest.fixture()
def sen_dir(tmp_path: Path) -> Path:
    """A SEN-layout database (``Dat/{SIC,SING,SIX}``, missing sisrdc files)."""
    return write_sen_case_map(tmp_path / "sen")


def _write_bess(sic: Path) -> None:
    """Two OSE2000 BESS (plant + storage) and one fixed-profile twin.

    ``Cen-ESS-1`` (Centro 220, 50 MW, 0.2 GWh) enters in March 2007;
    ``Cen-ESS-2`` in 2012, after the horizon.  The case map never lists
    these tables (``SisEmbAcu = *``), as in the published bases.
    """
    plants = sic / "Cen" / "Embalse" / "CenEmbParAcu.csv"
    plants.parent.mkdir(parents=True, exist_ok=True)
    plants.write_text(
        "CenINum,CenNom,CenFOpe,CenFecOpeIni,CenFecOpeFin,CenBar,CenConQGen,"
        "CenPotMax,CenPotMin,CenTurRen,CenDisEne,CenAux\n"
        "1,Cen-ESS-1,T,MesMar-2007,*,Centro 220,*,50,-50,1,1,Almacenamiento\n"
        "2,Cen-ESS-2,T,MesEne-2012,*,Centro 220,*,50,-50,1,1,Almacenamiento\n",
        encoding="latin-1",
    )
    store = sic / "Emb" / "EmbDatAcu.csv"
    store.parent.mkdir(parents=True, exist_ok=True)
    store.write_text(
        "EmbINum,EmbNom,EmbFOpe,EmbFAcu,EmbFecOpeIni,EmbFecOpeFin,EmbGenCnx,"
        "EmbEneIni,EmbEneFin,EmbEneMax,EmbEneMin\n"
        "1,Cen-ESS-1_Emb,T,T,MesMar-2007,*,Cen-ESS-1,0,0,0.2,0\n"
        "2,Cen-ESS-2_Emb,T,T,MesEne-2012,*,Cen-ESS-2,0,0,0.2,0\n",
        encoding="latin-1",
    )
    twin = sic / "Cen" / "Pasada" / "Almacenamiento" / "CenPasParAcu.csv"
    twin.parent.mkdir(parents=True, exist_ok=True)
    twin.write_text(
        "CenINum,CenNom,CenFOpe,CenFecOpeIni,CenFecOpeFin,CenBar,CenPMax,CenPMin,"
        "CenTurRen,CenDisEne,CenFReg,CenFAcu\n"
        "1,Almacenamiento Centro 01,T,MesMar-2007,*,Centro 220,50,-50,50,1,F,T\n",
        encoding="latin-1",
    )
