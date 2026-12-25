# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Python mirror of the gtopt-stability ``*.dyn.json`` schema (version 2).

The C++ contracts of gtopt-stability
(``include/gtopt_stability/json/json_dynamic.hpp``, documented in its
``docs/dyn-json.md``) are the reference; this table is what the gtopt
importers (``pf2gtopt``, ``psse2gtopt``) write against.  The stability
parser is strict (exact member mapping), so a record built here must use
exactly these names.

One array per model, one record per device; parameter names are the
PSS/E names in lower case, **in PSS/E CON order** (``icons`` first, then
``cons``), so a ``.dyr`` record maps 1:1 onto a record.  A CON that is a
ratio in PSS/E is named ``a_b`` (``ta_tb`` = TA/TB).  Units: p.u. on the
machine base ``mbase``, seconds, degrees for ``thetap``.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

#: Schema version written by the importers.
DYN_SCHEMA_VERSION = 2


@dataclass(frozen=True)
class ModelSchema:
    """One model: its array, foreign key and parameter lists.

    ``icons`` / ``cons`` are the PSS/E ICON / CON names in dyr order;
    ``optional`` the parameters the stability side defaults when absent;
    ``extra`` the record members that are not dyr CONs (``mbase``,
    ``ra``, ...: they come from the network case in PSS/E).
    """

    psse: str
    array: str
    kind: str  # machine | converter | facts | electrical | plant | exciter
    # | governor | pss | load
    icons: tuple[str, ...]
    cons: tuple[str, ...]
    optional: frozenset[str] = frozenset()
    extra: tuple[str, ...] = ()
    ref: str = "generator"
    #: the ICONs of the PSS/E dyr record when they differ from ``icons``
    #: (names not in ``icons`` are read by the importer, never written to
    #: the record: REECA1's remote bus, REPCA1's measured branch)
    dyr_icons: tuple[str, ...] | None = None
    #: trailing CONs a dyr record may leave out (GGOV1 ``delt``)
    dyr_tail: int = 0

    @property
    def dyr_names(self) -> tuple[str, ...]:
        """The values of a dyr record, in order (ICONs, then CONs)."""
        icons = self.icons if self.dyr_icons is None else self.dyr_icons
        return icons + self.cons

    @property
    def params(self) -> tuple[str, ...]:
        """Every parameter member (ICONs, CONs, extras)."""
        return self.icons + self.cons + self.extra

    @property
    def required(self) -> tuple[str, ...]:
        """Parameters that must be present."""
        return tuple(p for p in self.icons + self.cons if p not in self.optional)


def _t(text: str) -> tuple[str, ...]:
    return tuple(text.split())


_MACHINE_EXTRA = _t("mbase ra swing")

#: Every model of the schema, by lower-case PSS/E name.
MODELS: dict[str, ModelSchema] = {
    "gencls": ModelSchema(
        "GENCLS",
        "gencls_array",
        "machine",
        (),
        _t("h d"),
        frozenset({"d"}),
        # infinite_inertia: PSS/E's H = 0 (an EMF of infinite inertia
        # behind ZSORCE), not gtopt's h = 0 (fixed terminal voltage)
        _t("mbase ra xdp swing infinite_inertia"),
    ),
    "genrou": ModelSchema(
        "GENROU",
        "genrou_array",
        "machine",
        (),
        _t("td0p td0pp tq0p tq0pp h d xd xq xdp xqp xdpp xl s10 s12"),
        frozenset({"d", "s10", "s12"}),
        _MACHINE_EXTRA,
    ),
    "gensal": ModelSchema(
        "GENSAL",
        "gensal_array",
        "machine",
        (),
        _t("td0p td0pp tq0pp h d xd xq xdp xdpp xl s10 s12"),
        frozenset({"d", "s10", "s12"}),
        _MACHINE_EXTRA,
    ),
    # GENROE / GENSAE: GENROU / GENSAL with exponential saturation
    "genroe": ModelSchema(
        "GENROE",
        "genroe_array",
        "machine",
        (),
        _t("td0p td0pp tq0p tq0pp h d xd xq xdp xqp xdpp xl s10 s12"),
        frozenset({"d", "s10", "s12"}),
        _MACHINE_EXTRA,
    ),
    "gensae": ModelSchema(
        "GENSAE",
        "gensae_array",
        "machine",
        (),
        _t("td0p td0pp tq0pp h d xd xq xdp xdpp xl s10 s12"),
        frozenset({"d", "s10", "s12"}),
        _MACHINE_EXTRA,
    ),
    "regca": ModelSchema(
        "REGCA1",
        "regca_array",
        "converter",
        _t("lvplsw"),
        _t(
            "tg rrpwr brkpt zerox lvpl1 volim lvpnt1 lvpnt0 iolim tfltr khv "
            "iqrmax iqrmin accel"
        ),
        frozenset({"lvplsw", "accel"}),
        _t("mbase"),
    ),
    "reeca": ModelSchema(
        "REECA1",
        "reeca_array",
        "electrical",
        _t("pfflag vflag qflag pflag pqflag"),
        _t(
            "vdip vup trv dbd1 dbd2 kqv iqh1 iql1 vref0 iqfrz thld thld2 tp "
            "qmax qmin vmax vmin kqp kqi kvp kvi vref1 tiq dpmax dpmin pmax pmin "
            "imax tpord vq1 iq1 vq2 iq2 vq3 iq3 vq4 iq4 vp1 ip1 vp2 ip2 vp3 ip3 "
            "vp4 ip4"
        ),
        frozenset(_t("pfflag vflag qflag pflag pqflag iqfrz thld thld2")),
        _t("tpfilt t_track exit_hyst rate_convention"),
        dyr_icons=_t("ireg pfflag vflag qflag pflag pqflag"),
    ),
    "reecb": ModelSchema(
        "REECB1",
        "reecb_array",
        "electrical",
        _t("pfflag vflag qflag pqflag"),
        _t(
            "vdip vup trv dbd1 dbd2 kqv iqh1 iql1 vref0 tp qmax qmin vmax vmin "
            "kqp kqi kvp kvi tiq dpmax dpmin pmax pmin imax tpord"
        ),
        frozenset(_t("pfflag vflag qflag pqflag")),
        _t("tpfilt t_track exit_hyst rate_convention"),
        dyr_icons=_t("ireg pfflag vflag qflag pqflag"),
    ),
    "repca": ModelSchema(
        "REPCA1",
        "repca_array",
        "plant",
        _t("vcflag refflag fflag"),
        _t(
            "tfltr kp ki tft tfv vfrz rc xc kc emax emin dbd1 dbd2 qmax qmin "
            "kpg kig tp fdbd1 fdbd2 femax femin pmax pmin tg ddn dup"
        ),
        frozenset(_t("vcflag refflag fflag")),
        # vref: 0 = solved at initialisation (PSS/E; not a dyr CON)
        _t("reec share busr line line_end vref tf_meter t_track exit_hyst"),
        dyr_icons=_t("ireg brfrom brto brckt vcflag refflag fflag"),
    ),
    "csvgn1": ModelSchema(
        "CSVGN1",
        "csvgn1_array",
        "facts",
        (),
        _t("k t1 t2 t3 t4 t5 rmin vmax vmin cbase"),
        frozenset(),
        _t("mbase"),
    ),
    "sexs": ModelSchema(
        "SEXS", "sexs_array", "exciter", (), _t("ta_tb tb k te emin emax")
    ),
    "ieeet1": ModelSchema(
        "IEEET1",
        "ieeet1_array",
        "exciter",
        (),
        _t("tr ka ta vrmax vrmin ke te kf tf switch e1 se1 e2 se2"),
        frozenset({"switch", "e1", "se1", "e2", "se2"}),
        _t("sat_a sat_b"),
    ),
    "esst1a": ModelSchema(
        "ESST1A",
        "esst1a_array",
        "exciter",
        _t("uel vos"),
        _t(
            "tr vimax vimin tc tb tc1 tb1 ka ta vamax vamin vrmax vrmin "
            "kc kf tf klr ilr"
        ),
        frozenset(_t("uel vos vimax vimin tc1 tb1 vamax vamin klr ilr")),
    ),
    "esst4b": ModelSchema(
        "ESST4B",
        "esst4b_array",
        "exciter",
        (),
        _t("tr kpr kir vrmax vrmin ta kpm kim vmmax vmmin kg kp ki vbmax kc xl thetap"),
        frozenset(_t("kg ki vbmax xl thetap")),
    ),
    "tgov1": ModelSchema(
        "TGOV1",
        "tgov1_array",
        "governor",
        (),
        _t("r t1 vmax vmin t2 t3 dt"),
        frozenset({"dt"}),
    ),
    "hygov": ModelSchema(
        "HYGOV",
        "hygov_array",
        "governor",
        (),
        _t("r_perm r_temp tr tf tg velm gmax gmin tw at dturb qnl"),
    ),
    "ggov1": ModelSchema(
        "GGOV1",
        "ggov1_array",
        "governor",
        _t("rselect flag"),
        _t(
            "r tpelec maxerr minerr kpgov kigov kdgov tdgov vmax vmin tact "
            "kturb wfnl tb tc teng tfload kpload kiload ldref dm ropen rclose "
            "kimw aset ka ta trate db tsa tsb rup rdown delt"
        ),
        frozenset(
            _t("rselect flag kdgov tdgov tc teng dm kimw trate db rup rdown delt")
        ),
        _t("load_limiter"),
        # PSS/E writes 33 CONs (DELT is the simulation step there)
        dyr_tail=1,
    ),
    "ieeeg1": ModelSchema(
        "IEEEG1",
        "ieeeg1_array",
        "governor",
        _t("ibus2 im2"),
        _t("k t1 t2 t3 uo uc pmax pmin t4 k1 k2 t5 k3 k4 t6 k5 k6 t7 k7 k8"),
        frozenset(_t("ibus2 im2 k2 t5 k3 k4 t6 k5 k6 t7 k7 k8")),
    ),
    # IEEE Committee Report (1973) hydro governor as PSS/E draws it
    # (gtopt-stability ieeeg3_array): CONs TG TP Uo Uc PMAX PMIN sigma
    # delta TR TW a11 a13 a21 a23
    "ieeeg3": ModelSchema(
        "IEEEG3",
        "ieeeg3_array",
        "governor",
        (),
        _t("tg tp uo uc pmax pmin sigma delta tr tw a11 a13 a21 a23"),
    ),
    "stab1": ModelSchema(
        "STAB1", "stab1_array", "pss", (), _t("k_t t t1_t3 t3 t2_t4 t4 hlim")
    ),
    "ieeest": ModelSchema(
        "IEEEST",
        "ieeest_array",
        "pss",
        _t("ics ib"),
        _t("a1 a2 a3 a4 a5 a6 t1 t2 t3 t4 t5 t6 ks lsmax lsmin vcu vcl"),
        frozenset(_t("ics ib vcu vcl")),
    ),
    "pss1a": ModelSchema(
        "PSS1A",
        "pss1a_array",
        "pss",
        _t("ics ib"),
        _t("a1 a2 t1 t2 t3 t4 t5 t6 ks vstmax vstmin vcu vcl"),
        frozenset(_t("ics ib vcu vcl")),
    ),
    "pss2a": ModelSchema(
        "PSS2A",
        "pss2a_array",
        "pss",
        _t("ics1 ib1 ics2 ib2 m n"),
        _t("tw1 tw2 t6 tw3 tw4 t7 ks2 ks3 t8 t9 ks1 t1 t2 t3 t4 vstmax vstmin"),
        frozenset(_t("ics1 ib1 ics2 ib2 m n")),
    ),
    # static load models on a demand (gtopt-stability ZipLoad / ExpLoad;
    # no PSS/E dyr record: the importer / writer never see them)
    "zip_load": ModelSchema(
        "ZIP_LOAD",
        "zip_load_array",
        "load",
        (),
        _t("pz pi pp qz qi qp"),
        frozenset(_t("pz pi pp qz qi qp")),
        ref="demand",
    ),
    "exp_load": ModelSchema(
        "EXP_LOAD",
        "exp_load_array",
        "load",
        (),
        _t("np nq"),
        extra=_t("kpf kqf frequency_form tf vlow"),
        ref="demand",
    ),
}

#: Integer members (ICONs).
INTEGER_PARAMS = frozenset(p for m in MODELS.values() for p in m.icons)

#: Order of the model arrays in a written side-car.
ARRAY_ORDER: tuple[str, ...] = tuple(m.array for m in MODELS.values())

#: Policies of ``options.unmodeled_generator``.
UNMODELED_POLICIES = (
    "error",
    "constant_power",
    "constant_current",
    "constant_impedance",
)


class SchemaError(ValueError):
    """A record that the strict stability parser would reject."""


def make_record(
    model: str, uid: int, name: str, ref_uid: int, params: dict[str, Any]
) -> dict[str, Any]:
    """A record of ``model`` with its members in schema order.

    Raises :class:`SchemaError` on an unknown or missing parameter, so a
    misspelled name never reaches the (strict) simulator.
    """
    spec = MODELS[model]
    unknown = sorted(set(params) - set(spec.params))
    if unknown:
        raise SchemaError(f"{model}: unknown parameters {', '.join(unknown)}")
    missing = [p for p in spec.required if params.get(p) is None]
    if missing:
        raise SchemaError(f"{model}: missing parameters {', '.join(missing)}")
    rec: dict[str, Any] = {"uid": uid, "name": name, spec.ref: ref_uid}
    for key in spec.params:
        value = params.get(key)
        if value is None:
            continue
        rec[key] = int(value) if key in INTEGER_PARAMS else value
    return rec


def empty_sidecar(
    *,
    source_format: str,
    source_version: str = "",
    source_file: str = "",
    planning: str = "",
    network: str = "",
    unmodeled_generator: str = "error",
) -> dict[str, Any]:
    """The metadata members of a side-car, every model array empty."""
    if unmodeled_generator not in UNMODELED_POLICIES:
        raise SchemaError(f"unmodeled_generator '{unmodeled_generator}'")
    out: dict[str, Any] = {
        "version": DYN_SCHEMA_VERSION,
        "source": {
            "format": source_format,
            "version": source_version,
            "file": source_file,
        },
        "planning": planning,
        "network": network,
        "options": {"unmodeled_generator": unmodeled_generator},
    }
    for array in ARRAY_ORDER:
        out[array] = []
    out["provenance_array"] = []
    out["unmapped_array"] = []
    # data repairs of the network case: element, uid, name, kind, detail
    out["network_repair_array"] = []
    return out


def provenance(
    array: str,
    uid: int,
    *,
    block: str = "",
    frame: str = "",
    notes: list[str] | None = None,
    fallback_params: list[str] | None = None,
    fallback_source: str = "",
) -> dict[str, Any]:
    """A ``provenance_array`` entry (empty members omitted)."""
    out: dict[str, Any] = {"array": array, "uid": uid}
    if block:
        out["block"] = block
    if frame:
        out["frame"] = frame
    if notes:
        out["notes"] = list(notes)
    if fallback_params:
        out["fallback_params"] = list(fallback_params)
        out["fallback_source"] = fallback_source
    return out


def prune_empty(sidecar: dict[str, Any]) -> dict[str, Any]:
    """Drop empty model arrays (the stability parser accepts both)."""
    return {
        k: v
        for k, v in sidecar.items()
        if not (k.endswith("_array") and isinstance(v, list) and not v)
    }
