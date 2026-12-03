# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The published optima, recomputed from the MATPOWER data (needs network).

Downloads the pinned MATPOWER cases (BSD-3-Clause) once per session and
checks that the exact AC power flow of the published configurations
gives the published losses and minimum voltage: the data gtopt reads is
the data the papers used.  Skips when the files cannot be fetched.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from mpdist2gtopt.acflow import radial_power_flow
from mpdist2gtopt.cases import BENCHMARKS, Benchmark
from mpdist2gtopt.main import load_benchmark
from mpdist2gtopt.matpower import MpCase


@pytest.fixture(name="cache", scope="session")
def fixture_cache(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """Session cache of the downloaded MATPOWER files."""
    return tmp_path_factory.mktemp("matpower")


def _load(name: str, cache: Path) -> tuple[Benchmark, MpCase]:
    try:
        return load_benchmark(name, cache)
    except OSError as exc:  # URLError is an OSError
        pytest.skip(f"MATPOWER case not reachable: {exc}")


@pytest.mark.parametrize("name", sorted(BENCHMARKS))
def test_published_configuration_reproduces(name: str, cache: Path) -> None:
    bench, case = _load(name, cache)
    pub = bench.published
    base = radial_power_flow(case, case.tie_indices())
    opt = radial_power_flow(case, pub.opt_open)
    assert base.loss_kw == pytest.approx(pub.base_loss_kw, abs=0.05)
    assert opt.loss_kw == pytest.approx(pub.opt_loss_kw, abs=0.01)
    assert opt.vmin == pytest.approx(pub.opt_vmin, abs=1e-4)


def test_case_sizes(cache: Path) -> None:
    sizes = {}
    for name in sorted(BENCHMARKS):
        _, case = _load(name, cache)
        sizes[name] = (len(case.buses), len(case.branches), len(case.tie_indices()))
    assert sizes == {
        "case33bw": (33, 37, 5),
        "case69": (69, 73, 5),
        "case136ma": (136, 156, 21),
    }
