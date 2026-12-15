# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CSV dialect detection and reading.
The rules match gtopt's C++ reader (``test/source/test_csv_dialect_sniff.cpp``):
auto by default, ``;`` = semicolon/decimal-comma dialect with one warning.
"""

from __future__ import annotations

import argparse
import logging
from pathlib import Path

import pyarrow.csv as pa_csv
import pytest

from gtopt_shared.committed_csv import zstd_compress
from gtopt_shared.csv_dialect import (
    SEMICOLON_WARNING,
    SNIFF_BYTES,
    CsvDialect,
    CsvDialectError,
    CsvSettings,
    add_csv_dialect_arguments,
    arrow_csv_options,
    classify_csv_number,
    csv_settings_from_args,
    csv_settings_from_options,
    read_csv_with_dialect,
    resolve_csv_dialect,
    sniff_csv_dialect,
)

AUTO = CsvSettings()
COMMA = CsvSettings(delimiter="comma")
SEMI = CsvSettings(delimiter="semicolon")


def _write(tmp_path: Path, data: bytes, name: str = "t.csv") -> Path:
    path = tmp_path / name
    path.write_bytes(data)
    return path


def _warnings(caplog: pytest.LogCaptureFixture) -> list[str]:
    return [r.getMessage() for r in caplog.records if r.levelno == logging.WARNING]


# ── number shapes (same table as C++ classify_csv_number) ─────────────────


@pytest.mark.parametrize(
    ("field", "shape"),
    [
        ("12", "integer"),
        (" -3 ", "integer"),
        ("1.5", "point_decimal"),
        ("-1.5e-3", "point_decimal"),
        (".5", "point_decimal"),
        ("1,5", "comma_decimal"),
        ("-0,25", "comma_decimal"),
        ("1.234,5", "grouped"),
        ("1,234.5", "grouped"),
        ("1.234.567", "grouped"),
        ("", "not_number"),
        ("inf", "not_number"),
        ("NaN", "not_number"),
        ("uid:1", "not_number"),
        ("1e", "not_number"),
        ("1.", "not_number"),
        ("1e+5x", "not_number"),
    ],
)
def test_classify_csv_number(field: str, shape: str) -> None:
    assert classify_csv_number(field) == shape


# ── separator ──────────────────────────────────────────────────────────────


def test_plain_csv_is_silent(caplog: pytest.LogCaptureFixture) -> None:
    caplog.set_level(logging.INFO)
    d = resolve_csv_dialect(b"uid,value\n1,2.5\n2,-1e3\n")
    assert d == CsvDialect()
    assert not _warnings(caplog)


def test_semicolon_file_is_read_with_one_warning(
    caplog: pytest.LogCaptureFixture,
) -> None:
    caplog.set_level(logging.WARNING, logger="gtopt_shared.csv_dialect")
    d = resolve_csv_dialect(b"uid;value\n1;2,5\n2;0,5\n", name="x.csv")
    assert d == CsvDialect(delimiter=";", decimal=",")
    warns = _warnings(caplog)
    assert len(warns) == 1
    assert SEMICOLON_WARNING in warns[0]
    assert "x.csv" in warns[0]


def test_semicolon_file_with_decimal_points() -> None:
    assert resolve_csv_dialect(b"uid;value\n1;2.5\n") == CsvDialect(";", ".")


def test_forced_semicolon_implies_decimal_comma() -> None:
    assert resolve_csv_dialect(b"uid;value\n1;2,5\n", SEMI) == CsvDialect(";", ",")


def test_forced_comma_on_semicolon_file_is_an_error(tmp_path: Path) -> None:
    path = _write(tmp_path, b"uid;value\n1;2,5\n")
    with pytest.raises(CsvDialectError) as err:
        resolve_csv_dialect(path, COMMA)
    msg = str(err.value)
    assert f"{path} line 1" in msg
    assert "input_options.csv_delimiter" in msg
    assert "--csv-delimiter" in msg
    assert "GTOPT_CSV_DELIMITER" in msg


def test_forced_semicolon_on_comma_file_is_an_error() -> None:
    with pytest.raises(CsvDialectError, match="','-separated"):
        resolve_csv_dialect(b"uid,value\n1,2\n", SEMI)


def test_both_separators_in_header_is_an_error() -> None:
    with pytest.raises(CsvDialectError, match="cannot tell the separator"):
        sniff_csv_dialect(b"a,b;c\n1,2;3\n")
    assert resolve_csv_dialect(b"a,b;c\n1,2;3\n", COMMA).delimiter == ","


def test_single_column_file() -> None:
    assert sniff_csv_dialect(b"value\n1\n2.5\n").delimiter == ","
    assert resolve_csv_dialect(b"") == CsvDialect()
    with pytest.raises(CsvDialectError, match="neither ',' nor ';'"):
        sniff_csv_dialect(b"value\n1;2\n")


def test_quoted_separators_do_not_count() -> None:
    assert sniff_csv_dialect(b'"a;b",c\n1,2\n').delimiter == ","
    d = resolve_csv_dialect(b'uid,name\n1,"Pe, a"\n2,"1,5 MW"\n2,"a ""b"" c"\n')
    assert d.delimiter == ","


def test_tab_separated_is_an_error() -> None:
    with pytest.raises(CsvDialectError, match="tab-separated"):
        sniff_csv_dialect(b"a\tb\n1\t2\n")


# ── decimal mark ───────────────────────────────────────────────────────────


def test_unquoted_decimal_comma_in_comma_file_is_an_error() -> None:
    # pandas would silently shift the columns.
    with pytest.raises(CsvDialectError, match=r"line 3: 3 fields.*decimal comma"):
        resolve_csv_dialect(b"uid,value\n1,2.5\n2,1,5\n")


def test_fewer_fields_than_header_is_an_error() -> None:
    with pytest.raises(
        CsvDialectError, match=r"line 2: 1 fields, but the header has 2$"
    ):
        resolve_csv_dialect(b"uid;value\n1\n")


def test_quoted_decimal_comma_in_comma_file() -> None:
    with pytest.raises(CsvDialectError, match=r"line 2: '2,5'.*csv_decimal"):
        resolve_csv_dialect(b'uid,value\n1,"2,5"\n')
    forced = CsvSettings(delimiter="comma", decimal="comma")
    assert resolve_csv_dialect(b'uid,value\n1,"2,5"\n', forced).decimal == ","


def test_forced_point_rejects_decimal_comma() -> None:
    with pytest.raises(CsvDialectError, match=r"line 2: '2,5'.*= point"):
        resolve_csv_dialect(b"uid;value\n1;2,5\n", CsvSettings(decimal="point"))


def test_forced_point_accepts_semicolon_file_with_points() -> None:
    d = resolve_csv_dialect(b"uid;value\n1;2.5\n", CsvSettings(decimal="point"))
    assert d == CsvDialect(";", ".")


def test_forced_comma_rejects_decimal_point() -> None:
    with pytest.raises(CsvDialectError, match=r"'1\.234'.*thousands separator\?"):
        resolve_csv_dialect(b"s;v\n1;1.234\n", CsvSettings("semicolon", "comma"))


def test_mixed_decimal_marks_are_an_error() -> None:
    with pytest.raises(CsvDialectError, match="mixes decimal commas"):
        sniff_csv_dialect(b"s;v\n1;1,5\n2;2.5\n")


def test_thousands_separator_is_always_an_error() -> None:
    with pytest.raises(CsvDialectError, match=r"line 2: '1\.234,5' has a thousands"):
        sniff_csv_dialect(b"s;v\n1;1.234,5\n")
    with pytest.raises(CsvDialectError, match="thousands separator"):
        sniff_csv_dialect(b's,v\n1,"1,234.5"\n')
    with pytest.raises(CsvDialectError, match="thousands separator"):
        resolve_csv_dialect(b"s;v\n1;1.234,5\n", CsvSettings("semicolon", "comma"))


# ── line endings ───────────────────────────────────────────────────────────


def _body(eol: str, final: bool, semicolon: bool) -> bytes:
    rows = (
        ["stage;uid;value", "1;1;1,5", "2;1;2,5"]
        if semicolon
        else ["stage,uid,value", "1,1,1.5", "2,1,2.5"]
    )
    return (eol.join(rows) + (eol if final else "")).encode()


@pytest.mark.parametrize("eol", ["\n", "\r\n", "\r"], ids=["lf", "crlf", "cr"])
@pytest.mark.parametrize("final", [True, False], ids=["final", "nofinal"])
@pytest.mark.parametrize("semicolon", [False, True], ids=["comma", "semi"])
@pytest.mark.parametrize("zst", [False, True], ids=["csv", "zst"])
def test_line_endings_pandas_and_arrow(
    tmp_path: Path, eol: str, final: bool, semicolon: bool, zst: bool
) -> None:
    body = _body(eol, final, semicolon)
    path = (
        _write(tmp_path, zstd_compress(body), "t.csv.zst")
        if zst
        else _write(tmp_path, body)
    )
    df = read_csv_with_dialect(path)
    assert df.shape == (2, 3)
    assert df["value"].tolist() == pytest.approx([1.5, 2.5])
    assert str(df["value"].dtype) == "float64"

    d = resolve_csv_dialect(body)
    ro, po, co = arrow_csv_options(d)
    import io  # pylint: disable=import-outside-toplevel

    table = pa_csv.read_csv(
        io.BytesIO(body), read_options=ro, parse_options=po, convert_options=co
    )
    assert table.num_rows == 2
    assert table.column("value").to_pylist() == pytest.approx([1.5, 2.5])


@pytest.mark.parametrize("eol", ["\n", "\r\n", "\r"], ids=["lf", "crlf", "cr"])
def test_line_endings_every_row_is_sniffed(eol: str) -> None:
    # The bad field count on line 3 is found whatever ends the lines.
    body = eol.join(["s,v", "1,1.5", "2,2,5"]).encode()
    with pytest.raises(CsvDialectError, match="line 3"):
        sniff_csv_dialect(body)


def test_trailing_cr_is_not_kept_in_the_last_text_field(tmp_path: Path) -> None:
    path = _write(tmp_path, b"uid,name\r1,a\r2,b\r")
    df = read_csv_with_dialect(path)
    assert df["name"].tolist() == ["a", "b"]


def test_head_cut_between_cr_and_lf() -> None:
    # The sample ends on the CR of a CRLF: the line is complete anyway.
    base = b"s;v\r\n1;1,5\r\n"
    digits = SNIFF_BYTES - len(base) - len(b"2;,5\r")
    head = base + b"2;" + b"7" * digits + b",5\r"
    assert len(head) == SNIFF_BYTES
    assert resolve_csv_dialect(head + b"\n3;3,5\r\n") == CsvDialect(";", ",")


# ── encoding / BOM / compression ───────────────────────────────────────────


def test_read_excel_export(tmp_path: Path) -> None:
    data = b"\xef\xbb\xbfuid;name;value\r\n1;Pe\xc3\xb1a;1234,5\r\n2;N;0,25\r\n"
    df = read_csv_with_dialect(_write(tmp_path, data))
    assert list(df.columns) == ["uid", "name", "value"]
    assert df["value"].tolist() == pytest.approx([1234.5, 0.25])
    assert df["name"].iloc[0] == "Peña"


def test_forced_comma_read_raises(tmp_path: Path) -> None:
    path = _write(tmp_path, b"uid;value\n1;2,5\n")
    with pytest.raises(CsvDialectError):
        read_csv_with_dialect(path, COMMA)


def test_bom_and_crlf_are_transparent(tmp_path: Path) -> None:
    df = read_csv_with_dialect(_write(tmp_path, b"\xef\xbb\xbfuid,value\r\n1,2.5\r\n"))
    assert list(df.columns) == ["uid", "value"]
    assert df["value"].iloc[0] == pytest.approx(2.5)


def test_cp1252_is_an_error_with_offset_and_line(tmp_path: Path) -> None:
    path = _write(tmp_path, "uid,name\n1,Peña\n".encode("cp1252"))
    with pytest.raises(CsvDialectError) as err:
        read_csv_with_dialect(path)
    msg = str(err.value)
    assert f"{path} line 2: byte offset 13" in msg
    assert "--csv-encoding cp1252" in msg


def test_cp1252_line_counts_lone_cr() -> None:
    with pytest.raises(CsvDialectError, match="line 3"):
        resolve_csv_dialect("s,v\r1,2\rñ,3\r".encode("cp1252"))


def test_cp1252_reads_with_option(tmp_path: Path) -> None:
    path = _write(tmp_path, "uid;name;value\n1;Peña;2,5\n".encode("cp1252"))
    df = read_csv_with_dialect(path, CsvSettings(encoding="cp1252"))
    assert df["name"].iloc[0] == "Peña"
    assert df["value"].iloc[0] == pytest.approx(2.5)


def test_bad_byte_past_the_sample_is_reported(tmp_path: Path) -> None:
    body = b"uid,value\n" + b"1,2.5\n" * (SNIFF_BYTES // 6 + 10)
    path = _write(tmp_path, body + "9,Peña\n".encode("cp1252"))
    with pytest.raises(CsvDialectError, match=r"line \d+: byte offset \d+"):
        read_csv_with_dialect(path, dtype={"value": str})


def test_unicode_error_without_bad_bytes_reraises(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    # pylint: disable-next=import-outside-toplevel
    import pandas as pd

    path = _write(tmp_path, b"uid,value\n1,2.5\n")

    def boom(*_a: object, **_k: object) -> None:
        raise UnicodeDecodeError("utf-8", b"x", 0, 1, "synthetic")

    monkeypatch.setattr(pd, "read_csv", boom)
    with pytest.raises(UnicodeDecodeError):
        read_csv_with_dialect(path)


def test_utf8_char_cut_by_the_sample_is_not_an_error(tmp_path: Path) -> None:
    head = b"uid,name\n"
    pad = b"1,x\n" * ((SNIFF_BYTES - len(head) - 3) // 4)
    filler = b"1," + b"a" * (SNIFF_BYTES - len(head) - len(pad) - 3)
    data = head + pad + filler + "ñ\n".encode() + b"2,b\n"
    assert resolve_csv_dialect(_write(tmp_path, data)).delimiter == ","


def test_zstd_compressed_input(tmp_path: Path) -> None:
    path = _write(tmp_path, zstd_compress(b"uid;value\n1;2,5\n"), "t.csv.zst")
    with pytest.raises(CsvDialectError, match="t.csv.zst"):
        resolve_csv_dialect(path, COMMA)
    assert read_csv_with_dialect(path)["value"].iloc[0] == pytest.approx(2.5)


# ── settings plumbing ──────────────────────────────────────────────────────


def test_settings_validation() -> None:
    with pytest.raises(ValueError, match="csv_delimiter"):
        CsvSettings(delimiter="tab")
    with pytest.raises(ValueError, match="csv_decimal"):
        CsvSettings(decimal="dot")
    with pytest.raises(ValueError, match="csv_encoding"):
        CsvSettings(encoding="no-such-codec")


def test_settings_from_options() -> None:
    assert csv_settings_from_options(None) == AUTO
    assert csv_settings_from_options({"input_options": "x"}) == AUTO
    got = csv_settings_from_options(
        {
            "input_options": {
                "csv_delimiter": "semicolon",
                "csv_decimal": "comma",
                "csv_encoding": "cp1252",  # not a case option: ignored
            }
        }
    )
    assert got == CsvSettings("semicolon", "comma", "utf-8")


def test_cli_flags(monkeypatch: pytest.MonkeyPatch) -> None:
    for var in ("GTOPT_CSV_DELIMITER", "GTOPT_CSV_DECIMAL", "GTOPT_CSV_ENCODING"):
        monkeypatch.delenv(var, raising=False)
    parser = argparse.ArgumentParser()
    add_csv_dialect_arguments(parser)
    assert csv_settings_from_args(parser.parse_args([])) == AUTO
    args = parser.parse_args(
        [
            "--csv-delimiter",
            "semicolon",
            "--csv-decimal",
            "point",
            "--csv-encoding",
            "latin-1",
        ]
    )
    assert csv_settings_from_args(args) == CsvSettings("semicolon", "point", "latin-1")
    assert csv_settings_from_args(argparse.Namespace()) == AUTO


def test_cli_flag_defaults_from_env(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("GTOPT_CSV_DELIMITER", "Comma")
    monkeypatch.setenv("GTOPT_CSV_DECIMAL", "point")
    monkeypatch.setenv("GTOPT_CSV_ENCODING", "cp1252")
    parser = argparse.ArgumentParser()
    add_csv_dialect_arguments(parser)
    assert csv_settings_from_args(parser.parse_args([])) == CsvSettings(
        "comma", "point", "cp1252"
    )
    monkeypatch.setenv("GTOPT_CSV_DELIMITER", "tab")
    with pytest.raises(ValueError, match="GTOPT_CSV_DELIMITER"):
        add_csv_dialect_arguments(argparse.ArgumentParser())


def test_arrow_options(tmp_path: Path) -> None:
    path = _write(tmp_path, b"\xef\xbb\xbfuid;value\r\n1;2,5\r\n")
    ro, po, co = arrow_csv_options(resolve_csv_dialect(path))
    table = pa_csv.read_csv(path, read_options=ro, parse_options=po, convert_options=co)
    assert table.column_names == ["uid", "value"]
    assert table.column("value").to_pylist() == pytest.approx([2.5])


def test_pandas_kwargs_keeps_non_utf8_codec() -> None:
    kw = CsvDialect(encoding="cp1252").pandas_kwargs()
    assert kw == {"sep": ",", "decimal": ".", "encoding": "cp1252"}


# ── case readers honour input_options.csv_* ────────────────────────────────


def _semicolon_case(tmp_path: Path, options: dict) -> dict:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.testing.tiny_cases import tiny_planning

    planning = tiny_planning()
    planning.setdefault("options", {}).update(options)
    planning["options"]["input_format"] = "csv"
    planning["system"]["generator_array"][0]["pmax"] = "pmax"
    (tmp_path / "Generator").mkdir()
    uid = planning["system"]["generator_array"][0]["uid"]
    (tmp_path / "Generator" / "pmax.csv").write_bytes(
        f"stage;uid;value\r\n1;{uid};1234,5\r\n2;{uid};0,5\r\n".encode()
    )
    return planning


def test_case_reader_auto_and_forced(tmp_path: Path) -> None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.case_reader import GtoptCase

    (tmp_path / "a").mkdir()
    case = GtoptCase(_semicolon_case(tmp_path / "a", {}), tmp_path / "a")
    vals = case.field("Generator", case.elements("generator_array")[0], "pmax")
    assert vals[0, 0] == pytest.approx(1234.5)
    assert vals[0, -1] == pytest.approx(0.5)

    (tmp_path / "b").mkdir()
    forced = _semicolon_case(
        tmp_path / "b", {"input_options": {"csv_delimiter": "comma"}}
    )
    case = GtoptCase(forced, tmp_path / "b")
    gen = case.elements("generator_array")[0]
    with pytest.raises(CsvDialectError, match=r"pmax\.csv line 1"):
        case.field("Generator", gen, "pmax")


def test_stage_resolver_auto_and_forced(tmp_path: Path) -> None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.field_sched import StageSchedResolver

    (tmp_path / "a").mkdir()
    auto = _semicolon_case(tmp_path / "a", {})
    gen = auto["system"]["generator_array"][0]
    res = StageSchedResolver.from_planning(auto, tmp_path / "a")
    assert res.per_stage("Generator", "pmax", gen["uid"]) == pytest.approx(
        [1234.5, 0.5]
    )

    (tmp_path / "b").mkdir()
    forced = _semicolon_case(
        tmp_path / "b", {"input_options": {"csv_decimal": "point"}}
    )
    res = StageSchedResolver.from_planning(forced, tmp_path / "b")
    with pytest.raises(CsvDialectError):
        res.per_stage("Generator", "pmax", gen["uid"])
