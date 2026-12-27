# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Pre/post-flight checks around the external checker tools.

External tools (gtopt_check_json, gtopt_check_lp, gtopt_check_output) are
replaced by fakes; nothing is spawned.
"""

from __future__ import annotations

import builtins
import json
import logging
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from run_gtopt import _checks, _runner
from run_gtopt._checks import (
    CheckResult,
    check_input_files,
    check_json_syntax,
    check_json_tool,
    check_output_directory,
    post_check_lp,
    post_check_output,
    run_postflight_checks,
    run_preflight_checks,
)


def _plan(tmp_path: Path, data: Any, name: str = "plan.json") -> Path:
    path = tmp_path / name
    path.write_text(json.dumps(data), encoding="utf-8")
    return path


def _deny(monkeypatch: pytest.MonkeyPatch, denied: Path) -> None:
    real_access = _checks.os.access

    def _access(path: Any, mode: int) -> bool:
        if Path(path) == denied:
            return False
        return real_access(path, mode)

    monkeypatch.setattr(_checks.os, "access", _access)


# ---------------------------------------------------------------------------
# json_syntax
# ---------------------------------------------------------------------------


def test_json_syntax_unreadable(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    unreadable = tmp_path / "dir.json"
    unreadable.mkdir()  # is_file() False -> "does not exist"
    assert not check_json_syntax(unreadable).passed

    path = _plan(tmp_path, {})
    real_open = builtins.open

    def _open(file: Any, *args: Any, **kwargs: Any) -> Any:
        if Path(file) == path:
            raise PermissionError("denied")
        return real_open(file, *args, **kwargs)

    monkeypatch.setattr(builtins, "open", _open)
    res = check_json_syntax(path)
    assert not res.passed
    assert "cannot read" in res.errors[0]


# ---------------------------------------------------------------------------
# input_files
# ---------------------------------------------------------------------------


def test_input_files_absolute_dir_and_reference_kinds(tmp_path: Path) -> None:
    input_dir = tmp_path / "abs_input"
    (input_dir / "Generator").mkdir(parents=True)
    (input_dir / "Generator" / "pmax.parquet").write_text("", encoding="utf-8")
    (input_dir / "Demand").mkdir()
    plan = _plan(
        tmp_path,
        {
            "options": {"input_directory": str(input_dir), "input_format": "csv"},
            "system": {
                "generator_array": [
                    "not-a-dict",
                    {
                        "uid": 1,
                        "name": "g1",
                        "pmax": "pmax",
                        "pmin": 0.0,
                        "gcost": "",
                        "cogen_mode": "dispatched",
                        "lmax": "Demand@lmax#12",
                        "lmin": "Demand@lmin#x",
                    },
                    {"pmax": "pmax"},  # duplicate reference -> checked once
                ],
                "demand_array": {"not": "a list"},
            },
        },
    )
    res = check_input_files(plan)
    assert res.passed
    assert res.warnings == [
        f"missing input file: Demand/lmax.csv (in {input_dir / 'Demand'})",
        f"missing input file: Demand/lmin#x.csv (in {input_dir / 'Demand'})",
    ]


def test_input_files_missing_class_dir_warns(tmp_path: Path) -> None:
    """No ``input/Demand/`` at all must still flag ``lmax`` (#873)."""
    (tmp_path / "input").mkdir()
    plan = _plan(
        tmp_path,
        {
            "options": {"input_format": "parquet"},
            "system": {"demand_array": [{"uid": 1, "lmax": "lmax"}]},
        },
    )
    res = check_input_files(plan)
    assert res.warnings == [
        "missing input file: Demand/lmax.parquet "
        f"(in {tmp_path / 'input' / 'Demand'}: directory does not exist)"
    ]


def test_input_files_unreadable_dir(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    (tmp_path / "input").mkdir()
    plan = _plan(tmp_path, {"system": {}})
    _deny(monkeypatch, tmp_path / "input")
    res = check_input_files(plan)
    assert res.warnings == [f"input_directory is not readable: {tmp_path / 'input'}"]


# ---------------------------------------------------------------------------
# output_dir
# ---------------------------------------------------------------------------


def test_output_dir_bad_json(tmp_path: Path) -> None:
    bad = tmp_path / "bad.json"
    bad.write_text("{", encoding="utf-8")
    assert check_output_directory(bad).passed


def test_output_dir_existing_not_writable(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    out = tmp_path / "abs_out"
    out.mkdir()
    plan = _plan(tmp_path, {"options": {"output_directory": str(out)}})
    _deny(monkeypatch, out)
    res = check_output_directory(plan)
    assert not res.passed
    assert "not writable" in res.errors[0]


def test_output_dir_parent_not_writable(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    plan = _plan(tmp_path, {"options": {"output_directory": "new_out"}})
    _deny(monkeypatch, tmp_path)
    res = check_output_directory(plan)
    assert not res.passed
    assert "parent" in res.errors[0]
    assert "not writable" in res.errors[0]


def test_output_dir_parent_missing(tmp_path: Path) -> None:
    plan = _plan(tmp_path, {"options": {"output_directory": "a/b/c"}})
    res = check_output_directory(plan)
    assert not res.passed
    assert "does not exist" in res.errors[0]


def test_output_dir_ok_when_creatable(tmp_path: Path) -> None:
    plan = _plan(tmp_path, {"options": {}})
    assert check_output_directory(plan).passed


# ---------------------------------------------------------------------------
# check_json tool
# ---------------------------------------------------------------------------


class _FakeSubprocess:
    def __init__(self, results: list[SimpleNamespace]):
        self.results = results
        self.cmds: list[list[str]] = []

    def run(self, cmd: list[str], **_kw: Any) -> SimpleNamespace:
        self.cmds.append(cmd)
        return self.results.pop(0)


def test_check_json_tool_missing_binary(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setattr(_checks, "find_gtopt_tool", lambda _n: None)
    res = check_json_tool(tmp_path / "p.json")
    assert res.passed
    assert not res.warnings


def test_check_json_tool_reports_issues(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    fake = _FakeSubprocess(
        [
            SimpleNamespace(returncode=0, stdout="stats line\n", stderr=""),
            SimpleNamespace(returncode=1, stdout="  bad uid\n\n", stderr="oops\n"),
        ]
    )
    monkeypatch.setattr(_checks, "find_gtopt_tool", lambda _n: "/bin/gtopt_check_json")
    monkeypatch.setattr(_checks, "subprocess", fake)
    res = check_json_tool(tmp_path / "p.json")
    assert res.warnings == [
        "gtopt_check_json found issues (exit code 1)",
        "bad uid",
        "oops",
    ]
    assert fake.cmds[0][1] == "--info"
    assert fake.cmds[1][1] == "--quiet"


def test_check_json_tool_clean(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    fake = _FakeSubprocess(
        [
            SimpleNamespace(returncode=0, stdout="", stderr=""),
            SimpleNamespace(returncode=0, stdout="", stderr=""),
        ]
    )
    monkeypatch.setattr(_checks, "find_gtopt_tool", lambda _n: "/bin/gtopt_check_json")
    monkeypatch.setattr(_checks, "subprocess", fake)
    assert not check_json_tool(tmp_path / "p.json").warnings


# ---------------------------------------------------------------------------
# Post-flight: check_output
# ---------------------------------------------------------------------------


def test_post_check_output_skips_missing_inputs(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.INFO):
        res = post_check_output(tmp_path / "missing", tmp_path / "missing.json")
    assert res.passed
    assert not res.warnings
    # a successful run without output is suspicious: WARNING
    assert any(
        r.levelno == logging.WARNING and "nothing to check" in r.message
        for r in caplog.records
    )
    caplog.clear()
    with caplog.at_level(logging.INFO):
        post_check_output(tmp_path, tmp_path / "missing.json", gtopt_rc=3)
    # a failed run without output: INFO only
    assert [r.levelno for r in caplog.records] == [logging.INFO]


@pytest.fixture(name="fake_check_output")
def _fake_check_output(monkeypatch: pytest.MonkeyPatch) -> dict[str, Any]:
    import gtopt_check_output.main as co_main  # pylint: disable=import-outside-toplevel

    state: dict[str, Any] = {
        "printed": [],
        "report": None,
        "summaries": [],
        "key_files": [],
    }

    def _analysis(
        _r: Path, _c: list[Path], key_file: str | None = None, **_kw: Any
    ) -> Any:
        state["key_files"].append(key_file)
        return SimpleNamespace(report=state["report"])

    def _summary(path: Path, analysis: Any) -> Path:
        state["summaries"].append((path, analysis.report))
        return path

    monkeypatch.setattr(co_main, "run_analysis", _analysis)
    monkeypatch.setattr(co_main, "write_summary", _summary)
    monkeypatch.setattr(co_main, "summary_dict", lambda _report: {})
    monkeypatch.setattr(
        co_main,
        "_print_finding",
        lambda f, _c, quiet: state["printed"].append((f.severity, quiet)),
    )
    return state


def test_post_check_output_reports_findings(
    fake_check_output: dict[str, Any], tmp_path: Path
) -> None:
    fake_check_output["report"] = SimpleNamespace(
        findings=[
            SimpleNamespace(severity="INFO", message="x"),
            SimpleNamespace(severity="WARNING", message="y"),
        ],
        indicators={},
        ok=False,
    )
    plan = _plan(tmp_path, {})
    res = post_check_output(tmp_path, plan)
    assert fake_check_output["printed"] == [("WARNING", False)]
    assert res.warnings == ["output analysis found issues"]
    assert "negative_duals" not in res.summary
    assert set(res.summary) == {"summary_json"}


def test_post_check_output_negative_dual_status(
    fake_check_output: dict[str, Any], tmp_path: Path
) -> None:
    warn = {"status": "WARN", "message": "negative duals: WARN (5.00% ...)"}
    fake_check_output["report"] = SimpleNamespace(
        findings=[
            SimpleNamespace(severity="INFO", message="other info"),
            SimpleNamespace(severity="WARNING", message=warn["message"]),
        ],
        indicators={
            "negative_duals": warn,
            "loss_thermal_cost_exposure": {"status": "WARN", "message": "x"},
            "fictitious_losses": {"status": "WARN", "message": "losses: W"},
        },
        ok=True,
    )
    res = post_check_output(tmp_path, _plan(tmp_path, {}))
    assert fake_check_output["printed"] == [("WARNING", False)]
    assert res.summary["negative_duals"]["status"] == "WARN"
    assert res.warnings == [warn["message"], "losses: W"]
    assert _checks.final_summary_lines([res])[1] == "losses: W"


def test_post_check_output_negative_dual_ok_status_printed(
    fake_check_output: dict[str, Any], tmp_path: Path
) -> None:
    ok = {"status": "OK", "message": "negative duals: OK (none below -1e-06)"}
    fake_check_output["report"] = SimpleNamespace(
        findings=[SimpleNamespace(severity="INFO", message=ok["message"])],
        indicators={"negative_duals": ok},
        ok=True,
    )
    res = post_check_output(tmp_path, _plan(tmp_path, {}))
    # The OK status line is shown although it is INFO.
    assert fake_check_output["printed"] == [("INFO", False)]
    assert res.summary["negative_duals"]["status"] == "OK"
    assert not res.warnings


def test_post_check_output_ok_report(
    fake_check_output: dict[str, Any], tmp_path: Path
) -> None:
    fake_check_output["report"] = SimpleNamespace(findings=[], indicators={}, ok=True)
    res = post_check_output(tmp_path, _plan(tmp_path, {}))
    assert not res.warnings


def test_post_check_output_surfaces_errors(
    fake_check_output: dict[str, Any],
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
) -> None:
    fake_check_output["report"] = None  # .findings -> AttributeError
    with caplog.at_level(logging.DEBUG):
        res = post_check_output(tmp_path, _plan(tmp_path, {}))
    assert res.passed
    (rec,) = [r for r in caplog.records if "check_output failed" in r.message]
    assert rec.levelno == logging.WARNING
    assert "AttributeError" in rec.message
    assert res.warnings[0].startswith("check_output failed: AttributeError")
    assert not fake_check_output["summaries"]


def test_post_check_output_after_failed_run(
    fake_check_output: dict[str, Any],
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
) -> None:
    fake_check_output["report"] = SimpleNamespace(findings=[], indicators={}, ok=True)
    with caplog.at_level(logging.WARNING):
        res = post_check_output(tmp_path, _plan(tmp_path, {}), gtopt_rc=3)
    assert "gtopt exited with 3" in caplog.text
    assert res.summary["summary_json"] == str(tmp_path / "check_output_summary.json")
    assert (
        fake_check_output["summaries"][0][0] == tmp_path / "check_output_summary.json"
    )


def test_post_check_output_real_negative_duals(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """No fakes: a negative bus dual reaches the summary and the JSON."""
    pd = pytest.importorskip("pandas")
    part = tmp_path / "Bus" / "balance_dual.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True)
    pd.DataFrame({"block": [1, 2], "uid:1": [5.0, -2.0]}).to_parquet(
        part / "part.parquet", index=False
    )
    plan = _plan(
        tmp_path,
        {
            "system": {"bus_array": [{"uid": 1, "name": "b1"}]},
            "simulation": {"block_array": [{"uid": 1}, {"uid": 2}]},
        },
        name="planning.json",
    )
    res = post_check_output(tmp_path, plan)
    out = capsys.readouterr().out
    assert "negative duals: WARN" in out
    assert "negative price cause: energy surplus system" in out
    neg = res.summary["negative_duals"]
    assert neg["status"] == "WARN"
    assert neg["attribution"]["classes"]["unattributed"]["cells"] == 1
    data = json.loads((tmp_path / "check_output_summary.json").read_text())
    assert data["negative_duals"]["status"] == "WARN"
    lines = _checks.final_summary_lines([res])
    assert lines[0].startswith("negative duals: WARN")
    assert any(line.startswith("  negative price cause") for line in lines)
    assert lines[-1].startswith("summary: ")


def test_final_summary_lines_variants() -> None:
    assert not _checks.final_summary_lines([CheckResult(name="check_lp", passed=True)])
    failed = CheckResult(
        name="check_output",
        passed=True,
        warnings=["check_output failed: ValueError: x", "other"],
    )
    assert _checks.final_summary_lines([failed]) == [
        "check_output failed: ValueError: x"
    ]
    na = CheckResult(
        name="check_output", passed=True, summary={"negative_duals": {"status": "N/A"}}
    )
    assert _checks.final_summary_lines([na]) == ["negative duals: n/a"]


# ---------------------------------------------------------------------------
# Post-flight: check_lp
# ---------------------------------------------------------------------------


def test_post_check_lp(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    results = tmp_path / "results"
    results.mkdir()
    assert not post_check_lp(results, gtopt_rc=0).warnings

    logs = tmp_path / "output" / "logs"
    logs.mkdir(parents=True)
    (logs / "error_1.lp").write_text("", encoding="utf-8")
    (logs / "error_2.lp.gz").write_text("", encoding="utf-8")
    seen: list[list[Path]] = []
    monkeypatch.setattr(_runner, "run_check_lp", seen.append)
    res = post_check_lp(results, gtopt_rc=1)
    assert res.warnings == ["2 error LP file(s) found"]
    assert len(seen) == 1

    empty = tmp_path / "empty" / "results"
    empty.mkdir(parents=True)
    assert not post_check_lp(empty, gtopt_rc=1).warnings


# ---------------------------------------------------------------------------
# Orchestrators
# ---------------------------------------------------------------------------


def test_run_preflight_checks_outcomes(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
) -> None:
    checks = {
        "ok": lambda _p: CheckResult(name="ok", passed=True),
        "warn": lambda _p: CheckResult(name="warn", passed=True, warnings=["w"]),
        "fail": lambda _p: CheckResult(name="fail", passed=False, errors=["e"]),
    }
    monkeypatch.setattr(_checks, "_PRE_CHECKS", checks)
    with caplog.at_level(logging.DEBUG):
        assert run_preflight_checks(tmp_path, enabled={"ok", "warn"}) is True
    assert "ok: OK" in caplog.text
    assert run_preflight_checks(tmp_path, strict=True, enabled={"warn"}) is False
    assert run_preflight_checks(tmp_path) is False


def test_run_postflight_checks_filters(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    calls: list[tuple[str, dict[str, Any]]] = []

    def _mk(name: str):
        def _fn(**kwargs: Any) -> CheckResult:
            calls.append((name, kwargs))
            return CheckResult(name=name, passed=True)

        return _fn

    monkeypatch.setattr(_checks, "_POST_CHECKS", {"a": _mk("a"), "b": _mk("b")})
    out = run_postflight_checks(
        tmp_path, tmp_path / "p.json", gtopt_rc=3, enabled={"b"}
    )
    assert [c[0] for c in calls] == ["b"]
    assert [r.name for r in out] == ["b"]
    assert calls[0][1]["gtopt_rc"] == 3
    run_postflight_checks(tmp_path, tmp_path / "p.json")
    assert [c[0] for c in calls] == ["b", "a", "b"]


def test_run_postflight_checks_raising_check(
    monkeypatch: pytest.MonkeyPatch,
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
) -> None:
    def _boom(**_kw: Any) -> CheckResult:
        raise RuntimeError("kaput")

    def _ok(**_kw: Any) -> CheckResult:
        return CheckResult(name="ok", passed=True)

    monkeypatch.setattr(_checks, "_POST_CHECKS", {"boom": _boom, "ok": _ok})
    with caplog.at_level(logging.WARNING):
        out = run_postflight_checks(tmp_path, tmp_path / "p.json")
    assert "post-check boom failed: RuntimeError: kaput" in caplog.text
    assert [(r.name, r.passed) for r in out] == [("boom", False), ("ok", True)]
    assert out[0].warnings == ["boom failed: RuntimeError: kaput"]


# ---------------------------------------------------------------------------
# check_output on sealed outputs (confidential market mode)
# ---------------------------------------------------------------------------


def test_post_check_output_forwards_key_file(
    fake_check_output: dict[str, Any], tmp_path: Path
) -> None:
    fake_check_output["report"] = SimpleNamespace(findings=[], indicators={}, ok=True)
    post_check_output(tmp_path, _plan(tmp_path, {}), decrypt_key_file="/k/op.key")
    post_check_output(tmp_path, _plan(tmp_path, {}))
    assert fake_check_output["key_files"] == ["/k/op.key", None]


def test_run_postflight_checks_forwards_key_file(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    seen: list[Any] = []

    def _post(**kwargs: Any) -> CheckResult:
        seen.append(kwargs["decrypt_key_file"])
        return CheckResult(name="check_output", passed=True)

    monkeypatch.setitem(_checks._POST_CHECKS, "check_output", _post)  # pylint: disable=protected-access
    run_postflight_checks(tmp_path, tmp_path / "p.json", enabled={"check_output"})
    run_postflight_checks(
        tmp_path, tmp_path / "p.json", enabled={"check_output"}, decrypt_key_file="/k"
    )
    assert seen == [None, "/k"]


def _sealed_run(tmp_path: Path) -> tuple[Path, Path, Path, Path]:
    """Every output sealed (encrypt_outputs): results, case JSON, key, wrong key."""
    from gtopt_check_output.tests import sealed_helpers as sh  # pylint: disable=import-outside-toplevel
    from gtopt_shared import sealed_file as sf  # pylint: disable=import-outside-toplevel

    res = sh.write_run(tmp_path / "out", confidential=True)
    sk, key = sh.make_key(tmp_path)
    _, wrong = sh.make_key(tmp_path, "wrong.key")
    sh.seal_streams(res, None, [sf.public_key_of(sk)])
    case = _plan(tmp_path, sh.planning(), name="case.json")
    return res, case, key, wrong


def test_post_check_output_sealed_with_key(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.delenv("GTOPT_DECRYPT_KEY_FILE", raising=False)
    res, case, key, _ = _sealed_run(tmp_path)
    out = post_check_output(res, case, decrypt_key_file=str(key))
    assert out.summary["negative_duals"]["status"] == "WARN"
    assert out.summary["summary_json"].endswith("check_output_summary.json.gtseal")
    assert not (res / "check_output_summary.json").exists()
    assert "SKIPPED" not in capsys.readouterr().out
    assert str(key) not in json.dumps(out.summary)


def test_post_check_output_sealed_without_key(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.delenv("GTOPT_DECRYPT_KEY_FILE", raising=False)
    res, case, _, _ = _sealed_run(tmp_path)
    out = post_check_output(res, case)
    printed = capsys.readouterr().out
    assert "SKIPPED" in printed
    assert "Bus/balance_dual sealed, no --decrypt-key-file" in printed
    assert out.summary["negative_duals"]["status"] == "N/A"
    data = json.loads((res / "check_output_summary.json").read_text())
    assert data["sealed_outputs"]["skipped"]


def test_post_check_output_wrong_key_falls_back(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, caplog: pytest.LogCaptureFixture
) -> None:
    monkeypatch.delenv("GTOPT_DECRYPT_KEY_FILE", raising=False)
    res, case, _, wrong = _sealed_run(tmp_path)
    with caplog.at_level(logging.WARNING):
        out = post_check_output(res, case, decrypt_key_file=str(wrong))
    assert out.warnings[0].startswith("check_output: decrypt key not used:")
    assert "not a recipient" in caplog.text
    assert out.summary["negative_duals"]["status"] == "N/A"
    assert wrong.read_text() not in caplog.text


def test_post_check_output_encrypt_outputs_aggregates_only(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
    caplog: pytest.LogCaptureFixture,
) -> None:
    """encrypt_outputs + key: run_gtopt's output shows LMP averages and
    bus names, never a dual value or a per-bus LMP."""
    from gtopt_check_output.tests import sealed_helpers as sh  # pylint: disable=import-outside-toplevel

    monkeypatch.delenv("GTOPT_DECRYPT_KEY_FILE", raising=False)
    res, _, key = sh.encrypted_sentinel_run(tmp_path)
    case = _plan(tmp_path, sh.planning(), name="case.json")
    with caplog.at_level(logging.DEBUG):
        out = post_check_output(res, case, decrypt_key_file=str(key))
    lines = "\n".join(_checks.final_summary_lines([out]))
    printed = capsys.readouterr().out
    text = printed + lines + caplog.text + json.dumps(out.warnings)
    assert not sh.value_leaks(text), sh.value_leaks(text)
    system, neg = sh.expected_means()
    assert f"mean LMP over negative bus-hours {neg:.4g} $/MWh" in lines
    assert f"system mean LMP {system:.4g} $/MWh" in printed
    assert out.summary["summary_json"].endswith(".gtseal")
