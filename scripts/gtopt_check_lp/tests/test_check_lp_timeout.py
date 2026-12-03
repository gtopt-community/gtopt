# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solver timeout policy: default, clamping, per-runner timeout path,
exit code and report text.

Every solver is mocked (``subprocess.run``, ``threading`` via a blocking
fake ``highspy``, NEOS proxy), so no real solver runs.
"""

from __future__ import annotations

import argparse
import inspect
import subprocess
import sys
import threading
import types
from pathlib import Path
from typing import Any
from unittest.mock import MagicMock

import pytest

from gtopt_check_lp import _benchmark as bm
from gtopt_check_lp import _checker as ck
from gtopt_check_lp import _config as cf
from gtopt_check_lp import _neos as nm
from gtopt_check_lp import _solvers as sv
from gtopt_check_lp import _timeout as tm
from gtopt_check_lp import gtopt_check_lp as m
from gtopt_check_lp._cli import _build_parser

_LP = "Minimize\n obj: x\nSubject To\n c1: x >= 1\nBounds\n x <= 0\nEnd\n"


@pytest.fixture(name="lp")
def _lp(tmp_path: Path) -> Path:
    path = tmp_path / "error_0.lp"
    path.write_text(_LP, encoding="utf-8")
    return path


@pytest.fixture(name="conf")
def _conf(tmp_path: Path) -> Path:
    path = tmp_path / "g.conf"
    path.write_text("[global]\ncolor = never\nai_enabled = false\n")
    return path


def _expired(name: str, secs: int) -> Any:
    def _raise(*_a: Any, **_k: Any) -> Any:
        raise subprocess.TimeoutExpired(name, secs)

    return _raise


# ---------------------------------------------------------------------------
# Default = 7200 s (2 h) everywhere
# ---------------------------------------------------------------------------


def test_default_is_30_minutes() -> None:
    assert tm.DEFAULT_SOLVER_TIMEOUT == 7200
    assert cf._TOOL_DEFAULTS["timeout"] == "7200"  # noqa: SLF001


@pytest.mark.parametrize(
    "func",
    [
        sv.run_local_cplex,
        sv.run_local_highs_binary,
        sv.run_local_highs_python,
        sv.run_local_coinor,
        sv.run_all_solvers,
        sv.run_iis,
        sv._run_auto_solvers,  # noqa: SLF001
        bm.run_benchmark,
        m.check_lp,
    ],
)
def test_function_defaults(func: Any) -> None:
    assert inspect.signature(func).parameters["timeout"].default == 7200


def test_cli_help_states_default_and_exit_code() -> None:
    text = _build_parser().format_help()
    assert "(default: 7200)" in text
    assert "default: 5)" not in text
    assert f"  {tm.EXIT_SOLVER_TIMEOUT}  a solver stopped by timeout" in text


def test_config_default_when_missing(tmp_path: Path) -> None:
    path = tmp_path / "c.conf"
    path.write_text("[gtopt_check_lp]\nemail = a@b\n", encoding="utf-8")
    assert cf.load_config(path)["timeout"] == "7200"


# ---------------------------------------------------------------------------
# Validation / clamping
# ---------------------------------------------------------------------------


def test_parse_timeout_arg_valid() -> None:
    assert tm.parse_timeout_arg("60") == 60


@pytest.mark.parametrize("value", ["0", "-5", "ten", "1.5"])
def test_parse_timeout_arg_rejects(value: str) -> None:
    with pytest.raises(argparse.ArgumentTypeError):
        tm.parse_timeout_arg(value)


def test_parse_timeout_arg_clamps_huge(capsys: pytest.CaptureFixture[str]) -> None:
    assert tm.parse_timeout_arg("315360000") == tm.MAX_SOLVER_TIMEOUT
    err = capsys.readouterr().err
    assert "clamped to 604800 s" in err


def test_max_fits_poll_milliseconds() -> None:
    # subprocess waits with poll() in ms held in a C int.
    assert tm.MAX_SOLVER_TIMEOUT * 1000 < 2**31 - 1
    assert tm.MAX_SOLVER_TIMEOUT < threading.TIMEOUT_MAX


def test_parser_rejects_zero(capsys: pytest.CaptureFixture[str]) -> None:
    with pytest.raises(SystemExit) as exc:
        _build_parser().parse_args(["x.lp", "--timeout", "0"])
    assert exc.value.code == 2
    assert "must be at least 1 second" in capsys.readouterr().err


def test_parser_clamps_huge() -> None:
    args = _build_parser().parse_args(["x.lp", "--timeout", "315360000"])
    assert args.timeout == tm.MAX_SOLVER_TIMEOUT


def test_clamp_solver_timeout(capsys: pytest.CaptureFixture[str]) -> None:
    assert tm.clamp_solver_timeout(10**12, warn=False) == tm.MAX_SOLVER_TIMEOUT
    assert capsys.readouterr().err == ""
    assert tm.clamp_solver_timeout(0) == 1
    assert tm.clamp_solver_timeout(42) == 42


@pytest.mark.parametrize(
    ("raw", "expected", "warns"),
    [
        ("120", 120, False),
        ("abc", 7200, True),
        ("0", 7200, True),
        ("-3", 7200, True),
        ("999999999", tm.MAX_SOLVER_TIMEOUT, True),
    ],
)
def test_config_timeout(
    raw: str, expected: int, warns: bool, capsys: pytest.CaptureFixture[str]
) -> None:
    assert tm.config_timeout(raw) == expected
    assert bool(capsys.readouterr().err) is warns


def test_wizard_rejects_out_of_range_timeout(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(cf, "_OLD_CONFIG_PATH", tmp_path / "old.conf")
    monkeypatch.setattr(cf, "DEFAULT_CONFIG_PATH", tmp_path / "gtopt.conf")
    monkeypatch.setattr(cf, "read_git_email", lambda: "")
    monkeypatch.setattr(cf, "print_solver_status", lambda use_color: None)
    prompts: list[tuple[str, str]] = []

    def _answers(values: list[str]) -> Any:
        it = iter(values)

        def _prompt(text: str, default: str = "") -> str:
            prompts.append((text, default))
            return next(it, "") or default

        return _prompt

    # email, solver, timeout, ... -- an out-of-range timeout keeps the default
    monkeypatch.setattr(cf, "_prompt", _answers(["", "", "999999999"]))
    cfg = cf.run_interactive_setup(tmp_path / "w.conf", use_color=False)
    assert cfg["timeout"] == "7200"
    assert ("  Default solver timeout in seconds", "7200") in prompts
    monkeypatch.setattr(cf, "_prompt", _answers(["", "", "3600"]))
    cfg = cf.run_interactive_setup(tmp_path / "w2.conf", use_color=False)
    assert cfg["timeout"] == "3600"


def test_run_iis_clamps(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    seen: list[int] = []

    def _cplex(_p: Path, timeout: int, **_k: Any) -> tuple[bool, str]:
        seen.append(timeout)
        return True, "ok"

    monkeypatch.setattr(sv, "run_local_cplex", _cplex)
    sv.run_iis(lp, solver="cplex", timeout=315360000)
    assert seen == [tm.MAX_SOLVER_TIMEOUT]


def test_run_benchmark_clamps(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    seen: list[int] = []

    def _runner(_p: Path, _a: str, _t: int, timeout: int) -> None:
        seen.append(timeout)

    monkeypatch.setattr(bm, "_SOLVER_RUNNERS", [("x", _runner)])
    bm.run_benchmark(lp, algos=["dual"], thread_counts=[0], timeout=10**12)
    assert seen == [tm.MAX_SOLVER_TIMEOUT]


# ---------------------------------------------------------------------------
# Message / detection
# ---------------------------------------------------------------------------


def test_timeout_message_text() -> None:
    assert tm.timeout_message("CPLEX", 7200) == (
        "CPLEX stopped by timeout after 7200 s (--timeout); no conflict/IIS "
        "obtained. Re-run with a larger --timeout."
    )


def test_find_solver_timeouts() -> None:
    text = "\n".join(
        [
            "┌── CPLEX (local) ───",
            tm.timeout_message("CPLEX", 7200),
            "--- CBC ---",
            tm.timeout_message("CBC", 60),
            tm.timeout_message("CBC", 60),
            "HiGHS model status: kInfeasible",
        ]
    )
    assert tm.find_solver_timeouts(text) == [("CPLEX", 7200), ("CBC", 60)]
    assert not tm.find_solver_timeouts("CPLEX timed out")


# ---------------------------------------------------------------------------
# Timeout path of each runner
# ---------------------------------------------------------------------------


def test_cplex_timeout_passes_budget(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    seen: dict[str, Any] = {}

    def _run(*_a: Any, **kw: Any) -> Any:
        seen.update(kw)
        raise subprocess.TimeoutExpired("cplex", kw["timeout"])

    monkeypatch.setattr(sv, "find_cplex_binary", lambda: "/x/cplex")
    monkeypatch.setattr(sv.subprocess, "run", _run)
    ok, out = sv.run_local_cplex(lp)
    assert seen["timeout"] == 7200
    assert not ok
    assert out == tm.timeout_message("CPLEX", 7200)


def test_highs_binary_timeout(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sv.shutil, "which", lambda _n: "/x/highs")
    monkeypatch.setattr(sv.subprocess, "run", _expired("highs", 9))
    assert sv.run_local_highs_binary(lp, timeout=9) == (
        False,
        tm.timeout_message("HiGHS (binary)", 9),
    )


def test_coinor_timeout(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sv.shutil, "which", lambda n: f"/x/{n}")
    monkeypatch.setattr(sv.subprocess, "run", _expired("cbc", 11))
    ok, out = sv.run_local_coinor(lp, timeout=11)
    assert ok
    assert tm.find_solver_timeouts(out) == [("CBC", 11)]


class _FakeHighs:
    status = "HighsModelStatus.kInfeasible"
    block: threading.Event | None = None
    cancel_mode = "ok"  # "ok" | "raise" | "missing"
    options: dict[str, object] = {}
    cancelled: list[bool] = []

    def silent(self) -> None:
        pass

    def readModel(self, _path: str) -> None:  # noqa: N802
        pass

    def setOptionValue(self, name: str, value: object) -> None:  # noqa: N802
        type(self).options[name] = value

    def run(self) -> None:
        if self.block is not None:
            self.block.wait(5)

    def getModelStatus(self) -> str:  # noqa: N802
        return self.status


def _install(monkeypatch: pytest.MonkeyPatch, **attrs: Any) -> type[_FakeHighs]:
    attrs.setdefault("options", {})
    attrs.setdefault("cancelled", [])
    cls = type("H", (_FakeHighs,), dict(attrs))
    mode = attrs.get("cancel_mode", "ok")
    if mode != "missing":

        def cancelSolve(self: _FakeHighs) -> None:  # noqa: N802
            type(self).cancelled.append(True)
            if mode == "raise":
                raise RuntimeError("cannot cancel")
            if self.block is not None:
                self.block.set()

        cls.cancelSolve = cancelSolve  # type: ignore[attr-defined]
    mod = types.ModuleType("highspy")
    mod.Highs = cls  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "highspy", mod)
    return cls


def test_highspy_gets_time_limit(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    cls = _install(monkeypatch, status="HighsModelStatus.kOptimal")
    ok, _out = sv.run_local_highs_python(lp, timeout=7200)
    assert ok
    assert cls.options["time_limit"] == pytest.approx(7200.0)


def test_highspy_time_limit_status(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    _install(monkeypatch, status="HighsModelStatus.kTimeLimit")
    assert sv.run_local_highs_python(lp, timeout=7) == (
        False,
        tm.timeout_message("HiGHS (highspy)", 7),
    )


@pytest.mark.parametrize("mode", ["ok", "raise", "missing"])
def test_highspy_thread_timeout_cancels(
    lp: Path, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    gate = threading.Event()
    cls = _install(monkeypatch, block=gate, cancel_mode=mode)
    monkeypatch.setattr(sv, "_HIGHSPY_CANCEL_GRACE", 0.5)
    try:
        ok, out = sv.run_local_highs_python(lp, timeout=0)
    finally:
        gate.set()
    assert not ok
    # Even when the cancelled worker returned a status, it is not a verdict.
    assert out == tm.timeout_message("HiGHS (highspy)", 0)
    assert cls.cancelled == ([] if mode == "missing" else [True])


def test_neos_wait_timeout_message() -> None:
    client = nm.NeosClient(timeout=0)
    proxy = MagicMock()
    proxy.getJobStatus.return_value = "Running"
    client._proxy = proxy  # noqa: SLF001
    ok, msg = client.wait_for_result(42, "pw", poll_interval=0.0)
    assert not ok
    assert tm.find_solver_timeouts(msg) == [("NEOS (CPLEX)", 0)]
    assert "NEOS job 42" in msg


def test_neos_request_timeout_is_separate() -> None:
    client = nm.NeosClient(timeout=7200, request_timeout=nm.NEOS_REQUEST_TIMEOUT)
    assert client.timeout == 7200
    assert client.request_timeout == 120
    assert nm.NeosClient(timeout=9).request_timeout == 9


@pytest.mark.parametrize("dispatch", ["auto", "all", "highs"])
def test_dispatch_highspy_gets_full_budget(
    lp: Path, monkeypatch: pytest.MonkeyPatch, dispatch: str
) -> None:
    seen: list[int] = []

    def _hp(_p: Path, timeout: int, **_k: Any) -> tuple[bool, str]:
        seen.append(timeout)
        return False, tm.timeout_message("HiGHS (highspy)", timeout)

    _install(monkeypatch)
    monkeypatch.setattr(sv, "run_local_highs_python", _hp)
    monkeypatch.setattr(sv.shutil, "which", lambda _n: None)
    monkeypatch.setattr(sv, "find_cplex_binary", lambda: None)
    _ok, _name, out = sv.run_iis(lp, solver=dispatch, timeout=7200)
    assert seen == [7200]  # no hidden min(timeout, 30) cap
    assert tm.find_solver_timeouts(out) == [("HiGHS (highspy)", 7200)]


def test_dispatch_neos_split_timeouts(
    lp: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: dict[str, Any] = {}

    class _Neos:
        def __init__(self, url: str, timeout: int, request_timeout: int) -> None:
            seen.update(url=url, timeout=timeout, request_timeout=request_timeout)

        def submit_and_wait(self, *_a: Any, **_k: Any) -> tuple[bool, str]:
            return True, "neos"

    monkeypatch.setattr(sv, "NeosClient", _Neos)
    sv.run_iis(lp, solver="neos", email="a@b", timeout=7200)
    assert seen["timeout"] == 7200
    assert seen["request_timeout"] == nm.NEOS_REQUEST_TIMEOUT


# ---------------------------------------------------------------------------
# Report text and exit code
# ---------------------------------------------------------------------------


def test_format_iis_report_labels_timeout() -> None:
    msg = tm.timeout_message("CPLEX", 7200)
    screen, ai = ck._format_iis_report("CPLEX", False, msg)  # noqa: SLF001
    assert "Solver timeout:" in screen
    assert "Solver error" not in screen
    assert msg in ai
    screen, _ai = ck._format_iis_report("CPLEX", False, "boom")  # noqa: SLF001
    assert "Solver error:" in screen


def test_format_timeout_summary() -> None:
    text = ck._format_timeout_summary([("CPLEX", 7200), ("CBC", 60)])  # noqa: SLF001
    assert "Solver timeout" in text
    assert "INCOMPLETE" in text
    assert "CPLEX stopped by timeout after 7200 s (--timeout)" in text
    assert "CBC stopped by timeout after 60 s (--timeout)" in text
    assert "neither a solver failure nor a feasibility verdict" in text
    assert "--timeout 14400" in text


def _mixed_output() -> str:
    """CPLEX timed out, then a fallback solver produced an IIS."""
    return (
        "\n┌── CPLEX (local) ───\n"
        + tm.timeout_message("CPLEX", 7200)
        + "\n┌── COIN-OR (cbc) ───\nPrimal infeasible - objective value 0\n"
    )


@pytest.mark.parametrize(("quiet", "rc"), [(False, tm.EXIT_SOLVER_TIMEOUT), (True, 0)])
def test_check_lp_timeout_exit_code_and_report(
    lp: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
    quiet: bool,
    rc: int,
) -> None:
    seen: dict[str, Any] = {}

    def _iis(_p: Path, **kw: Any) -> tuple[bool, str, str]:
        seen.update(kw)
        return True, "all", _mixed_output()

    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cplex", "cbc"])
    monkeypatch.setattr(m, "run_iis", _iis)
    report = tmp_path / "report.txt"
    got = m.check_lp(
        lp,
        solver="all",
        output_file=report,
        quiet=quiet,
        ai=m.AiOptions(enabled=False),
    )
    assert got == rc
    assert seen["timeout"] == 7200
    out = capsys.readouterr().out
    # The final summary comes after the fallback solver output.
    assert out.rindex("Solver timeout") > out.rindex("Primal infeasible")
    assert "CPLEX stopped by timeout after 7200 s (--timeout)" in out
    text = report.read_text()
    assert "Solver timeout" in text
    assert "Re-run with a larger --timeout" in text


def test_check_lp_no_timeout_exit_zero(
    lp: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cbc"])
    monkeypatch.setattr(
        m, "run_iis", lambda _p, **_k: (True, "COIN-OR (cbc)", "Primal infeasible")
    )
    assert m.check_lp(lp, solver="coinor", ai=m.AiOptions(enabled=False)) == 0
    assert "Solver timeout" not in capsys.readouterr().out


def test_check_lp_clamps(lp: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    seen: dict[str, Any] = {}

    def _iis(_p: Path, **kw: Any) -> tuple[bool, str, str]:
        seen.update(kw)
        return True, "x", "ok"

    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cbc"])
    monkeypatch.setattr(m, "run_iis", _iis)
    m.check_lp(lp, solver="coinor", timeout=10**12, ai=m.AiOptions(enabled=False))
    assert seen["timeout"] == tm.MAX_SOLVER_TIMEOUT


def test_main_returns_timeout_exit_code(
    lp: Path, conf: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: dict[str, Any] = {}

    def _iis(_p: Path, **kw: Any) -> tuple[bool, str, str]:
        seen.update(kw)
        return False, "CPLEX", tm.timeout_message("CPLEX", kw["timeout"])

    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cplex"])
    monkeypatch.setattr(m, "run_iis", _iis)
    rc = m.main(["--config", str(conf), "--solver", "cplex", "--no-ai", str(lp)])
    assert rc == tm.EXIT_SOLVER_TIMEOUT
    assert seen["timeout"] == 7200  # default from config defaults


def test_main_config_timeout_and_cli_clamp(
    lp: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    conf = tmp_path / "t.conf"
    conf.write_text(
        "[global]\ncolor = never\nai_enabled = false\n[gtopt_check_lp]\ntimeout = 90\n",
        encoding="utf-8",
    )
    seen: list[int] = []

    def _iis(_p: Path, **kw: Any) -> tuple[bool, str, str]:
        seen.append(kw["timeout"])
        return True, "CPLEX", "ok"

    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cplex"])
    monkeypatch.setattr(m, "run_iis", _iis)
    base = ["--config", str(conf), "--solver", "cplex", "--no-ai", str(lp)]
    assert m.main(base) == 0
    assert m.main([*base, "--timeout", "315360000"]) == 0
    assert seen == [90, tm.MAX_SOLVER_TIMEOUT]
