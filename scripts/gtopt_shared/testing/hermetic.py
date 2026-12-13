# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hermetic tests: gtopt's packages must come from the checkout under test.

A stale ``gtopt_scripts`` in ``~/.local/lib/python3.X/site-packages``
once shadowed the checkout's ``gtopt_shared`` and broke tests that run
the tools in a subprocess. The test sessions
(``scripts/conftest.py``, ``tools/conftest.py``) call :func:`problems`
before they import any gtopt package and stop with the offending paths:

* every top-level package of ``scripts/`` must resolve inside the
  checkout (``importlib.util.find_spec``: nothing is imported);
* no gtopt distribution (``gtopt-scripts``, ``gtopt-guiservice``, ...)
  may be installed on ``sys.path`` unless it is an editable install of
  this same checkout (CI and ``uv pip install -e ./scripts``), or is the
  in-tree build metadata of this checkout (the git-ignored
  ``scripts/gtopt_scripts.egg-info`` that an editable install leaves
  next to the sources).

``GTOPT_TEST_ALLOW_EXTERNAL=1`` turns the stop into a warning.

Standard library only: the conftests load this file by path, so a stale
installed ``gtopt_shared`` cannot replace the guard itself.
"""

from __future__ import annotations

import importlib.metadata
import importlib.util
import json
import os
import sys
from collections.abc import Iterable, Mapping
from pathlib import Path
from urllib.parse import unquote, urlparse

ALLOW_ENV = "GTOPT_TEST_ALLOW_EXTERNAL"


def allowed(environ: Mapping[str, str] | None = None) -> bool:
    """``GTOPT_TEST_ALLOW_EXTERNAL`` set to anything but ``""`` / ``0``."""
    env = os.environ if environ is None else environ
    return env.get(ALLOW_ENV, "") not in ("", "0")


def checkout_packages(scripts_dir: Path) -> list[str]:
    """Top-level packages of ``scripts/`` (dirs with ``__init__.py``)."""
    return sorted(
        p.name
        for p in scripts_dir.iterdir()
        if p.is_dir() and (p / "__init__.py").is_file() and p.name.isidentifier()
    )


def _inside(path: Path, root: Path) -> bool:
    try:
        return path.resolve().is_relative_to(root.resolve())
    except OSError:
        return False


def _spec_location(name: str) -> Path | None:
    module = sys.modules.get(name)
    if module is not None:
        where = getattr(module, "__file__", None)
        return Path(where) if where else None
    try:
        spec = importlib.util.find_spec(name)
    except (ImportError, ValueError):
        return None
    if spec is None:
        return None
    if spec.origin and spec.origin not in ("built-in", "frozen", "namespace"):
        return Path(spec.origin)
    locations = list(spec.submodule_search_locations or [])
    return Path(locations[0]) if locations else None


def foreign_packages(
    scripts_dir: Path, names: Iterable[str] | None = None
) -> list[tuple[str, Path]]:
    """``(package, location)`` of each gtopt package outside the checkout."""
    out: list[tuple[str, Path]] = []
    for name in checkout_packages(scripts_dir) if names is None else names:
        where = _spec_location(name)
        if where is not None and not _inside(where, scripts_dir):
            out.append((name, where))
    return out


def _is_gtopt_dist(name: str) -> bool:
    norm = name.lower().replace("_", "-")
    return norm == "gtopt" or norm.startswith("gtopt-")


def _editable_target(dist: importlib.metadata.Distribution) -> Path | None:
    try:
        text = dist.read_text("direct_url.json")
        data = json.loads(text) if text else {}
    except (OSError, ValueError):
        return None
    if not data.get("dir_info", {}).get("editable"):
        return None
    url = urlparse(str(data.get("url", "")))
    return Path(unquote(url.path)) if url.scheme == "file" else None


_SITE_DIRS = frozenset({"site-packages", "dist-packages"})


def _in_tree_metadata(where: Path, checkout: Path) -> bool:
    """Metadata of a build of this checkout, kept inside the checkout.

    ``where`` is the directory that holds the ``*.egg-info`` /
    ``*.dist-info`` (``Distribution.locate_file("")``).  A copy installed
    into a ``site-packages`` directory is never in-tree, even inside the
    checkout (e.g. a non-editable install into ``<checkout>/.venv``): it
    holds its own, possibly stale, copy of the code.
    """
    if not _inside(where, checkout):
        return False
    rel = where.resolve().relative_to(checkout.resolve())
    return not _SITE_DIRS.intersection(rel.parts)


def stray_distributions(
    scripts_dir: Path,
    dists: Iterable[importlib.metadata.Distribution] | None = None,
) -> list[tuple[str, Path]]:
    """``("name version", location)`` of each gtopt distribution on the path.

    An editable install whose target is this checkout (``scripts/`` or
    any directory inside the checkout root) is not stray, nor is build
    metadata located inside the checkout outside any ``site-packages``
    (``scripts/gtopt_scripts.egg-info``, which has no
    ``direct_url.json``).
    """
    checkout = scripts_dir.parent
    found = importlib.metadata.distributions() if dists is None else dists
    out: list[tuple[str, Path]] = []
    for dist in found:
        name = dist.metadata["Name"] or ""
        if not _is_gtopt_dist(name):
            continue
        target = _editable_target(dist)
        if target is not None and _inside(target, checkout):
            continue
        where = Path(str(dist.locate_file("")))
        if target is None and _in_tree_metadata(where, checkout):
            continue
        label = f"{name} {dist.version}"
        if target is not None:
            label += f" (editable: {target})"
        out.append((label, where))
    return out


def problems(scripts_dir: Path) -> list[str]:
    """Every reason the session is not hermetic (empty = hermetic)."""
    msgs = [
        f"package {name!r} resolves outside the checkout: {where}"
        for name, where in foreign_packages(scripts_dir)
    ]
    msgs += [
        f"gtopt distribution {label} is installed at {where}"
        for label, where in stray_distributions(scripts_dir)
    ]
    return msgs


def report(scripts_dir: Path, msgs: list[str]) -> str:
    """The message a test session stops (or warns) with."""
    lines = "\n".join(f"  - {m}" for m in msgs)
    return (
        f"gtopt tests are not hermetic: gtopt code from outside the checkout "
        f"{scripts_dir.parent} would be used.\n{lines}\n"
        "Remove the stray copy (e.g. `python3 -m pip uninstall --user "
        "gtopt-scripts`, or delete the dist-info / package directory), "
        f"or set {ALLOW_ENV}=1 to run anyway."
    )
