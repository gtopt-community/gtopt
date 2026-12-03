# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end: a real sealed install of the gtopt Python tools.

Installs ``scripts/`` with the real installer (``uv``, the committed hash
lock, checked-hash ``.pyc``, isolated launchers) into a temporary prefix,
then

* converts a small PLP case with the sealed ``plp2gtopt``;
* solves IEEE 9-bus (and, opt-in, IEEE 118-bus) with the sealed
  ``run_gtopt`` driving the pinned gtopt binary (``GTOPT_BIN``; the
  static sealed build in the sealed ctest leg);
* tampers a ``.py`` and a ``.pyc`` of the tree and checks the launchers
  refuse to run (exit 3).

Opt-in (marker ``wheel``; downloads the locked wheels unless
``GTOPT_SEALED_WHEELHOUSE`` names an offline wheel directory)::

    GTOPT_SEALED_E2E=1 GTOPT_BIN=<build>/standalone/gtopt \\
    GTOPT_SEALED_E2E_PYTHON=python3.12 \\
      pytest -m wheel -p no:xdist gtopt_sealed/tests/test_e2e_sealed.py

``GTOPT_SEALED_E2E_LARGE=1`` adds the IEEE 118-bus run (the slow ctest
leg ``sealed_python_e2e_ieee118`` sets it).
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
from pathlib import Path

import pytest

from gtopt_sealed import _install
from gtopt_sealed import _manifest as m

pytestmark = pytest.mark.wheel

SCRIPTS = Path(__file__).resolve().parents[2]
REPO = SCRIPTS.parent
EXIT_REFUSED = 3


def _need(var: str) -> str:
    value = os.environ.get(var, "")
    if not value:
        pytest.skip(f"set {var} to run the sealed-install end-to-end test")
    return value


@pytest.fixture(scope="module")
def sealed(tmp_path_factory: pytest.TempPathFactory) -> Path:
    """One real sealed install for the module."""
    _need("GTOPT_SEALED_E2E")
    if shutil.which("uv") is None:
        pytest.skip("uv is not installed")
    gtopt_bin = Path(_need("GTOPT_BIN")).resolve()
    python = os.environ.get("GTOPT_SEALED_E2E_PYTHON", "python3")
    python_path = shutil.which(python) or python
    prefix = tmp_path_factory.mktemp("sealed-e2e") / "gtopt-python"
    args = [
        "--prefix",
        str(prefix),
        "--python",
        python_path,
        "--source",
        str(SCRIPTS),
        "--gtopt-bin",
        str(gtopt_bin),
    ]
    wheelhouse = os.environ.get("GTOPT_SEALED_WHEELHOUSE", "")
    if wheelhouse:
        args += ["--wheelhouse", wheelhouse]
    assert _install.main(args) == 0
    return prefix


def _env() -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith(("LD_", "PYTHON"))}
    env.pop("GTOPT_BIN", None)  # the launcher pins it
    return env


def _run(prefix: Path, tool: str, *args: str, cwd: Path | None = None):
    return subprocess.run(
        [str(prefix / "bin" / tool), *args],
        capture_output=True,
        text=True,
        env=_env(),
        cwd=cwd,
        check=False,
    )


def test_install_verifies(sealed: Path) -> None:
    r = _run(sealed, "gtopt-verify-install", "--json")
    rep = json.loads(r.stdout)
    assert r.returncode == 0 and rep["ok"], rep["problems"][:10]
    assert rep["checked"] > 1000
    assert not (sealed / "lib" / "bin").exists()
    assert (sealed / "bin" / "plp2gtopt").is_file()
    assert (sealed / "bin" / "run_gtopt").is_file()


def test_plp2gtopt_converts(sealed: Path, tmp_path: Path) -> None:
    out = tmp_path / "case"
    r = _run(
        sealed,
        "plp2gtopt",
        "-i",
        str(SCRIPTS / "cases" / "plp_min_1bus"),
        "-o",
        str(out),
    )
    assert r.returncode == 0, r.stdout[-2000:] + r.stderr[-2000:]
    assert list(out.rglob("*.json"))


def _solve(sealed: Path, case: str, tmp_path: Path) -> dict[str, str]:
    work = tmp_path / case
    shutil.copytree(
        REPO / "cases" / case, work, ignore=shutil.ignore_patterns("output*")
    )
    # --verify-binary needs an installed gtopt (a build tree has no
    # install manifest).
    gtopt_bin = Path(os.environ["GTOPT_BIN"]).resolve()
    installed = (
        gtopt_bin.parent.parent / "share/gtopt/install-manifest.json"
    ).is_file()
    verify = ["--verify-binary"] if installed else []
    r = _run(sealed, "run_gtopt", "--no-tui", *verify, str(work))
    assert r.returncode == 0, r.stdout[-3000:] + r.stderr[-3000:]
    sol = next(work.rglob("solution.csv"))
    lines = sol.read_text(encoding="utf-8").splitlines()
    rows = [ln.split(",") for ln in lines]
    header, values = rows[0], rows[1]
    return dict(zip(header, values, strict=False))


def test_run_gtopt_ieee_9b(sealed: Path, tmp_path: Path) -> None:
    sol = _solve(sealed, "ieee_9b", tmp_path)
    golden = REPO / "cases" / "ieee_9b" / "output" / "solution.csv"
    ref = golden.read_text(encoding="utf-8").splitlines()
    ref_row = dict(zip(ref[0].split(","), ref[1].split(","), strict=False))
    assert float(sol["obj_value"]) == pytest.approx(
        float(ref_row["obj_value"]), rel=1e-6
    )


def test_run_gtopt_ieee_118b(sealed: Path, tmp_path: Path) -> None:
    _need("GTOPT_SEALED_E2E_LARGE")
    sol = _solve(sealed, "ieee_118b", tmp_path)
    assert float(sol["obj_value"]) > 0


def test_tampered_py_and_pyc_refused(sealed: Path, tmp_path: Path) -> None:
    """Last: modifies the module-scoped install."""
    target = sealed / "lib" / "plp2gtopt" / "__init__.py"
    original = target.read_bytes()
    os.chmod(target, 0o644)
    target.write_bytes(original + b"\nprint('tampered')\n")
    r = _run(sealed, "plp2gtopt", "--help")
    assert r.returncode == EXIT_REFUSED
    assert "plp2gtopt/__init__.py: modified" in r.stderr
    target.write_bytes(original)
    assert _run(sealed, "plp2gtopt", "--help").returncode == 0
    pyc = next((sealed / "lib" / "plp2gtopt" / "__pycache__").glob("__init__.*.pyc"))
    data = pyc.read_bytes()
    pyc.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    r = _run(sealed, "run_gtopt", "--help")
    assert r.returncode == EXIT_REFUSED
    assert ".pyc: modified" in r.stderr
    pyc.write_bytes(data)
    # An added .pth file never runs (-S) and is refused as unlisted.
    pth = sealed / "lib" / "evil.pth"
    pth.write_text(
        f"import os; open({str(tmp_path / 'ran')!r}, 'w')\n", encoding="utf-8"
    )
    os.chmod(pth, 0o644)
    r = _run(sealed, "plp2gtopt", "--help")
    assert r.returncode == EXIT_REFUSED and "evil.pth" in r.stderr
    assert not (tmp_path / "ran").exists()
    pth.unlink()
    rep = m.verify_tree(sealed)
    assert rep.ok, rep.problems[:5]
