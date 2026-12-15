# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Dynamic data of a DGS export -> gtopt-stability ``*.dyn.json`` side-car.

The side-car references the gtopt planning by ``uid`` (design:
``gtopt-stability/docs/estado-del-arte.md`` §5.3): one
``sync_machine_array`` entry per converted synchronous machine plus
``exciter_array`` / ``governor_array`` / ``pss_array`` entries for the
DSL controllers whose block definition is a standard IEEE / PSS(R)E
model with all its parameters exported.

Synchronous machines (``TypSym``)
---------------------------------
PowerFactory stores reactances in p.u. of the machine rating and the
*short-circuit* time constants (``tds``, ``tqs``, ``tdss``, ``tqss``).
The open-circuit constants of the PSS(R)E models follow the classical
relations (Kundur, *Power System Stability and Control*, §4.2)::

    T'd0 = T'd · xd / x'd          T''d0 = T''d · x'd / x''d
    T'q0 = T'q · xq / x'q          T''q0 = T''q · x'q / x''q
                                   (salient pole: T''q0 = T''q · xq / x''q)

The inertia constant is ``H = tag / 2`` (``tag`` = acceleration time
constant on the machine rating), damping ``D = dpu``.  The model is
``genrou`` (round rotor: a q-axis transient circuit, ``tqs > 0`` and
``xqs > 0``) or ``gensal`` (salient pole); ``gencls`` when the type has
no transient data (``xds <= 0``).  ``mbase`` is ``sgn · ngnum`` (the
parallel machines of the element).

DSL controllers (``ElmDsl``)
----------------------------
An ``ElmDsl`` points at a block definition (``typ_id`` -> ``BlkDef``);
its parameter values are the vector ``params``; their names come from
``parameterNames`` when exported, else from the block definition
(``sParams`` then the lower and upper limiting parameters, used only
when the count matches).  A controller is mapped when the block name
(``avr_IEEET1``, ``gov_TGOV1``, ``pss_PSS2A``, ...) is one of
:data:`STANDARD_MODELS` and every required parameter is found by name.
Nothing is guessed: everything else is listed in ``unmapped_models``
(block, frame, count, units, reason).

Converter models (``ElmDsl`` of a static generator)
---------------------------------------------------
A DSL whose block name is a WECC REGC_A or REEC_B (``REGC_A``,
``REGCA1``, ``REGCAU1``, ``REEC_B``, ``REECB1``, ...; see
:func:`ibr_model_key`) driving a converted ``ElmGenstat`` / ``ElmPvsys``
gives the named parameters it carries (:func:`ibr_parameters`), even an
incomplete set.  They are not written to the side-car (an incomplete
record would be rejected by the strict stability parser): they go to
:attr:`DynamicResult.ibr_dsl`, written by pf2gtopt as
``<name>.ibr_dsl.json``; ``pf2gtopt.controllers`` then builds the
REGCA1 / REECB1 records from them and fills only the missing parameters
with the typical set (:mod:`pf2gtopt.ibr_typical`).
"""

from __future__ import annotations

import csv
import io
import math
import re
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.compressed_open import read_text
from gtopt_shared.dyn_schema import (
    MODELS,
    SchemaError,
    empty_sidecar,
    make_record,
    provenance,
    prune_empty,
)

from .dgs_reader import DgsFile, DgsObject, to_float
from .gtopt_writer import UidMaps
from .network import Network

#: Machine classes a controller frame may drive.
MACHINE_CLASSES = ("ElmSym", "ElmGenstat", "ElmPvsys", "ElmAsm")


@dataclass(frozen=True)
class ModelSpec:
    """A standard controller: kind, required and optional parameters.

    Parameters map the side-car name (PSS(R)E naming, lower case) to the
    PowerFactory parameter spellings accepted for it (matched exactly
    first, then case-insensitively when that is unambiguous).
    """

    kind: str  # exciter | governor | pss
    required: dict[str, tuple[str, ...]]
    optional: dict[str, tuple[str, ...]] = field(default_factory=dict)
    #: alternative groups: at least one group must be complete
    alternatives: tuple[dict[str, tuple[str, ...]], ...] = ()


def _p(*names: str) -> tuple[str, ...]:
    return names


#: Standard models recognised by block-definition name.
STANDARD_MODELS: dict[str, ModelSpec] = {
    "ieeet1": ModelSpec(
        "exciter",
        required={
            "tr": _p("Tr"),
            "ka": _p("Ka"),
            "ta": _p("Ta"),
            "vrmax": _p("Vrmax"),
            "vrmin": _p("Vrmin"),
            "ke": _p("Ke"),
            "te": _p("Te"),
            "kf": _p("Kf"),
            "tf": _p("Tf"),
        },
        alternatives=(
            {
                "e1": _p("E1"),
                "se1": _p("Se1", "SE1", "SeE1"),
                "e2": _p("E2"),
                "se2": _p("Se2", "SE2", "SeE2"),
            },
            {"sat_a": _p("A"), "sat_b": _p("B")},
        ),
    ),
    "sexs": ModelSpec(
        "exciter",
        required={
            "tb": _p("Tb"),
            "k": _p("K"),
            "te": _p("Te"),
            "emin": _p("Emin"),
            "emax": _p("Emax"),
        },
        alternatives=({"ta_tb": _p("Ta_Tb", "TaTb", "Ta/Tb")}, {"ta": _p("Ta")}),
    ),
    "esst1a": ModelSpec(
        "exciter",
        required={
            "tr": _p("Tr"),
            "tc": _p("Tc"),
            "tb": _p("Tb"),
            "ka": _p("Ka"),
            "ta": _p("Ta"),
            "vrmax": _p("Vrmax"),
            "vrmin": _p("Vrmin"),
            "kc": _p("Kc"),
            "kf": _p("Kf"),
            "tf": _p("Tf"),
        },
        optional={
            "vimax": _p("Vimax"),
            "vimin": _p("Vimin"),
            "tc1": _p("Tc1"),
            "tb1": _p("Tb1"),
            "vamax": _p("Vamax"),
            "vamin": _p("Vamin"),
            "klr": _p("Klr"),
            "ilr": _p("Ilr"),
        },
    ),
    "esst4b": ModelSpec(
        "exciter",
        required={
            "tr": _p("Tr"),
            "kpr": _p("Kpr"),
            "kir": _p("Kir"),
            "vrmax": _p("Vrmax"),
            "vrmin": _p("Vrmin"),
            "ta": _p("Ta"),
            "kpm": _p("Kpm"),
            "kim": _p("Kim"),
            "vmmax": _p("Vmmax"),
            "vmmin": _p("Vmmin"),
            "kp": _p("Kp"),
            "kc": _p("Kc"),
        },
        optional={
            "kg": _p("Kg"),
            "ki": _p("Ki"),
            "vbmax": _p("Vbmax"),
            "xl": _p("Xl"),
            "thetap": _p("Thetap", "ThetaP"),
        },
    ),
    "tgov1": ModelSpec(
        "governor",
        required={
            "r": _p("R"),
            "t1": _p("T1"),
            "vmax": _p("Vmax"),
            "vmin": _p("Vmin"),
            "t2": _p("T2"),
            "t3": _p("T3"),
        },
        optional={"dt": _p("Dt")},
    ),
    "hygov": ModelSpec(
        "governor",
        required={
            "r_perm": _p("R"),
            "r_temp": _p("r"),
            "tr": _p("Tr"),
            "tf": _p("Tf"),
            "tg": _p("Tg"),
            "velm": _p("Velm", "VELM"),
            "gmax": _p("Gmax"),
            "gmin": _p("Gmin"),
            "tw": _p("Tw"),
            "at": _p("At"),
            "dturb": _p("Dturb"),
            "qnl": _p("qNL", "Qnl"),
        },
    ),
    "ieeeg1": ModelSpec(
        "governor",
        required={
            "k": _p("K"),
            "t1": _p("T1"),
            "t2": _p("T2"),
            "t3": _p("T3"),
            "uo": _p("Uo"),
            "uc": _p("Uc"),
            "pmax": _p("Pmax"),
            "pmin": _p("Pmin"),
            "t4": _p("T4"),
            "k1": _p("K1"),
        },
        optional={
            "k2": _p("K2"),
            "t5": _p("T5"),
            "k3": _p("K3"),
            "k4": _p("K4"),
            "t6": _p("T6"),
            "k5": _p("K5"),
            "k6": _p("K6"),
            "t7": _p("T7"),
            "k7": _p("K7"),
            "k8": _p("K8"),
        },
    ),
    # PowerFactory gov_IEEEG3 / pcu_IEEEG3 (PSS/E IEEEG3 names; sigma /
    # delta also as the PSLF / PowerWorld Rperm / Rtemp)
    "ieeeg3": ModelSpec(
        "governor",
        required={
            "tg": _p("Tg"),
            "tp": _p("Tp"),
            "uo": _p("Uo"),
            "uc": _p("Uc"),
            "pmax": _p("Pmax"),
            "pmin": _p("Pmin"),
            "sigma": _p("sigma", "Rperm"),
            "delta": _p("delta", "Rtemp"),
            "tr": _p("Tr"),
            "tw": _p("Tw"),
            "a11": _p("a11"),
            "a13": _p("a13"),
            "a21": _p("a21"),
            "a23": _p("a23"),
        },
    ),
    "ieeest": ModelSpec(
        "pss",
        required={
            **{f"a{i}": _p(f"A{i}") for i in range(1, 7)},
            **{f"t{i}": _p(f"T{i}") for i in range(1, 7)},
            "ks": _p("Ks", "KS"),
            "lsmax": _p("Lsmax", "LSMAX"),
            "lsmin": _p("Lsmin", "LSMIN"),
        },
        optional={"vcu": _p("Vcu", "VCU"), "vcl": _p("Vcl", "VCL")},
    ),
    "pss1a": ModelSpec(
        "pss",
        required={
            "a1": _p("A1"),
            "a2": _p("A2"),
            **{f"t{i}": _p(f"T{i}") for i in range(1, 7)},
            "ks": _p("Ks", "KS"),
            "vstmax": _p("Vstmax", "VSTMAX"),
            "vstmin": _p("Vstmin", "VSTMIN"),
        },
        optional={"vcu": _p("Vcu", "VCU"), "vcl": _p("Vcl", "VCL")},
    ),
    "pss2a": ModelSpec(
        "pss",
        required={
            "tw1": _p("Tw1"),
            "tw2": _p("Tw2"),
            "t6": _p("T6"),
            "tw3": _p("Tw3"),
            "tw4": _p("Tw4"),
            "t7": _p("T7"),
            "ks2": _p("Ks2"),
            "ks3": _p("Ks3"),
            "t8": _p("T8"),
            "t9": _p("T9"),
            "ks1": _p("Ks1"),
            "t1": _p("T1"),
            "t2": _p("T2"),
            "t3": _p("T3"),
            "t4": _p("T4"),
            "vstmax": _p("Vstmax", "VSTMAX"),
            "vstmin": _p("Vstmin", "VSTMIN"),
        },
        optional={"m": _p("M"), "n": _p("N")},
    ),
}

#: Block-definition name variants -> standard model key.
MODEL_ALIASES: dict[str, str] = {
    "ieeet1": "ieeet1",
    "ieeet1s": "ieeet1",
    "sexs": "sexs",
    "esst1a": "esst1a",
    "esst4b": "esst4b",
    "tgov1": "tgov1",
    "hygov": "hygov",
    "ieeeg1": "ieeeg1",
    "ieeeg3": "ieeeg3",
    "ieeest": "ieeest",
    "pss1a": "pss1a",
    "pss2a": "pss2a",
}

_KIND_PREFIXES = {
    "avr_": "exciter",
    "gov_": "governor",
    "pcu_": "governor",
    "pss_": "pss",
}


def model_key(block_name: str) -> str | None:
    """Standard model of a block definition name (``avr_IEEET1`` -> ``ieeet1``)."""
    name = block_name.strip().lower()
    for prefix in _KIND_PREFIXES:
        if name.startswith(prefix):
            name = name[len(prefix) :]
            break
    return MODEL_ALIASES.get(name.replace(" ", ""))


#: ``format`` of the ``<name>.ibr_dsl.json`` file (see :class:`DynamicResult`).
IBR_DSL_FORMAT = "pf2gtopt ibr_dsl v1"

#: PowerFactory / PSLF spellings of the REGCA1 / REECB1 parameters that
#: differ from the side-car (PSS/E) name; the name itself always matches
#: (case-insensitively when unambiguous).  PSLF ``vtmax`` / ``qmin`` /
#: ``accel`` of REGC_A are PSS/E ``Volim`` / ``Iolim`` / ``Khv`` (WECC
#: REMTF PV model specification, 2012, Table 3 p. 8); ``Iqhl`` / ``Iqll``
#: are the 2012 spelling of ``iqh1`` / ``iql1`` (Table 4 p. 9).
IBR_SPELLINGS: dict[str, dict[str, tuple[str, ...]]] = {
    "regca": {
        "volim": ("Volim", "Vtmax"),
        "iolim": ("Iolim", "Qmin"),
        "khv": ("Khv",),
    },
    "reecb": {
        "iqh1": ("Iqh1", "Iqhl"),
        "iql1": ("Iql1", "Iqll"),
    },
}


def ibr_model_key(block_name: str) -> str | None:
    """``regca`` / ``reecb`` for a WECC REGC_A / REEC_B block name."""
    norm = re.sub(r"[^a-z0-9]", "", block_name.lower())
    for key in ("regca", "reecb"):
        if key in norm:
            return key
    return None


def ibr_parameters(
    key: str, params: dict[str, float]
) -> tuple[dict[str, float], list[str]]:
    """``(side-car name -> value, DSL names not used)`` of a REGC_A /
    REEC_B DSL; ``mbase`` never comes from the DSL (network capacity)."""
    aliases = IBR_SPELLINGS.get(key, {})
    out: dict[str, float] = {}
    used: set[str] = set()
    lower = {k.lower(): k for k in params}
    for name in MODELS[key].params:
        if name == "mbase":
            continue
        for spelling in (name, *aliases.get(name, ())):
            src = spelling if spelling in params else lower.get(spelling.lower())
            if src is not None and src not in used:
                out[name] = params[src]
                used.add(src)
                break
    return out, sorted(k for k in params if k not in used)


def name_list(cells: list[str]) -> list[str]:
    """Flatten DGS name-list cells (``"Tr,Ka,Ta"``) with :mod:`csv`."""
    names: list[str] = []
    for cell in cells:
        if not cell:
            continue
        for row in csv.reader(io.StringIO(cell), skipinitialspace=True):
            names.extend(n.strip() for n in row if n.strip())
    return names


#: Accepted ``limit_order`` values of :func:`dsl_parameters`.
LIMIT_ORDERS = ("low-up",)


def dsl_parameters(
    dgs: DgsFile, dsl: DgsObject, limit_order: str | None = None
) -> tuple[dict[str, float], str]:
    """``(name -> value, name source)`` of an ``ElmDsl``.

    The names come from the exported ``parameterNames`` when present.
    Otherwise they are derived from the block definition: ``sParams``
    alone is unambiguous; when the block also has limiting parameters
    (``sLowLimPar`` / ``sUpLimPar``) their position in ``params`` is not
    documented, so they are used only with ``limit_order="low-up"``
    (``sParams``, then the lower, then the upper limits).  The source
    string is the name origin or the reason no names exist.
    """
    values = dsl.vector("params")
    if not values:
        return {}, "no parameters exported (ElmDsl params missing)"
    names = name_list(dsl.vector("parameterNames"))
    source = "parameterNames"
    if not names:
        blk = dgs.deref(dsl, "typ_id")
        if blk is None:
            return {}, "block definition not exported"
        limits = name_list(blk.vector("sLowLimPar")) + name_list(
            blk.vector("sUpLimPar")
        )
        if limits and limit_order != "low-up":
            return {}, (
                "parameter names not exported and the block has limiting "
                "parameters (order undocumented; --dsl-limit-order low-up accepts it)"
            )
        names = name_list(blk.vector("sParams")) + limits
        source = "BlkDef sParams" + (" + limits (low-up)" if limits else "")
    if len(names) != len(values):
        return {}, f"{len(names)} parameter names for {len(values)} values"
    out: dict[str, float] = {}
    for name, text in zip(names, values):
        value = to_float(text)
        if value is not None:
            out[name] = value
    return out, source


def _lookup(params: dict[str, float], spellings: tuple[str, ...]) -> float | None:
    for name in spellings:
        if name in params:
            return params[name]
    lower: dict[str, list[str]] = defaultdict(list)
    for key in params:
        lower[key.lower()].append(key)
    for name in spellings:
        keys = lower.get(name.lower(), [])
        if len(keys) == 1:
            return params[keys[0]]
    return None


def map_parameters(
    spec: ModelSpec, params: dict[str, float]
) -> tuple[dict[str, float] | None, list[str]]:
    """Standard parameters of ``spec`` from named DSL parameters.

    Returns ``(mapped, missing)``; ``mapped`` is ``None`` when a required
    parameter (or every alternative group) is missing.
    """
    out: dict[str, float] = {}
    missing: list[str] = []
    for key, spellings in spec.required.items():
        value = _lookup(params, spellings)
        if value is None:
            missing.append(key)
        else:
            out[key] = value
    if spec.alternatives:
        for group in spec.alternatives:
            found = {k: _lookup(params, s) for k, s in group.items()}
            if all(v is not None for v in found.values()):
                out.update({k: v for k, v in found.items() if v is not None})
                break
        else:
            missing.append(" | ".join("+".join(g) for g in spec.alternatives))
    for key, spellings in spec.optional.items():
        value = _lookup(params, spellings)
        if value is not None:
            out[key] = value
    return (None, missing) if missing else (out, [])


def _open_circuit(t_sc: float, x_big: float, x_small: float) -> float:
    """Open-circuit time constant from a short-circuit one."""
    if t_sc <= 0.0 or x_small <= 0.0:
        return 0.0
    return t_sc * x_big / x_small


def _round(v: float) -> float:
    return round(v, 9) if math.isfinite(v) else v


@dataclass
class MachineData:
    """Machine parameters from a source other than the DGS export.

    ``rows`` maps a unit name (``ElmSym`` ``loc_name``) to parameter
    values (side-car names: ``h``, ``xdp``, ``td0p``, ...; a ``model``
    entry forces gencls / genrou / gensal); ``sources`` the citation of
    each row.  ``mode`` ``fill`` uses them only where the DGS has no
    value, ``override`` lets them win.  Every value taken is listed in
    the record's provenance (``fallback_params``).
    """

    rows: dict[str, dict[str, Any]] = field(default_factory=dict)
    sources: dict[str, str] = field(default_factory=dict)
    mode: str = "fill"


#: Parameters a machine-data file may give.
MACHINE_DATA_PARAMS = frozenset(
    p for m in ("gencls", "genrou", "gensal") for p in MODELS[m].params
) - {"swing"}


def read_machine_data(path: Path, mode: str = "fill") -> MachineData:
    """Read a machine-data CSV (``name``, ``source``, parameter columns)."""
    if mode not in ("fill", "override"):
        raise ValueError(f"machine data mode '{mode}': expected fill or override")
    text = read_text(path)
    out = MachineData(mode=mode)
    reader = csv.DictReader(io.StringIO(text))
    cols = set(reader.fieldnames or [])
    if "name" not in cols:
        raise ValueError(f"{path}: machine data needs a 'name' column")
    unknown = cols - MACHINE_DATA_PARAMS - {"name", "source", "model"}
    if unknown:
        raise ValueError(f"{path}: unknown columns {', '.join(sorted(unknown))}")
    for row in reader:
        name = (row.get("name") or "").strip()
        if not name:
            continue
        vals: dict[str, Any] = {}
        for key, text_val in row.items():
            if key in ("name", "source") or text_val is None or not text_val.strip():
                continue
            vals[key] = text_val.strip() if key == "model" else float(text_val)
        out.rows[name] = vals
        out.sources[name] = (row.get("source") or str(path.name)).strip()
    return out


def machine_params(
    typ: DgsObject, n_parallel: int
) -> tuple[str, dict[str, Any], list[str]]:
    """``(model, side-car parameters, notes)`` of a ``TypSym``."""
    xd, xq = typ.real("xd"), typ.real("xq")
    xdp, xqp = typ.real("xds"), typ.real("xqs")
    xdpp, xqpp = typ.real("xdss"), typ.real("xqss")
    tds, tqs = typ.real("tds"), typ.real("tqs")
    tdss, tqss = typ.real("tdss"), typ.real("tqss")
    notes: list[str] = []
    if xdp <= 0.0:
        model = "gencls"
    elif tqs > 0.0 and xqp > 0.0:
        model = "genrou"
    else:
        model = "gensal"
    tag = typ.opt_real("tag")
    h = typ.opt_real("h")
    if h is None and tag is not None:
        h = tag / 2.0
    rec: dict[str, Any] = {
        "mbase": typ.real("sgn") * max(n_parallel, 1),
        "h": h,
        "d": typ.opt_real("dpu"),
        "ra": typ.real("rstr"),
    }
    if model == "gencls":
        xsat = typ.opt_real("xdsss")
        if xsat:
            rec["xdp"] = xsat
            notes.append(
                "no transient data: xdp = saturated subtransient xd''sat (xdsss)"
            )
    else:
        rec.update(
            {
                "xd": xd,
                "xq": xq,
                "xdp": xdp,
                "xdpp": xdpp or None,
                "xl": typ.opt_real("xl"),
                "td0p": _open_circuit(tds, xd, xdp) or None,
                "td0pp": _open_circuit(tdss, xdp, xdpp) or None,
            }
        )
        if model == "genrou":
            rec["xqp"] = xqp
            rec["tq0p"] = _open_circuit(tqs, xq, xqp) or None
            rec["tq0pp"] = _open_circuit(tqss, xqp, xqpp) or None
        else:
            rec["tq0pp"] = _open_circuit(tqss, xq, xqpp) or None
        if xqpp > 0.0 and xdpp > 0.0 and abs(xqpp - xdpp) > 1e-9:
            notes.append(
                f"x''q = {xqpp:g} != x''d = {xdpp:g}: PSS/E {model.upper()} "
                "uses x''d on both axes"
            )
        if typ.integer("satur", 0) != 0:
            rec["s10"] = typ.opt_real("sg10")
            rec["s12"] = typ.opt_real("sg12")
    params = {
        k: (_round(v) if isinstance(v, float) else v)
        for k, v in rec.items()
        if v is not None
    }
    return model, params, notes


def apply_machine_data(
    model: str, params: dict[str, Any], data: MachineData | None, unit: str
) -> tuple[str, dict[str, Any], list[str], str]:
    """Overlay ``data`` on ``params``; returns the taken parameter names."""
    if data is None or unit not in data.rows:
        return model, params, [], ""
    row = dict(data.rows[unit])
    forced = row.pop("model", None)
    if forced:
        model = str(forced).lower()
    allowed = set(MODELS[model].params)
    taken: list[str] = []
    out = {k: v for k, v in params.items() if k in allowed}
    for key, value in row.items():
        if key not in allowed:
            continue
        if data.mode == "override" or out.get(key) is None:
            if out.get(key) != value:
                out[key] = value
                taken.append(key)
    return model, out, sorted(taken), data.sources.get(unit, "")


#: ``ra`` above this [p.u. on the machine base] is flagged (typical
#: 0.001-0.01; larger values give the machine negative damping)
RA_SUSPECT_PU = 0.05


def suspect_ra(
    ra: float | None, xdpp: float | None, sn_mva: float, un_kv: float | None
) -> tuple[str, float | None] | None:
    """``(note, ra if it were ohms, in p.u.)`` of an implausible ``ra``.

    ``ra`` is suspect above :data:`RA_SUSPECT_PU` or when it is not
    below X''d.  The ohm reading (``ra / (Un^2 / Sn)``) is proposed only
    when it is plausible; otherwise the second element is ``None``.
    Never changes anything itself (``--fix-suspect-units`` applies it).
    """
    if ra is None or ra <= 0.0:
        return None
    big = ra > RA_SUSPECT_PU
    above_x = xdpp is not None and 0.0 < xdpp <= ra
    if not (big or above_x):
        return None
    reasons = [f"> {RA_SUSPECT_PU:g}"] if big else []
    if above_x:
        reasons.append(f">= xdpp = {xdpp:g}")
    why = f"ra = {ra:g} p.u. " + " and ".join(reasons)
    if un_kv and un_kv > 0.0 and sn_mva > 0.0:
        ra_pu = ra / (un_kv * un_kv / sn_mva)
        if ra_pu <= RA_SUSPECT_PU and (xdpp is None or ra_pu < xdpp):
            return (
                f"{why}: looks like ohms ({ra_pu:.4g} p.u. at "
                f"{un_kv:g} kV, {sn_mva:g} MVA)",
                _round(ra_pu),
            )
    return f"{why}: implausible, unit unknown", None


@dataclass
class UnmodeledShare:
    """Generators simulated without a machine model (not the slack)."""

    count: int = 0
    mw: float = 0.0
    total_mw: float = 0.0
    policy: str = "constant_power"

    @property
    def share(self) -> float:
        """Fraction of the scheduled generation [MW]."""
        return self.mw / self.total_mw if self.total_mw > 0.0 else 0.0

    def warning(self) -> str:
        """The risk note of a large constant-power share ('' when none)."""
        if self.policy != "constant_power" or self.share <= UNMODELED_SHARE_WARN:
            return ""
        return (
            f"{self.share:.0%} of the generation has no machine model and is "
            "simulated as constant-power injections without voltage support: "
            "the operating point may be statically unstable; use "
            "--unmodeled-generator constant_current until inverter models "
            "exist for these units"
        )


#: gtopt-stability's validate_case warns above this share too
UNMODELED_SHARE_WARN = 0.2


def unmodeled_share(
    case: dict[str, Any], sidecar: dict[str, Any], policy: str
) -> UnmodeledShare:
    """Unmodeled generation of a stability network case and its side-car."""
    slack = {b["uid"] for b in case.get("bus_array", []) if b.get("type") == "slack"}
    modeled = {
        r[spec.ref]
        for spec in MODELS.values()
        if spec.kind in ("machine", "converter", "facts")
        for r in sidecar.get(spec.array, [])
    }
    out = UnmodeledShare(policy=policy)
    for g in case.get("generator_array", []):
        p = max(float(g.get("pgen", 0.0)), 0.0)
        out.total_mw += p
        if g["uid"] not in modeled and g["bus"] not in slack:
            out.count += 1
            out.mw += p
    return out


@dataclass
class DynamicResult:
    """The side-car dict plus the mapping statistics."""

    sidecar: dict[str, Any]
    machines: int = 0
    machines_skipped: int = 0
    controllers_mapped: dict[str, int] = field(default_factory=dict)
    unmapped: list[dict[str, Any]] = field(default_factory=list)
    fallback_machines: int = 0
    #: machine parameters flagged as a suspect unit (repairs CSV rows:
    #: element, uid, name, kind = suspect_unit, detail)
    suspect_units: list[dict[str, Any]] = field(default_factory=list)
    #: :func:`unmodeled_share` of the simulated case (None: not computed)
    unmodeled: UnmodeledShare | None = None
    #: REGC_A / REEC_B parameters of static-generator DSLs (one entry per
    #: generator and model: generator, unit, model, block, frame, dsl,
    #: names, params, ignored)
    ibr_dsl: list[dict[str, Any]] = field(default_factory=list)
    #: effective machine inertia published on the planning generators
    #: (gtopt generator uid -> (H [s], S [MVA])): the same H/S the
    #: side-car machine records carry, stamped on the
    #: ``generator_array`` entries as ``inertia_constant`` /
    #: ``rated_power`` (the unit's source of truth on the planning side)
    machine_hs: dict[int, tuple[float, float]] = field(default_factory=dict)


def _frame_name(dgs: DgsFile, comp: DgsObject | None) -> str:
    if comp is None:
        return ""
    frame = dgs.deref(comp, "typ_id")
    return frame.name if frame is not None else ""


def _machine_of(dgs: DgsFile, dsl: DgsObject) -> DgsObject | None:
    """Machine driven by a DSL: its own slots, else its composite frame's."""
    for oid in dsl.vector("pelm"):
        obj = dgs.get(oid)
        if obj is not None and obj.cls in MACHINE_CLASSES:
            return obj
    comp = dgs.deref(dsl, "fold_id")
    if comp is None or comp.cls != "ElmComp":
        return None
    machines = [
        o
        for o in (dgs.get(x) for x in comp.vector("pelm"))
        if o is not None and o.cls in MACHINE_CLASSES
    ]
    return machines[0] if len(machines) == 1 else None


def controller_params(
    key: str, mapped: dict[str, float]
) -> tuple[dict[str, float], list[str]]:
    """Side-car parameters of a mapped controller (unit conversions)."""
    notes: list[str] = []
    out = dict(mapped)
    if key == "sexs" and "ta" in out:
        ta = out.pop("ta")
        tb = out["tb"]
        if tb <= 0.0:
            raise SchemaError("SEXS: Tb <= 0, TA/TB undefined")
        out["ta_tb"] = _round(ta / tb)
        notes.append(f"ta_tb = Ta/Tb = {ta:g}/{tb:g}")
    return out, notes


class _Unmapped:
    """Grouped ``unmapped_array`` entries (block, frame, reason)."""

    def __init__(self) -> None:
        self.entries: dict[tuple[str, str, str], dict[str, Any]] = {}

    def add(self, block: str, frame: str, reason: str, unit: str) -> None:
        entry = self.entries.setdefault(
            (block, frame, reason),
            {"block": block, "frame": frame, "reason": reason, "count": 0, "units": []},
        )
        entry["count"] += 1
        if unit and unit not in entry["units"]:
            entry["units"].append(unit)

    def sorted(self) -> list[dict[str, Any]]:
        return sorted(self.entries.values(), key=lambda e: (-e["count"], e["block"]))


def _add_machines(
    dgs: DgsFile,
    net: Network,
    maps: UidMaps,
    sidecar: dict[str, Any],
    unmapped: _Unmapped,
    machine_data: MachineData | None,
    suspect: list[dict[str, Any]] | None = None,
    fix_suspect_units: bool = False,
) -> tuple[dict[str, int], int, int, dict[int, tuple[float, float]]]:
    """Machine records; returns (ElmSym id -> generator uid, skipped,
    fallbacks, the effective (H, S) by gtopt generator uid).

    Implausible ``ra`` values (:func:`suspect_ra`) get a provenance note
    and a ``suspect_unit`` row in ``suspect``; the value changes only
    with ``fix_suspect_units`` and a plausible ohm reading.
    """
    gen_of: dict[str, int] = {}
    skipped = 0
    fallbacks = 0
    machine_hs: dict[int, tuple[float, float]] = {}
    for unit in net.units:
        if unit.pf_class != "ElmSym":
            continue
        sym = dgs.get(unit.pf_id)
        typ = dgs.deref(sym, "typ_id") if sym is not None else None
        if sym is None or typ is None or typ.cls != "TypSym":
            skipped += 1
            unmapped.add("ElmSym", "", "no TypSym exported", unit.name)
            continue
        model, params, notes = machine_params(typ, sym.integer("ngnum", 1))
        model, params, taken, source = apply_machine_data(
            model, params, machine_data, unit.name
        )
        if "xdp" in taken:  # the xd''sat stand-in was replaced
            notes = [n for n in notes if "xdsss" not in n]
        gen_uid = maps.generator[(unit.pf_class, unit.pf_id)]
        spec = MODELS[model]
        missing = [p for p in spec.required if params.get(p) is None]
        if missing:
            skipped += 1
            unmapped.add(
                f"TypSym ({model})",
                typ.name,
                "incomplete: " + ", ".join(missing) + " not exported",
                unit.name,
            )
            continue
        flag = suspect_ra(
            params.get("ra"),
            params.get("xdpp"),
            typ.real("sgn"),
            typ.opt_real("ugn"),
        )
        if flag is not None:
            text, ra_ohm = flag
            fixed = fix_suspect_units and ra_ohm is not None
            if fixed:
                text += f"; converted (--fix-suspect-units): ra = {ra_ohm:g}"
                params["ra"] = ra_ohm
            else:
                text += "; value kept"
            notes = [*notes, text]
            if suspect is not None:
                suspect.append(
                    {
                        "element": "generator",
                        "uid": gen_uid,
                        "name": unit.name,
                        "kind": "suspect_unit",
                        "detail": text,
                    }
                )
        arr = sidecar[spec.array]
        uid = len(arr) + 1
        arr.append(make_record(model, uid, unit.name, gen_uid, params))
        # the effective H/S also belong on the planning generator (the
        # unit's source of truth; InertiaProvision inherits them)
        h, s = params.get("h"), params.get("mbase")
        if h is not None and s:
            machine_hs[gen_uid] = (h, s)
        if taken:
            fallbacks += 1
        if notes or taken:
            sidecar["provenance_array"].append(
                provenance(
                    spec.array,
                    uid,
                    block="TypSym",
                    frame=typ.name,
                    notes=notes,
                    fallback_params=taken,
                    fallback_source=source,
                )
            )
        gen_of[unit.pf_id] = gen_uid
    return gen_of, skipped, fallbacks, machine_hs


def build_dynamics(
    dgs: DgsFile,
    net: Network,
    maps: UidMaps,
    *,
    planning_file: str = "",
    network_file: str = "",
    source_file: str = "",
    limit_order: str | None = None,
    machine_data: MachineData | None = None,
    unmodeled_generator: str = "constant_power",
    fix_suspect_units: bool = False,
) -> DynamicResult:
    """Build the ``*.dyn.json`` side-car (schema v2) of a converted case."""
    sidecar = empty_sidecar(
        source_format="PowerFactory DGS",
        source_version=dgs.version or "",
        source_file=source_file,
        planning=planning_file,
        network=network_file,
        unmodeled_generator=unmodeled_generator,
    )
    unmapped = _Unmapped()
    suspect: list[dict[str, Any]] = []
    gen_of, skipped, fallbacks, machine_hs = _add_machines(
        dgs,
        net,
        maps,
        sidecar,
        unmapped,
        machine_data,
        suspect=suspect,
        fix_suspect_units=fix_suspect_units,
    )
    machines = len(gen_of)

    mapped_by_kind: dict[str, int] = defaultdict(int)
    ibr_dsl: list[dict[str, Any]] = []
    for dsl in dgs.objects("ElmDsl"):
        blk = dgs.deref(dsl, "typ_id")
        block = blk.name if blk is not None else dsl.text("typ_id")
        comp = dgs.deref(dsl, "fold_id")
        frame = _frame_name(dgs, comp)
        machine = _machine_of(dgs, dsl)
        ikey = ibr_model_key(block)
        if ikey is not None and not dsl.out_of_service:
            entry, reason = _ibr_entry(
                dgs, dsl, ikey, machine, maps, limit_order, ibr_dsl
            )
            if entry is not None:
                entry.update(block=block, frame=frame)
                ibr_dsl.append(entry)
                continue
            unmapped.add(block, frame, reason, machine.name if machine else "")
            continue
        reason = ""
        record: dict[str, Any] | None = None
        notes: list[str] = []
        key = model_key(block)
        spec = STANDARD_MODELS.get(key) if key else None
        if dsl.out_of_service:
            reason = "out of service"
        elif spec is None or key is None:
            reason = "custom / non-standard DSL model"
        else:
            params, source = dsl_parameters(dgs, dsl, limit_order)
            if not params:
                reason = source
            elif machine is None or machine.oid not in gen_of:
                reason = "no converted synchronous machine in its frame"
            else:
                mapped, missing = map_parameters(spec, params)
                if mapped is None:
                    reason = "missing parameters: " + ", ".join(missing)
                else:
                    try:
                        values, notes = controller_params(key, mapped)
                        arr = sidecar[MODELS[key].array]
                        record = make_record(
                            key,
                            len(arr) + 1,
                            dsl.name,
                            gen_of[machine.oid],
                            {k: _round(v) for k, v in values.items()},
                        )
                    except SchemaError as exc:
                        reason = str(exc)
        if record is not None and key is not None and spec is not None:
            arr = sidecar[MODELS[key].array]
            arr.append(record)
            mapped_by_kind[spec.kind] += 1
            sidecar["provenance_array"].append(
                provenance(
                    MODELS[key].array,
                    record["uid"],
                    block=block,
                    frame=frame,
                    notes=notes,
                )
            )
            continue
        unit_name = (
            machine.name
            if machine is not None
            else (comp.name if comp is not None else "")
        )
        unmapped.add(block, frame, reason, unit_name)

    unmapped_list = unmapped.sorted()
    sidecar["unmapped_array"] = unmapped_list
    return DynamicResult(
        sidecar=prune_empty(sidecar),
        machines=machines,
        machines_skipped=skipped,
        controllers_mapped={
            k: mapped_by_kind.get(k, 0) for k in ("exciter", "governor", "pss")
        },
        unmapped=unmapped_list,
        fallback_machines=fallbacks,
        suspect_units=suspect,
        ibr_dsl=ibr_dsl,
        machine_hs=machine_hs,
    )


def _ibr_entry(
    dgs: DgsFile,
    dsl: DgsObject,
    key: str,
    machine: DgsObject | None,
    maps: UidMaps,
    limit_order: str | None,
    seen: list[dict[str, Any]],
) -> tuple[dict[str, Any] | None, str]:
    """``(ibr_dsl entry, "")`` of a REGC_A / REEC_B DSL, else
    ``(None, reason)``."""
    gen = (
        maps.generator.get((machine.cls, machine.oid))
        if machine is not None and machine.cls != "ElmSym"
        else None
    )
    if machine is None or gen is None:
        return None, "no converted static generator in its frame"
    params, source = dsl_parameters(dgs, dsl, limit_order)
    if not params:
        return None, source
    mapped, ignored = ibr_parameters(key, params)
    if not mapped:
        return None, f"no {key.upper()} parameter name matched"
    if any(e["generator"] == gen and e["model"] == key for e in seen):
        return None, f"second {key.upper()} DSL of the unit (first one used)"
    return {
        "generator": gen,
        "unit": machine.name,
        "model": key,
        "dsl": dsl.name,
        "names": source,
        "params": {k: _round(v) for k, v in mapped.items()},
        "ignored": ignored,
    }, ""


def restrict_to_generators(dyn: DynamicResult, generators: set[int]) -> int:
    """Drop the records of units outside the stability network case.

    The stability case holds one synchronous island
    (:func:`pf2gtopt.stab_network.build_stab_network`): a record whose
    ``generator`` is not in it would be an unknown foreign key there.
    Dropped records are reported in ``unmapped_array`` (one entry per
    model array) and their provenance entries removed.  Returns the
    number of records dropped.
    """
    side = dyn.sidecar
    gone: set[tuple[str, int]] = set()
    for spec in MODELS.values():
        records = side.get(spec.array)
        if not records or spec.ref != "generator":
            continue
        keep = [r for r in records if r[spec.ref] in generators]
        out = [r for r in records if r[spec.ref] not in generators]
        if not out:
            continue
        gone.update((spec.array, r["uid"]) for r in out)
        if spec.kind == "machine":
            dyn.machines -= len(out)
            dyn.machines_skipped += len(out)
        else:
            dyn.controllers_mapped[spec.kind] = dyn.controllers_mapped.get(
                spec.kind, 0
            ) - len(out)
        entry = {
            "block": spec.psse,
            "frame": "",
            "reason": "outside the simulated synchronous island",
            "count": len(out),
            "units": [r["name"] for r in out],
        }
        dyn.unmapped.append(entry)
        side["unmapped_array"] = dyn.unmapped
        if keep:
            side[spec.array] = keep
        else:
            del side[spec.array]
    if gone and "provenance_array" in side:
        side["provenance_array"] = [
            p for p in side["provenance_array"] if (p["array"], p["uid"]) not in gone
        ]
    return len(gone)
