# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Published typical REGC_A / REEC_B parameters of the IBR converter models.

``pf2gtopt.controllers --ibr`` gives every solar / wind / battery unit
without a converter model of its own the REGCA1 + REECB1 plant type of
the library (``<prefix>ibr_pv|wind|bess``).  ``--ibr-typical`` chooses
the values of the parameters that are not source data:

``wecc`` (default)
    The published typical set below, overlaid on the library type.
``legacy``
    The library values as they are (the pre-2026-12 behaviour).  The
    ``sen_typical.json`` set of gtopt-stability disables the voltage-dip
    logic (``vdip`` -99, ``vup`` 99), has no reactive current injection
    (``kqv`` 0) and ``iqh1`` / ``iql1`` = +/-1.5, outside the published
    range [-1.1, 1.1]: a PV plant becomes a constant-P / constant-Q
    current sink whose reactive absorption grows as 1/V in a voltage
    dip.  Kept only to reproduce earlier runs.

Sources (local copies and URLs in
``~/data/fuentes/papers/ibr_typical_params/SOURCES.txt``):

[EPRI-T4-2]
    EPRI 3002027129, *Model User Guide for Generic Renewable Energy
    System Models*, Technical Update, October 2023, Table 4-2 "Parameter
    list for the REGC_* models", p. 4-8, column "Typical Value".
[EPRI-T4-4]
    Same report, Table 4-4 "Parameter list for the REEC_* models",
    p. 4-20, column "Typical Value".  The REEC_* table covers REEC_A /
    C / D; REEC_B is a simplified REEC_A whose parameters are a subset
    with the same names and meaning (WECC REMTF, *White Paper on
    Converting REEC_B to REEC_A for Solar PV Generators*, June 2019,
    p. 2), so its typical values apply 1:1.
[WECC19-T10]
    WECC, *Solar Photovoltaic Power Plant Modeling and Validation
    Guideline*, December 2019, Table 10 "REEC_A Input Parameters",
    p. 61: ``kqv`` typical 2.0 (EPRI gives no typical value, "OEM").
[WECC12-T3]
    WECC REMTF, *Generic Solar Photovoltaic System Dynamic Simulation
    Model Specification*, September 2012, Table 3 "REGC_A Input
    Parameters", p. 8: the PSS/E names ``Volim``, ``Iolim``, ``Khv`` of
    the PSLF ``vtmax``, ``qmin``, ``accel`` of the EPRI table (same
    values: 1.2, -1.0 to -1.5, 0.7).

Rule (no tuning): a parameter takes the EPRI typical value; where EPRI
gives none ("OEM") the WECC 2019 typical point value; where neither
publishes a point value (control flags, the local Q / V PI gains,
``dbd1`` / ``dbd2``, ``qmax`` / ``qmin``, ``imax``) the library value
stays and is listed in :data:`KEPT_FROM_LIBRARY` with the published
range it lies in.  A battery keeps the library ``pmin`` (a storage
choice; EPRI Table 4-4 allows a negative ``pmin`` only for REEC_C / D).

LVPL stays off: EPRI Table 4-2 gives ``lvplsw`` typical 0 (the 2012 and
2019 WECC tables leave it to the OEM).
"""

from __future__ import annotations

from typing import Any

#: ``--ibr-typical`` choices (first = default).
IBR_TYPICAL_SETS = ("wecc", "legacy")

#: Short reference written as ``fallback_source`` of the records.
WECC_REFERENCE = (
    "EPRI 3002027129 (2023) Table 4-2 p. 4-8 (REGC_*) and Table 4-4 "
    "p. 4-20 (REEC_*), typical values; kqv: WECC Solar PV Plant Modeling "
    "and Validation Guideline (2019) Table 10 p. 61; REEC_B = REEC_A subset "
    "(WECC REMTF white paper 2019 p. 2); PSS/E names: WECC REMTF PV model "
    "specification (2012) Table 3 p. 8"
)

#: REGCA1 (PSS/E names) -> (value, source).
WECC_REGCA: dict[str, tuple[float, str]] = {
    "lvplsw": (0, "EPRI-T4-2 lvplsw"),
    "tg": (0.02, "EPRI-T4-2 tg"),
    "rrpwr": (10.0, "EPRI-T4-2 rrpwr"),
    "brkpt": (0.9, "EPRI-T4-2 brkpt"),
    "zerox": (0.4, "EPRI-T4-2 zerox"),
    "lvpl1": (1.22, "EPRI-T4-2 lvpl1"),
    "volim": (1.2, "EPRI-T4-2 vtmax (= Volim, WECC12-T3)"),
    "lvpnt1": (0.8, "EPRI-T4-2 lvpnt1"),
    "lvpnt0": (0.4, "EPRI-T4-2 lvpnt0"),
    "iolim": (-1.3, "EPRI-T4-2 qmin (= Iolim, WECC12-T3)"),
    "tfltr": (0.02, "EPRI-T4-2 tfltr"),
    "khv": (0.7, "EPRI-T4-2 accel (= Khv, WECC12-T3)"),
    "iqrmax": (999.0, "EPRI-T4-2 iqrmax"),
    "iqrmin": (-999.0, "EPRI-T4-2 iqrmin"),
}

#: REECB1 (PSS/E names) -> (value, source).
WECC_REECB: dict[str, tuple[float, str]] = {
    "vdip": (0.9, "EPRI-T4-4 vdip"),
    "vup": (1.1, "EPRI-T4-4 vup"),
    "trv": (0.02, "EPRI-T4-4 trv"),
    "kqv": (2.0, "WECC19-T10 kqv (EPRI-T4-4: OEM, range 0-5)"),
    "iqh1": (1.0, "EPRI-T4-4 iqh1"),
    "iql1": (-1.0, "EPRI-T4-4 iql1"),
    "vref0": (0.0, "EPRI-T4-4 vref0"),
    "tp": (0.02, "EPRI-T4-4 tp"),
    "vmax": (1.1, "EPRI-T4-4 vmax"),
    "vmin": (0.9, "EPRI-T4-4 vmin"),
    "tiq": (0.02, "EPRI-T4-4 tiq"),
    "dpmax": (999.0, "EPRI-T4-4 dpmax"),
    "dpmin": (-999.0, "EPRI-T4-4 dpmin"),
    "pmax": (1.0, "EPRI-T4-4 pmax"),
    "pmin": (0.0, "EPRI-T4-4 pmin"),
    "tpord": (0.02, "EPRI-T4-4 tpord"),
}

#: Parameters without a published point value: the library value stays
#: (``parameter -> published range / note``).
KEPT_FROM_LIBRARY: dict[str, str] = {
    "pfflag": "control strategy, OEM (EPRI-T4-4)",
    "vflag": "control strategy, OEM (EPRI-T4-4)",
    "qflag": "control strategy, OEM (EPRI-T4-4)",
    "pqflag": "control strategy, OEM (EPRI-T4-4)",
    "dbd1": "OEM, range [-0.15, 0] (EPRI-T4-4), [-0.10, 0] (WECC19-T10)",
    "dbd2": "OEM, range [0, 0.15] (EPRI-T4-4), [0, 0.10] (WECC19-T10)",
    "qmax": "OEM (EPRI-T4-4); used with vflag = 1 only",
    "qmin": "OEM (EPRI-T4-4); used with vflag = 1 only",
    "kqp": "OEM (EPRI-T4-4)",
    "kqi": "OEM (EPRI-T4-4)",
    "kvp": "OEM (EPRI-T4-4)",
    "kvi": "OEM (EPRI-T4-4)",
    "imax": "OEM, range [1, 1.2] (EPRI-T4-4), [1.0, 1.7] (WECC19-T10)",
}

#: Per IBR kind: parameters of the set NOT applied (the library keeps them).
KIND_EXCEPTIONS: dict[str, frozenset[str]] = {
    "bess": frozenset({"pmin"}),
}

_BY_ROLE = {"converter": WECC_REGCA, "electrical": WECC_REECB}


def typical_overlay(set_name: str, kind: str) -> dict[str, dict[str, Any]]:
    """``{role: {param: value}}`` of ``set_name`` for an IBR ``kind``
    (``pv`` / ``wind`` / ``bess``); empty for ``legacy``.

    Raises ``ValueError`` on an unknown set.
    """
    if set_name not in IBR_TYPICAL_SETS:
        raise ValueError(
            f"unknown IBR typical set {set_name!r} (choices: {IBR_TYPICAL_SETS})"
        )
    if set_name == "legacy":
        return {}
    skip = KIND_EXCEPTIONS.get(kind, frozenset())
    return {
        role: {p: v for p, (v, _) in table.items() if p not in skip}
        for role, table in _BY_ROLE.items()
    }


def typical_reference(set_name: str, library_reference: str) -> str:
    """``fallback_source`` text of a record built with ``set_name``."""
    if set_name == "legacy":
        return f"typical: {library_reference}"
    kept = ", ".join(sorted(KEPT_FROM_LIBRARY))
    return (
        f"typical: {WECC_REFERENCE}; no published point value, library "
        f"kept for {kept} ({library_reference})"
    )
