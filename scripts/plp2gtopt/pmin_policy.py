# -*- coding: utf-8 -*-

"""``Generator.pmin`` policy of plp2gtopt (``--pmin-clamp`` / ``--thermal-pmin``).

``Generator.pmin`` is gtopt's ALWAYS-ON floor (``gen >= pmin`` in every
block).  PLP has no unit commitment, so a PLP ``Pmin`` is an always-on
floor ON PURPOSE -- for hydro the minimum downstream / ecological flow
through the turbine, for thermal a forced minimum consumption
(inflexible gas, take-or-pay GNL).  It is therefore written to
``Generator.pmin`` (never to a ``Commitment``):

* ``--pmin-clamp clamp`` (default; alias ``--hydro-pmin``): where a
  block's ``Pmax`` (``plpmance`` maintenance / entry / retirement) falls
  below the floor, the floor is capped to that ``Pmax`` (``Pmax = 0`` ->
  ``0``), for every central type, and each clamped unit is reported.
  ``raw`` writes the PLP values unchanged.
* ``--thermal-pmin keep`` (default) writes the thermal floor as PLP does;
  ``drop`` (explicit opt-in) removes the positive part of the floor of
  non-hydro centrals -- classified by the PLP SOURCE type
  (:func:`plp2gtopt.tech_detect.is_hydro_plp_type`), never by name -- and
  reports each unit.  Negative ``Pmin`` values (PLP load-type centrals)
  are not a floor and are always kept.  Hydro floors are never dropped.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass, field
from typing import Any, Mapping

import pandas as pd

from .tech_detect import is_hydro_plp_type

logger = logging.getLogger(__name__)

THERMAL_PMIN_MODES = ("keep", "drop")
PMIN_CLAMP_MODES = ("clamp", "raw")

_LIST_MAX = 12


def _names(items: list[str]) -> str:
    head = ", ".join(items[:_LIST_MAX])
    return head + (
        f", ... (+{len(items) - _LIST_MAX})" if len(items) > _LIST_MAX else ""
    )


@dataclass
class PminPolicy:
    """The two modes plus what they changed (for the report)."""

    thermal: str = "keep"
    clamp: str = "clamp"
    thermal_dropped: list[str] = field(default_factory=list)
    clamped: dict[str, int] = field(default_factory=dict)

    def __post_init__(self) -> None:
        if self.thermal not in THERMAL_PMIN_MODES:
            raise ValueError(f"thermal_pmin must be one of {THERMAL_PMIN_MODES}")
        if self.clamp not in PMIN_CLAMP_MODES:
            raise ValueError(f"pmin_clamp must be one of {PMIN_CLAMP_MODES}")

    @classmethod
    def from_options(cls, options: Mapping[str, Any] | None) -> "PminPolicy":
        """Policy from the plp2gtopt options dict (defaults when unset)."""
        opts = options or {}
        return cls(
            thermal=str(opts.get("thermal_pmin") or "keep"),
            clamp=str(opts.get("pmin_clamp") or "clamp"),
        )

    def _drops(self, plp_type: str) -> bool:
        return self.thermal == "drop" and not is_hydro_plp_type(plp_type)

    def _count(self, name: str, n: int) -> None:
        self.clamped[name] = self.clamped.get(name, 0) + n

    # -- scalar (plpcnfce) ------------------------------------------------
    def scalar(self, name: str, plp_type: str, pmin: Any, pmax: Any) -> Any:
        """The ``Generator.pmin`` to write for a scalar PLP ``Pmin``.

        ``None`` means "omit the field".  Non-numeric values (a parquet
        column reference) pass through unchanged.
        """
        if not isinstance(pmin, (int, float)) or isinstance(pmin, bool):
            return pmin
        if self._drops(plp_type) and pmin > 0.0:
            self.thermal_dropped.append(name)
            return None
        if (
            self.clamp == "clamp"
            and isinstance(pmax, (int, float))
            and not isinstance(pmax, bool)
            and 0.0 <= pmax < pmin
        ):
            self._count(name, 1)
            return float(pmax)
        return pmin

    # -- per block (plpmance) ---------------------------------------------
    def frames(
        self,
        df_pmin: pd.DataFrame,
        df_pmax: pd.DataFrame,
        centrals: Mapping[str, Mapping[str, Any]],
    ) -> pd.DataFrame:
        """Apply the policy to the ``plpmance`` per-block ``pmin`` frame.

        ``centrals`` maps a parquet column name to its PLP central (needs
        ``name`` and ``type``).  Returns the frame to write: every column
        clamped block by block to the same column of ``df_pmax``; with
        ``--thermal-pmin drop`` the thermal columns are removed (or
        clipped at 0 when they hold negative values).
        """
        if df_pmin.empty:
            return df_pmin
        out = df_pmin.copy()
        for col in list(out.columns):
            central = centrals.get(col)
            if col == "stage" or central is None:
                continue
            name = str(central.get("name", col))
            vals = pd.to_numeric(out[col], errors="coerce")
            if self._drops(str(central.get("type", ""))):
                if bool((vals > 0.0).any()):
                    self.thermal_dropped.append(name)
                    if bool((vals < 0.0).any()):
                        out[col] = vals.clip(upper=0.0)
                    else:
                        out = out.drop(columns=col)
                continue
            if self.clamp != "clamp" or col not in df_pmax.columns:
                continue
            cap = pd.to_numeric(df_pmax[col], errors="coerce").reindex(out.index)
            over = (vals > cap) & (cap >= 0.0)
            n = int(over.sum())
            if n:
                out.loc[over, col] = cap[over]
                self._count(name, n)
        return out

    def report(self) -> None:
        """Log every thermal floor dropped and every floor clamped."""
        if self.thermal_dropped:
            names = sorted(set(self.thermal_dropped))
            logger.info(
                "thermal Generator.pmin dropped for %d central(s) "
                "(--thermal-pmin drop): %s",
                len(names),
                _names(names),
            )
        if self.clamped:
            items = [f"{k} ({v})" for k, v in sorted(self.clamped.items())]
            logger.warning(
                "Generator.pmin clamped to the available pmax on %d "
                "block(s) of %d central(s) (--pmin-clamp clamp): %s",
                sum(self.clamped.values()),
                len(items),
                _names(items),
            )
