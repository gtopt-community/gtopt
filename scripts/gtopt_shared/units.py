# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Strict SI unit catalog + unit engine shared with C++.

``share/gtopt/units_catalog.json`` is the single source of truth for every
unit string that crosses a file boundary (cut files, inputs, outputs,
converter data).  The package ships a byte-identical copy
(``gtopt_shared/data/units_catalog.json``; ``test_units.py`` checks the
two stay equal).  This module mirrors the C++ engine
(``include/gtopt/units.hpp``) algorithm for algorithm, so both languages
give bit-identical factors (``test/fixtures/units_parity_golden.json``).

Grammar (case-sensitive, no whitespace, no automatic SI prefixes)::

    unit    := "" | product
    product := power (("*" | "." | "/") power)*
    power   := primary ("^" ["-"] digits)?
    primary := SYMBOL | "(" product ")"

``/`` divides by the next power only (``USD/MW/year`` = USD/(MW*year)); a
run that is not itself a symbol is split at ``.`` (``MW.s`` = ``MW*s``;
``p.u.`` is a symbol); ``1`` and ``""`` are dimensionless.

Modes: ``"strict"`` (default; unknown symbols, case-variants such as
``KWh`` / ``kwh`` and deprecated aliases are errors) and ``"lenient"``
(deprecated aliases warn and normalize).  Case-variants are errors in
both modes unless the catalog lists them.

Scale certification: a stored quantity carries ``ScaledUnit(unit,
scale)`` with ``physical = stored * scale``; :func:`rescale_factor` maps
stored values between two pairs and refuses incompatible dimensions.

pint interop: :func:`pint_registry` builds a *restricted* pint registry
(no default definitions) from the same catalog; :func:`to_pint` maps a
validated expression onto it.  pint is imported lazily.
"""

from __future__ import annotations

import json
import logging
import math
import os
from dataclasses import dataclass, field
from enum import Enum
from functools import lru_cache
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

#: Upper bound on base dimensions (same as C++ ``kMaxBaseDimensions``).
MAX_BASE_DIMENSIONS = 12
#: Largest |exponent| after ``^`` and in a resolved dimension.
MAX_EXPONENT = 99
_OPERATORS = "*/^()"
_WHITESPACE = " \t\n\r"
#: Env override of the catalog file, honoured only under pytest.
CATALOG_ENV = "GTOPT_UNITS_CATALOG_FILE"


class UnitMode(str, Enum):
    """Parsing strictness."""

    STRICT = "strict"
    LENIENT = "lenient"


class UnitErrorCode(str, Enum):
    """Same codes as C++ ``gtopt::units::UnitErrorCode``."""

    SYNTAX = "syntax"
    UNKNOWN_SYMBOL = "unknown_symbol"
    CASE_MISMATCH = "case_mismatch"
    DEPRECATED_ALIAS = "deprecated_alias"
    OFFSET_UNIT = "offset_unit"
    DIMENSION_MISMATCH = "dimension_mismatch"
    INVALID_SCALE = "invalid_scale"


class UnitError(ValueError):
    """A unit expression is invalid, or a conversion is impossible."""

    def __init__(self, code: UnitErrorCode, message: str) -> None:
        super().__init__(message)
        self.code = code


class CatalogError(RuntimeError):
    """The catalog file itself is malformed or inconsistent."""


Dimension = tuple[int, ...]


@dataclass(frozen=True)
class Unit:
    """A resolved unit expression (``si = value * factor + offset``)."""

    canonical: str
    factor: float
    offset: float
    dimension: Dimension
    warnings: tuple[str, ...] = ()


@dataclass(frozen=True)
class UnitAlias:
    symbol: str
    status: str  # "accepted" | "deprecated"


@dataclass(frozen=True)
class CatalogEntry:
    symbol: str
    dimension: Dimension
    factor: float
    offset: float
    description: str
    llnl: str
    aliases: tuple[UnitAlias, ...] = ()


@dataclass(frozen=True)
class ScaledUnit:
    """Unit certificate of a stored quantity: physical = stored * scale."""

    unit: str
    scale: float = 1.0


def _mode(mode: UnitMode | str) -> UnitMode:
    try:
        return UnitMode(mode)
    except ValueError as exc:
        raise ValueError(
            f"unknown unit mode '{mode}' (expected 'strict' or 'lenient')"
        ) from exc


def _ipow(x: float, n: int) -> float:
    """x**n by repeated multiplication (C++ mirror: ``ipow``)."""
    if n == 0:
        return 1.0
    m = -n if n < 0 else n
    r = x
    for _ in range(1, m):
        r *= x
    return 1.0 / r if n < 0 else r


def _valid_symbol_text(s: str) -> bool:
    return bool(s) and not any(c in _OPERATORS or c in _WHITESPACE for c in s)


@dataclass
class _Lookup:
    entry: int
    alias: str | None  # None = the entry's own symbol


@dataclass
class _Token:
    kind: str  # atom | mul | div | pow | lparen | rparen
    text: str
    exponent: int = 0


class UnitCatalog:
    """The SI unit catalog plus the strict expression engine."""

    def __init__(self, data: dict[str, Any]) -> None:
        if data.get("version") != 1:
            raise CatalogError(
                f"units_catalog: unsupported version {data.get('version')} (expected 1)"
            )
        self.version = 1
        base = data.get("base_dimensions") or []
        if not 1 <= len(base) <= MAX_BASE_DIMENSIONS:
            raise CatalogError(
                f"units_catalog: needs 1..{MAX_BASE_DIMENSIONS} base "
                f"dimensions, got {len(base)}"
            )
        self.base_dimensions: list[tuple[str, str]] = []
        for b in base:
            name = str(b.get("name", ""))
            if not name or any(name == n for n, _ in self.base_dimensions):
                raise CatalogError(
                    f"units_catalog: empty or duplicate base dimension '{name}'"
                )
            self.base_dimensions.append((name, str(b.get("symbol", ""))))
        index = {n: i for i, (n, _) in enumerate(self.base_dimensions)}

        self.entries: list[CatalogEntry] = []
        for u in data.get("units", []):
            symbol = str(u["symbol"])
            factor = float(u["factor"])
            offset = float(u.get("offset") or 0.0)
            if not math.isfinite(factor) or factor <= 0.0:
                raise CatalogError(
                    f"units_catalog: unit '{symbol}' has a non-positive or "
                    "non-finite factor"
                )
            if not math.isfinite(offset):
                raise CatalogError(
                    f"units_catalog: unit '{symbol}' has a non-finite offset"
                )
            dim = [0] * MAX_BASE_DIMENSIONS
            for name, exp in (u.get("dimension") or {}).items():
                if name not in index:
                    raise CatalogError(
                        f"units_catalog: unit '{symbol}' uses unknown "
                        f"dimension '{name}'"
                    )
                if not -MAX_EXPONENT <= int(exp) <= MAX_EXPONENT:
                    raise CatalogError(
                        f"units_catalog: unit '{symbol}' has exponent {exp} "
                        "out of range"
                    )
                dim[index[name]] = int(exp)
            aliases = []
            for a in u.get("aliases") or []:
                status = str(a.get("status", ""))
                if status not in ("accepted", "deprecated"):
                    raise CatalogError(
                        f"units_catalog: alias '{a.get('symbol')}' of "
                        f"'{symbol}' has status '{status}' (expected "
                        "'accepted' or 'deprecated')"
                    )
                aliases.append(UnitAlias(str(a["symbol"]), status))
            self.entries.append(
                CatalogEntry(
                    symbol=symbol,
                    dimension=tuple(dim),
                    factor=factor,
                    offset=offset,
                    description=str(u.get("description", "")),
                    llnl=str(u.get("llnl") or ""),
                    aliases=tuple(aliases),
                )
            )

        self._lookup: dict[str, _Lookup] = {}
        self._folded: dict[str, str] = {}
        for i, e in enumerate(self.entries):
            self._add_lookup(e.symbol, _Lookup(i, None))
            for a in e.aliases:
                self._add_lookup(a.symbol, _Lookup(i, a.status))

    # -- construction -------------------------------------------------------

    def _add_lookup(self, name: str, lookup: _Lookup) -> None:
        if not _valid_symbol_text(name):
            raise CatalogError(
                f"units_catalog: invalid symbol '{name}' (empty, whitespace "
                f"or one of '{_OPERATORS}')"
            )
        if name in self._lookup:
            raise CatalogError(f"units_catalog: symbol / alias '{name}' listed twice")
        owner = self.entries[lookup.entry].symbol
        folded = _ascii_lower(name)
        other = self._folded.get(folded)
        if other is not None and other != owner:
            raise CatalogError(
                f"units_catalog: '{name}' (unit '{owner}') collides "
                f"case-insensitively with unit '{other}' — a case typo must "
                "never land on a different unit"
            )
        self._folded.setdefault(folded, owner)
        self._lookup[name] = lookup

    @classmethod
    def from_file(cls, path: str | Path) -> UnitCatalog:
        """Load a catalog JSON file."""
        try:
            data = json.loads(Path(path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise CatalogError(f"units_catalog: cannot read '{path}': {exc}") from exc
        return cls(data)

    # -- queries ------------------------------------------------------------

    def find_symbol(self, symbol: str) -> CatalogEntry | None:
        """Entry whose symbol (not alias) is exactly ``symbol``."""
        for e in self.entries:
            if e.symbol == symbol:
                return e
        return None

    def symbols_and_aliases(self) -> list[str]:
        """Every accepted spelling (symbols + aliases), catalog order."""
        out: list[str] = []
        for e in self.entries:
            out.append(e.symbol)
            out.extend(a.symbol for a in e.aliases)
        return out

    def dimension_string(self, dim: Dimension) -> str:
        """``"mass.length^2.time^-3"``; ``"1"`` when dimensionless."""
        parts = []
        for i, (name, _) in enumerate(self.base_dimensions):
            e = dim[i]
            if e == 0:
                continue
            parts.append(name if e == 1 else f"{name}^{e}")
        return ".".join(parts) if parts else "1"

    # -- parsing ------------------------------------------------------------

    def parse(self, expr: str, mode: UnitMode | str = UnitMode.STRICT) -> Unit:
        """Resolve ``expr``; raises :class:`UnitError`."""
        m = _mode(mode)
        if expr == "":
            return Unit("1", 1.0, 0.0, (0,) * MAX_BASE_DIMENSIONS)
        return _Parser(self, expr, m).run()

    def is_valid(self, expr: str, mode: UnitMode | str = UnitMode.STRICT) -> bool:
        """True when ``expr`` resolves in ``mode``."""
        try:
            self.parse(expr, mode)
        except UnitError:
            return False
        return True

    def normalize(self, expr: str, mode: UnitMode | str = UnitMode.STRICT) -> str:
        """Canonical spelling of ``expr`` (aliases → catalog symbols)."""
        return self.parse(expr, mode).canonical

    # -- conversions ----------------------------------------------------------

    def _pair(self, src: str, dst: str, mode: UnitMode | str) -> tuple[Unit, Unit]:
        f = self.parse(src, mode)
        t = self.parse(dst, mode)
        if f.dimension != t.dimension:
            raise UnitError(
                UnitErrorCode.DIMENSION_MISMATCH,
                f"cannot convert '{src}' [{self.dimension_string(f.dimension)}] "
                f"to '{dst}' [{self.dimension_string(t.dimension)}]",
            )
        return f, t

    def conversion_factor(
        self, src: str, dst: str, mode: UnitMode | str = UnitMode.STRICT
    ) -> float:
        """k with ``value_in_dst = value_in_src * k`` (linear units only)."""
        f, t = self._pair(src, dst, mode)
        return unit_conversion_factor(f, t)

    def convert(
        self,
        value: float,
        src: str,
        dst: str,
        mode: UnitMode | str = UnitMode.STRICT,
    ) -> float:
        """Convert one value (offset units allowed when standalone)."""
        f, t = self._pair(src, dst, mode)
        if f.offset == 0.0 and t.offset == 0.0:
            return value * (f.factor / t.factor)
        si = (value * f.factor) + f.offset
        return (si - t.offset) / t.factor

    def rescale_factor(
        self,
        src: ScaledUnit,
        dst: ScaledUnit,
        mode: UnitMode | str = UnitMode.STRICT,
    ) -> float:
        """r with ``stored_dst = stored_src * r`` = src.scale * k / dst.scale."""
        for s in (src, dst):
            if not math.isfinite(s.scale) or s.scale == 0.0:
                raise UnitError(
                    UnitErrorCode.INVALID_SCALE,
                    f"scale {s.scale} of unit '{s.unit}' must be finite and non-zero",
                )
        k = self.conversion_factor(src.unit, dst.unit, mode)
        return src.scale * k / dst.scale

    def to_physical(
        self,
        stored: float,
        src: ScaledUnit,
        target_unit: str,
        mode: UnitMode | str = UnitMode.STRICT,
    ) -> float:
        """Physical value of ``stored`` (certified by ``src``) in ``target_unit``."""
        return stored * self.rescale_factor(src, ScaledUnit(target_unit, 1.0), mode)

    def check_dimension(
        self, expr: str, reference: str, mode: UnitMode | str = UnitMode.STRICT
    ) -> None:
        """Raise unless ``expr`` has the dimension of ``reference``."""
        u = self.parse(expr, mode)
        r = self.parse(reference, mode)
        if u.dimension != r.dimension:
            raise UnitError(
                UnitErrorCode.DIMENSION_MISMATCH,
                f"unit '{expr}' has dimension [{self.dimension_string(u.dimension)}]"
                f", expected [{self.dimension_string(r.dimension)}] "
                f"(like '{reference}')",
            )

    # -- pint interop ---------------------------------------------------------

    def pint_name(self, symbol: str) -> str:
        """pint-safe identifier of a catalog symbol."""
        if symbol.isidentifier():
            return symbol
        special = {"%": "percent", "p.u.": "per_unit", "1": "dimensionless"}
        if symbol in special:
            return special[symbol]
        return "u_" + "".join(c if c.isalnum() else "_" for c in symbol)


def unit_conversion_factor(src: Unit, dst: Unit) -> float:
    """Multiplier between two resolved units (linear units only)."""
    if src.offset != 0.0 or dst.offset != 0.0:
        raise UnitError(
            UnitErrorCode.OFFSET_UNIT,
            f"'{src.canonical}' -> '{dst.canonical}': offset units have no "
            "conversion factor; use convert()",
        )
    if src.dimension != dst.dimension:
        raise UnitError(
            UnitErrorCode.DIMENSION_MISMATCH,
            f"cannot convert '{src.canonical}' to '{dst.canonical}': "
            "incompatible dimensions",
        )
    return src.factor / dst.factor


def _ascii_lower(s: str) -> str:
    return "".join(chr(ord(c) + 32) if "A" <= c <= "Z" else c for c in s)


class _Parser:
    """Recursive-descent parser (C++ mirror: the local ``Parser`` struct)."""

    def __init__(self, cat: UnitCatalog, text: str, mode: UnitMode) -> None:
        self.cat = cat
        self.text = text
        self.mode = mode
        self.tokens: list[_Token] = []
        self.pos = 0
        self.warnings: list[str] = []
        self.saw_offset_unit = False

    def _syntax(self, why: str) -> UnitError:
        return UnitError(UnitErrorCode.SYNTAX, f"unit '{self.text}': {why}")

    def _known_run(self, run: str) -> bool:
        # pylint: disable=protected-access
        return run in self.cat._lookup or _ascii_lower(run) in self.cat._folded

    def _lex(self) -> None:
        text = self.text
        i = 0
        simple = {"*": "mul", "/": "div", "(": "lparen", ")": "rparen"}
        while i < len(text):
            c = text[i]
            if c in _WHITESPACE:
                raise self._syntax("whitespace is not allowed")
            if c in simple:
                self.tokens.append(_Token(simple[c], c))
                i += 1
                continue
            if c == "^":
                i += 1
                negative = False
                if i < len(text) and text[i] == "-":
                    negative = True
                    i += 1
                start = i
                while i < len(text) and "0" <= text[i] <= "9":
                    i += 1
                digits = text[start:i]
                if not digits or len(digits) > 2:
                    raise self._syntax(
                        "'^' must be followed by an integer in [-99, 99]"
                    )
                n = int(digits)
                self.tokens.append(_Token("pow", "^", -n if negative else n))
                continue
            start = i
            while (
                i < len(text)
                and text[i] not in _OPERATORS
                and text[i] not in _WHITESPACE
            ):
                i += 1
            run = text[start:i]
            if "." not in run or self._known_run(run):
                self.tokens.append(_Token("atom", run))
                continue
            pieces = run.split(".")
            for k, piece in enumerate(pieces):
                if not piece:
                    raise self._syntax("empty symbol around '.'")
                self.tokens.append(_Token("atom", piece))
                if k + 1 < len(pieces):
                    self.tokens.append(_Token("mul", "."))

    def _resolve_atom(self, name: str) -> Unit:
        zero = (0,) * MAX_BASE_DIMENSIONS
        if name == "1":
            return Unit("1", 1.0, 0.0, zero)
        # pylint: disable=protected-access
        lk = self.cat._lookup.get(name)
        if lk is None:
            hint = self.cat._folded.get(_ascii_lower(name))
            if hint is not None:
                raise UnitError(
                    UnitErrorCode.CASE_MISMATCH,
                    f"unit '{self.text}': '{name}' is not a catalog symbol "
                    f"(symbols are case-sensitive); did you mean '{hint}'?",
                )
            raise UnitError(
                UnitErrorCode.UNKNOWN_SYMBOL,
                f"unit '{self.text}': unknown symbol '{name}' (see "
                "share/gtopt/units_catalog.json)",
            )
        entry = self.cat.entries[lk.entry]
        if lk.alias == "deprecated":
            if self.mode is UnitMode.STRICT:
                raise UnitError(
                    UnitErrorCode.DEPRECATED_ALIAS,
                    f"unit '{self.text}': '{name}' is a deprecated alias of "
                    f"'{entry.symbol}' (rejected in strict mode; write "
                    f"'{entry.symbol}')",
                )
            self.warnings.append(
                f"unit '{self.text}': deprecated alias '{name}' normalized to "
                f"'{entry.symbol}'"
            )
        if entry.offset != 0.0:
            self.saw_offset_unit = True
        return Unit(entry.symbol, entry.factor, entry.offset, entry.dimension)

    def _primary(self) -> Unit:
        if self.pos >= len(self.tokens):
            raise self._syntax("unexpected end of expression")
        tok = self.tokens[self.pos]
        if tok.kind == "atom":
            self.pos += 1
            return self._resolve_atom(tok.text)
        if tok.kind == "lparen":
            self.pos += 1
            inner = self._product()
            if self.pos >= len(self.tokens) or self.tokens[self.pos].kind != "rparen":
                raise self._syntax("missing ')'")
            self.pos += 1
            return Unit(
                f"({inner.canonical})", inner.factor, inner.offset, inner.dimension
            )
        raise self._syntax(f"unexpected '{tok.text}'")

    def _power(self) -> Unit:
        base = self._primary()
        if self.pos < len(self.tokens) and self.tokens[self.pos].kind == "pow":
            n = self.tokens[self.pos].exponent
            self.pos += 1
            dim = tuple(e * n for e in base.dimension)
            if any(not -MAX_EXPONENT <= e <= MAX_EXPONENT for e in dim):
                raise self._syntax("exponent out of range")
            base = Unit(
                f"{base.canonical}^{n}", _ipow(base.factor, n), base.offset, dim
            )
        return base

    def _product(self) -> Unit:
        acc = self._power()
        while self.pos < len(self.tokens) and self.tokens[self.pos].kind in (
            "mul",
            "div",
        ):
            divide = self.tokens[self.pos].kind == "div"
            op = self.tokens[self.pos].text
            self.pos += 1
            rhs = self._power()
            dim = tuple(
                (a - b) if divide else (a + b)
                for a, b in zip(acc.dimension, rhs.dimension, strict=True)
            )
            if any(not -MAX_EXPONENT <= e <= MAX_EXPONENT for e in dim):
                raise self._syntax("exponent out of range")
            factor = acc.factor / rhs.factor if divide else acc.factor * rhs.factor
            acc = Unit(acc.canonical + op + rhs.canonical, factor, acc.offset, dim)
        return acc

    def run(self) -> Unit:
        self._lex()
        result = self._product()
        if self.pos != len(self.tokens):
            raise self._syntax(f"unexpected '{self.tokens[self.pos].text}'")
        if self.saw_offset_unit and (
            len(self.tokens) != 1 or self.tokens[0].kind != "atom"
        ):
            raise UnitError(
                UnitErrorCode.OFFSET_UNIT,
                f"unit '{self.text}': an offset unit (e.g. degC) may only be "
                "used on its own, never inside a compound unit",
            )
        for w in self.warnings:
            logger.warning("units: %s", w)
        return Unit(
            result.canonical,
            result.factor,
            result.offset if self.saw_offset_unit else 0.0,
            result.dimension,
            tuple(self.warnings),
        )


# ---------------------------------------------------------------------------
# Catalog loading
# ---------------------------------------------------------------------------


def catalog_path() -> Path:
    """The packaged catalog; ``$GTOPT_UNITS_CATALOG_FILE`` under pytest only."""
    override = os.environ.get(CATALOG_ENV)
    if override and "PYTEST_CURRENT_TEST" in os.environ:
        return Path(override)
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.resources import package_data_file

    return package_data_file(
        "gtopt_shared", "data", "units_catalog.json", purpose="SI unit catalog"
    )


@lru_cache(maxsize=4)
def _load(path: str) -> UnitCatalog:
    return UnitCatalog.from_file(path)


def get_catalog() -> UnitCatalog:
    """The process-wide catalog (cached per file)."""
    return _load(str(catalog_path()))


# ---------------------------------------------------------------------------
# Module-level convenience wrappers
# ---------------------------------------------------------------------------


def parse_unit(expr: str, mode: UnitMode | str = UnitMode.STRICT) -> Unit:
    """Resolve ``expr`` against the catalog."""
    return get_catalog().parse(expr, mode)


def is_valid_unit(expr: str, mode: UnitMode | str = UnitMode.STRICT) -> bool:
    """True when ``expr`` is a valid catalog expression."""
    return get_catalog().is_valid(expr, mode)


def normalize_unit(expr: str, mode: UnitMode | str = UnitMode.STRICT) -> str:
    """Canonical spelling of ``expr``."""
    return get_catalog().normalize(expr, mode)


def conversion_factor(
    src: str, dst: str, mode: UnitMode | str = UnitMode.STRICT
) -> float:
    """k with ``value_in_dst = value_in_src * k``."""
    return get_catalog().conversion_factor(src, dst, mode)


def convert(
    value: float, src: str, dst: str, mode: UnitMode | str = UnitMode.STRICT
) -> float:
    """Convert one value between compatible units."""
    return get_catalog().convert(value, src, dst, mode)


def rescale_factor(
    src: ScaledUnit, dst: ScaledUnit, mode: UnitMode | str = UnitMode.STRICT
) -> float:
    """r with ``stored_dst = stored_src * r``."""
    return get_catalog().rescale_factor(src, dst, mode)


# ---------------------------------------------------------------------------
# pint interop (restricted registry built from the catalog)
# ---------------------------------------------------------------------------


@dataclass
class _PintBundle:
    registry: Any
    names: dict[str, str] = field(default_factory=dict)


def _pint_bundle(cat: UnitCatalog) -> _PintBundle:
    # pylint: disable-next=import-outside-toplevel
    import pint

    reg = pint.UnitRegistry(None, autoconvert_offset_to_baseunit=False)
    bundle = _PintBundle(reg)
    base_names: list[str] = []
    for name, symbol in cat.base_dimensions:
        pname = "base_" + name
        reg.define(f"{pname} = [{name}]")
        base_names.append(pname)
        del symbol  # the catalog symbol is defined below like any unit
    for e in cat.entries:
        pname = cat.pint_name(e.symbol)
        bundle.names[e.symbol] = pname
        for a in e.aliases:
            bundle.names[a.symbol] = pname
        if pname == "dimensionless":
            continue
        terms = [
            f"{base_names[i]} ** {exp}" for i, exp in enumerate(e.dimension) if exp
        ]
        expr = " * ".join([repr(e.factor), *terms])
        if e.offset:
            reg.define(f"{pname} = {expr}; offset: {e.offset!r}")
        else:
            reg.define(f"{pname} = {expr}")
    return bundle


@lru_cache(maxsize=4)
def _pint_for(path: str) -> _PintBundle:
    return _pint_bundle(_load(path))


def pint_registry() -> Any:
    """Restricted ``pint.UnitRegistry``: only catalog units, case-sensitive."""
    return _pint_for(str(catalog_path())).registry


def to_pint(expr: str, mode: UnitMode | str = UnitMode.STRICT) -> Any:
    """Validate ``expr`` strictly, then return the matching pint unit."""
    cat = get_catalog()
    unit = cat.parse(expr, mode)
    bundle = _pint_for(str(catalog_path()))
    if unit.canonical == "1":
        return bundle.registry.dimensionless
    # Rebuild the expression from the validated canonical form with
    # pint-safe names ('.' product -> '*', '^' -> '**').
    parser = _Parser(cat, unit.canonical, UnitMode.STRICT)
    parser._lex()  # pylint: disable=protected-access
    out: list[str] = []
    for tok in parser.tokens:
        if tok.kind == "atom":
            out.append(bundle.names.get(tok.text, "dimensionless"))
        elif tok.kind == "mul":
            out.append("*")
        elif tok.kind == "pow":
            out.append(f"**({tok.exponent})")
        else:
            out.append(tok.text)
    text = "".join(out)
    if not any(unit.dimension):
        # pint 0.26 raises KeyError when every factor cancels (`m**(0)`);
        # "*dimensionless" keeps it a plain multiplicative unit.
        text += "*dimensionless"
    return bundle.registry.parse_units(text)


# ---------------------------------------------------------------------------
# C++ / Python parity golden (test/fixtures/units_parity_golden.json)
# ---------------------------------------------------------------------------

#: Compound and invalid expressions checked on top of every catalog
#: symbol and alias (both modes).  Factors are compared bit for bit.
PARITY_EXPRESSIONS: tuple[str, ...] = (
    "",
    "1/year",
    "MMBtu/MWh",
    "MW.s",
    "MW*s",
    "MW/h",
    "MW/min",
    "MWh/Mm3",
    "USD/(m3/s)/h",
    "USD/GWh",
    "USD/MMBtu",
    "USD/MW/year",
    "USD/MWh",
    "USD/MWh/year",
    "USD/h",
    "USD/kW/year",
    "USD/kWh",
    "USD/tCO2e",
    "kgCO2e/MMBtu",
    "tCO2e/MMBtu",
    "tCO2e/MWh",
    "t/MWh",
    "tCO2e/hm3",
    "m3/s",
    "hm3/h",
    "MW/(m3/s)",
    "USD/hm3",
    "W/m2",
    "kV^2/MVA",
    "MW^2",
    "(m3/s)^-1",
    "m^3",
    "km2*m",
    "AUD/MWh",
    "%/year",
    "m^0",
    "MW^-2",
    # invalid
    "km2^60",
    "km2^40*km2^40",
    "KWh",
    "kwh",
    "Mw",
    "MWH",
    "mwh",
    "Kwh",
    "USD/(m3/s",
    "USD/",
    "MW^",
    "MW^100",
    "a b",
    "degC/h",
    "degC^2",
    "foo",
    "MW..s",
    "$/MWh",
    "hm³/s",
)

#: (value, from, to) conversions in the golden.
PARITY_CONVERSIONS: tuple[tuple[float, str, str], ...] = (
    (1.0, "MWh", "kWh"),
    (1.0, "kWh", "MWh"),
    (1.0, "MWh", "GJ"),
    (1.0, "GJ", "MWh"),
    (1.0, "kWh", "GJ"),
    (1.0, "hm3", "m3"),
    (1.0, "m3", "hm3"),
    (1.0, "hm3", "Mm3"),
    (1.0, "USD/MWh", "USD/kWh"),
    (1.0, "USD/kWh", "USD/MWh"),
    (1.0, "MMBtu", "GJ"),
    (1.0, "m3/s", "hm3/h"),
    (1.0, "MW/min", "MW/h"),
    (1.0, "USD/kW/year", "USD/MW/year"),
    (1.0, "tCO2e", "kgCO2e"),
    (20.0, "degC", "K"),
    (300.0, "K", "degC"),
    (180.0, "deg", "rad"),
    (1.0, "MW", "MWh"),
    (1.0, "USD", "AUD"),
    (1.0, "t", "tCO2e"),
)


def _hex(x: float) -> str:
    return float(x).hex()


def build_parity_golden(cat: UnitCatalog) -> dict[str, Any]:
    """Golden record of every catalog spelling + :data:`PARITY_EXPRESSIONS`."""
    exprs = [*cat.symbols_and_aliases(), *PARITY_EXPRESSIONS]
    rows: list[dict[str, Any]] = []
    for expr in exprs:
        for mode in UnitMode:
            row: dict[str, Any] = {"expr": expr, "mode": mode.value}
            try:
                u = cat.parse(expr, mode)
            except UnitError as exc:
                row["error"] = exc.code.value
            else:
                row["canonical"] = u.canonical
                row["factor"] = _hex(u.factor)
                row["offset"] = _hex(u.offset)
                row["dimension"] = list(u.dimension[: len(cat.base_dimensions)])
            rows.append(row)
    conv: list[dict[str, Any]] = []
    for value, src, dst in PARITY_CONVERSIONS:
        item: dict[str, Any] = {"value": _hex(value), "from": src, "to": dst}
        try:
            item["result"] = _hex(cat.convert(value, src, dst))
        except UnitError as exc:
            item["error"] = exc.code.value
        conv.append(item)
    return {
        "doc": (
            "GENERATED by `python -m gtopt_shared.units --write-parity-golden "
            "test/fixtures/units_parity_golden.json` from "
            "share/gtopt/units_catalog.json.  Do not edit by hand.  "
            "Floats are C99 hex (float.hex) and must match bit for bit in "
            "C++ (test_units.cpp) and Python (test_units.py)."
        ),
        "expressions": rows,
        "conversions": conv,
    }


def main(argv: list[str] | None = None) -> int:
    """``python -m gtopt_shared.units`` — validate / convert / golden."""
    # pylint: disable-next=import-outside-toplevel
    import argparse

    ap = argparse.ArgumentParser(
        prog="python -m gtopt_shared.units",
        description="gtopt SI unit catalog.",
    )
    ap.add_argument("units", nargs="*", help="unit expressions to validate")
    ap.add_argument("--mode", choices=[m.value for m in UnitMode], default="strict")
    ap.add_argument(
        "--convert",
        nargs=3,
        metavar=("VALUE", "FROM", "TO"),
        help="convert VALUE from FROM to TO",
    )
    ap.add_argument(
        "--write-parity-golden",
        metavar="PATH",
        help="write the C++/Python parity golden JSON",
    )
    ap.add_argument(
        "--catalog", metavar="PATH", help="catalog file (default: packaged copy)"
    )
    args = ap.parse_args(argv)
    cat = UnitCatalog.from_file(args.catalog) if args.catalog else get_catalog()
    rc = 0
    if args.write_parity_golden:
        Path(args.write_parity_golden).write_text(
            json.dumps(build_parity_golden(cat), indent=1, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    if args.convert:
        value, src, dst = args.convert
        try:
            print(repr(cat.convert(float(value), src, dst, args.mode)))
        except UnitError as exc:
            print(f"error [{exc.code.value}]: {exc}")
            rc = 1
    for expr in args.units:
        try:
            u = cat.parse(expr, args.mode)
        except UnitError as exc:
            print(f"{expr!r}: error [{exc.code.value}]: {exc}")
            rc = 1
        else:
            print(
                f"{expr!r}: {u.canonical} = {u.factor!r} "
                f"[{cat.dimension_string(u.dimension)}]"
            )
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
