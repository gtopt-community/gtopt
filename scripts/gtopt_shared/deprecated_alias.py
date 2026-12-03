# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Deprecated package-name aliases for renamed converters.

A renamed converter keeps its old import name as a tiny shim package
whose ``__init__`` calls :func:`alias_package`.  The shim then *is* the
new package: ``import old`` and ``from old.sub import x`` return the very
same module objects as ``new`` / ``new.sub`` (no second copy, so
monkeypatching either name affects both), and a :class:`DeprecationWarning`
names the replacement.

The console-script side of a rename is a ``legacy_main`` next to the new
``main`` (see ``sienna2gtopt.__main__.legacy_main``).
"""

from __future__ import annotations

import importlib
import pkgutil
import sys
import warnings
from types import ModuleType


def alias_package(old: str, new: str, *, stacklevel: int = 3) -> ModuleType:
    """Make import name *old* an alias of package *new*.

    Imports *new* and every direct submodule of it (``tests`` and
    ``__main__`` excluded: ``python -m old`` still finds ``__main__``
    through the shared ``__path__``) and registers each one under the
    *old* prefix in :data:`sys.modules`.  Returns the *new* package.
    """
    warnings.warn(
        f"{old} is deprecated and will be removed in a future release; "
        f"import {new} instead.",
        DeprecationWarning,
        stacklevel=stacklevel,
    )
    package = importlib.import_module(new)
    for info in pkgutil.iter_modules(package.__path__):
        if info.name in ("tests", "__main__"):
            continue
        sys.modules[f"{old}.{info.name}"] = importlib.import_module(
            f"{new}.{info.name}"
        )
    sys.modules[old] = package
    return package
