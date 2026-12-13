"""Static load models of the stability side-car from PowerFactory TypLod.

PowerFactory's general load type (``TypLod``) gives the static voltage
dependence of P and Q as three terms::

    P = P0 (aP v^kpu0 + bP v^kpu1 + (1 - aP - bP) v^kpu)
    Q = Q0 (aQ v^kqu0 + bQ v^kqu1 + (1 - aQ - bQ) v^kqu)

(DIgSILENT PowerFactory, General Load technical reference, "Load
characteristics for RMS / load flow").  Each demand of the stability
network gets one record:

* one term per side (after merging equal exponents): ``exp_load`` with
  ``np`` / ``nq``, exact;
* several terms with exponents in {0, 1, 2}: ``zip_load``, exact;
* several terms otherwise: ``exp_load`` with the exponent of equal
  dP/dV at 1 p.u. (``sum c_i k_i``), flagged as approximated;
* no ``TypLod``: the typical ZIP below, flagged (never a silent
  constant impedance, the simulator's default without a record).

The DGS export carries no frequency dependence (``kpf``): none is set.
"""

from __future__ import annotations

from collections import Counter
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.dyn_schema import MODELS, make_record, provenance

from .dgs_reader import DgsFile
from .network import Network

#: Load models of ``--load-models``: ``dgs`` (TypLod, typical where
#: missing) or ``off`` (no records: the simulator's constant impedance).
LOAD_MODES = ("dgs", "off")

#: Typical static load without data: P constant current, Q constant
#: impedance.
TYPICAL_ZIP = {"pz": 0.0, "pi": 1.0, "pp": 0.0, "qz": 1.0, "qi": 0.0, "qp": 0.0}
TYPICAL_SOURCE = (
    "typical: IEEE Task Force on Load Representation for Dynamic "
    "Performance, 'Load representation for dynamic performance analysis', "
    "IEEE Trans. Power Syst. 8(2), 1993: without data, P constant current, "
    "Q constant impedance"
)

_ZIP_EXP = {2.0: "z", 1.0: "i", 0.0: "p"}
_TOL = 1e-9


def terms(a: float, b: float, k0: float, k1: float, k: float) -> dict[float, float]:
    """``{exponent: coefficient}`` of a TypLod side (zero terms dropped,
    equal exponents merged)."""
    out: dict[float, float] = {}
    for coef, exp in ((a, k0), (b, k1), (1.0 - a - b, k)):
        if abs(coef) > _TOL:
            key = round(exp, 9)
            out[key] = out.get(key, 0.0) + coef
    return {e: c for e, c in out.items() if abs(c) > _TOL} or {0.0: 1.0}


def _equivalent(t: Mapping[float, float]) -> float:
    """The exponent of equal dP/dV at 1 p.u."""
    return sum(c * e for e, c in t.items()) / sum(t.values())


@dataclass
class LoadModel:
    """One demand's model: ``exp_load`` or ``zip_load`` with its params."""

    model: str
    params: dict[str, float]
    kind: str  # exact | approximated | typical
    note: str = ""


def classify(
    p_terms: Mapping[float, float], q_terms: Mapping[float, float]
) -> LoadModel:
    """The record of a TypLod given as P and Q terms."""
    if len(p_terms) == 1 and len(q_terms) == 1:
        return LoadModel(
            "exp_load",
            {"np": next(iter(p_terms)), "nq": next(iter(q_terms))},
            "exact",
        )
    if all(e in _ZIP_EXP for e in (*p_terms, *q_terms)):
        params = {f"{s}{letter}": 0.0 for s in "pq" for letter in _ZIP_EXP.values()}
        for side, t in (("p", p_terms), ("q", q_terms)):
            for e, c in t.items():
                params[f"{side}{_ZIP_EXP[e]}"] = c
        return LoadModel("zip_load", params, "exact")
    np_, nq = _equivalent(p_terms), _equivalent(q_terms)
    return LoadModel(
        "exp_load",
        {"np": round(np_, 6), "nq": round(nq, 6)},
        "approximated",
        "several non-ZIP terms: one exponent of equal dV-sensitivity at "
        f"1 p.u. (P {dict(p_terms)} -> {np_:.4g}, Q {dict(q_terms)} -> {nq:.4g})",
    )


def typlod_model(typ: Any) -> LoadModel:
    """The record of a ``TypLod`` DGS object."""
    p = terms(*(typ.real(k) for k in ("aP", "bP", "kpu0", "kpu1", "kpu")))
    q = terms(*(typ.real(k) for k in ("aQ", "bQ", "kqu0", "kqu1", "kqu")))
    return classify(p, q)


@dataclass
class LoadSummary:
    """Counts and MW of the load models written."""

    by_kind: Counter[str] = field(default_factory=Counter)
    mw_by_kind: dict[str, float] = field(default_factory=dict)
    by_type: Counter[str] = field(default_factory=Counter)

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready summary."""
        return {
            "demands": dict(self.by_kind),
            "mw": {k: round(v, 1) for k, v in self.mw_by_kind.items()},
            "types": dict(self.by_type),
        }


def add_load_models(
    sidecar: dict[str, Any],
    dgs: DgsFile,
    net: Network,
    demands: Iterable[Mapping[str, Any]],
) -> LoadSummary:
    """Append ``exp_load`` / ``zip_load`` records for ``demands`` (the
    stability network's ``demand_array``) to ``sidecar``."""
    by_uid = {ld.uid: ld for ld in net.loads}
    summary = LoadSummary()
    for dem in demands:
        uid = int(dem["uid"])
        load = by_uid.get(uid)
        obj = dgs.get(load.pf_id) if load is not None else None
        typ = dgs.deref(obj, "typ_id") if obj is not None else None
        if typ is not None and typ.cls == "TypLod":
            lm = typlod_model(typ)
            block = typ.name
        else:
            lm = LoadModel(
                "zip_load",
                dict(TYPICAL_ZIP),
                "typical",
                "no TypLod: " + TYPICAL_SOURCE,
            )
            block = ""
        spec = MODELS[lm.model]
        arr = sidecar.setdefault(spec.array, [])
        rec = make_record(lm.model, len(arr) + 1, str(dem["name"]), uid, lm.params)
        arr.append(rec)
        sidecar.setdefault("provenance_array", []).append(
            provenance(
                spec.array,
                rec["uid"],
                block=block or "typical ZIP",
                frame=str(dem["name"]),
                notes=[lm.note] if lm.note else None,
                fallback_params=sorted(lm.params) if lm.kind == "typical" else None,
                fallback_source=TYPICAL_SOURCE if lm.kind == "typical" else "",
            )
        )
        summary.by_kind[lm.kind] += 1
        summary.mw_by_kind[lm.kind] = summary.mw_by_kind.get(lm.kind, 0.0) + float(
            dem.get("p") or 0.0
        )
        summary.by_type[block or "typical ZIP"] += 1
    return summary
