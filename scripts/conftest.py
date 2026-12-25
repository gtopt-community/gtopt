"""Top-level conftest for the gtopt scripts test tree.

Thread caps
-----------
Caps native thread pools in this process and (via inherited environment)
in every subprocess started by tests.  Pytest-xdist already runs ~20
worker processes in parallel; many tests then spawn another Python via
``subprocess.run([sys.executable, "-m", ...])`` which can in turn open
its own ThreadPoolExecutor / numpy BLAS pool sized to ``os.cpu_count()``.
On a 20-core box that compounds to 20 workers x 20 BLAS threads = 400
threads competing for 20 cores.

Forcing OMP/MKL to 1 keeps each Python interpreter single-threaded for
linear-algebra work; xdist still parallelises across tests, and
ThreadPoolExecutor instances we explicitly construct are unaffected.
``setdefault`` so a developer can still override via shell.

HOME sandbox
------------
Tests must write only under ``$TMPDIR`` / ``tmp_path``.  Several tools
keep per-user state under the home directory and some resolve it at
*import* time (``plexos2gtopt.PLEXOS_RUN_REGISTRY``,
``gtopt_config.DEFAULT_CONFIG_PATH``, the ``cen2gtopt`` cache roots,
``nrel2gtopt`` data cache, ...).  pytest imports this conftest
before any test module, so pointing ``HOME`` and ``XDG_*`` at a
throw-away per-process directory here makes every such constant, every
runtime ``Path.home()`` / ``expanduser`` lookup and every subprocess a
test spawns resolve inside ``$TMPDIR``.  Read-only download caches
(``gtopt/sienna``: test data fetched from upstream on first use) are
*copied* into the sandbox so offline reruns keep working without ever
writing to the real cache.

Guard: the xdist controller (or the single process without xdist)
snapshots the real ``~/.gtopt*``, ``~/.config/gtopt*`` and
``~/.cache/gtopt`` at session start and fails the run if anything there
changed at session end.  ``~/.cache/gtopt/runs`` is excluded: the C++
solver registers every live run there, including the user's own runs
that may happen concurrently.  Set ``GTOPT_TEST_HOME_GUARD=0`` to skip
the guard (e.g. while a converter is legitimately refreshing the real
cache on the same box).

xdist worker cap
----------------
``addopts`` carries ``-n auto``, which xdist resolves to one worker per
CPU: 40 workers on the 40-core nsv hosts, more than the suite can use
(its tests spawn gtopt / Python subprocesses of their own).
``pytest_xdist_auto_num_workers`` resolves ``-n auto`` to
``min(cpus, 16)`` (``gtopt_shared/testing/xdist_workers.py``).
``GTOPT_PYTEST_WORKERS=N`` sets the auto count explicitly (``all`` = one
per CPU, the old behaviour).  An explicit ``-n N`` (and ``-n logical``)
is never touched.

Source-tree guard
-----------------
The same controller also lists the LP / MPS model files (``*.lp``,
``*.lp.*``, ``*.mps``, ``*.mps.*``) directly in ``scripts/`` and in the
directory pytest was started from, and fails the run when a new one
appears: a gtopt run whose cwd is the checkout (``gtopt -l ERROR`` meant
as a log level is ``--lp-file ERROR``, which left ``scripts/ERROR.lp.zst``
behind) must run in ``tmp_path`` instead.  ``GTOPT_TEST_TREE_GUARD=0``
skips it.

Keep in sync with ``guiservice/tests/conftest.py``.
"""

from __future__ import annotations

import atexit
import importlib.util
import os
import shutil
import site
import sys
import tempfile
from collections.abc import Iterator
from pathlib import Path
from types import ModuleType

import pytest

_SCRIPTS_DIR = Path(__file__).resolve().parent


def _load_hermetic_guard() -> ModuleType:
    """``gtopt_shared/testing/hermetic.py`` of THIS checkout, by path.

    Loaded by path (not imported) so a stale installed ``gtopt_shared``
    can never replace the guard that looks for it.
    """
    path = _SCRIPTS_DIR / "gtopt_shared" / "testing" / "hermetic.py"
    spec = importlib.util.spec_from_file_location("_gtopt_test_hermetic", path)
    if spec is None or spec.loader is None:
        raise ImportError(f"cannot load the hermetic-test guard {path}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# Hermetic tests: every gtopt package must come from this
# checkout, checked BEFORE any gtopt package is imported; the Python
# subprocesses the tests start (python -m <tool>) import the checkout too.
_HERMETIC = _load_hermetic_guard()
os.environ["PYTHONPATH"] = os.pathsep.join(
    p for p in (str(_SCRIPTS_DIR), os.environ.get("PYTHONPATH", "")) if p
)
if _problems := _HERMETIC.problems(_SCRIPTS_DIR):
    if not _HERMETIC.allowed():
        pytest.exit(_HERMETIC.report(_SCRIPTS_DIR, _problems), returncode=4)
    print(
        f"WARNING: {_HERMETIC.ALLOW_ENV} is set; running anyway.\n"
        + _HERMETIC.report(_SCRIPTS_DIR, _problems),
        file=sys.stderr,
    )

# pylint: disable=wrong-import-position
from gtopt_shared.testing.built_gtopt import install_built_gtopt  # noqa: E402
from gtopt_shared.testing.xdist_workers import (  # noqa: E402
    WORKERS_ENV,
    WorkerCountError,
    auto_num_workers,
    cpu_count,
)

# pylint: enable=wrong-import-position

for _var in ("OMP_NUM_THREADS", "MKL_NUM_THREADS"):
    os.environ.setdefault(_var, "1")

_REAL_HOME_ENV = "GTOPT_TEST_REAL_HOME"
_GUARD_ENV = "GTOPT_TEST_HOME_GUARD"
_XDG_DIRS = {
    "XDG_CACHE_HOME": ".cache",
    "XDG_CONFIG_HOME": ".config",
    "XDG_DATA_HOME": ".local/share",
    "XDG_STATE_HOME": ".local/state",
}
# Download caches copied (never linked) into the sandbox at start-up.
_SEEDED_CACHES = ("gtopt/sienna",)


def _install_fake_home() -> tuple[Path, Path]:
    """Point HOME / XDG_* at a fresh temp dir; return (real, fake) homes."""
    # Inherited by xdist workers and nested runs: always the user's home.
    real = Path(os.environ.setdefault(_REAL_HOME_ENV, str(Path.home())))
    # Keep the real user site-packages importable in subprocesses
    # (``python -m <tool>``): its location is derived from HOME.
    os.environ.setdefault("PYTHONUSERBASE", site.getuserbase())
    real_cache = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache")
    fake = Path(tempfile.mkdtemp(prefix="gtopt-test-home-"))
    for seed in _SEEDED_CACHES:
        if (real_cache / seed).is_dir():
            shutil.copytree(real_cache / seed, fake / ".cache" / seed)
    os.environ["HOME"] = str(fake)
    for var, rel in _XDG_DIRS.items():
        os.environ[var] = str(fake / rel)
    atexit.register(shutil.rmtree, fake, ignore_errors=True)
    return real, fake


def _guarded_roots(home: Path) -> list[Path]:
    """Per-user gtopt state that tests must never touch.

    Not the install itself (``~/opt/gtopt``) or the shell rc files: a
    concurrent install from another host sharing this home may change
    them legitimately, and tests reach them only through the fake HOME.
    """
    return [
        *home.glob(".gtopt*"),
        *(home / ".config").glob("gtopt*"),
        home / ".cache" / "gtopt",
    ]


def _snapshot(home: Path) -> dict[str, tuple[int, int]]:
    """Map every guarded file to ``(mtime_ns, size)`` (dirs to ``(0, 0)``)."""
    # runs/: run history; src/: install.sh's source clone, refreshed by a
    # concurrent install on another host sharing this home (not a test).
    skip = {home / ".cache" / "gtopt" / d for d in ("runs", "src")}
    snap: dict[str, tuple[int, int]] = {}
    for root in _guarded_roots(home):
        if root.is_file():
            st = root.stat()
            snap[str(root)] = (st.st_mtime_ns, st.st_size)
            continue
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames[:] = [d for d in dirnames if Path(dirpath, d) not in skip]
            snap[dirpath] = (0, 0)
            for name in filenames:
                path = os.path.join(dirpath, name)
                try:
                    st = os.stat(path)
                except OSError:
                    continue
                snap[path] = (st.st_mtime_ns, st.st_size)
    return snap


_REAL_HOME, _FAKE_HOME = _install_fake_home()

# Solver tests run the gtopt compiled from this checkout (GTOPT_BIN or the
# in-tree build), never an installed gtopt (~/opt/gtopt/bin/gtopt, or the
# old ~/.local/bin/gtopt): see
# gtopt_shared/testing/built_gtopt.py.
install_built_gtopt()
_GUARD_STASH = pytest.StashKey[dict[str, tuple[int, int]]]()
_TREE_GUARD_ENV = "GTOPT_TEST_TREE_GUARD"
_TREE_GUARD_STASH = pytest.StashKey[tuple[list[Path], set[str]]]()
_MODEL_FILE_GLOBS = ("*.lp", "*.lp.*", "*.mps", "*.mps.*")


def _model_files(dirs: list[Path]) -> set[str]:
    """LP / MPS model files directly in ``dirs`` (not recursive)."""
    return {
        str(path)
        for directory in dirs
        for pattern in _MODEL_FILE_GLOBS
        for path in directory.glob(pattern)
        if path.is_file()
    }


def pytest_report_header(config: pytest.Config) -> list[str]:
    """The interpreter and the checkout the gtopt packages come from."""
    del config
    return [
        f"gtopt tests: python {sys.executable} ({sys.version.split()[0]}); "
        f"gtopt packages from {_SCRIPTS_DIR} (hermetic guard: "
        f"{_HERMETIC.ALLOW_ENV}=1 to bypass)"
    ]


@pytest.hookimpl(optionalhook=True)
def pytest_xdist_auto_num_workers(config: pytest.Config) -> int | None:
    """Resolve ``-n auto`` to a capped count (see the module docstring)."""
    if getattr(config.option, "numprocesses", None) == "logical":
        return None  # -n logical: xdist's own (psutil) count
    try:
        return auto_num_workers(os.environ.get(WORKERS_ENV), cpu_count())
    except WorkerCountError as exc:
        raise pytest.UsageError(str(exc)) from exc


def _guard_active(session: pytest.Session) -> bool:
    is_xdist_worker = hasattr(session.config, "workerinput")
    return not is_xdist_worker and os.environ.get(_GUARD_ENV, "1") != "0"


def pytest_sessionstart(session: pytest.Session) -> None:
    """Snapshot the real per-user gtopt state and the tree's model files."""
    if _guard_active(session):
        session.stash[_GUARD_STASH] = _snapshot(_REAL_HOME)
    is_xdist_worker = hasattr(session.config, "workerinput")
    if not is_xdist_worker and os.environ.get(_TREE_GUARD_ENV, "1") != "0":
        dirs = sorted({_SCRIPTS_DIR.resolve(), Path.cwd().resolve()})
        session.stash[_TREE_GUARD_STASH] = (dirs, _model_files(dirs))


def _fail_session(session: pytest.Session, lines: list[str]) -> None:
    """Print ``lines`` in red and mark the run failed."""
    reporter = session.config.pluginmanager.get_plugin("terminalreporter")
    if reporter is not None:
        reporter.write_line("")
        for line in lines:
            reporter.write_line(line, red=True)
    session.exitstatus = pytest.ExitCode.TESTS_FAILED


def _check_tree_guard(session: pytest.Session) -> None:
    """Fail the run if a test left a new LP / MPS file in the tree."""
    stashed = session.stash.get(_TREE_GUARD_STASH, None)
    if stashed is None:
        return
    dirs, before = stashed
    new = sorted(_model_files(dirs) - before)
    if new:
        _fail_session(
            session,
            [
                (
                    "source-tree guard: tests left model files in the checkout "
                    "(run gtopt with cwd=tmp_path; gtopt's -l is --lp-file, "
                    f"not a log level; set {_TREE_GUARD_ENV}=0 to skip):"
                ),
                *(f"  {p}" for p in new[:50]),
            ],
        )


def pytest_sessionfinish(session: pytest.Session, exitstatus: int) -> None:
    """Fail the run if any test wrote to the real per-user gtopt state."""
    del exitstatus
    _check_tree_guard(session)
    before = session.stash.get(_GUARD_STASH, None)
    if before is None:
        return
    after = _snapshot(_REAL_HOME)
    changed = sorted(
        p for p in before.keys() | after.keys() if before.get(p) != after.get(p)
    )
    if not changed:
        return
    _fail_session(
        session,
        [
            (
                f"HOME sandbox guard: tests modified the real home {_REAL_HOME} "
                f"(tests must write only under $TMPDIR / tmp_path; "
                f"set {_GUARD_ENV}=0 to skip):"
            ),
            *(f"  {p}" for p in changed[:50]),
        ],
    )


@pytest.fixture(autouse=True)
def _reset_compress_csv_mode() -> Iterator[None]:
    """A converter CLI sets the process-wide ``--compress-csv`` mode
    (:mod:`gtopt_shared.case_csv`); never let it leak into the next test."""
    yield
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared import case_csv

    case_csv.reset()


@pytest.fixture(name="fake_home")
def fixture_fake_home() -> Path:
    """The per-process sandbox directory that ``HOME`` points at."""
    return _FAKE_HOME


@pytest.fixture(name="real_home")
def fixture_real_home() -> Path:
    """The user's real home directory (read-only use in tests!)."""
    return _REAL_HOME


def _inside_checkout(path: Path) -> bool:
    """True when *path* or an ancestor looks like a gtopt checkout."""
    for parent in [path, *path.parents]:
        if (parent / "include" / "gtopt").is_dir() or (parent / ".git").exists():
            return True
    return False


@pytest.fixture(name="outside_checkout_dir")
def fixture_outside_checkout_dir() -> Iterator[Path]:
    """A fresh empty directory guaranteed NOT inside any source checkout.

    ``tmp_path`` follows ``$TMPDIR``, which may legitimately sit inside a
    checkout (CI builds in ``<checkout>/build``); tests that walk up the
    tree looking for repo markers need a start point that cannot find one.
    """
    candidates = [Path("/tmp"), Path("/var/tmp"), Path(tempfile.gettempdir())]
    for base in candidates:
        resolved = base.resolve()
        if resolved.is_dir() and not _inside_checkout(resolved):
            path = Path(tempfile.mkdtemp(prefix="gtopt-outside-", dir=resolved))
            try:
                yield path
            finally:
                shutil.rmtree(path, ignore_errors=True)
            return
    pytest.skip("no temp directory outside a source checkout")
