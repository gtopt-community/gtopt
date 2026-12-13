# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Discover the gtopt binary and the other gtopt commands.

Closed by default: a gtopt command is taken from the
install the running Python tool belongs to, never from a bare ``PATH``
search, so a stale or foreign ``gtopt`` / ``plp2gtopt`` earlier on
``PATH`` is never run by accident.

The gtopt binary, in order:

1. ``GTOPT_BIN`` (explicit, so always honoured);
2. the bin dir of this install (``<venv>/gtopt-bindir``, written by
   ``install.sh``: ``GTOPT_HOME/bin`` in the default layout, where the venv
   is ``GTOPT_HOME/share/gtopt/venv``);
3. the build tree of the checkout these packages come from
   (``<checkout>/build/standalone/gtopt``);
4. the scripts dir of the install these packages belong to (a venv's
   ``bin``; see :func:`interpreter_bin_dirs`);
5. ``PATH`` only with ``GTOPT_ALLOW_PATH_TOOLS=1``, which logs a warning.

The Python commands (``plp2gtopt``, ``gtopt_check_json``, ...): steps 2,
4 and 5.

The downloaded CI artifact (:func:`ci_bin_dir`) is not searched
implicitly: ``export GTOPT_BIN=$(python tools/get_gtopt_binary.py)``.
Neither is ``GTOPT_HOME`` (the install dir that ``install.sh``'s env
scripts export): it names the install for people and job scripts and is
never a search path, so it cannot point the tools at another tree.

Shared by :mod:`run_gtopt`, :mod:`gtopt_check_solvers` and every tool
that runs gtopt.
"""

from __future__ import annotations

import logging
import os
import shutil
import site
import sys
import sysconfig
from collections.abc import Mapping
from pathlib import Path

log = logging.getLogger(__name__)

#: Opt-in to the old ``PATH`` search (warns at every lookup that uses it).
ALLOW_PATH_ENV = "GTOPT_ALLOW_PATH_TOOLS"
#: File in the venv (``sys.prefix``) naming the bin dir of its install.
BINDIR_MARKER = "gtopt-bindir"


def ci_bin_dir(environ: Mapping[str, str] | None = None) -> Path:
    """Per-user directory for the downloaded CI ``gtopt`` artifact.

    ``$XDG_CACHE_HOME/gtopt/ci-bin`` (default ``~/.cache/gtopt/ci-bin``):
    never a shared, world-writable location such as ``/tmp``.  Not
    searched implicitly; point ``GTOPT_BIN`` at it.
    """
    env = os.environ if environ is None else environ
    base = env.get("XDG_CACHE_HOME") or str(Path.home() / ".cache")
    return Path(base) / "gtopt" / "ci-bin"


def _is_exe(path: Path) -> bool:
    return path.is_file() and os.access(path, os.X_OK)


def _repo_root() -> Path:
    # scripts/gtopt_shared/gtopt_binary.py -> the checkout root
    return Path(__file__).resolve().parent.parent.parent


def _standard_build_paths() -> list[Path]:
    """The build tree of the checkout these packages come from.

    Empty when the packages are installed (no checkout around them).
    """
    repo = _repo_root()
    if not (repo / "include" / "gtopt").is_dir():
        return []
    return [
        repo / "build" / "standalone" / "gtopt",
        repo / "build" / "test" / "_deps" / "gtopt-build" / "standalone" / "gtopt",
    ]


def path_lookup_allowed(environ: Mapping[str, str] | None = None) -> bool:
    """``GTOPT_ALLOW_PATH_TOOLS`` set to anything but ``""`` / ``0``."""
    env = os.environ if environ is None else environ
    return env.get(ALLOW_PATH_ENV, "") not in ("", "0")


def marker_bin_dir() -> Path | None:
    """The bin dir recorded in ``<sys.prefix>/gtopt-bindir``, if any."""
    try:
        text = (Path(sys.prefix) / BINDIR_MARKER).read_text(encoding="utf-8")
    except OSError:
        return None
    text = text.strip()
    return Path(text) if text else None


def interpreter_bin_dirs() -> list[Path]:
    """Scripts dirs of the install these packages belong to.

    In a venv: the dir of ``sys.executable`` (not resolved: a venv python
    is a symlink) and the venv's scripts dir.  Outside a venv: the
    interpreter's scripts dir only when these packages are installed in
    its site-packages, and the user scripts dir only when they are
    installed in the user site-packages.  A checkout used through
    ``PYTHONPATH`` with the system Python gets none: a ``gtopt`` in
    ``/usr/local/bin`` is not part of it.
    """
    here = Path(__file__).resolve()

    def _inside(path: str | None) -> bool:
        return bool(path) and here.is_relative_to(Path(str(path)).resolve())

    dirs: list[Path] = []
    if sys.prefix != sys.base_prefix:
        if sys.executable:
            dirs.append(Path(sys.executable).parent)
        dirs.append(Path(sysconfig.get_path("scripts")))
    elif _inside(sysconfig.get_path("purelib")) or _inside(
        sysconfig.get_path("platlib")
    ):
        dirs.append(Path(sysconfig.get_path("scripts")))
    if _inside(site.getusersitepackages()):
        dirs.append(Path(sysconfig.get_path("scripts", f"{os.name}_user")))
    out: list[Path] = []
    for d in dirs:
        if d not in out:
            out.append(d)
    return out


def _from_path(name: str) -> str | None:
    if not path_lookup_allowed():
        return None
    found = shutil.which(name)
    if found:
        log.warning(
            "%s is set: using %s found on PATH (outside this gtopt install)",
            ALLOW_PATH_ENV,
            found,
        )
    return found


def _first_exe(candidates: list[Path]) -> str | None:
    for candidate in candidates:
        if _is_exe(candidate):
            return str(candidate)
    return None


def find_gtopt_binary() -> str | None:
    """Locate the gtopt binary of this install (see the module doc)."""
    env_bin = os.environ.get("GTOPT_BIN")
    if env_bin and Path(env_bin).is_file():
        return env_bin
    marker = marker_bin_dir()
    candidates = [marker / "gtopt"] if marker is not None else []
    candidates += _standard_build_paths()
    candidates += [d / "gtopt" for d in interpreter_bin_dirs()]
    return _first_exe(candidates) or _from_path("gtopt")


def find_gtopt_tool(name: str) -> str | None:
    """Locate the gtopt command ``name`` of this install (module doc)."""
    marker = marker_bin_dir()
    dirs = ([marker] if marker is not None else []) + interpreter_bin_dirs()
    return _first_exe([d / name for d in dirs]) or _from_path(name)


def not_found_hint(name: str = "gtopt") -> str:
    """One-line hint for a command that is not in this install."""
    if name == "gtopt":
        return (
            "set GTOPT_BIN=/path/to/gtopt (a gtopt on PATH is not used "
            f"unless {ALLOW_PATH_ENV}=1)"
        )
    return (
        f"{name} not found in this gtopt install (a {name} on PATH is not "
        f"used unless {ALLOW_PATH_ENV}=1)"
    )


def resolve_gtopt_arg(value: str | os.PathLike[str] | None) -> str | None:
    """Resolve a ``--gtopt`` style option.

    An explicit path is used as given.  ``None``, ``""`` or the bare name
    ``gtopt`` (the old default, which meant "search PATH") resolve
    through :func:`find_gtopt_binary`.
    """
    text = "" if value is None else os.fspath(value)
    if text and text != "gtopt":
        return text
    return find_gtopt_binary()


def require_gtopt_binary(value: str | os.PathLike[str] | None = None) -> str:
    """:func:`resolve_gtopt_arg`, or exit 2 with :func:`not_found_hint`."""
    found = resolve_gtopt_arg(value)
    if not found:
        raise SystemExit(
            "error: gtopt binary not found: pass --gtopt or " + not_found_hint()
        )
    return found


def find_plp2gtopt() -> str | None:
    """Locate the plp2gtopt command of this install."""
    return find_gtopt_tool("plp2gtopt")


def find_plexos2gtopt() -> str | None:
    """Locate the plexos2gtopt command of this install."""
    return find_gtopt_tool("plexos2gtopt")
