# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Regressions found by the options fuzz (tools/fuzz_options.py).

Every option value must end in rc 0 or a clean error naming the option,
never a traceback.
"""

from __future__ import annotations

import argparse
import importlib
import json
import logging
import sys
from pathlib import Path

import pytest

from gtopt_config import conf_bool, conf_number, load_config
from gtopt_shared.arg_types import finite_float, int_at_least
from gtopt_shared.parallel import WORKERS_ENV, parse_workers, resolve_workers
from gtopt_shared.state_snapshot import apply_state_to_args
from run_gtopt._paths import options_block

# ── arg types ──────────────────────────────────────────────────────────


def test_int_at_least() -> None:
    t = int_at_least(1)
    assert t("3") == 3
    assert t.__name__ == "int>=1"
    for bad in ("0", "-1", "abc", "1.5", ""):
        with pytest.raises(argparse.ArgumentTypeError):
            t(bad)


@pytest.mark.parametrize("bad", ["nan", "inf", "-inf", "1e400", "abc", "1"])
def test_finite_float_rejects(bad: str) -> None:
    with pytest.raises(argparse.ArgumentTypeError):
        finite_float(minimum=2.0, maximum=10.0)(bad)


def test_finite_float_bounds() -> None:
    assert finite_float()("1e-400") == 0.0
    assert finite_float(minimum=0.0)("0") == 0.0
    with pytest.raises(argparse.ArgumentTypeError):
        finite_float(minimum=0.0, exclusive_minimum=True)("0")
    assert finite_float(minimum=0.0, exclusive_minimum=True)("0.5") == 0.5
    with pytest.raises(argparse.ArgumentTypeError):
        finite_float(maximum=1.0)("2")


# ── .gtopt.conf values ─────────────────────────────────────────────────


def test_conf_bool(caplog: pytest.LogCaptureFixture) -> None:
    for text, want in (("yes", True), ("OFF", False), ("1", True), ("no", False)):
        assert conf_bool({"k": text}, "k", not want) is want
    assert conf_bool({}, "k", True) is True
    assert conf_bool({"k": " "}, "k", False) is False
    with caplog.at_level(logging.WARNING):
        assert conf_bool({"k": "maybe"}, "k", True, "sec") is True
    assert "[sec] k = 'maybe'" in caplog.text


def test_conf_number(caplog: pytest.LogCaptureFixture) -> None:
    assert conf_number({"k": "7"}, "k", 1, int) == 7
    assert conf_number({"k": "2.5"}, "k", 1.0, float) == 2.5
    assert conf_number({}, "k", 3, int) == 3
    with caplog.at_level(logging.WARNING):
        assert conf_number({"k": "abc"}, "k", 3, int, "s") == 3
        assert conf_number({"k": "1e400"}, "k", 1.0, float, "s") == 1.0
        assert conf_number({"k": "nan"}, "k", 1.0, float, "s") == 1.0
    assert caplog.text.count("(ignored)") == 3


def test_conf_percent_is_literal(tmp_path: Path) -> None:
    conf = tmp_path / ".gtopt.conf"
    conf.write_text("[plp2gtopt]\noutput_dir = a%b\nx = %(y)s\n", encoding="utf-8")
    cfg = load_config(conf)
    assert dict(cfg.items("plp2gtopt")) == {"output_dir": "a%b", "x": "%(y)s"}


def _run_main(module: str, argv: list[str], home: Path, monkeypatch) -> int:
    monkeypatch.setenv("HOME", str(home))
    import gtopt_config._config as cfgmod  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(cfgmod, "DEFAULT_CONFIG_PATH", home / ".gtopt.conf")
    mod = importlib.import_module(module)
    monkeypatch.setattr(sys, "argv", argv)
    with pytest.raises(SystemExit) as exc:
        mod.main()
    code = exc.value.code
    return code if isinstance(code, int) else 1


def test_plp2gtopt_bad_conf_values_do_not_kill_the_parser(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    (tmp_path / ".gtopt.conf").write_text(
        "[plp2gtopt]\ncompression_level = abc\ndemand_fail_cost = x\n"
        "vert_cost_cap = 1e400\nscale_objective = nan\nrule_split_cost = ?\n"
        "discount_rate = abc\nirrigation_options = %,bogus\n"
        "cenpmax_check = off\nsoft_storage_bounds = maybe\noutput_dir = a%b\n",
        encoding="utf-8",
    )
    rc = _run_main(
        "plp2gtopt.main",
        ["plp2gtopt", "--check-options", "-i", "x"],
        tmp_path,
        monkeypatch,
    )
    assert rc == 0
    opts = json.loads(capsys.readouterr().out)["options"]
    assert opts["cenpmax_check"] is False  # "off" was read as True before
    assert opts["demand_fail_cost"] is None
    assert opts["compression_level"] is None
    assert opts["soft_storage_bounds"] is False
    assert opts["discount_rate"] == 0.0
    assert opts["irrigation_option"] is None


# ── environment ────────────────────────────────────────────────────────


def test_bad_workers_env_is_ignored(
    monkeypatch: pytest.MonkeyPatch, caplog: pytest.LogCaptureFixture
) -> None:
    monkeypatch.setenv(WORKERS_ENV, "abc")
    with caplog.at_level(logging.WARNING):
        assert resolve_workers(default=3) == 3
    assert WORKERS_ENV in caplog.text
    monkeypatch.setenv(WORKERS_ENV, "0")
    assert resolve_workers(default=2) == 2
    with pytest.raises(ValueError, match="integer >= 1"):
        parse_workers("abc")


# ── run_gtopt ──────────────────────────────────────────────────────────


@pytest.mark.parametrize(
    "data",
    [None, "x", [], {"options": None}, {"options": "x"}, {"options": [1]}],
)
def test_options_block_malformed(data: object) -> None:
    assert options_block(data) == {}
    assert options_block(data, "model_options") == {}


def test_options_block_nested() -> None:
    data = {"options": {"model_options": {"a": 1}, "sddp_options": None}}
    assert options_block(data) == data["options"]
    assert options_block(data, "model_options") == {"a": 1}
    assert options_block(data, "sddp_options") == {}
    assert options_block(data, "model_options", "a") == {}


@pytest.mark.parametrize(
    ("module", "argv", "flag"),
    [
        ("run_gtopt.main", ["run_gtopt", "--check-options", "-t", "-1"], "--threads"),
        (
            "pp2gtopt.main",
            ["pp2gtopt", "--check-options", "--block-hours", "0"],
            "--block-hours",
        ),
    ],
)
def test_out_of_range_flags_exit_2(
    module: str,
    argv: list[str],
    flag: str,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    assert _run_main(module, argv, tmp_path, monkeypatch) == 2
    assert flag in capsys.readouterr().err


def test_cen2gtopt_workers_and_pause_ranges(
    capsys: pytest.CaptureFixture[str],
) -> None:
    from cen2gtopt import heat_rate, marginal_period  # pylint: disable=import-outside-toplevel

    for parser, args, flag in (
        (marginal_period.build_parser(), ["--workers", "0"], "--workers"),
        (heat_rate.build_parser(), ["fetch", "--pause", "inf"], "--pause"),
        (heat_rate.build_parser(), ["fetch", "--pause", "-1"], "--pause"),
    ):
        with pytest.raises(SystemExit) as exc:
            parser.parse_args(args)
        assert exc.value.code == 2
        assert flag in capsys.readouterr().err


# ── --from-state ───────────────────────────────────────────────────────


def test_from_state_drops_unknown_keys(caplog: pytest.LogCaptureFixture) -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--workers", type=int, default=1)
    with caplog.at_level(logging.WARNING):
        merged = apply_state_to_args(
            parser, {"workers": 4, "evil": "x", "__class__": 1}, []
        )
    assert merged.workers == 4
    assert not hasattr(merged, "evil")
    assert "unknown key" in caplog.text
