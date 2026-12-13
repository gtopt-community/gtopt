# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/bench_validators.py (log parsing, synthetic cases)."""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

import pytest

_SPEC = importlib.util.spec_from_file_location(
    "bench_validators", Path(__file__).with_name("bench_validators.py")
)
assert _SPEC is not None and _SPEC.loader is not None
bv = importlib.util.module_from_spec(_SPEC)
sys.modules["bench_validators"] = bv
_SPEC.loader.exec_module(bv)

LOG = """\
[2026-12-06 19:11:43.284] [info]   Parse all input files time 6.773s
[2026-12-06 19:11:43.399] [info] Validation pass: 48 check families, \
8 thread(s), 114.0 ms (slowest: model_sanity (132.9 ms))
[2026-12-06 19:11:43.399] [info] Planning validation passed
[2026-12-06 19:11:44.258] [info] Bound check (strict): 0 inversion(s), \
0 warning category(ies), 3 input table(s) read, 0.86 s (8 thread(s))
"""


def test_parse_log_reads_both_timings():
    s = bv.parse_log(LOG)
    assert s.validate_ms == pytest.approx(114.0)
    assert s.threads == 8
    assert s.bound_ms == pytest.approx(860.0)


def test_parse_log_old_bound_line_without_threads():
    s = bv.parse_log(
        "[x] [info] Bound check (strict): 1 inversion(s), 0 warning "
        "category(ies), 0 input table(s) read, 1.25 s\n"
    )
    assert s.validate_ms is None
    assert s.threads is None
    assert s.bound_ms == pytest.approx(1250.0)


def test_parse_log_empty():
    s = bv.parse_log("")
    assert (s.validate_ms, s.bound_ms, s.threads) == (None, None, None)


def test_synthetic_case_sizes():
    d = bv.synthetic_case(50, num_stages=2)
    system = d["system"]
    assert len(system["generator_array"]) == 50
    assert len(system["demand_array"]) == 25
    assert len(system["line_array"]) == 25
    assert len(system["bus_array"]) == 10
    assert len(d["simulation"]["block_array"]) == 48
    assert len(d["simulation"]["stage_array"]) == 2
    gen = system["generator_array"][0]
    assert len(gen["pmax"]) == 2 and len(gen["pmax"][0]) == 24


def test_median_and_fmt():
    assert bv.median([None, 3.0, 1.0, 2.0]) == pytest.approx(2.0)
    assert bv.median([None]) is None
    assert bv.fmt(None) == "-"
    assert bv.fmt(1.234) == "1.2"


def test_main_requires_a_case(tmp_path):
    with pytest.raises(SystemExit):
        bv.main(["--gtopt", str(tmp_path / "gtopt")])
