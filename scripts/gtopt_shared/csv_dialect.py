# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Detect and read the CSV dialect of an input file (``,`` or ``;``).

Chilean (and other) source data often comes out of Excel: ``;`` as the
field separator and ``,`` as the decimal mark (``1,5``), a UTF-8
byte-order mark, Windows-1252 text and CRLF line ends.  Read with the
plain comma/point defaults, such a file does not fail: a ``;`` file
becomes ONE text column, and an unquoted ``1,5`` in a comma file adds a
column -- pandas then silently shifts the columns.  Wrong numbers, no
error.

Policy (the same rules as gtopt's C++ reader,
``source/csv_dialect_sniff.cpp``):

* ``csv_delimiter`` (``auto`` default | ``comma`` | ``semicolon``).
  ``auto`` reads the header: only ``,`` -> comma, silently; only ``;``
  -> the semicolon/decimal-comma dialect, with ONE warning naming the
  file; both (outside quotes) -> :class:`CsvDialectError`; neither ->
  one column, comma, unless the rows have ``;`` (error).
* ``csv_decimal`` (``auto`` default | ``point`` | ``comma``): ``auto``
  reads a decimal comma (``1,5``) in a ``;`` file and ``.`` otherwise; a
  decimal comma in a ``,`` file, or both marks in one file, is an
  error.  ``point`` / ``comma`` force one.
* a number with a thousands separator (``1.234,5``, ``1,234.5``) and a
  row with more or fewer fields than the header are always errors.
* ``csv_encoding`` (``utf-8`` default; ``cp1252``, ``latin-1`` or any
  Python codec): converters only, gtopt reads UTF-8.
* a UTF-8 BOM is always stripped; lines may end in LF, CRLF or a lone
  CR (old macOS), with or without a final line break.

The knobs come from the case options ``input_options.csv_delimiter`` /
``input_options.csv_decimal``, the converter flags ``--csv-delimiter`` /
``--csv-decimal`` / ``--csv-encoding``, or, as the default of those
flags, the environment variables ``GTOPT_CSV_DELIMITER`` /
``GTOPT_CSV_DECIMAL`` / ``GTOPT_CSV_ENCODING``.
"""

from __future__ import annotations

import argparse
import io
import logging
import os
import re
from collections.abc import Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Literal

logger = logging.getLogger(__name__)

DelimiterName = Literal["auto", "comma", "semicolon"]
DecimalName = Literal["auto", "point", "comma"]

CSV_DELIMITERS: tuple[str, ...] = ("auto", "comma", "semicolon")
CSV_DECIMALS: tuple[str, ...] = ("auto", "point", "comma")
DEFAULT_CSV_DELIMITER = "auto"
DEFAULT_CSV_DECIMAL = "auto"
DEFAULT_CSV_ENCODING = "utf-8"

#: Environment variables that set the defaults of the CLI flags.
ENV_CSV_DELIMITER = "GTOPT_CSV_DELIMITER"
ENV_CSV_DECIMAL = "GTOPT_CSV_DECIMAL"
ENV_CSV_ENCODING = "GTOPT_CSV_ENCODING"

_DELIMS = {"comma": ",", "semicolon": ";"}

#: Bytes of a file sniffed for the dialect (header + first rows).
SNIFF_BYTES = 64 * 1024
#: Lines (header included) sniffed for the dialect, as in C++.
SNIFF_LINES = 200

_LINE_BREAK = re.compile(r"\r\n|\r|\n")
_EXPONENT_DIGITS = re.compile(r"^[+-]?\d+$")

SEMICOLON_WARNING = "semicolon/decimal-comma dialect detected"


class CsvDialectError(ValueError):
    """A CSV input does not match the dialect it is read with."""


@dataclass(frozen=True)
class CsvSettings:
    """What the caller says the CSV input is (the user-facing knobs)."""

    delimiter: str = DEFAULT_CSV_DELIMITER
    decimal: str = DEFAULT_CSV_DECIMAL
    encoding: str = DEFAULT_CSV_ENCODING

    def __post_init__(self) -> None:
        if self.delimiter not in CSV_DELIMITERS:
            raise ValueError(
                f"csv_delimiter must be one of {', '.join(CSV_DELIMITERS)}, "
                f"got {self.delimiter!r}"
            )
        if self.decimal not in CSV_DECIMALS:
            raise ValueError(
                f"csv_decimal must be one of {', '.join(CSV_DECIMALS)}, "
                f"got {self.decimal!r}"
            )
        try:
            io.TextIOWrapper(io.BytesIO(), encoding=self.encoding)
        except LookupError as exc:
            raise ValueError(f"csv_encoding {self.encoding!r}: {exc}") from exc


@dataclass(frozen=True)
class CsvDialect:
    """The resolved dialect a file is read with."""

    delimiter: str = ","
    decimal: str = "."
    encoding: str = DEFAULT_CSV_ENCODING

    def pandas_kwargs(self) -> dict[str, Any]:
        """``pandas.read_csv`` keywords for this dialect."""
        return {
            "sep": self.delimiter,
            "decimal": self.decimal,
            "encoding": _bom_codec(self.encoding),
        }


def _bom_codec(encoding: str) -> str:
    """``utf-8-sig`` for UTF-8 (strips a BOM), the codec itself otherwise."""
    norm = encoding.lower().replace("_", "-")
    return "utf-8-sig" if norm in ("utf-8", "utf8", "utf-8-sig") else encoding


# ---------------------------------------------------------------------------
# Number shapes (same classification as C++ classify_csv_number)
# ---------------------------------------------------------------------------


def classify_csv_number(field: str) -> str:
    """Shape of one field: ``not_number`` | ``integer`` | ``point_decimal``
    | ``comma_decimal`` | ``grouped`` (thousands separator)."""
    text = field.strip(" \t")
    if text[:1] in ("-", "+"):
        text = text[1:]
    mantissa = text
    epos = next((i for i, ch in enumerate(text) if ch in "eE"), -1)
    if epos >= 0:
        if not _EXPONENT_DIGITS.match(text[epos + 1 :]):
            return "not_number"
        mantissa = text[:epos]
    if not mantissa or not mantissa[-1].isdigit():
        return "not_number"
    dots = commas = 0
    for ch in mantissa:
        if ch == ".":
            dots += 1
        elif ch == ",":
            commas += 1
        elif ch < "0" or ch > "9":
            return "not_number"
    if dots + commas == 0:
        return "integer"
    if dots + commas > 1:
        return "grouped"
    return "point_decimal" if dots == 1 else "comma_decimal"


# ---------------------------------------------------------------------------
# Sniffing
# ---------------------------------------------------------------------------


def _read_sample(path: Path) -> bytes:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.compressed_open import open_binary

    with open_binary(path) as fh:
        return bytes(fh.read(SNIFF_BYTES))


def _count_line_breaks(data: bytes) -> int:
    """LF, CRLF and lone CR line breaks in ``data``."""
    return len(re.findall(rb"\r\n|\r|\n", data))


def _row_of_offset(raw: bytes, offset: int) -> int:
    """1-based line number holding byte ``offset``."""
    return _count_line_breaks(raw[:offset]) + 1


def _decode(raw: bytes, encoding: str, name: str, *, truncated: bool) -> str:
    codec = _bom_codec(encoding)
    try:
        return raw.decode(codec, errors="strict")
    except UnicodeDecodeError as exc:
        # A multi-byte UTF-8 character cut by the sample boundary is not
        # an error of the file.
        if (
            truncated
            and exc.start >= len(raw) - 4
            and exc.reason in ("unexpected end of data",)
        ):
            return raw[: exc.start].decode(codec, errors="strict")
        raise _encoding_error(name, raw, exc, encoding) from exc


def _encoding_error(
    name: str, raw: bytes, exc: UnicodeDecodeError, encoding: str
) -> CsvDialectError:
    bad = raw[exc.start : exc.end]
    return CsvDialectError(
        f"{name} line {_row_of_offset(raw, exc.start)}: byte offset "
        f"{exc.start}: byte(s) {bad!r} are not valid {encoding} "
        f"({exc.reason}).  The file is probably Windows-1252/Latin-1 (an "
        "Excel export).  Fix: re-save it as UTF-8 (e.g. `iconv -f cp1252 "
        "-t utf-8`), or read it with --csv-encoding cp1252 (or latin-1)."
    )


def _sniff_lines(text: str, complete: bool) -> list[tuple[int, str]]:
    """Non-empty ``(line_number, text)`` pairs; LF, CRLF or lone CR end a
    line; a trailing partial line is dropped unless ``complete``."""
    parts = _LINE_BREAK.split(text)
    if not complete:
        parts = parts[:-1]  # text after the last break may be cut
    elif parts and parts[-1] == "":
        parts = parts[:-1]
    out = [(k, line) for k, line in enumerate(parts, start=1) if line]
    return out[:SNIFF_LINES]


def _count_unquoted(line: str, char: str) -> int:
    count = 0
    quoted = False
    for ch in line:
        if ch == '"':
            quoted = not quoted
        elif ch == char and not quoted:
            count += 1
    return count


def _split_fields(line: str, sep: str) -> list[str]:
    """Fields of ``line`` split at ``sep`` outside double quotes, unquoted."""
    out = [""]
    quoted = False
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == '"':
            if quoted and i + 1 < len(line) and line[i + 1] == '"':
                out[-1] += '"'
                i += 1
            else:
                quoted = not quoted
        elif ch == sep and not quoted:
            out.append("")
        else:
            out[-1] += ch
        i += 1
    return out


_OPTIONS_HINT = "options.input_options.{key} (converters: --{flag}, env {env})"


def _hint(key: str) -> str:
    flag = key.replace("_", "-")
    env = {"csv_delimiter": ENV_CSV_DELIMITER, "csv_decimal": ENV_CSV_DECIMAL}[key]
    return _OPTIONS_HINT.format(key=key, flag=flag, env=env)


def _resolve_delimiter(lines: list[tuple[int, str]], delimiter: str, fail: Any) -> str:
    header_no, header = lines[0]
    commas = _count_unquoted(header, ",")
    semis = _count_unquoted(header, ";")
    tabs = _count_unquoted(header, "\t")
    if tabs > 0 and commas == 0 and semis == 0:
        fail(
            header_no,
            "the header is tab-separated, which gtopt does not read; "
            "re-save the file with ',' (or ';') separators",
        )
    if delimiter == "comma":
        if semis > 0 and commas == 0:
            fail(
                header_no,
                f"the header {header!r} is ';'-separated, but "
                f"{_hint('csv_delimiter')} = comma; use semicolon or auto",
            )
        return ","
    if delimiter == "semicolon":
        if commas > 0 and semis == 0:
            fail(
                header_no,
                f"the header {header!r} is ','-separated, but "
                f"{_hint('csv_delimiter')} = semicolon; use comma or auto",
            )
        return ";"
    if commas > 0 and semis > 0:
        fail(
            header_no,
            f"cannot tell the separator: the header {header!r} has both ',' "
            f"and ';'.  Set {_hint('csv_delimiter')} = comma or semicolon",
        )
    if commas == 0 and semis == 0:
        if any(_count_unquoted(line, ";") > 0 for _, line in lines[1:]):
            fail(
                header_no,
                f"cannot tell the separator: the header {header!r} has "
                "neither ',' nor ';' but the rows have ';'.  Set "
                f"{_hint('csv_delimiter')} = comma or semicolon",
            )
    return ";" if semis > 0 else ","


def resolve_csv_dialect(
    source: str | Path | bytes,
    settings: CsvSettings | None = None,
    *,
    name: str | None = None,
) -> CsvDialect:
    """Check ``source`` against ``settings`` and return the dialect to use.

    ``source`` is a path (any compression gtopt reads) or the raw bytes of
    the file (``name`` then labels it in messages).  Only the first
    :data:`SNIFF_BYTES` / :data:`SNIFF_LINES` are inspected.  A ``;``
    file logs ONE warning (``semicolon/decimal-comma dialect detected``).

    Raises:
        CsvDialectError: naming the file, the line and the fix (see the
            module docstring for the rules).
    """
    cfg = settings or CsvSettings()
    if isinstance(source, bytes):
        raw, label = source[:SNIFF_BYTES], name or "<csv>"
        complete = len(source) <= SNIFF_BYTES
    else:
        path = Path(source)
        raw, label = _read_sample(path), name or str(path)
        complete = len(raw) < SNIFF_BYTES
    text = _decode(raw, cfg.encoding, label, truncated=not complete)

    def fail(line_no: int, what: str) -> None:
        raise CsvDialectError(f"{label} line {line_no}: {what}")

    lines = _sniff_lines(text, complete)
    if not lines:
        return CsvDialect(encoding=cfg.encoding)  # empty: the reader reports it

    # -- separator --------------------------------------------------------
    delimiter = _resolve_delimiter(lines, cfg.delimiter, fail)

    # -- field counts and number shapes -----------------------------------
    n_header = len(_split_fields(lines[0][1], delimiter))
    comma_dec: tuple[int, str] | None = None
    point_dec: tuple[int, str] | None = None
    for line_no, line in lines[1:]:
        fields = _split_fields(line, delimiter)
        if len(fields) != n_header:
            comma_split = (
                delimiter == ","
                and len(fields) > n_header
                and any(f[:1].isdigit() for f in fields)
            )
            fail(
                line_no,
                f"{len(fields)} fields, but the header has {n_header}"
                + (
                    " (a decimal comma such as 1,5 in a ','-separated file "
                    "splits one number into two fields; re-save the file "
                    "with '.' decimals, or with ';' separators (read as the "
                    "semicolon/decimal-comma dialect by csv_delimiter = auto)"
                    ")"
                    if comma_split
                    else ""
                ),
            )
        for field in fields:
            shape = classify_csv_number(field)
            if shape == "grouped":
                fail(
                    line_no,
                    f"{field!r} has a thousands separator, which gtopt does "
                    "not read.  Format the column without digit grouping and "
                    "re-export",
                )
            elif shape == "comma_decimal" and comma_dec is None:
                comma_dec = (line_no, field)
            elif shape == "point_decimal" and point_dec is None:
                point_dec = (line_no, field)

    # -- decimal mark -----------------------------------------------------
    if comma_dec is not None and point_dec is not None:
        fail(
            max(comma_dec[0], point_dec[0]),
            f"mixes decimal commas ({comma_dec[1]!r}, line {comma_dec[0]}) "
            f"and decimal points ({point_dec[1]!r}, line {point_dec[0]}); "
            "use one convention",
        )
    decimal = "."
    if cfg.decimal == "point":
        if comma_dec is not None:
            fail(
                comma_dec[0],
                f"{comma_dec[1]!r} uses a decimal comma, but "
                f"{_hint('csv_decimal')} = point; use comma or auto",
            )
    elif cfg.decimal == "comma":
        if point_dec is not None:
            fail(
                point_dec[0],
                f"{point_dec[1]!r} has a '.', but {_hint('csv_decimal')} = "
                "comma (a thousands separator?)",
            )
        decimal = ","
    elif comma_dec is not None:
        if delimiter == ",":
            fail(
                comma_dec[0],
                f"{comma_dec[1]!r} uses a decimal comma in a ','-separated "
                "file.  Re-save the file with '.' decimals (or with ';' "
                f"separators), or set {_hint('csv_decimal')} = comma",
            )
        decimal = ","
    if delimiter == ";":
        logger.warning(
            "CSV %s: %s (separator ';', decimal mark %r)",
            label,
            SEMICOLON_WARNING,
            decimal,
        )
    return CsvDialect(delimiter=delimiter, decimal=decimal, encoding=cfg.encoding)


def sniff_csv_dialect(
    source: str | Path | bytes, *, name: str | None = None
) -> CsvDialect:
    """What ``source`` looks like (``auto`` for every knob, UTF-8)."""
    return resolve_csv_dialect(source, CsvSettings(), name=name)


# ---------------------------------------------------------------------------
# Readers
# ---------------------------------------------------------------------------


def _first_bad_offset(path: Path, encoding: str) -> CsvDialectError | None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.compressed_open import open_binary

    with open_binary(path) as fh:
        raw = bytes(fh.read())
    try:
        raw.decode(_bom_codec(encoding), errors="strict")
    except UnicodeDecodeError as exc:
        return _encoding_error(str(path), raw, exc, encoding)
    return None


def read_csv_with_dialect(
    path: str | Path,
    settings: CsvSettings | None = None,
    **kwargs: Any,
) -> Any:
    """``pandas.read_csv`` of ``path`` after :func:`resolve_csv_dialect`.

    ``kwargs`` go to pandas (``usecols``, ``dtype``, ...); ``sep``,
    ``decimal`` and ``encoding`` come from the resolved
    dialect.  Invalid bytes past the sniffed sample are reported with
    their byte offset, like those inside it.
    """
    import pandas as pd  # pylint: disable=import-outside-toplevel

    p = Path(path)
    dialect = resolve_csv_dialect(p, settings)
    try:
        if p.name.endswith(".csv"):
            return pd.read_csv(p, **{**kwargs, **dialect.pandas_kwargs()})
        # A compressed variant goes through the size-capped reader
        # (gtopt_shared.input_limits), not pandas' own decompression.
        # pylint: disable-next=import-outside-toplevel
        from gtopt_shared.compressed_open import open_binary

        with open_binary(p) as fh:
            return pd.read_csv(fh, **{**kwargs, **dialect.pandas_kwargs()})
    except UnicodeDecodeError as exc:
        err = _first_bad_offset(p, dialect.encoding)
        if err is not None:
            raise err from exc
        raise


def arrow_csv_options(dialect: CsvDialect) -> tuple[Any, Any, Any]:
    """``(ReadOptions, ParseOptions, ConvertOptions)`` for :mod:`pyarrow.csv`.

    Arrow's lexer ends a row at LF, CRLF or a lone CR, like pandas.
    """
    import pyarrow.csv as pa_csv  # pylint: disable=import-outside-toplevel

    return (
        pa_csv.ReadOptions(encoding=_bom_codec(dialect.encoding)),
        pa_csv.ParseOptions(delimiter=dialect.delimiter),
        pa_csv.ConvertOptions(decimal_point=dialect.decimal),
    )


# ---------------------------------------------------------------------------
# Options / CLI
# ---------------------------------------------------------------------------


def csv_settings_from_options(options: Mapping[str, Any] | None) -> CsvSettings:
    """:class:`CsvSettings` from a planning ``options`` object.

    Reads ``options.input_options.csv_delimiter`` / ``csv_decimal``
    (absent = ``auto``), the keys gtopt itself reads.  The encoding is not
    a case option (gtopt's strict JSON contract has no ``csv_encoding``
    and reads UTF-8 only): it stays UTF-8 here and is set per converter
    run with ``--csv-encoding``.
    """
    opts = options or {}
    sub = opts.get("input_options") or {}
    if not isinstance(sub, Mapping):
        sub = {}
    return CsvSettings(
        delimiter=str(sub.get("csv_delimiter") or DEFAULT_CSV_DELIMITER),
        decimal=str(sub.get("csv_decimal") or DEFAULT_CSV_DECIMAL),
        encoding=DEFAULT_CSV_ENCODING,
    )


def _env_choice(var: str, choices: tuple[str, ...], fallback: str) -> str:
    value = os.environ.get(var, "").strip().lower()
    if not value:
        return fallback
    if value not in choices:
        raise ValueError(f"${var} must be one of {', '.join(choices)}, got {value!r}")
    return value


def add_csv_dialect_arguments(parser: argparse.ArgumentParser) -> None:
    """Add ``--csv-delimiter`` / ``--csv-decimal`` / ``--csv-encoding``.

    Their defaults come from ``$GTOPT_CSV_DELIMITER`` /
    ``$GTOPT_CSV_DECIMAL`` / ``$GTOPT_CSV_ENCODING`` when set.
    """
    group = parser.add_argument_group(
        "CSV input dialect",
        "How input CSV files are written.  Default auto: ',' files are read "
        "silently; ';' files as the semicolon/decimal-comma dialect (1,5), "
        "with a warning; what cannot be read unambiguously is an error "
        "naming the file and the fix.",
    )
    group.add_argument(
        "--csv-delimiter",
        choices=CSV_DELIMITERS,
        default=_env_choice(ENV_CSV_DELIMITER, CSV_DELIMITERS, DEFAULT_CSV_DELIMITER),
        help="field separator of input CSV files: auto (default; "
        f"${ENV_CSV_DELIMITER}), comma, or semicolon (implies a decimal "
        "comma unless --csv-decimal point)",
    )
    group.add_argument(
        "--csv-decimal",
        choices=CSV_DECIMALS,
        default=_env_choice(ENV_CSV_DECIMAL, CSV_DECIMALS, DEFAULT_CSV_DECIMAL),
        help="decimal mark of input CSV numbers: auto (default; "
        f"${ENV_CSV_DECIMAL}: comma in ';' files, point otherwise), point, "
        "or comma",
    )
    group.add_argument(
        "--csv-encoding",
        default=os.environ.get(ENV_CSV_ENCODING) or DEFAULT_CSV_ENCODING,
        metavar="CODEC",
        help="text encoding of input CSV files (default utf-8; "
        f"${ENV_CSV_ENCODING}; a BOM is always stripped); e.g. cp1252 or "
        "latin-1 for Excel exports",
    )


def csv_settings_from_args(args: argparse.Namespace) -> CsvSettings:
    """:class:`CsvSettings` from :func:`add_csv_dialect_arguments` flags."""
    return CsvSettings(
        delimiter=getattr(args, "csv_delimiter", None) or DEFAULT_CSV_DELIMITER,
        decimal=getattr(args, "csv_decimal", None) or DEFAULT_CSV_DECIMAL,
        encoding=getattr(args, "csv_encoding", None) or DEFAULT_CSV_ENCODING,
    )
