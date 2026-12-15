# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS generator auxiliary use (``_aux_use``, ``--generation-aux-use``).

Pins the property binding (Aux Fixed / Aux Base [MW], Aux Incr [%]), the
Region ``Load Metering Point`` default (Generator Terminal = not
applied), the ``on`` / ``off`` overrides, the explicit
``--generation-aux-use-file``, the gross / net rating basis and the
CEN PCP regression: COCHRANE_1 30.06 MW on a 246.1 MW net rating is
10.9 % of gross (12.2 % on a gross basis), never 30 %.
"""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)

from plexos2gtopt import _aux_use as A
from plexos2gtopt import gtopt_writer as gw
from plexos2gtopt.entities import GeneratorSpec
from plexos2gtopt.parsers import extract_generators
from plexos2gtopt.plexos_loader import locate_bundle
from plexos2gtopt.plexos_xml import load_xml
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle

_LOGGER = A.logger.name


@pytest.fixture(autouse=True)
def _clean_env(monkeypatch: pytest.MonkeyPatch) -> None:
    for var in (
        A.GENERATION_AUX_USE_ENV,
        A.GENERATION_AUX_USE_FILE_ENV,
        A.GENERATION_AUX_RATING_ENV,
    ):
        monkeypatch.delenv(var, raising=False)


def _gen(name: str, pmax: float, **kw: Any) -> GeneratorSpec:
    return GeneratorSpec(object_id=1, name=name, bus_name="b", pmax=pmax, **kw)


def _kit(
    props: dict[str, dict[str, float]],
    metering: tuple[int, ...] | None = (0,),
    units: dict[str, float] | None = None,
) -> DbKit:
    """Generators with Aux properties + Regions with Load Metering Point."""
    kit = DbKit()
    for name, values in props.items():
        oid = kit.obj("Generator", name)
        for prop, val in values.items():
            kit.sysprop("Generator", oid, prop, val)
        if units and name in units:
            kit.sysprop("Generator", oid, "Units", units[name])
    for k, mp in enumerate(metering or ()):
        rid = kit.obj("Region", f"R{k}")
        kit.sysprop("Region", rid, "Load Metering Point", float(mp))
    return kit


def _lf(gens: tuple[GeneratorSpec, ...]) -> dict[str, float]:
    return {g.name: g.aux_lossfactor for g in gens}


# ── binding detection and units ────────────────────────────────────────


def test_xml_binding_all_three_properties(tmp_path: Path) -> None:
    kit = _kit(
        {"BOB": {"Aux Fixed": 0.5, "Aux Base": 3.0, "Aux Incr": 3.0}},
        units={"BOB": 2.0},
    )
    aux, bound = A.read_generator_aux(kit.db, bundle(tmp_path))
    assert bound == frozenset()
    bob = aux["BOB"]
    assert (bob.aux_fixed, bob.aux_base, bob.aux_incr, bob.units) == (
        0.5,
        3.0,
        3.0,
        2.0,
    )
    assert dict(bob.sources) == {
        "Aux Fixed": "xml",
        "Aux Base": "xml",
        "Aux Incr": "xml",
    }
    # PLEXOS help example (units 2, rating 250 MW): MW parts every unit on
    # m = (0.5 + 3) x 2 = 7 MW; Aux Incr 3 % -> lossfactor 0.03 + 7 / 250.
    assert A.aux_lossfactor(bob, 250.0, "gross") == pytest.approx(0.058)


def test_units_mw_vs_percent() -> None:
    """Aux Incr is % (pct / 100); Aux Base / Fixed are MW (aux / rating)."""
    incr = A.GeneratorAux(name="G", aux_incr=5.0)
    base = A.GeneratorAux(name="G", aux_base=5.0)
    assert A.aux_lossfactor(incr, 100.0, "gross") == pytest.approx(0.05)
    assert A.aux_lossfactor(incr, 100.0, "net") == pytest.approx(0.05)
    assert A.aux_lossfactor(base, 100.0, "gross") == pytest.approx(0.05)
    assert A.aux_lossfactor(base, 100.0, "net") == pytest.approx(5.0 / 105.0)
    assert A.aux_lossfactor(base, 0.0, "gross") == 0.0
    assert A.aux_lossfactor(A.GeneratorAux(name="G", aux_incr=100.0), 1, "net") == 1


def test_datafile_binding_reads_bound_csv(tmp_path: Path) -> None:
    """A row tagged with a Data File takes its value from that CSV."""
    kit = _kit({})
    df = kit.obj("Data File", "AuxFile")
    kit.sysprop("Data File", df, "Filename", 0.0, text="Data\\Gen_AuxUse.csv")
    dfl = kit.obj("Data File", "AuxLong")
    kit.sysprop("Data File", dfl, "Filename", 0.0, text="Gen_AuxLong.csv")
    g1 = kit.obj("Generator", "G1")
    kit.sysprop("Generator", g1, "Aux Base", 0.0, tags=[df])
    g2 = kit.obj("Generator", "G2")
    kit.sysprop("Generator", g2, "Aux Incr", 0.0, tags=[dfl])
    g3 = kit.obj("Generator", "G3")
    kit.sysprop("Generator", g3, "Aux Base", 1.5, tags=[df])  # not in the file
    b = bundle(
        tmp_path,
        {
            "Gen_AuxUse.csv": "Name,Value\nG1,7.5\nbad,x\n",
            "Gen_AuxLong.csv": "NAME,YEAR,MONTH,DAY,PERIOD,BAND,VALUE\n"
            "G2,2026,1,1,1,1,4\nG2,2026,1,1,2,1,4\n",
        },
    )
    aux, bound = A.read_generator_aux(kit.db, b)
    assert bound == {"Gen_AuxUse.csv", "Gen_AuxLong.csv"}
    assert aux["G1"].aux_base == 7.5
    assert dict(aux["G1"].sources) == {"Aux Base": "Gen_AuxUse.csv"}
    assert aux["G2"].aux_incr == 4.0
    assert aux["G3"].aux_base == 1.5  # row value when the CSV lacks the gen


def test_bound_aux_csv_is_not_reported_as_orphan(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    kit = _kit({})
    df = kit.obj("Data File", "AuxFile")
    kit.sysprop("Data File", df, "Filename", 0.0, text="Gen_AuxUse.csv")
    g = kit.obj("Generator", "G")
    kit.sysprop("Generator", g, "Aux Base", 0.0, tags=[df])
    b = bundle(tmp_path, {"Gen_AuxUse.csv": "Name,Value\nG,5\n"})
    with caplog.at_level(logging.INFO, logger=_LOGGER):
        out = A.plan_generation_aux(kit.db, b, (_gen("G", 100.0),))
    assert "not bound" not in caplog.text
    assert "not applied" in caplog.text  # metering 0 -> informational
    assert _lf(out) == {"G": 0.0}


def test_no_generator_collection_or_aux_property(tmp_path: Path) -> None:
    assert A.read_generator_aux(DbKit().db, bundle(tmp_path)) == ({}, frozenset())
    kit = DbKit()
    kit.sysprop("Generator", kit.obj("Generator", "G"), "Max Capacity", 5.0)
    assert A.read_generator_aux(kit.db, bundle(tmp_path)) == ({}, frozenset())
    assert not A.datafile_filenames(kit.db)


# ── metering point and mode ────────────────────────────────────────────


def test_metering_generator_terminal_not_applied(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    kit = _kit({"G": {"Aux Base": 10.0}}, metering=(0, 0))
    gens = (_gen("G", 100.0), _gen("H", 50.0))
    with caplog.at_level(logging.INFO, logger=_LOGGER):
        out = A.plan_generation_aux(kit.db, bundle(tmp_path), gens)
    assert out == gens
    assert "not applied" in caplog.text
    assert "1 generator(s), ~10.0 MW" in caplog.text
    assert "Generator Terminal" in caplog.text
    assert "lossfactor" not in gw.build_generator_array(out)[0]


def test_no_region_defaults_to_generator_terminal(tmp_path: Path) -> None:
    kit = _kit({"G": {"Aux Base": 10.0}}, metering=None)
    gens = (_gen("G", 100.0),)
    assert A.plan_generation_aux(kit.db, bundle(tmp_path), gens) == gens


def test_metering_sent_out_applied(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    kit = _kit({"G": {"Aux Base": 10.0}, "I": {"Aux Incr": 2.0}}, metering=(1,))
    gens = (_gen("G", 100.0), _gen("H", 50.0), _gen("I", 200.0))
    with caplog.at_level(logging.WARNING, logger=_LOGGER):
        out = A.plan_generation_aux(kit.db, bundle(tmp_path), gens)
    assert _lf(out) == pytest.approx({"G": 0.10, "H": 0.0, "I": 0.02})
    assert out[0].pmax == 100.0  # gross basis: pmax unchanged
    assert "LOSS factor" in caplog.text and "approximation" in caplog.text
    arr = gw.build_generator_array(out)
    assert arr[0]["lossfactor"] == pytest.approx(0.10)
    assert "lossfactor" not in arr[1]


@pytest.mark.parametrize(
    ("mode", "metering", "applied"),
    [
        ("on", 0, True),
        ("off", 1, False),
        ("auto", 1, True),
        ("auto", 0, False),
    ],
)
def test_mode_overrides(
    tmp_path: Path, mode: str, metering: int, applied: bool
) -> None:
    kit = _kit({"G": {"Aux Fixed": 4.0}}, metering=(metering,))
    out = A.plan_generation_aux(
        kit.db, bundle(tmp_path), (_gen("G", 100.0),), mode=mode
    )
    assert out[0].aux_lossfactor == pytest.approx(0.04 if applied else 0.0)


def test_mode_from_env(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv(A.GENERATION_AUX_USE_ENV, "ON")
    monkeypatch.setenv(A.GENERATION_AUX_RATING_ENV, "net")
    kit = _kit({"G": {"Aux Base": 5.0}})
    out = A.plan_generation_aux(kit.db, bundle(tmp_path), (_gen("G", 100.0),))
    assert out[0].aux_lossfactor == pytest.approx(5.0 / 105.0)
    assert out[0].pmax == pytest.approx(105.0)


def test_mixed_metering_warns_not_applied(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING, logger=_LOGGER):
        assert not A.aux_applies("auto", {"A": 1, "B": 0})
    assert "mixed" in caplog.text and "A" in caplog.text
    assert not A.aux_applies("auto", {})


def test_invalid_mode_and_rating() -> None:
    with pytest.raises(ValueError, match="generation-aux-use"):
        A.generation_aux_use_mode("yes")
    with pytest.raises(ValueError, match="generation-aux-rating"):
        A.generation_aux_rating("terminal")
    assert A.generation_aux_use_mode() == "auto"
    assert A.generation_aux_rating() == "gross"


# ── plausibility and degenerate data ───────────────────────────────────


def test_plausibility_warning(tmp_path: Path, caplog: pytest.LogCaptureFixture) -> None:
    kit = _kit({"G": {"Aux Base": 30.0}, "OK": {"Aux Base": 3.0}})
    gens = (_gen("G", 100.0), _gen("OK", 100.0))
    with caplog.at_level(logging.WARNING, logger=_LOGGER):
        A.plan_generation_aux(kit.db, bundle(tmp_path), gens)
    assert "above 20 %" in caplog.text
    assert "G 30.0 %" in caplog.text
    assert "OK" not in caplog.text.split("above 20 %")[1].split("\n")[0]


def test_zero_rating_or_full_aux_skipped(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    kit = _kit({"Z": {"Aux Base": 3.0}, "F": {"Aux Incr": 100.0}})
    gens = (_gen("Z", 0.0), _gen("F", 10.0))
    with caplog.at_level(logging.WARNING, logger=_LOGGER):
        out = A.plan_generation_aux(kit.db, bundle(tmp_path), gens, mode="on")
    assert _lf(out) == {"Z": 0.0, "F": 0.0}
    assert "2 generator(s) without a positive rating" in caplog.text


def test_negative_values_clamped(tmp_path: Path) -> None:
    kit = _kit({"G": {"Aux Base": -3.0}}, units={"G": 0.0})
    aux, _ = A.read_generator_aux(kit.db, bundle(tmp_path))
    assert aux["G"].aux_base == 0.0 and aux["G"].units == 1.0
    assert not aux["G"].any_nonzero()


# ── orphan Gen_AuxUse.csv and the explicit file ────────────────────────

_PCP_AUX = "Name,Value\nCOCHRANE_1,30.06\nKELAR,11.0\nCAMPICHE,21.5\nZERO,0\n"


def _pcp_gens() -> tuple[GeneratorSpec, ...]:
    return (
        _gen("COCHRANE_1", 246.1, pmax_profile=(246.1, 200.0)),
        _gen("KELAR", 462.7),
        _gen("CAMPICHE", 248.3),
    )


def test_orphan_csv_reported_never_applied(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """CEN PCP shape: Aux Base rows all 0, CSV unbound -> INFO only."""
    kit = _kit({n: {"Aux Base": 0.0} for n in ("COCHRANE_1", "KELAR", "CAMPICHE")})
    gens = _pcp_gens()
    b = bundle(tmp_path, {"Gen_AuxUse.csv": _PCP_AUX})
    for mode in A.GENERATION_AUX_USE_MODES:
        caplog.clear()
        with caplog.at_level(logging.INFO, logger=_LOGGER):
            out = A.plan_generation_aux(kit.db, b, gens, mode=mode)
        assert out == gens
        assert all("lossfactor" not in e for e in gw.build_generator_array(out))
        assert "Gen_AuxUse.csv is not bound" in caplog.text
        assert "3 generator(s), total 62.6 MW" in caplog.text
        assert "max 10.9 % (COCHRANE_1)" in caplog.text
        assert not [r for r in caplog.records if r.levelno >= logging.WARNING]


def test_orphan_csv_disagreement_warned(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    kit = _kit({"KELAR": {"Aux Base": 5.0}, "CAMPICHE": {"Aux Base": 21.5}})
    b = bundle(tmp_path, {"Gen_AuxUse.csv": _PCP_AUX})
    with caplog.at_level(logging.WARNING, logger=_LOGGER):
        A.plan_generation_aux(kit.db, b, _pcp_gens())
    assert "disagrees" in caplog.text
    assert "KELAR xml 5 MW vs csv 11 MW" in caplog.text
    assert "CAMPICHE" not in caplog.text


def test_orphan_csv_all_zero_is_silent(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    b = bundle(tmp_path, {"Gen_AuxUse.csv": "Name,Value\nG,0\n"})
    with caplog.at_level(logging.INFO, logger=_LOGGER):
        A.plan_generation_aux(_kit({}).db, b, (_gen("NOPE", 0.0),))
    assert caplog.text == ""


@pytest.mark.parametrize(
    ("basis", "expected"),
    [("net", 30.06 / (246.1 + 30.06)), ("gross", 30.06 / 246.1)],
)
def test_cochrane_regression_never_30_percent(
    tmp_path: Path, basis: str, expected: float
) -> None:
    """30.06 MW on 246.1 MW: 10.9 % (net) / 12.2 % (gross), never 30 %."""
    b = bundle(tmp_path, {"Gen_AuxUse.csv": _PCP_AUX})
    out = A.plan_generation_aux(
        _kit({}).db, b, _pcp_gens(), aux_file="Gen_AuxUse.csv", rating=basis
    )
    coch = out[0]
    assert coch.aux_lossfactor == pytest.approx(expected)
    assert coch.aux_lossfactor < 0.2
    assert coch.aux_lossfactor != pytest.approx(0.3006)
    assert round(coch.aux_lossfactor * 100.0, 1) == (10.9 if basis == "net" else 12.2)
    if basis == "net":
        # gross pmax so the net (sent-out) limit stays the rating
        assert coch.pmax == pytest.approx(246.1 + 30.06)
        assert coch.pmax * (1.0 - coch.aux_lossfactor) == pytest.approx(246.1)
        assert coch.pmax_profile[1] == pytest.approx(200.0 / (1 - expected))
    else:
        assert coch.pmax == 246.1


def test_explicit_file_off_and_disk_path(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    path = tmp_path / "ext" / "aux.csv"
    path.parent.mkdir()
    path.write_text("NAME,VALUE\nKELAR,11.0\n")
    b = bundle(tmp_path / "b")
    off = A.plan_generation_aux(
        _kit({}).db, b, _pcp_gens(), aux_file=str(path), mode="off"
    )
    assert _lf(off)["KELAR"] == 0.0
    monkeypatch.setenv(A.GENERATION_AUX_USE_FILE_ENV, str(path))
    on = A.plan_generation_aux(_kit({}).db, b, _pcp_gens())
    assert _lf(on)["KELAR"] == pytest.approx(11.0 / 462.7)
    with pytest.raises(FileNotFoundError, match="generation-aux-use-file"):
        A.read_aux_file(b, str(tmp_path / "missing.csv"))


# ── extract_generators no longer reads Gen_AuxUse.csv ──────────────────


def test_extract_generators_ignores_aux_csv(tmp_path: Path) -> None:
    kit = DbKit()
    node = kit.obj("Node", "n1")
    g = kit.obj("Generator", "COCHRANE_1")
    kit.mem("Generator", "Node", g, node, coll_name="Nodes")
    b = bundle(
        tmp_path,
        {
            "Gen_AuxUse.csv": _PCP_AUX,
            "Gen_Rating.csv": "NAME,YEAR,MONTH,DAY,PERIOD,BAND,VALUE\n"
            "COCHRANE_1,2026,1,1,1,1,246.1\n",
        },
    )
    gen = extract_generators(kit.db, b)[0]
    assert gen.aux_lossfactor == 0.0
    assert "lossfactor" not in gw.build_generator_array((gen,))[0]


# ── CEN PCP 2026-11-03: no lossfactor from aux under any mode ──────────

_PCP_REL = "chile/daily_scheduling/pcp_2026-11-03/source/DATOS20261103.zip.xz"
_PCP = external_case_path(_PCP_REL)


@pytest.mark.slow
@pytest.mark.skipif(_PCP is None, reason=missing_case_reason(_PCP_REL))
@pytest.mark.parametrize("mode", A.GENERATION_AUX_USE_MODES)
def test_pcp_20261103_no_aux_lossfactor(mode: str) -> None:
    """PCP: XML Aux Base all 0, metering Generator Terminal, CSV unbound."""
    assert _PCP is not None
    with locate_bundle(_PCP) as b:
        db = load_xml(b.xml_path)
        assert set(A.load_metering_points(db).values()) == {0}
        aux, bound = A.read_generator_aux(db, b)
        assert "Gen_AuxUse.csv" not in bound
        assert aux and not any(a.any_nonzero() for a in aux.values())
        gens = extract_generators(db, b)
        out = A.plan_generation_aux(db, b, gens, mode=mode)
    assert out == gens
    assert all("lossfactor" not in e for e in gw.build_generator_array(out))
