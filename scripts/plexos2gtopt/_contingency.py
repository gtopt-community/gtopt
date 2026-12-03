# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--contingency-mode`` / ``--plexos-sd-limits``: endogenous N-1.

gtopt can check the post-contingency DC flows itself
(``model_options.contingency_mode``, formulation §5.6 quater).  The PLEXOS
case carries the operator's precomputed N-1 transfer limits instead: the
``SD_*`` (and dated numeric) security user constraints, the ``security``
family of :mod:`plexos2gtopt.uc_families`.  Both together would count the
same contingency twice, so

* ``--contingency-mode {off,report,preventive}`` (default ``off``) sets
  ``model_options.contingency_mode``;
* ``--plexos-sd-limits {keep,replace}`` (default: ``replace`` when the
  contingency mode is not ``off``, else ``keep``) drops the ``security``
  user constraints under ``replace``;
* ``--contingency-file PATH`` (a JSON list, or an object with a
  ``contingency_array``) becomes ``system.contingency_array``; under
  ``replace`` without a file the array is written empty, ready to fill
  (or use ``--set model_options.contingency_auto=lines``).

The default (mode ``off``, no file) leaves the planning untouched.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

logger = logging.getLogger(__name__)

#: ``--contingency-mode`` choices (gtopt ``model_options.contingency_mode``).
CONTINGENCY_MODES = ("off", "report", "preventive")

#: ``--plexos-sd-limits`` choices.
SD_LIMIT_CHOICES = ("keep", "replace")

#: The UC family of the PLEXOS N-1 security rows (``uc_families``).
SECURITY_FAMILY = "security"


def resolve_sd_limits(mode: str | None, sd_limits: str | None) -> str:
    """``keep`` / ``replace``: the explicit choice, else by the mode."""
    mode = mode or "off"
    if mode not in CONTINGENCY_MODES:
        raise ValueError(
            f"--contingency-mode must be one of {', '.join(CONTINGENCY_MODES)} "
            f"(got {mode!r})"
        )
    if sd_limits:
        if sd_limits not in SD_LIMIT_CHOICES:
            raise ValueError(
                f"--plexos-sd-limits must be keep or replace (got {sd_limits!r})"
            )
        if sd_limits == "replace" and mode == "off":
            logger.warning(
                "--plexos-sd-limits replace with --contingency-mode off: the "
                "SD_* security limits are dropped and nothing replaces them"
            )
        return sd_limits
    return "keep" if mode == "off" else "replace"


def load_contingency_file(path: str | Path) -> list[dict[str, Any]]:
    """Read a contingency list (JSON list or ``{"contingency_array": [...]}``)."""
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    if isinstance(data, dict):
        data = data.get("contingency_array", [])
    if not isinstance(data, list) or not all(isinstance(c, dict) for c in data):
        raise ValueError(
            f"{path}: expected a JSON list of contingencies or an object "
            "with a 'contingency_array' list"
        )
    return data


def apply_contingency_options(
    planning: dict[str, Any],
    *,
    mode: str | None,
    sd_limits: str | None,
    contingency_file: str | Path | None = None,
) -> dict[str, Any]:
    """Set the contingency options on ``planning`` in place.

    Returns the provenance report (``mode``, ``sd_limits``,
    ``contingencies``).  The caller drops the ``security`` UC family when
    ``sd_limits == "replace"`` (see :func:`security_families_off`).
    """
    mode = mode or "off"
    resolved = resolve_sd_limits(mode, sd_limits)
    sys_d = planning.setdefault("system", {})
    if mode != "off":
        model_opts = planning.setdefault("options", {}).setdefault("model_options", {})
        model_opts["contingency_mode"] = mode
    if contingency_file is not None:
        sys_d["contingency_array"] = load_contingency_file(contingency_file)
    elif resolved == "replace":
        sys_d.setdefault("contingency_array", [])
    report = {
        "mode": mode,
        "sd_limits": resolved,
        "contingencies": len(sys_d.get("contingency_array", []) or []),
    }
    if mode != "off" or resolved == "replace":
        logger.info(
            "contingency: mode %s, SD_* security limits %s, %d contingenc%s",
            mode,
            "dropped (replaced by the endogenous N-1)"
            if resolved == "replace"
            else "kept",
            report["contingencies"],
            "y" if report["contingencies"] == 1 else "ies",
        )
    return report


def security_families_off(sd_limits: str) -> frozenset[str]:
    """UC families to drop for a resolved ``--plexos-sd-limits``."""
    return frozenset({SECURITY_FAMILY}) if sd_limits == "replace" else frozenset()


__all__ = [
    "CONTINGENCY_MODES",
    "SD_LIMIT_CHOICES",
    "SECURITY_FAMILY",
    "apply_contingency_options",
    "load_contingency_file",
    "resolve_sd_limits",
    "security_families_off",
]
