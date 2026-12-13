# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""SI unit catalog + strict unit engine, Python side.

Mirrors ``test/source/test_units.cpp``: the catalog parses, ambiguity
(``KWh`` / ``kwh``) is rejected, conversions and dimension checks work,
(unit, scale) certificates rescale, every gtopt unit string validates,
the C++/Python parity golden is bit-exact and the restricted pint
registry agrees with the catalog engine.
"""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared import units as U
from gtopt_shared.units import (
    ScaledUnit,
    UnitCatalog,
    UnitError,
    UnitErrorCode,
    UnitMode,
)

REPO = Path(__file__).resolve().parents[3]
SHARE_CATALOG = REPO / "share" / "gtopt" / "units_catalog.json"
GOLDEN = REPO / "test" / "fixtures" / "units_parity_golden.json"
DIALECTS = REPO / "share" / "gtopt" / "unit_dialects.json"


@pytest.fixture(name="cat")
def fixture_cat() -> UnitCatalog:
    return U.get_catalog()


def _code(expr: str, mode: str = "strict") -> UnitErrorCode:
    with pytest.raises(UnitError) as info:
        U.parse_unit(expr, mode)
    return info.value.code


def _catalog(units: list[dict[str, Any]], **extra: Any) -> dict[str, Any]:
    return {
        "version": 1,
        "base_dimensions": [{"name": "length", "symbol": "m"}],
        "units": units,
        **extra,
    }


def _u(symbol: str, **kw: Any) -> dict[str, Any]:
    row: dict[str, Any] = {
        "symbol": symbol,
        "dimension": {"length": 1},
        "factor": 1,
        "description": "",
        "aliases": [],
    }
    row.update(kw)
    return row


# -- catalog ----------------------------------------------------------------


def test_catalog_parses(cat: UnitCatalog) -> None:
    assert cat.version == 1
    assert len(cat.base_dimensions) >= 8
    for sym in ("MW", "MWh", "GWh", "kWh", "hm3", "Mm3", "m3", "USD", "tCO2e"):
        assert cat.find_symbol(sym) is not None, sym
    for sym in ("h", "%", "p.u.", "rad", "kV", "MVA", "year", "GJ", "MMBtu"):
        assert cat.find_symbol(sym) is not None, sym
    assert cat.find_symbol("pu") is None  # alias, not a symbol
    assert "pu" in cat.symbols_and_aliases()


def test_packaged_catalog_matches_share_copy() -> None:
    packaged = Path(U.__file__).parent / "data" / "units_catalog.json"
    assert packaged.read_bytes() == SHARE_CATALOG.read_bytes(), (
        "cp share/gtopt/units_catalog.json scripts/gtopt_shared/data/"
    )


@pytest.mark.parametrize(
    ("data", "needle"),
    [
        (_catalog([_u("mW"), _u("MW", factor=2)]), "collides"),
        (_catalog([_u("m"), _u("m")]), "listed twice"),
        (_catalog([_u("s", dimension={"time": 1})]), "unknown dimension"),
        (_catalog([_u("m", factor=0)]), "non-positive"),
        (_catalog([_u("m", factor=float("inf"))]), "non-positive"),
        (_catalog([_u("m", offset=float("nan"))]), "non-finite offset"),
        (_catalog([_u("m", dimension={"length": 200})]), "out of range"),
        (_catalog([_u("m/s")]), "invalid symbol"),
        (
            _catalog([_u("m", aliases=[{"symbol": "metre", "status": "maybe"}])]),
            "status",
        ),
        ({"version": 2}, "version"),
        ({"version": 1, "base_dimensions": []}, "base dimensions"),
        (
            {
                "version": 1,
                "base_dimensions": [
                    {"name": "l", "symbol": "m"},
                    {"name": "l", "symbol": "m"},
                ],
            },
            "duplicate base",
        ),
    ],
)
def test_inconsistent_catalogs_rejected(data: dict[str, Any], needle: str) -> None:
    with pytest.raises(U.CatalogError, match=needle):
        UnitCatalog(data)


def test_catalog_from_file_errors(tmp_path: Path) -> None:
    bad = tmp_path / "bad.json"
    bad.write_text("{", encoding="utf-8")
    with pytest.raises(U.CatalogError, match="cannot read"):
        UnitCatalog.from_file(bad)
    with pytest.raises(U.CatalogError, match="cannot read"):
        UnitCatalog.from_file(tmp_path / "missing.json")


def test_env_override_only_under_pytest(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    small = tmp_path / "cat.json"
    small.write_text(json.dumps(_catalog([_u("m")])), encoding="utf-8")
    monkeypatch.setenv(U.CATALOG_ENV, str(small))
    assert U.catalog_path() == small
    assert len(U.get_catalog().entries) == 1
    monkeypatch.delenv("PYTEST_CURRENT_TEST")
    assert U.catalog_path() != small  # production never reads the env


# -- strictness -------------------------------------------------------------


def test_ambiguous_units_rejected_in_both_modes() -> None:
    for mode in ("strict", "lenient"):
        assert _code("KWh", mode) is UnitErrorCode.CASE_MISMATCH
        assert _code("kwh", mode) is UnitErrorCode.CASE_MISMATCH
    assert _code("Mw") is UnitErrorCode.CASE_MISMATCH
    assert _code("MWH") is UnitErrorCode.CASE_MISMATCH
    assert _code("foo") is UnitErrorCode.UNKNOWN_SYMBOL
    assert _code("kJ") is UnitErrorCode.UNKNOWN_SYMBOL  # no automatic prefixes
    with pytest.raises(UnitError, match="did you mean 'kWh'"):
        U.parse_unit("KWh")


def test_case_typo_hint_of_non_ascii_symbol() -> None:
    """Mirror of the C++ locale test: only A-Z are folded, so the UTF-8
    bytes of a symbol such as degree sign + "c" stay intact in the hint."""
    assert _code("\u00b0c") is UnitErrorCode.CASE_MISMATCH
    with pytest.raises(UnitError, match="did you mean 'degC'") as exc:
        U.parse_unit("\u00b0c")
    assert "'\u00b0c'" in str(exc.value)
    with pytest.raises(UnitError, match="did you mean 'ohm'"):
        U.parse_unit("OHM")
    assert U.parse_unit("\u03a9").canonical == U.parse_unit("ohm").canonical


@pytest.mark.parametrize(
    "bad",
    ["USD/(m3/s", "USD/", "MW^", "MW^100", "a b", "MW..s", "()", "*MW", "MW)"],
)
def test_syntax_errors(bad: str) -> None:
    assert _code(bad) is UnitErrorCode.SYNTAX


def test_exponent_edges(cat: UnitCatalog) -> None:
    zero = cat.parse("m^0")
    assert zero.factor == 1.0
    assert cat.dimension_string(zero.dimension) == "1"
    assert cat.parse("MW^-2").factor == 1e-12
    assert _code("km2^60") is UnitErrorCode.SYNTAX  # |2*60| > 99
    assert _code("km2^40*km2^40") is UnitErrorCode.SYNTAX
    assert not cat.is_valid("KWh")
    assert cat.is_valid("kWh")


def test_offset_units_standalone_only() -> None:
    assert U.is_valid_unit("degC")
    assert _code("degC/h") is UnitErrorCode.OFFSET_UNIT
    assert _code("degC^2") is UnitErrorCode.OFFSET_UNIT
    with pytest.raises(UnitError) as info:
        U.conversion_factor("degC", "K")
    assert info.value.code is UnitErrorCode.OFFSET_UNIT


def test_deprecated_aliases(caplog: pytest.LogCaptureFixture) -> None:
    assert _code("pu") is UnitErrorCode.DEPRECATED_ALIAS
    assert _code("$/MWh") is UnitErrorCode.DEPRECATED_ALIAS
    assert _code("hm³") is UnitErrorCode.DEPRECATED_ALIAS
    assert _code("tCO2") is UnitErrorCode.DEPRECATED_ALIAS
    u = U.parse_unit("$/MWh", UnitMode.LENIENT)
    assert u.canonical == "USD/MWh"
    assert len(u.warnings) == 1
    assert "deprecated alias" in caplog.text
    # accepted aliases normalize silently in strict mode
    yr = U.parse_unit("USD/kW/yr")
    assert yr.canonical == "USD/kW/year"
    assert not yr.warnings
    assert U.normalize_unit("hm³/s", "lenient") == "hm3/s"


def test_bad_mode_name() -> None:
    with pytest.raises(ValueError, match="unknown unit mode"):
        U.parse_unit("MW", "loose")


@pytest.mark.parametrize(
    ("expr", "canonical", "dim"),
    [
        ("", "1", "1"),
        ("1/year", "1/year", "time^-1"),
        ("MW.s", "MW.s", "length^2.mass.time^-2"),
        ("USD/(m3/s)/h", "USD/(m3/s)/h", "length^-3.currency"),
        ("p.u.", "p.u.", "1"),
        ("(m3/s)^-1", "(m3/s)^-1", "length^-3.time"),
        ("tCO2e/MWh", "tCO2e/MWh", "length^-2.mass^-1.time^2.emission"),
    ],
)
def test_canonical_and_dimension(
    cat: UnitCatalog, expr: str, canonical: str, dim: str
) -> None:
    u = cat.parse(expr)
    assert u.canonical == canonical
    assert cat.dimension_string(u.dimension) == dim


# -- conversions ------------------------------------------------------------


@pytest.mark.parametrize(
    ("value", "src", "dst", "expected"),
    [
        (1.0, "MWh", "kWh", 1000.0),
        (1000.0, "kWh", "MWh", 1.0),
        (1.0, "MWh", "GJ", 3.6),
        (3.6, "GJ", "MWh", 1.0),
        (1.0, "kWh", "GJ", 0.0036),
        (1.0, "hm3", "m3", 1e6),
        (1e6, "m3", "hm3", 1.0),
        (1.0, "hm3", "Mm3", 1.0),
        (1.0, "USD/MWh", "USD/kWh", 0.001),
        (1.0, "USD/kWh", "USD/MWh", 1000.0),
        (1.0, "m3/s", "hm3/h", 0.0036),
        (1.0, "MW/min", "MW/h", 60.0),
        (20.0, "degC", "K", 293.15),
        (300.0, "K", "degC", 26.85),
    ],
)
def test_conversions(value: float, src: str, dst: str, expected: float) -> None:
    assert U.convert(value, src, dst) == pytest.approx(expected)


@pytest.mark.parametrize(
    ("src", "dst"),
    [("MW", "MWh"), ("USD", "AUD"), ("t", "tCO2e"), ("hm3", "m3/s")],
)
def test_dimension_mismatch(cat: UnitCatalog, src: str, dst: str) -> None:
    with pytest.raises(UnitError) as info:
        cat.convert(1.0, src, dst)
    assert info.value.code is UnitErrorCode.DIMENSION_MISMATCH
    with pytest.raises(UnitError):
        cat.check_dimension(src, dst)


def test_unit_conversion_factor_direct(cat: UnitCatalog) -> None:
    with pytest.raises(UnitError) as info:
        U.unit_conversion_factor(cat.parse("MW"), cat.parse("MWh"))
    assert info.value.code is UnitErrorCode.DIMENSION_MISMATCH
    assert U.unit_conversion_factor(cat.parse("GWh"), cat.parse("MWh")) == 1000.0
    cat.check_dimension("GWh", "MWh")


def test_scaled_unit_certificates(cat: UnitCatalog) -> None:
    assert U.rescale_factor(ScaledUnit("MWh", 1000.0), ScaledUnit("GWh")) == 1.0
    assert cat.to_physical(2.5, ScaledUnit("hm3", 1e-3), "m3") == pytest.approx(2500)
    for scale in (0.0, math.inf, math.nan):
        with pytest.raises(UnitError) as info:
            cat.rescale_factor(ScaledUnit("MW", scale), ScaledUnit("MW"))
        assert info.value.code is UnitErrorCode.INVALID_SCALE
    with pytest.raises(UnitError) as info:
        cat.rescale_factor(ScaledUnit("MW"), ScaledUnit("MWh"))
    assert info.value.code is UnitErrorCode.DIMENSION_MISMATCH


# -- every gtopt unit string validates ----------------------------------------


def test_every_unit_dialect_string_validates(cat: UnitCatalog) -> None:
    rows = json.loads(DIALECTS.read_text(encoding="utf-8"))["units"]
    bad = [r for r in rows if not cat.is_valid(r["unit"])]
    assert not bad, bad


def test_converter_unit_strings_validate(cat: UnitCatalog) -> None:
    # pylint: disable=import-outside-toplevel
    from gtopt_emission_dual.main import STORAGE_STREAMS
    from gtopt_shared.cost_defaults import COST_DEFAULTS
    from gtopt_shared.country import load_country
    from plexos2gtopt.gtopt_writer import _PROVENANCE_CLASS_DOC

    strings: list[str] = []
    for doc in _PROVENANCE_CLASS_DOC.values():
        strings.extend(doc["units"].values())
    for d in COST_DEFAULTS.values():
        strings.append(d.unit_cost)
        if d.emissions_mode is not None:
            strings.append(d.unit_emissions)
    strings.extend(unit for _, unit in STORAGE_STREAMS.values())
    for cc in ("au", "cl", "co", "gt", "pe"):
        c = load_country(cc)
        if c.unserved_energy is not None:
            strings.append(c.unserved_energy.unit)
        if c.carbon_unit:
            strings.append(c.carbon_unit)
    bad = [s for s in strings if not cat.is_valid(s)]
    assert not bad, bad


# -- C++ / Python parity ------------------------------------------------------


def test_parity_golden_is_current(cat: UnitCatalog) -> None:
    golden = json.loads(GOLDEN.read_text(encoding="utf-8"))
    assert golden == U.build_parity_golden(cat), (
        "regenerate: python -m gtopt_shared.units --write-parity-golden "
        "test/fixtures/units_parity_golden.json"
    )
    spellings = len(cat.symbols_and_aliases())
    assert len(golden["expressions"]) >= 2 * spellings


def test_main_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    out = tmp_path / "golden.json"
    assert U.main(["--write-parity-golden", str(out), "MWh", "USD/kWh"]) == 0
    assert json.loads(out.read_text(encoding="utf-8"))["expressions"]
    assert U.main(["KWh"]) == 1
    assert U.main(["--convert", "1", "MWh", "GJ"]) == 0
    assert U.main(["--convert", "1", "MW", "MWh"]) == 1
    assert U.main(["--catalog", str(SHARE_CATALOG), "--mode", "lenient", "pu"]) == 0
    text = capsys.readouterr().out
    assert "3.6" in text and "case_mismatch" in text and "dimension_mismatch" in text


# -- pint interop ---------------------------------------------------------------


def test_pint_registry_matches_catalog(cat: UnitCatalog) -> None:
    pint = pytest.importorskip("pint")
    reg = U.pint_registry()
    # restricted: case-variants and pint's own defaults are unknown
    for name in ("KWh", "kwh", "kilowatt_hour", "foot"):
        with pytest.raises(pint.errors.UndefinedUnitError):
            reg.parse_units(name)
    exprs = [*cat.symbols_and_aliases(), *U.PARITY_EXPRESSIONS]
    checked = 0
    for expr in exprs:
        try:
            u = cat.parse(expr, "lenient")
        except UnitError:
            continue
        if u.offset:
            continue
        q = (1.0 * U.to_pint(expr, "lenient")).to_base_units()
        assert q.magnitude == pytest.approx(u.factor, rel=1e-12), expr
        dims = dict(q.dimensionality.items())
        expected = {
            f"[{name}]": u.dimension[i]
            for i, (name, _) in enumerate(cat.base_dimensions)
            if u.dimension[i]
        }
        assert dims == expected, expr
        checked += 1
    assert checked > 50
    # offset unit through pint
    q = reg.Quantity(20.0, U.to_pint("degC"))
    assert q.to(U.to_pint("K")).magnitude == pytest.approx(293.15)
    assert U.to_pint("") == reg.dimensionless
    with pytest.raises(UnitError):
        U.to_pint("KWh")


def test_pint_name(cat: UnitCatalog) -> None:
    assert cat.pint_name("MWh") == "MWh"
    assert cat.pint_name("%") == "percent"
    assert cat.pint_name("p.u.") == "per_unit"
    assert cat.pint_name("°C") == "u__C"
