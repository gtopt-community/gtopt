# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/bench_cuopt_pluggable.py (log parsing and CLI runner)."""

from __future__ import annotations

import gzip
import importlib.util
import sys
from pathlib import Path

import pytest

_SPEC = importlib.util.spec_from_file_location(
    "bench_cuopt_pluggable", Path(__file__).with_name("bench_cuopt_pluggable.py")
)
assert _SPEC is not None and _SPEC.loader is not None
bp = importlib.util.module_from_spec(_SPEC)
sys.modules["bench_cuopt_pluggable"] = bp
_SPEC.loader.exec_module(bp)

NATIVE_LOG = """\
[info] PDLP finished
[info] PDLP solve time: 1.2345s
[info] Status: Optimal   Objective: 1.70000000e+01  Iterations: 42  Time: 1.235s
[info] PDLP crossover backends: lu=gtlu crossover=native
[info] Crossover summary: crossover_backend=native lu_backend=gtlu status=0 \
obj=+1.70000000e+01 primal_viol=1.000e-12 dual_viol=2.000e-11 \
dual_pushes=5 primal_pushes=3 lu_factors=4 lu_updates=8 lu_nnz=1234 \
lu_factor_s=0.0100 lu_ftran_s=0.0200 lu_btran_s=0.0300 lu_update_s=0.0050 \
lu_growth=0.750 stage_s[basis=0.0010 factor=0.0100 dual_push=0.0500 \
primal_push=0.0200 cleanup=0.0150] crossover_s=0.0960
"""

HIGHS_LOG = """\
[info] PDLP solve time: 0.9000s
[info] PDLP crossover backends: lu=native crossover=highs
[info] Crossover summary: crossover_backend=highs status=0 \
obj=+1.70000000e+01 highs_obj=+1.70000000e+01 \
primal_viol=1.000e-12 dual_viol=2.000e-11 \
highs_primal_viol=1.000e-12 highs_dual_viol=2.000e-11 \
pushes=7 iters=9 crossover_s=0.0420
"""


def test_parse_native_gtlu_summary():
    r = bp.parse_cuopt_log("case_a", "gtlu", 0, NATIVE_LOG)
    assert r.lu_backend == "gtlu"
    assert r.effective_crossover == "native"
    assert r.pdlp_s == pytest.approx(1.2345)
    assert r.crossover_s == pytest.approx(0.096)
    assert r.objective == pytest.approx(17.0)
    assert r.primal_viol == pytest.approx(1e-12)
    assert r.dual_viol == pytest.approx(2e-11)
    assert r.pushes == 8
    assert (r.lu_factors, r.lu_updates, r.lu_nnz) == (4, 8, 1234)
    assert r.lu_factor_s == pytest.approx(0.01)
    assert r.lu_ftran_s == pytest.approx(0.02)
    assert r.lu_btran_s == pytest.approx(0.03)
    assert r.lu_update_s == pytest.approx(0.005)
    assert r.lu_growth == pytest.approx(0.75)
    assert r.stage_basis_s == pytest.approx(0.001)
    assert r.stage_dual_push_s == pytest.approx(0.05)
    assert r.stage_primal_push_s == pytest.approx(0.02)
    assert r.stage_cleanup_s == pytest.approx(0.015)


def test_parse_highs_summary():
    r = bp.parse_cuopt_log("case_a", "highs", 1, HIGHS_LOG)
    assert r.lu_backend == "native"
    assert r.effective_crossover == "highs"
    assert r.pdlp_s == pytest.approx(0.9)
    assert r.crossover_s == pytest.approx(0.042)
    assert r.pushes == 7
    assert r.objective == pytest.approx(17.0)
    assert r.lu_factor_s is None


def test_parse_fallback_to_native_keeps_fallback_label():
    text = (
        "PDLP crossover backends: lu=native crossover=highs\n"
        "WARNING: Crossover backend 'highs' unavailable "
        "(libhighs.so: highs_xover_* symbols not exported); using native\n" + NATIVE_LOG
    )
    r = bp.parse_cuopt_log("case_a", "highs", 0, text)
    assert r.crossover_backend == "highs"
    assert r.effective_crossover == "native (fallback)"


def test_parse_off_summary():
    text = (
        "PDLP solve time: 0.5000s\n"
        "Crossover summary: crossover_backend=off (diagnostic interior point) "
        "status=1 obj=+1.23400000e+00 primal_viol=1.0e-09 dual_viol=2.0e-08\n"
    )
    r = bp.parse_cuopt_log("case_a", "off", 0, text)
    assert r.effective_crossover == "off"
    assert r.pdlp_s == pytest.approx(0.5)
    assert r.crossover_s is None
    assert r.objective == pytest.approx(1.234)


def test_parse_empty_log():
    r = bp.parse_cuopt_log("case_a", "native", 0, "")
    assert r.pdlp_s is None
    assert r.crossover_s is None
    assert r.objective is None


def test_materialize_mps_decompresses_gz(tmp_path: Path):
    raw = b"NAME TINY\nENDATA\n"
    gz_path = tmp_path / "tiny.mps.gz"
    with gzip.open(gz_path, "wb") as fh:
        fh.write(raw)
    out = bp.materialize_mps(gz_path, tmp_path / "out")
    assert out.name == "tiny.mps"
    assert out.read_bytes() == raw


def test_run_cli_with_fake_cuopt_cli(tmp_path: Path):
    fake_cli = tmp_path / "fake_cuopt_cli"
    fake_cli.write_text(
        "#!/bin/sh\n"
        'while [ "$#" -gt 0 ]; do\n'
        '  if [ "$1" = "--log-file" ]; then\n'
        '    shift; log="$1"\n'
        "  fi\n"
        "  shift\n"
        "done\n"
        f"cat > \"$log\" << 'EOF'\n{HIGHS_LOG}EOF\n"
    )
    fake_cli.chmod(0o755)
    mps = tmp_path / "tiny.mps"
    mps.write_text("NAME TINY\nENDATA\n")

    r = bp.run_cli(str(fake_cli), "tiny", mps, "highs", 0, tmp_path / "work", [])
    assert r.returncode == 0
    assert r.effective_crossover == "highs"
    assert r.pdlp_s == pytest.approx(0.9)
    assert r.crossover_s == pytest.approx(0.042)
    prm = (tmp_path / "work" / "tiny__highs__r0" / "params.prm").read_text()
    assert "simplex_factor_backend = native" in prm
    assert "crossover_backend = highs" in prm


def test_export_case_lp_with_fake_gtopt(tmp_path: Path):
    fake_gtopt = tmp_path / "fake_gtopt"
    fake_gtopt.write_text(
        "#!/bin/sh\n"
        "seen_lponly=0; seen_comp=0; out_lp=\n"
        'while [ "$#" -gt 0 ]; do\n'
        '  if [ "$1" = "--lp-only" ]; then seen_lponly=1; fi\n'
        '  if [ "$1" = "--lp-file" ]; then shift; out_lp="$1"; fi\n'
        '  if [ "$1" = "--set" ]; then\n'
        "    shift\n"
        '    case "$1" in lp_compression=none) seen_comp=1 ;; esac\n'
        "  fi\n"
        "  shift\n"
        "done\n"
        '[ "$seen_lponly" = 1 ] && [ "$seen_comp" = 1 ] && [ -n "$out_lp" ] || exit 2\n'
        'printf "minimize\\n obj: x1\\nend\\n" > "$out_lp"\n'
    )
    fake_gtopt.chmod(0o755)
    case_json = tmp_path / "case.json"
    case_json.write_text("{}")
    out = bp.export_case_lp(str(fake_gtopt), case_json, tmp_path / "dumps")
    assert out is not None
    assert out.name == "model.lp"
    assert "minimize" in out.read_text()
