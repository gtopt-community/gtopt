# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures: a workspace root, a fake gtopt binary, tool factories."""

from __future__ import annotations

import os
import shutil
import stat
import sys
from collections.abc import Callable
from pathlib import Path
from typing import Any

import pytest

from gtopt_mcp._policy import Policy
from gtopt_mcp._tools import GtoptTools

REPO = Path(__file__).resolve().parents[3]
CASES = REPO / "cases"

#: A stand-in for gtopt: --version, --solvers, --lp-only (writes a log
#: with the lines in $FAKE_GTOPT_LOG) and a "solve" that writes
#: solution.csv into output_directory.  $FAKE_GTOPT_RC sets the exit
#: code, $FAKE_GTOPT_SLEEP delays the solve.
_FAKE = r"""#!{python}
import os, sys, time
from pathlib import Path
args = sys.argv[1:]
sets = dict(a.split("=", 1) for a in args if "=" in a)
rc = int(os.environ.get("FAKE_GTOPT_RC", "0"))
if "--version" in args:
    print("gtopt 9.9.9 (fake)")
    sys.exit(0)
if "--solvers" in args:
    print("Available LP solvers:")
    print("  highs")
    print("  clp")
    sys.exit(0)
if "--json-schema" in args:
    sys.exit(1)
if "--lp-only" in args:
    log = Path(sets["log_directory"]) / "gtopt_1.log"
    if args[args.index("--sandbox-root") + 1] != sets["output_directory"]:
        sys.exit(7)
    if "--sandbox-read-root" not in args:
        sys.exit(8)
    log.write_text(os.environ.get("FAKE_GTOPT_LOG", "").replace("|", "\n"))
    if rc:
        print("[2026-01-01 00:00:00] [error] fake engine failure")
    sys.exit(rc)
out = Path(sets.get("output_directory", "output"))
out.mkdir(parents=True, exist_ok=True)
print("[info] fake gtopt solving " + args[0], flush=True)
time.sleep(float(os.environ.get("FAKE_GTOPT_SLEEP", "0")))
(out / "solution.csv").write_text(
    "scene,phase,status,status_name,obj_value,scale_objective\n"
    "0,0,0,optimal,123.5,1\n"
)
for i in range(3):
    print(f"line {{i}}", flush=True)
if rc:
    print("[2026-01-01 00:00:00] [error] fake solve failure", flush=True)
sys.exit(rc)
"""


@pytest.fixture(name="fake_gtopt")
def fixture_fake_gtopt(tmp_path_factory: pytest.TempPathFactory) -> str:
    """Path of an executable fake gtopt."""
    path = tmp_path_factory.mktemp("fakebin") / "gtopt"
    path.write_text(_FAKE.format(python=sys.executable), encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return str(path)


@pytest.fixture(name="ws")
def fixture_ws(tmp_path: Path) -> Path:
    """An empty workspace root."""
    root = tmp_path / "ws"
    root.mkdir()
    return root


ToolsFactory = Callable[..., GtoptTools]


@pytest.fixture(name="make_tools")
def fixture_make_tools(ws: Path, fake_gtopt: str) -> ToolsFactory:
    """Build tools over *ws* (+ the bundled cases as examples)."""

    def make(
        *,
        roots: list[Path] | None = None,
        examples: list[Path] | None = None,
        gtopt_bin: str | None = "fake",
        docs_dir: Path | None = None,
        **options: Any,
    ) -> GtoptTools:
        policy = Policy.create(
            roots or [ws],
            [CASES] if examples is None else examples,
            **options,
        )
        binary = fake_gtopt if gtopt_bin == "fake" else gtopt_bin
        return GtoptTools(policy, gtopt_bin=binary, docs_dir=docs_dir)

    return make


def copy_case(name: str, dest: Path) -> Path:
    """Copy ``cases/<name>`` into *dest* (a new directory)."""
    shutil.copytree(CASES / name, dest)
    return dest


@pytest.fixture(name="no_gtopt")
def fixture_no_gtopt(monkeypatch: pytest.MonkeyPatch) -> None:
    """Make the binary lookup find nothing."""
    monkeypatch.delenv("GTOPT_BIN", raising=False)
    monkeypatch.setattr(
        "gtopt_shared.gtopt_binary.find_gtopt_binary", lambda: None, raising=True
    )
    monkeypatch.setenv("PATH", os.defpath)
