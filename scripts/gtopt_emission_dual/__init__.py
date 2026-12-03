# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_emission_dual — carbon value of stored water and energy.

Solves a case with ``model_options.objective_mode = "emissions"`` and
reads the storage duals of that run: by LP duality
``Reservoir/water_value_dual`` and ``Battery/energy_dual`` are then the
emissions avoided (now or later) by one more unit in storage, in
tCO2-eq of the reference emission zone per stored unit.

Public API:
    main                 — argparse entry point
    emissions_overrides  — the ``--set`` options of the emissions run
    read_storage_duals   — read the storage dual streams of a run
    emission_value_duals — label them as ``emission_value_dual`` tables
"""

from __future__ import annotations

from gtopt_emission_dual.main import (
    STORAGE_STREAMS,
    emission_value_duals,
    emissions_overrides,
    main,
    read_storage_duals,
)

__all__ = [
    "STORAGE_STREAMS",
    "emission_value_duals",
    "emissions_overrides",
    "main",
    "read_storage_duals",
]
