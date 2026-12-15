# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_shared.checks: finding model, registry, report helpers, aliases."""

import json
import sys

import pytest

from gtopt_shared import checks
from gtopt_shared.checks import (
    CHEAP,
    COSTLY,
    CheckRegistry,
    CheckSpec,
    Finding,
    Severity,
    count_by_severity,
    finding_line,
    json_report_text,
    severity_rank,
    worst_by_check,
    write_json_report,
)


def _fn(tag):
    def run(ctx, **kwargs):
        return [(tag, ctx, tuple(sorted(kwargs.items())))]

    return run


def test_severity_and_rank():
    assert [s.value for s in Severity] == ["CRITICAL", "WARNING", "NOTE", "INFO"]
    assert severity_rank(Severity.CRITICAL) == 2
    assert severity_rank("warning") == 1
    assert severity_rank("NOTE") == severity_rank("INFO") == 0
    f = Finding("x", Severity.NOTE, "msg")
    assert f.action == ""


def test_counts_and_worst():
    items = [("a", "INFO"), ("b", "WARNING"), ("a", "CRITICAL"), ("b", "INFO")]
    counts = count_by_severity(items, ("CRITICAL", "WARNING", "INFO"), lambda f: f[1])
    assert counts == {"CRITICAL": 1, "WARNING": 1, "INFO": 2}
    assert list(counts) == ["CRITICAL", "WARNING", "INFO"]
    worst = worst_by_check(items, lambda f: f[0], lambda f: f[1])
    assert worst == {"a": "CRITICAL", "b": "WARNING"}
    assert list(worst) == ["a", "b"]


def test_registry_order_needs_and_cost():
    reg = CheckRegistry(
        [
            CheckSpec("one", _fn(1)),
            CheckSpec("two", _fn(2), needs=frozenset({"base_dir"})),
            CheckSpec("slow", _fn(3), cost=COSTLY),
        ]
    )
    assert len(reg) == 3
    assert reg.ids() == ["one", "two", "slow"]
    assert reg.find("two") is not None
    assert reg.find("nope") is None
    out = reg.run("ctx", base_dir="d", unused=5)
    assert out == [(1, "ctx", ()), (2, "ctx", (("base_dir", "d"),))]
    out = reg.run("ctx", run_costly=True)
    assert [o[0] for o in out] == [1, 2, 3]
    # explicit selection runs a costly check too, in registry order
    out = reg.run("ctx", {"slow", "one"})
    assert [o[0] for o in out] == [1, 3]
    assert [s.check_id for s in reg.selected()] == ["one", "two"]
    assert CHEAP == "cheap"


def test_registry_rejects_bad_specs():
    reg = CheckRegistry()
    reg.add(CheckSpec("a", _fn(0)))
    with pytest.raises(ValueError, match="duplicate"):
        reg.add(CheckSpec("a", _fn(0)))
    with pytest.raises(ValueError, match="empty"):
        reg.add(CheckSpec("", _fn(0)))
    with pytest.raises(ValueError, match="cost"):
        reg.add(CheckSpec("b", _fn(0), cost="free"))


def test_finding_line_and_json(tmp_path):
    assert finding_line("INFO", "m", use_color=False) == "  [INFO    ] m"
    colored = finding_line("CRITICAL", "m", use_color=True)
    assert colored == "  \033[91m[CRITICAL]\033[0m m"
    assert finding_line("ODD", "m", use_color=True) == "  [ODD     ]\033[0m m"
    data = {"ok": True, "counts": {"INFO": 1}}
    assert json_report_text(data) == json.dumps(data, indent=2) + "\n"
    path = tmp_path / "r.json"
    write_json_report(path, data)
    assert json.loads(path.read_text(encoding="utf-8")) == data


def test_tool_aliases_are_the_shared_modules():
    from gtopt_check_json import _colors, _terminal  # noqa: PLC0415

    assert _terminal is sys.modules["gtopt_shared.checks.terminal"]
    assert _colors is sys.modules["gtopt_shared.checks.colors"]
    from gtopt_check_json._checks_common import (  # noqa: PLC0415
        Finding as JsonFinding,
        Severity as JsonSeverity,
    )

    assert JsonFinding is checks.Finding
    assert JsonSeverity is checks.Severity


def test_check_json_registry_view():
    from gtopt_check_json._checks import _CHECK_REGISTRY, CHECKS  # noqa: PLC0415

    assert [c for c, _f, _a in _CHECK_REGISTRY] == CHECKS.ids()
    assert [c for c, _f, ai in _CHECK_REGISTRY if ai] == ["ai_system_analysis"]
    spec = CHECKS.find("engine_validate")
    assert spec is not None
    assert spec.needs == frozenset({"json_paths", "base_dir"})
