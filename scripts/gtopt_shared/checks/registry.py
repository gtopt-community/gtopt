# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Ordered registry of named checks with a cost class.

The Python counterpart of the C++ ``gtopt/validation/check_registry.hpp``.
A check is a callable ``fn(ctx, **kwargs) -> Iterable[finding]``; it
declares the optional keyword arguments it needs (``needs``), and
:meth:`CheckRegistry.run` passes exactly those from the values the
caller makes available.  Registration order is output order.  ``costly``
checks run only when the caller opts in (gtopt's "cheap checks by
default" rule) or selects them explicitly.
"""

from __future__ import annotations

from collections.abc import Callable, Iterable, Iterator
from dataclasses import dataclass, field
from typing import Any

CHEAP = "cheap"
COSTLY = "costly"


@dataclass(frozen=True)
class CheckSpec:
    """One registered check."""

    check_id: str
    fn: Callable[..., Iterable[Any]]
    cost: str = CHEAP
    needs: frozenset[str] = field(default_factory=frozenset)
    description: str = ""


class CheckRegistry:
    """Name-unique, ordered collection of :class:`CheckSpec`."""

    def __init__(self, specs: Iterable[CheckSpec] = ()) -> None:
        self._specs: list[CheckSpec] = []
        for spec in specs:
            self.add(spec)

    def add(self, spec: CheckSpec) -> CheckRegistry:
        """Register *spec* at the end (``ValueError`` on a bad spec)."""
        if not spec.check_id:
            raise ValueError("CheckRegistry: empty check id")
        if spec.cost not in (CHEAP, COSTLY):
            raise ValueError(f"CheckRegistry: bad cost class {spec.cost!r}")
        if self.find(spec.check_id) is not None:
            raise ValueError(f"CheckRegistry: duplicate check {spec.check_id!r}")
        self._specs.append(spec)
        return self

    def find(self, check_id: str) -> CheckSpec | None:
        """The spec named *check_id*, or ``None``."""
        return next((s for s in self._specs if s.check_id == check_id), None)

    def __iter__(self) -> Iterator[CheckSpec]:
        return iter(self._specs)

    def __len__(self) -> int:
        return len(self._specs)

    def ids(self) -> list[str]:
        """Check ids in registration order."""
        return [s.check_id for s in self._specs]

    def selected(
        self, enabled: set[str] | None = None, *, run_costly: bool = False
    ) -> list[CheckSpec]:
        """Specs that run: all cheap ones when *enabled* is ``None`` (plus
        the costly ones under *run_costly*), else exactly *enabled*."""
        if enabled is not None:
            return [s for s in self._specs if s.check_id in enabled]
        return [s for s in self._specs if s.cost == CHEAP or run_costly]

    def run(
        self,
        ctx: Any,
        enabled: set[str] | None = None,
        *,
        run_costly: bool = False,
        **available: Any,
    ) -> list[Any]:
        """Run the selected checks in order and concatenate their findings.

        Each check gets ``ctx`` and the subset of *available* named in its
        ``needs``.
        """
        findings: list[Any] = []
        for spec in self.selected(enabled, run_costly=run_costly):
            kwargs = {k: available[k] for k in spec.needs if k in available}
            findings.extend(spec.fn(ctx, **kwargs))
        return findings
