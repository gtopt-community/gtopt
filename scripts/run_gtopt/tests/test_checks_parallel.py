# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""run_gtopt checks on a worker pool: overlap, stable order, worker count."""

from __future__ import annotations

import argparse
import logging
import threading
from pathlib import Path
from typing import Any

import pytest

from run_gtopt import _checks
from run_gtopt import main as rg_main
from run_gtopt._checks import (
    CheckResult,
    post_check_lp,
    post_check_output,
    run_postflight_checks,
    run_preflight_checks,
)
from gtopt_shared import parallel as par


def _overlapping(names: list[str], barrier: threading.Barrier, record: list[str]):
    """Checks that only finish when all of them run at once; the LAST
    registered one finishes first (completion order != check order)."""
    done = {n: threading.Event() for n in names}

    def make(name: str):
        def fn(*_a: Any, **kwargs: Any) -> CheckResult:
            barrier.wait()  # deadlocks unless every check is in flight
            idx = names.index(name)
            if idx + 1 < len(names):
                done[names[idx + 1]].wait()
            record.append(name)
            stdout = kwargs.get("stdout")
            if stdout is not None:
                stdout.write(f"out of {name}\n")
            done[name].set()
            return CheckResult(name=name, passed=True, warnings=[f"w {name}"])

        return fn

    return {n: make(n) for n in names}


def test_preflight_checks_overlap_and_log_in_order(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    names = ["json_syntax", "input_files", "output_dir"]
    record: list[str] = []
    checks = _overlapping(names, threading.Barrier(len(names)), record)
    monkeypatch.setattr(_checks, "_PRE_CHECKS", checks)
    with caplog.at_level(logging.WARNING):
        assert run_preflight_checks(tmp_path, workers=4) is True
    assert record == list(reversed(names))  # they really overlapped
    warns = [r.getMessage() for r in caplog.records if "WARNING: w" in r.getMessage()]
    assert warns == [f"  WARNING: w {n}" for n in names]
    caplog.clear()
    with caplog.at_level(logging.WARNING):
        assert run_preflight_checks(tmp_path, strict=True, workers=4) is False


def test_preflight_parallel_equals_serial(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    checks = {
        "ok": lambda _p: CheckResult(name="ok", passed=True),
        "warn": lambda _p: CheckResult(name="warn", passed=True, warnings=["w"]),
        "fail": lambda _p: CheckResult(name="fail", passed=False, errors=["e"]),
    }
    monkeypatch.setattr(_checks, "_PRE_CHECKS", checks)
    logs = []
    for workers in (1, 4):
        caplog.clear()
        with caplog.at_level(logging.DEBUG, logger="run_gtopt._checks"):
            ok = run_preflight_checks(tmp_path, enabled={"ok", "warn"}, workers=workers)
        logs.append(
            (ok, [r.getMessage() for r in caplog.records if r.name.endswith("_checks")])
        )
    assert logs[0] == logs[1]
    assert run_preflight_checks(tmp_path, workers=4) is False


def test_postflight_checks_overlap_print_in_order(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    names = ["check_output", "check_lp"]
    record: list[str] = []
    checks = _overlapping(names, threading.Barrier(len(names)), record)
    monkeypatch.setattr(_checks, "_POST_CHECKS", checks)
    out = run_postflight_checks(tmp_path, tmp_path / "p.json", gtopt_rc=1, workers=3)
    assert record == ["check_lp", "check_output"]
    assert [r.name for r in out] == names
    assert capsys.readouterr().out == "out of check_output\nout of check_lp\n"
    assert out[0].output == "out of check_output\n"


def test_postflight_parallel_failure_and_kwargs(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    seen: dict[str, Any] = {}

    def _boom(**_kw: Any) -> CheckResult:
        raise RuntimeError("kaput")

    def _ok(**kw: Any) -> CheckResult:
        seen.update(kw)
        return CheckResult(name="ok", passed=True)

    monkeypatch.setattr(_checks, "_POST_CHECKS", {"boom": _boom, "ok": _ok})
    with caplog.at_level(logging.WARNING):
        out = run_postflight_checks(
            tmp_path, tmp_path / "p.json", decrypt_key_file="/k", workers=2
        )
    assert [(r.name, r.passed) for r in out] == [("boom", False), ("ok", True)]
    assert out[0].warnings == ["boom failed: RuntimeError: kaput"]
    assert seen["workers"] == 2 and seen["decrypt_key_file"] == "/k"
    assert "stdout" in seen
    assert not run_postflight_checks(
        tmp_path, tmp_path / "p.json", enabled=set(), workers=2
    )


def test_post_check_output_buffers_and_passes_workers(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import io  # noqa: PLC0415

    from gtopt_check_output.tests import sealed_helpers as sh  # noqa: PLC0415

    monkeypatch.delenv("GTOPT_DECRYPT_KEY_FILE", raising=False)
    res = sh.write_run(tmp_path / "out")
    serial = post_check_output(res, res / "planning.json")
    buf = io.StringIO()
    para = post_check_output(res, res / "planning.json", workers=4, stdout=buf)
    assert "negative duals: WARN" in buf.getvalue()
    assert para.summary == serial.summary
    assert para.warnings == serial.warnings


def test_post_check_lp_buffered(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import io  # noqa: PLC0415

    from run_gtopt import _runner  # noqa: PLC0415

    results = tmp_path / "results"
    logs = results / "logs"
    logs.mkdir(parents=True)
    (logs / "error_1.lp").write_text("", encoding="utf-8")
    monkeypatch.setattr(_runner, "find_gtopt_tool", lambda _n: None)
    buf = io.StringIO()
    res = post_check_lp(results, gtopt_rc=1, stdout=buf)
    assert res.warnings == ["1 error LP file(s) found"]
    assert "gtopt_check_lp not installed" in buf.getvalue()


# ---------------------------------------------------------------------------
# worker count
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("threads", "extra", "want"),
    [
        (None, [], None),
        (6, [], 6),
        (0, [], None),
        (None, ["--threads", "5"], 5),
        (None, ["-t", "3"], 3),
        (None, ["--threads=7"], 7),
        (None, ["--set", "solver_options.threads=4"], 4),
        (None, ["solver_options.threads=4"], None),  # not after --set
        (2, ["--threads", "x"], 2),
        (None, ["--cpu-quota", "50"], 8),
        (None, ["--cpu-quota=25"], 4),
        (None, ["--cpu-factor", "0.5"], 8),
        (None, ["--cpu-factor", "4"], 16),
        (None, ["--cpu-quota", "50", "--cpu-factor", "0.5"], 4),
        (None, ["--cpu-quota", "bad"], None),
    ],
)
def test_gtopt_core_count(
    monkeypatch: pytest.MonkeyPatch,
    threads: int | None,
    extra: list[str],
    want: int | None,
) -> None:
    monkeypatch.setattr(rg_main, "detected_cores", lambda: 16)
    assert rg_main.gtopt_core_count(threads, extra) == want


def test_check_workers_precedence(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(par, "detected_cores", lambda: 16)
    monkeypatch.setattr(rg_main, "detected_cores", lambda: 16)
    monkeypatch.delenv(par.WORKERS_ENV, raising=False)
    args = argparse.Namespace(check_workers=None, threads=None)
    assert rg_main.check_workers(args, []) == 16
    assert rg_main.check_workers(args, ["--cpu-quota", "25"]) == 4
    args.threads = 3
    assert rg_main.check_workers(args, []) == 3
    monkeypatch.setenv(par.WORKERS_ENV, "2")
    assert rg_main.check_workers(args, []) == 2
    args.check_workers = "1"
    assert rg_main.check_workers(args, []) == 1


def test_check_workers_flag_parses() -> None:
    parser = rg_main.make_parser()
    assert parser.parse_args(["--check-workers", "3"]).check_workers == "3"
    with pytest.raises(SystemExit):
        parser.parse_args(["--check-workers", "0"])


def test_run_post_checks_forwards_workers(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    seen: list[int] = []

    def fake(*_a: Any, workers: int = 1, **_k: Any) -> list[CheckResult]:
        seen.append(workers)
        return []

    monkeypatch.setattr(rg_main, "run_postflight_checks", fake)
    rg_main.run_post_checks(
        tmp_path, tmp_path / "p.json", 0, {"check_output"}, workers=5
    )
    rg_main.run_post_checks(tmp_path, tmp_path / "p.json", 0, {"check_output"})
    assert seen == [5, 1]
    assert capsys.readouterr().out == ""


def test_run_check_lp_into_buffer(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    import io  # noqa: PLC0415
    import subprocess  # noqa: PLC0415

    from run_gtopt import _runner  # noqa: PLC0415

    lps = [tmp_path / "error_1.lp", tmp_path / "error_2.lp"]
    monkeypatch.setattr(_runner, "find_gtopt_tool", lambda _n: "/bin/check_lp")
    monkeypatch.setattr(
        _runner.subprocess,
        "run",
        lambda *_a, **_k: subprocess.CompletedProcess([], 0, "static report\n", ""),
    )
    buf = io.StringIO()
    _runner.run_check_lp(lps, file=buf)
    text = buf.getvalue()
    assert "Analysing first error LP: error_1.lp" in text
    assert "  static report" in text
    assert "(and 1 more)" in text
