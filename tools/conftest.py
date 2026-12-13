# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""pytest configuration for the ``tools/`` test suite.

Caps xdist ``-n auto`` to a single worker when the ambient default solver is a
GPU first-order backend (cuOpt).  The GPU-solving tests here (``ucjl2gtopt``)
spawn ``gtopt`` subprocesses that solve on the one GPU; under many parallel
xdist workers they oversubscribe it, starving the pinned CPLEX-MIP subprocesses
into suboptimal incumbents and loosening cuOpt's own PDLP convergence — flaky
failures that vanish when the suite runs serially (verified: ``-n 1`` and
``-p no:xdist`` are green under cuOpt).  Exact CPU solvers keep full ``-n auto``
parallelism, so normal CI is unaffected.
"""

from __future__ import annotations

import importlib.util
import os
import sys
from pathlib import Path

import pytest

# Import the scripts packages from THIS checkout, never a stale installed
# copy (e.g. ~/.local/lib/python3.x/site-packages/gtopt_shared).
_SCRIPTS = Path(__file__).resolve().parent.parent / "scripts"
if str(_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(_SCRIPTS))
# ...and the same for the Python subprocesses the tool tests start.
os.environ["PYTHONPATH"] = os.pathsep.join(
    p for p in (str(_SCRIPTS), os.environ.get("PYTHONPATH", "")) if p
)


def _hermetic_problems() -> None:
    """Stop when a gtopt package or distribution is foreign (#798).

    Same guard as scripts/conftest.py, loaded by path from this checkout.
    """
    path = _SCRIPTS / "gtopt_shared" / "testing" / "hermetic.py"
    if not path.is_file():  # bare checkout without the scripts packages
        return
    spec = importlib.util.spec_from_file_location("_gtopt_test_hermetic", path)
    if spec is None or spec.loader is None:
        raise ImportError(f"cannot load the hermetic-test guard {path}")
    guard = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(guard)
    problems = guard.problems(_SCRIPTS)
    if not problems:
        return
    if not guard.allowed():
        pytest.exit(guard.report(_SCRIPTS, problems), returncode=4)
    print(
        f"WARNING: {guard.ALLOW_ENV} is set; running anyway.\n"
        + guard.report(_SCRIPTS, problems),
        file=sys.stderr,
    )


_hermetic_problems()

try:  # absent only in a bare checkout without scripts/
    from gtopt_shared.testing.built_gtopt import install_built_gtopt
except ImportError:  # bare checkout without the scripts packages
    install_built_gtopt = None

# Kept in sync with tools/test_ucjl2gtopt.py::_FIRST_ORDER_SOLVERS and
# tools/validate_sddp_output.py::FIRST_ORDER_SOLVERS.
_FIRST_ORDER_SOLVERS = frozenset({"cuopt"})


def pytest_xdist_auto_num_workers(config) -> int | None:  # pylint: disable=unused-argument
    """xdist hook: resolve ``-n auto`` to 1 worker under a first-order solver."""
    if os.environ.get("GTOPT_SOLVER", "") in _FIRST_ORDER_SOLVERS:
        return 1
    return None


def pytest_configure(config) -> None:
    """Register the ``slow`` marker used by the long MIP cross-checks."""
    config.addinivalue_line(
        "markers",
        "slow: long-running solve (minutes); skipped unless GTOPT_RUN_SLOW=1 "
        "or selected with -m slow",
    )


def pytest_collection_modifyitems(config, items) -> None:
    """Skip ``slow`` tests by default instead of time-limiting their solves.

    Opt in with ``GTOPT_RUN_SLOW=1`` (nightly) or an explicit ``-m`` that
    names ``slow``.
    """
    if os.environ.get("GTOPT_RUN_SLOW", "") not in ("", "0"):
        return
    if "slow" in (config.getoption("markexpr", "") or ""):
        return
    skip_slow = pytest.mark.skip(
        reason="slow solve: set GTOPT_RUN_SLOW=1 or pass -m slow to run it"
    )
    for item in items:
        if "slow" in item.keywords:
            item.add_marker(skip_slow)


# ucjl2gtopt / sienna comparisons must run the compiled gtopt (GTOPT_BIN or
# the in-tree build), never an installed one.
if install_built_gtopt is not None:
    install_built_gtopt()
