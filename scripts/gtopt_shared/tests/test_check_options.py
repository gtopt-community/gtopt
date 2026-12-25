# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of gtopt_shared.check_options (the --check-options flag)."""

from __future__ import annotations

import argparse
import enum
import json
from pathlib import Path

import pytest

from gtopt_shared.check_options import (
    CHECK_OPTIONS_FLAG,
    add_check_options_argument,
    effective_options,
    parse_args_checked,
)


class _Color(enum.Enum):
    RED = 1


def _parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="tool")
    p.add_argument("--workers", type=int, default=4)
    p.add_argument("--mode", choices=["a", "b"], default="a")
    p.add_argument("input", nargs="?")
    return p


def test_without_flag_returns_namespace() -> None:
    args = parse_args_checked(_parser(), ["--workers", "8"])
    assert args.workers == 8
    assert args.check_options is False


def test_flag_prints_options_and_exits_0(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        parse_args_checked(_parser(), [CHECK_OPTIONS_FLAG, "--mode", "b", "in.json"])
    assert exc.value.code == 0
    doc = json.loads(capsys.readouterr().out)
    assert doc["tool"] == "tool"
    assert doc["options"] == {"input": "in.json", "mode": "b", "workers": 4}


def test_bad_value_exits_2_naming_option(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        parse_args_checked(_parser(), [CHECK_OPTIONS_FLAG, "--workers", "abc"])
    assert exc.value.code == 2
    assert "--workers" in capsys.readouterr().err


def test_validator_rejects(capsys: pytest.CaptureFixture[str]) -> None:
    def validate(a: argparse.Namespace) -> str | None:
        return "--workers must be >= 1" if a.workers < 1 else None

    with pytest.raises(SystemExit) as exc:
        parse_args_checked(
            _parser(), [CHECK_OPTIONS_FLAG, "--workers", "0"], validate=validate
        )
    assert exc.value.code == 2
    assert "--workers must be >= 1" in capsys.readouterr().err
    with pytest.raises(SystemExit) as ok:
        parse_args_checked(
            _parser(), [CHECK_OPTIONS_FLAG, "--workers", "2"], validate=validate
        )
    assert ok.value.code == 0


def test_validator_not_run_without_flag() -> None:
    args = parse_args_checked(
        _parser(), ["--workers", "0"], validate=lambda a: "never reported"
    )
    assert args.workers == 0


def test_add_is_idempotent_and_respects_existing() -> None:
    p = _parser()
    add_check_options_argument(p)
    add_check_options_argument(p)
    flags = [a for a in p._actions if CHECK_OPTIONS_FLAG in a.option_strings]  # noqa: SLF001  # pylint: disable=protected-access
    assert len(flags) == 1


def test_effective_options_jsonable() -> None:
    ns = argparse.Namespace(
        check_options=True,
        path=Path("/a/b"),
        color=_Color.RED,
        inf=float("inf"),
        x=1.5,
        items=(1, Path("c")),
        mapping={1: Path("d")},
        func=print,
        obj=object,
        none=None,
    )
    eff = effective_options(ns)
    assert "check_options" not in eff and "func" not in eff and "obj" not in eff
    assert eff["path"] == "/a/b"
    assert eff["color"] == "RED"
    assert eff["inf"] == "inf"
    assert eff["x"] == 1.5
    assert eff["items"] == [1, "c"]
    assert eff["mapping"] == {"1": "d"}
    assert eff["none"] is None
    json.dumps(eff)


def test_effective_options_repr_fallback() -> None:
    class Odd:  # pylint: disable=too-few-public-methods
        def __repr__(self) -> str:
            return "Odd()"

    assert effective_options(argparse.Namespace(o=Odd()))["o"] == "Odd()"


def _sub_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="tool")
    p.add_argument("--top", type=int, default=1)
    sp = p.add_subparsers(dest="cmd", required=True)
    c = sp.add_parser("convert", aliases=["cv"])
    c.add_argument("input")
    c.add_argument("--hours", type=int, default=24)
    return p


@pytest.mark.parametrize(
    "argv",
    [
        ["convert", "in", "--hours", "3", CHECK_OPTIONS_FLAG],
        ["cv", CHECK_OPTIONS_FLAG, "in", "--hours", "3"],
        [CHECK_OPTIONS_FLAG, "convert", "in", "--hours", "3"],
    ],
)
def test_flag_after_subcommand(
    argv: list[str], capsys: pytest.CaptureFixture[str]
) -> None:
    """[regresión] ``tool sub ... --check-options`` was rejected (rc 2,
    "unrecognized arguments") in every CLI with subcommands; before the
    subcommand it must survive the subcommand's defaults."""
    with pytest.raises(SystemExit) as exc:
        parse_args_checked(_sub_parser(), argv)
    assert exc.value.code == 0, capsys.readouterr().err
    doc = json.loads(capsys.readouterr().out)
    assert doc["options"]["hours"] == 3 and doc["options"]["input"] == "in"


def test_subcommand_without_flag() -> None:
    args = parse_args_checked(_sub_parser(), ["convert", "in"])
    assert args.check_options is False and args.hours == 24


def test_resolve_is_reflected(capsys: pytest.CaptureFixture[str]) -> None:
    """[regresión] Post-parse resolution (legacy profiles, --from-state)
    shows in the --check-options JSON and in the returned namespace."""

    def resolve(a: argparse.Namespace) -> None:
        if a.mode == "b":
            a.workers = 99

    with pytest.raises(SystemExit) as exc:
        parse_args_checked(
            _parser(), [CHECK_OPTIONS_FLAG, "--mode", "b"], resolve=resolve
        )
    assert exc.value.code == 0
    assert json.loads(capsys.readouterr().out)["options"]["workers"] == 99
    replaced = argparse.Namespace(workers=7, mode="a", input=None)
    args = parse_args_checked(_parser(), [], resolve=lambda a: replaced)
    assert args is replaced and args.check_options is False


def test_credentials_are_redacted(
    capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    """--check-options never echoes a credential: neither one given on the
    command line nor one defaulted from the environment (cen_demanda's
    ``--user-key`` falls back to $CEN_USER_KEY), nor a key in a URL."""
    monkeypatch.setenv("CEN_USER_KEY", "env-secret-123456")
    p = argparse.ArgumentParser(prog="tool")
    p.add_argument("--api-key")
    p.add_argument("--user-key", default="env-secret-123456")
    p.add_argument("--password")
    p.add_argument("--token")
    p.add_argument("--base-url")
    p.add_argument("--keyword", default="visible")
    with pytest.raises(SystemExit) as exc:
        parse_args_checked(
            p,
            [
                CHECK_OPTIONS_FLAG,
                "--api-key",
                "cli-secret-abcdef",
                "--password",
                "hunter2-xyz",
                "--base-url",
                "https://api.example/v1?user_key=url-secret-999&x=1",
            ],
        )
    assert exc.value.code == 0
    out = capsys.readouterr().out
    for secret in (
        "cli-secret-abcdef",
        "env-secret-123456",
        "hunter2-xyz",
        "url-secret-999",
    ):
        assert secret not in out
    opts = json.loads(out)["options"]
    assert opts["api_key"] == "***"
    assert opts["user_key"] == "***"
    assert opts["password"] == "***"
    assert opts["token"] is None  # unset stays visible as unset
    assert opts["base_url"] == "https://api.example/v1?user_key=***&x=1"
    assert opts["keyword"] == "visible"
