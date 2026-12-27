# -*- coding: utf-8 -*-

"""Irrigation-model variants: the agreement texts versus PLP.

The Laja and Maule transforms model each agreement mechanism in the
form closest to the agreement TEXT by default.  Where PLP (CEN65
``genpdlajam.f`` / ``genpdmaule.f`` / ``FijaMaule``) implements a
mechanism differently, the PLP form stays reachable.

Selection, from the canonical ``laja.json`` / ``maule.json``:

* ``irrigation_model``: ``"agreement"`` (default) or ``"plp"``
  (``"legacy"`` is an alias of ``"plp"``) picks the variant of every
  item at once;
* ``irrigation_options``: ``{item: value}`` overrides single items
  (``plp2gtopt --irrigation-option ITEM=VALUE``).

Each item lists the value of both models plus any extra value that
keeps an earlier gtopt behaviour reachable.  The numeric items of
:data:`NUMERIC_ITEMS` (Laguna del Maule zone thresholds in hm3, the
Laja electric cost in USD/hm3) take a number instead of a choice and
are unset unless given.  The difference table that
justifies every default is in ``docs/irrigation-agreements.md`` §10.6.
"""

from __future__ import annotations

import math
from collections.abc import Mapping
from dataclasses import dataclass
from typing import Any

#: Canonical model names.
AGREEMENT = "agreement"
PLP = "plp"
MODELS = (AGREEMENT, PLP)
#: Accepted spellings of the model names.
MODEL_ALIASES = {
    "agreement": AGREEMENT,
    "text": AGREEMENT,
    "clean": AGREEMENT,
    "plp": PLP,
    "legacy": PLP,
}


#: ``rules_mode`` values (owner 2026-12-06, "hard first"): binding
#: agreement rules are HARD rows (SDDP feasibility cuts handle the dry
#: states) and PLP steering costs that are not agreement terms are
#: dropped; ``legacy`` keeps the earlier output unchanged.  Same names
#: as ``plp2gtopt --rules-mode``.
HARD_FIRST = "hard_first"
LEGACY_RULES = "legacy"
RULES_MODES = (HARD_FIRST, LEGACY_RULES)
DEFAULT_RULES_MODE = HARD_FIRST
#: ``infeasible_rules``: a rule no operation can meet is clipped to the
#: deliverable level (``adjust``) or kept hard at that level with a
#: small tie-breaker on the remainder (``split``).
INFEASIBLE_RULES = ("adjust", "split")
DEFAULT_INFEASIBLE_RULES = "adjust"
#: Tie-breaker on the undeliverable remainder under ``split``
#: [$/(m³/s·h) for flows].
DEFAULT_RULE_SPLIT_COST = 0.1


@dataclass(frozen=True)
class RulesPolicy:
    """Resolved hard-first settings of one agreement."""

    mode: str
    infeasible_rules: str
    split_cost: float

    @property
    def hard_first(self) -> bool:
        """True under ``rules_mode = hard_first``."""
        return self.mode == HARD_FIRST

    @property
    def split(self) -> bool:
        """True under ``infeasible_rules = split``."""
        return self.infeasible_rules == "split"


def resolve_rules(cfg: Mapping[str, Any]) -> RulesPolicy:
    """Resolve ``rules_mode`` / ``infeasible_rules`` / ``rule_split_cost``.

    Unset (``None``) values take the defaults (hard_first, adjust, 0.1).
    """
    mode = cfg.get("rules_mode")
    mode = DEFAULT_RULES_MODE if mode is None else str(mode).strip().lower()
    if mode not in RULES_MODES:
        raise ValueError(f"unknown rules_mode {mode!r}: expected one of {RULES_MODES}")
    infeasible = cfg.get("infeasible_rules")
    infeasible = (
        DEFAULT_INFEASIBLE_RULES
        if infeasible is None
        else str(infeasible).strip().lower()
    )
    if infeasible not in INFEASIBLE_RULES:
        raise ValueError(
            f"unknown infeasible_rules {infeasible!r}: expected one of"
            f" {INFEASIBLE_RULES}"
        )
    cost = cfg.get("rule_split_cost")
    split_cost = DEFAULT_RULE_SPLIT_COST if cost is None else float(cost)
    if not math.isfinite(split_cost) or split_cost < 0.0:
        raise ValueError(f"rule_split_cost must be a finite value >= 0, got {cost!r}")
    return RulesPolicy(mode=mode, infeasible_rules=infeasible, split_cost=split_cost)


#: ``irrigation_sign_form`` values (owner 2026-12-23).  ``balance_cost``
#: writes every agreement state as a remaining balance (reservoir sign:
#: more state, lower or equal future cost) and every objective term as
#: a cost >= 0: the anticipado up-counter becomes the remaining
#: allowance, unused rights are always forfeitable, the Maule
#: irrigation rewards become shortfall costs (their constant is
#: reported in ``<artifact>_sign_form.json``, never put in the LP).
#: ``legacy`` keeps the earlier output byte for byte.
BALANCE_COST = "balance_cost"
LEGACY_SIGN_FORM = "legacy"
SIGN_FORMS = (BALANCE_COST, LEGACY_SIGN_FORM)


def resolve_sign_form(cfg: Mapping[str, Any]) -> str:
    """Resolve ``irrigation_sign_form`` of *cfg*.

    An explicit value wins.  Unset: ``balance_cost`` when ``method`` is
    a cascade (``cascade``, ``cascade-reduced``: the early levels drop
    the agreement files, a pure relaxation only in this form), else
    ``legacy``.
    """
    form = cfg.get("irrigation_sign_form")
    if form is None:
        method = str(cfg.get("method") or "").strip().lower()
        return BALANCE_COST if method.startswith("cascade") else LEGACY_SIGN_FORM
    form = str(form).strip().lower()
    if form not in SIGN_FORMS:
        raise ValueError(
            f"unknown irrigation_sign_form {form!r}: expected one of {SIGN_FORMS}"
        )
    return form


def check_balance_cost_entities(
    artifact: str,
    flow_rights: list[dict[str, Any]],
    volume_rights: list[dict[str, Any]],
    exempt_volume_rights: tuple[str, ...] = (),
    *,
    keep_unused: bool = False,
) -> None:
    """Raise ``ValueError`` when a ``balance_cost`` invariant fails.

    * no FlowRight carries a positive ``uvalue`` (a reward) or a
      negative ``fcost``;
    * every VolumeRight with ``ecost > 0`` (a holding cost) has
      ``forfeit: true``, which neutralises it, unless *keep_unused*
      (``unused_rights = keep``: PLP's equality ledgers, where a stored
      right pays its holding cost until it is used or lost);
    * no VolumeRight is an up-counter (``reset_value: 0`` on a
      non-economy ledger, or the source of a ``reset_debit_right``
      not in ``reset_debit_mode: remaining``), except the documented
      *exempt_volume_rights*;
    * no VolumeRight has a negative ``ecost``.
    """

    def _values(value: Any) -> list[float]:
        if value is None:
            return []
        if isinstance(value, (int, float)):
            return [float(value)]
        if isinstance(value, list):
            out: list[float] = []
            for item in value:
                out.extend(_values(item))
            return out
        return []  # file-backed schedule: not checked here

    errors: list[str] = []
    for fr in flow_rights:
        name = fr.get("name")
        if any(v > 0.0 for v in _values(fr.get("uvalue"))):
            errors.append(f"FlowRight {name}: positive uvalue (a reward)")
        if any(v < 0.0 for v in _values(fr.get("fcost"))):
            errors.append(f"FlowRight {name}: negative fcost")
    for vr in volume_rights:
        name = str(vr.get("name"))
        ecosts = _values(vr.get("ecost"))
        if any(v < 0.0 for v in ecosts):
            errors.append(f"VolumeRight {name}: negative ecost")
        if (
            not keep_unused
            and any(v > 0.0 for v in ecosts)
            and vr.get("forfeit") is not True
        ):
            errors.append(
                f"VolumeRight {name}: ecost > 0 (a holding cost) needs forfeit"
            )
        if name in exempt_volume_rights:
            continue
        if vr.get("purpose") != "economy" and vr.get("reset_value") == 0:
            errors.append(f"VolumeRight {name}: up-counter (reset_value 0)")
        if vr.get("reset_debit_right") is not None and (
            vr.get("reset_debit_mode") != "remaining"
        ):
            errors.append(
                f"VolumeRight {name}: debits the up-counter"
                f" {vr['reset_debit_right']} (reset_debit_mode != remaining)"
            )
    if errors:
        raise ValueError(
            f"{artifact}: irrigation_sign_form = balance_cost violated: "
            + "; ".join(errors)
        )


@dataclass(frozen=True)
class IrrigationItem:
    """One agreement mechanism whose PLP form differs from the text."""

    name: str
    agreement: str
    plp: str
    choices: tuple[str, ...]
    summary: str


#: Every selectable item.  Values are the per-item option values.
ITEMS: dict[str, IrrigationItem] = {
    item.name: item
    for item in (
        IrrigationItem(
            "first_stage_reset",
            agreement="keep",
            plp="keep",
            choices=("keep", "provision"),
            summary=(
                "a horizon that starts in the reset month of a rights "
                "ledger: keep the initial balance of the case (keep; PLP "
                "resets only for IEta > 1) | re-provision the ledger at the "
                "first stage (provision, gtopt before 2026-12-23)"
            ),
        ),
        IrrigationItem(
            "laja_reserve_economy",
            agreement="cancel",
            plp="cancel",
            choices=("cancel", "carry"),
            summary=(
                "1958 mode only: reserve economies (IVERF) cancelled when "
                "the lake rises above the lower cushion (1958 cl. 6 and "
                "PLP FijaLaja) | carry (gtopt before 2026-12)"
            ),
        ),
        IrrigationItem(
            "laja_forced_flows",
            agreement="ignore",
            plp="apply",
            choices=("ignore", "apply"),
            summary=(
                "plplajam NumCaudalToro forced El Toro flows: ignore (not "
                "agreement terms) | apply (fix the stage average of El "
                "Toro, drop the riego cap in those stages, "
                "genpdlajam.f:290/761)"
            ),
        ),
        IrrigationItem(
            "laja_district_deficit",
            agreement="stage_average",
            plp="stage_average",
            choices=("per_block", "stage_average"),
            summary=(
                "Laja district demand and deficit: per_block | "
                "stage_average (delivery free over the blocks, deficit on "
                "the average, genpdlajam.f:302)"
            ),
        ),
        IrrigationItem(
            "laja_delivery_shape",
            agreement="per_block",
            plp="per_block",
            choices=("per_block", "stage_uniform"),
            summary=(
                "Laja irrigation deliveries over the blocks of a stage: "
                "per_block (free, genpdlajam.f:302) | stage_uniform (one "
                "constant flow per stage, as PLP does in the Maule); the "
                "Maule twin is res105_shape"
            ),
        ),
        IrrigationItem(
            "laja_districts",
            agreement="all",
            plp="plp",
            choices=("all", "plp"),
            summary=(
                "Laja irrigation districts (plplajam.dat retiros): all "
                "(every district, with or without an injection central) "
                "| plp (drop the districts with a blank injection, as "
                "PLP's reader does, leelajam.f:290 -- in the CEN data "
                "only RieSaltos is left)"
            ),
        ),
        IrrigationItem(
            "laja_mixed_generation",
            agreement="until_november",
            plp="riego_cap",
            choices=("until_november", "riego_cap"),
            summary=(
                "Laja mixed right (lower zone, 30 hm3) outside the riego "
                "season: until_november (the unused mixed volume may go to "
                "generation from May to 30 Nov, 2017 Acuerdo Art. 1 b: "
                "laja_der_mixto leaves the riego-side cap in those stages) "
                "| riego_cap (always inside qdrh + qdmh + qgah <= qdefm, "
                "genpdlajam.f:289-296, so with qdefm = 0 in May-Aug it is "
                "never used for generation)"
            ),
        ),
        IrrigationItem(
            "laja_electric_cost",
            agreement="none",
            plp="plp",
            choices=("none", "plp"),
            summary=(
                "Laja electric-right usage cost: none (the 2017 Acuerdo "
                "Art. 3 c puts no restriction on extraction rates or "
                "months, and no agreement prices the electric volumes; "
                "laja_electric_cost_usd_hm3 sets an explicit uniform cost "
                "instead) | plp (plplajam.dat CQVar(IQDE) x the monthly "
                "factors, 1150 USD/(m3/s*h) x 1.5 = 479,167 USD/hm3 in "
                "Dec-Jan in the CEN data, genpdlajam.f:163-165)"
            ),
        ),
        IrrigationItem(
            "maule_deficit_inflow",
            agreement="hydrology",
            plp="hydrology",
            choices=("mean", "hydrology"),
            summary=(
                "hoya-intermedia inflow of the Maule irrigation deficit: "
                "mean (one series, mean of the hydrologies) | hydrology "
                "(the inflow of each scenario and aperture, GetQsMaule, "
                "genpdmaule.f:597-634)"
            ),
        ),
        IrrigationItem(
            "laja_qdefm_inflow",
            agreement="hydrology",
            plp="hydrology",
            choices=("mean", "hydrology"),
            summary=(
                "hoya-intermedia inflow of the Laja net lake requirement "
                "(qdefm): mean (one series, mean of the hydrologies) | "
                "hydrology (the inflow of each scenario and aperture, "
                "GetQsLajaM, genpdlajam.f:403-473)"
            ),
        ),
        IrrigationItem(
            "laja_primary_target",
            agreement="hydrology",
            plp="hydrology",
            choices=("mean", "hydrology"),
            summary=(
                "Laja first-irrigators (1o_reg) demand: mean (netted by the "
                "mean hoya-intermedia inflow) | hydrology (min(QP, QFiltHist "
                "+ QHoya) of each scenario and aperture, the deficit priced "
                "against it like PLP qrhr, genpdlajam.f:448-467 / 302-309)"
            ),
        ),
        IrrigationItem(
            "unused_rights",
            agreement="forfeit",
            plp="keep",
            choices=("forfeit", "keep"),
            summary=(
                "unused Laja / Maule rights: forfeit (free disposal at any "
                "stage) | keep (lost only at the reset, PLP ledger rows "
                "are equalities, genpdlajam.f:229-252)"
            ),
        ),
        IrrigationItem(
            "maule_reserve_rows",
            agreement="month_end",
            plp="stage_end",
            choices=("per_block", "stage_end", "month_end"),
            summary=(
                "Laguna del Maule extraordinary reserve and ordinary-reserve "
                "ledgers: per_block (the volume and the balances hold in "
                "every block, accrual <= the share of the inflow; on a "
                "typical day a shortage at its start is repeated every day "
                "of the month, which multiplies the water value) | "
                "stage_end (PLP: one row per stage on the final volume, use "
                "and accrual of the whole stage, accrual = the share of the "
                "inflow, genpdmaule.f:300-329) | month_end (stage_end, with "
                "the lake floor only in the stage that closes a month: the "
                "same with monthly stages, free inside the month with "
                "weekly ones)"
            ),
        ),
        IrrigationItem(
            "maule_reserve_ledger",
            agreement="reserve_start",
            plp="reserve_start",
            choices=("reserve_start", "accrue"),
            summary=(
                "ordinary-reserve rights: reserve_start (20/80 % of the "
                "full ordinary reserve when the lake enters it, then of "
                "the inflows; 1947 art. 3b/5b) | accrue (gtopt 2026-11: "
                "accrual in every regime, January provision 0 in the "
                "normal regime)"
            ),
        ),
        IrrigationItem(
            "invernada_rule",
            agreement="always",
            plp="plp_flags",
            choices=("always", "plp_flags"),
            summary=(
                "La Invernada release >= natural inflow in deficit stages "
                "(1947 art. 8): always | plp_flags (RelaxInvern drops it, "
                "NoDesembInv blocks releases above the inflow in the "
                "ordinary regime)"
            ),
        ),
        IrrigationItem(
            "invernada_relaxation",
            agreement="elastic",
            plp="plp",
            choices=("elastic", "plp"),
            summary=(
                "How the 1947 art. 8 La Invernada rule stays feasible: "
                "elastic (gtopt: the rule is always emitted; water spilled "
                "from La Invernada passes the inflow on like turbined "
                "water; only the rest may be stored, priced at VOLL x the "
                "energy factor of the Invernada chain, the SDDP elastic-"
                "penalty convention; releasing more than the inflow is "
                "free) | plp (PLP: RelaxInvern = T switches the rule off, "
                "IQNINV <=; CostoEmbalsar / CostoNoEmbalsar steering costs)"
            ),
        ),
        IrrigationItem(
            "invernada_excess",
            agreement="physical",
            plp="off",
            choices=("physical", "off"),
            summary=(
                "1947 art. 8 La Invernada deficit-stage release, capped by "
                "what can physically pass: physical (storing the inflow the "
                "tunnel cannot carry, max(0, inflow - tunnel capacity) per "
                "scenario / aperture, is free (no fixed filtration taken "
                "off: a dry lake does not seep); only "
                "the rest pays the storing price) | off (every stored "
                "m3/s pays, as PLP CostoEmbalsar)"
            ),
        ),
        IrrigationItem(
            "invernada_economy",
            agreement="upper_portion",
            plp="plp_flags",
            choices=("upper_portion", "plp_flags", "none"),
            summary=(
                "Invernada economias (1947 art. 8, PLP IVMDEIF/IQMEI): "
                "upper_portion (usable only in the normal regime, 2021 "
                "Supreme Court ruling; carried over) | plp_flags "
                "(EconInvernUsoEnReserva / AcumAnual / Costo / Activas) "
                "| none (gtopt 2026-11)"
            ),
        ),
        IrrigationItem(
            "res105_shortfall",
            agreement="net",
            plp="plp",
            choices=("net", "plp"),
            summary=(
                "Res. 105 district shortfall price: net (CostoRiegoNS105 "
                "+ ValorRiego105, no profit on undelivered water) | plp "
                "(CostoRiegoNS105 only, genpdmaule.f:536)"
            ),
        ),
        IrrigationItem(
            "operation_tables",
            agreement="tables",
            plp="tables",
            choices=("rules", "tables"),
            summary=(
                "Values set between stages (regime, reserve rights, "
                "irrigation deficit, La Invernada class, Laja rights): "
                "tables (operation_table_array, computed from the stage-start "
                "state and each hydrology's inflow as FijaMaule / FijaLajaM "
                "do) | rules (stage-start bound rules, calendar resets and "
                "inflow rules; each month's use of a granted right is also "
                "capped at the rule of the stage-start volume, without the "
                "inflow share of the month)"
            ),
        ),
        IrrigationItem(
            "grant_volume_slope",
            agreement="cut",
            plp="none",
            choices=("cut", "none"),
            summary=(
                "SDDP cuts of the stage that grants a right from the lake "
                "volume (Laguna del Maule in January and on entering the "
                "ordinary reserve, Laja in December), operation_tables = "
                "tables only: cut (the grant keeps its slope with the "
                "volume, as VolumeRight.start_set_volume / start_set_slope) "
                "| none (the grant is a constant of the stage, as PLP: the "
                "lake is undervalued before the grant and the cut is not "
                "valid at larger volumes)"
            ),
        ),
        IrrigationItem(
            "maule_reserve_electric",
            agreement="once_a_year",
            plp="each_entry",
            choices=("once_a_year", "each_entry"),
            summary=(
                "Electric 20 % of the ordinary reserve when the lake enters "
                "it again within a calendar year, operation_tables = tables "
                "only: once_a_year (1947 art. 5 b: only the inflow share is "
                "added) | each_entry (granted again on every entry, "
                "genpdmaule.f:802-810)"
            ),
        ),
        IrrigationItem(
            "maule_flow_caps",
            agreement="agreement",
            plp="plp",
            choices=("agreement", "plp"),
            summary=(
                "Maule rights flow caps: agreement (compensation <= "
                "GastoElecDiaMax, art. 4; irrigation <= monthly curve x "
                "GastoRiegoMax, art. 2) | plp (DINFTY in season / in the "
                "normal regime; GastoElecDiaMax on the stage average, not "
                "per block; ordinary rights open below the extraordinary "
                "threshold, FijaMaule)"
            ),
        ),
        IrrigationItem(
            "maule_monthly_electric",
            agreement="all_electric",
            plp="plp",
            choices=("all_electric", "plp"),
            summary=(
                "Maule monthly 25 m3/s ENDESA counter (1947 art. 4: every "
                "electric extraction): all_electric (normal + ordinary + "
                "compensation + Invernada economias) | plp (normal + "
                "ordinary only, IVMGEMF, genpdmaule.f:268-272)"
            ),
        ),
        IrrigationItem(
            "maule_irrigation_cap",
            agreement="deficit",
            plp="none",
            choices=("deficit", "none"),
            summary=(
                "Maule irrigation-labelled release (qmnr + qmor <= qdrah): "
                "deficit (qdrah <= QDefRiego, 1947 art. 2/3: the lake only "
                "completes the river deficit, so lake water beyond it can "
                "not be booked as irrigation and escape ENDESA's limits) "
                "| none (qdrah bounded below only, genpdmaule.f:404-416)"
            ),
        ),
        IrrigationItem(
            "maule_irrigation_cap_inflow",
            agreement="hydrology",
            plp="mean",
            choices=("mean", "hydrology"),
            summary=(
                "QDefRiego of the maule_irrigation_cap = deficit row: mean "
                "(one series, mean of the hydrologies) | hydrology (the "
                "deficit max(QRiego - QHoyaInter, 0) of each scenario and "
                "aperture, GetQsMaule, genpdmaule.f:597-634; needs a gtopt "
                "with FlowRight.fmax_rule)"
            ),
        ),
        IrrigationItem(
            "maule_reward_mode",
            agreement="deficit_capped",
            plp="plp",
            choices=("deficit_capped", "plp"),
            summary=(
                "Maule irrigation rewards (ValorRiegoMaule on qmnr / qmor, "
                "ValorRiego105 on qa105): deficit_capped (each reward at "
                "most the shortfall cost of its account, CostoRiegoNSMaule "
                "/ CostoRiegoNS105: a Maule release above the irrigation "
                "deficit max(QDefRiego - qinv, 0) earns nothing) | plp "
                "(1100 against 1000: every release, needed or not, earns "
                "the difference, genpdmaule.f:404-416, 523-525)"
            ),
        ),
        IrrigationItem(
            "res105_shape",
            agreement="per_block",
            plp="stage_uniform",
            choices=("per_block", "stage_uniform"),
            summary=(
                "Res. 105 delivery over the blocks of a stage: per_block "
                "(free, stage balance only) | stage_uniform (one constant "
                "flow per stage, PLP qa105 / qri, genpdmaule.f:476-487); "
                "the Laja twin is laja_delivery_shape"
            ),
        ),
        IrrigationItem(
            "offtake_requirement",
            agreement="available",
            plp="priced",
            choices=("available", "priced"),
            summary=(
                "Laja and Maule irrigation deliveries: available (hard, no "
                "price: at least the smaller of the right and the water "
                "available for it -- the stage's own inflow and seepage plus "
                "what the agreement lets the irrigators take from the lake -- "
                "set by an operation table; needs operation_tables = tables "
                "and the balance_cost sign form, else priced) | priced (the "
                "right as a target, its shortfall charged at the "
                "plpmaulen.dat / plplajam.dat cost, as PLP)"
            ),
        ),
        IrrigationItem(
            "maule_lake_supply",
            agreement="res105",
            plp="res105",
            choices=("res105", "convenio_1947"),
            summary=(
                "how far Laguna del Maule completes the river in the irrigation "
                "season: res105 (up to the larger of the Res. 105 curve and "
                "the 1947 monthly table; PLP leaves the irrigation release "
                "open in the season and rewards the delivery up to the "
                "Res. 105 curve, genpdmaule.f:526, 819-831) | convenio_1947 "
                "(only up to the 1947 art. 2 table; a Res. 105 curve above it "
                "gets the natural flow).  Out of the season the lake gives "
                "nothing, as PLP.  The texts do not settle it"
            ),
        ),
        IrrigationItem(
            "maule_shortage_spread",
            agreement="none",
            plp="none",
            choices=("season", "none"),
            summary=(
                "offtake_requirement = available, Laguna del Maule in its "
                "reserve portion: season (the lake's part of the irrigation "
                "is reduced from the start of the season so that the "
                "remaining right lasts to its end, PLP friego_corr, "
                "genpdmaule.f:612-640) | none (served in full until the right "
                "ends; the CEN data keep that factor off).  The 1947 text "
                "does not say how a shortage is shared between months"
            ),
        ),
        IrrigationItem(
            "maule_undelivered",
            agreement="none",
            plp="data",
            choices=("none", "price", "reserve", "data"),
            summary=(
                "offtake_requirement = available: how the plan looks after "
                "the Res. 105 irrigation of the coming dry months, on top of "
                "the hard delivery of each stage: none (no agreement asks La "
                "Invernada to keep water for it; 1 USD/hm3 not delivered, as "
                "in reserve, only breaks ties) | price (each m3 not "
                "delivered costs 140 000 USD/hm3, about the smallest price "
                "that keeps water in a dry year; another one with "
                "maule_undelivered_price_usd_hm3; a modelling price, not a "
                "real cost) | reserve (hard: La Invernada only "
                "releases for generation what is above the irrigation "
                "expected to be missing until the end of the season less what "
                "Laguna del Maule can give with its volume, and what it keeps "
                "is delivered in the deficit stages) | data (the "
                "plpmaulen.dat price, as PLP)"
            ),
        ),
        IrrigationItem(
            "maule_shortage_price",
            agreement="once",
            plp="twice",
            choices=("once", "twice"),
            summary=(
                "offtake_requirement = priced under balance_cost: the Maule "
                "shortage is charged on the Res. 105 delivery only, plus the "
                "part of the 1947 deficit above the Res. 105 curve (once) | "
                "on the Res. 105 delivery and again on the 1947 irrigation "
                "account qdrah (twice, PLP CostoRiegoNSMaule, "
                "genpdmaule.f:523-526)"
            ),
        ),
        IrrigationItem(
            "maule_canelon_cost",
            agreement="none",
            plp="plp",
            choices=("none", "plp"),
            summary=(
                "price of the Canelon intake flow: none (no agreement asks "
                "for it) | plp (CostoCanelon of plpmaulen.dat, "
                "genpdmaule.f:186-202)"
            ),
        ),
        IrrigationItem(
            "maule_offtake_slack",
            agreement="none",
            plp="plp",
            choices=("plp", "sur123scdz", "all", "none"),
            summary=(
                "Res. 105 offtakes with a deficit slack: plp (only those "
                "flagged in plpmaulen.dat HolgRiego; in the CEN data only "
                "Melado, so every share falls to 0 when one offtake has no "
                "water, e.g. Sur123SCDZ in March with COLBUN out) | "
                "sur123scdz (also RieSur123SCDZ, priced like the others; not "
                "enough with COLBUN out, RieMolinosOtros is fed through it) | "
                "all (every offtake, so one canal without water does not "
                "cancel the Res. 105 delivery of the rest) | "
                "none (no priced deficit: exact shares; an offtake fed only by "
                "its own river, e.g. Melado, takes the least of its share, "
                "its canal and the river inflow of the hydrology; "
                "COLBUN out in an irrigation stage only gives a warning)"
            ),
        ),
        IrrigationItem(
            "agreement_requirements",
            agreement="warning",
            plp="warning",
            choices=("warning", "error"),
            summary=(
                "What the case data must meet for the agreement to work "
                "(COLBUN in service in the stages with Res. 105 irrigation; "
                "a known river and canal of a hard offtake): warning "
                "(report and go on) | error (critical: the conversion stops "
                "and writes no case, so nothing runs)"
            ),
        ),
        IrrigationItem(
            "anchor_spill",
            agreement="generation",
            plp="generation_spill",
            choices=("generation", "generation_spill"),
            summary=(
                "Maule / Invernada partition anchor: generation (spilled "
                "water serves no right) | generation_spill (PLP qg + qv, "
                "genpdmaule.f:75-103)"
            ),
        ),
        IrrigationItem(
            "maule_zone_thresholds",
            agreement="curve2025",
            plp="plp",
            choices=("plp", "design1947", "curve2025"),
            summary=(
                "Laguna del Maule zone thresholds: curve2025 (upper / "
                "intermediate boundary 670 hm3 under the DGA capacity curve "
                "adopted in January 2026, JVRM Memoria 2025-26 p. 67; the "
                "document defines no lower boundary, so the extraordinary "
                "reserve follows PLP's plpmaulen.dat, 170 hm3 in the CEN "
                "data) | plp (plpmaulen.dat VReservaExtraord / "
                "VReservaOrdinaria, 170 + 460 = 630 hm3 in the CEN 2026-11 "
                "data) | design1947 (1947 art. 1 volumes at full "
                "irrigation development: 170 + 500 = 670 hm3).  "
                "Per-threshold overrides: "
                "maule_extraordinary_hm3, maule_ordinary_hm3, "
                "maule_upper_min_hm3"
            ),
        ),
        IrrigationItem(
            "maule_savings",
            agreement="model",
            plp="none",
            choices=("model", "none"),
            summary=(
                "2025 Colbun savings/return and DOH-Enel agreements "
                "(--maule-agreements): model | none (PLP has no savings "
                "ledger; only the Colbun minimum trajectory of "
                "plpminembh.dat stands in)"
            ),
        ),
        IrrigationItem(
            "maule_savings_return",
            agreement="hard",
            plp="hard",
            choices=("hard", "soft"),
            summary=(
                "irrigation_sign_form = balance_cost only: the A25 savings "
                "return plan (§4.a Periodo de Devolución) as hard rows with "
                "a balance floor S.efin >= return still due - deposits to "
                "come, no penalty (hard) | a target whose shortfall is "
                "priced at the irrigation value, no floor (soft)"
            ),
        ),
    )
}


#: Numeric per-threshold overrides [hm3] of the Laguna del Maule zones,
#: on PLP's useful-volume axis (volume above VEmbalseUtilMin).  They are
#: unset unless given and win over ``maule_zone_thresholds``.
NUMERIC_ITEMS: dict[str, str] = {
    "maule_extraordinary_hm3": (
        "top of the extraordinary reserve (lower portion) [hm3]"
    ),
    "maule_ordinary_hm3": (
        "size of the ordinary reserve (intermediate portion) [hm3]; "
        "upper boundary = extraordinary + ordinary"
    ),
    "maule_upper_min_hm3": (
        "upper / intermediate boundary [hm3] (bottom of the upper portion)"
    ),
    "laja_electric_cost_usd_hm3": (
        "uniform usage cost of the Laja electric right [USD/hm3], every "
        "month; wins over laja_electric_cost (default: unset = 0 under "
        "none)"
    ),
    "maule_reserve_coverage": (
        "maule_undelivered = reserve: share of the hydrologies whose missing "
        "irrigation the reserve covers, 0 to 1; 1 = the driest (default: 1)"
    ),
    "maule_undelivered_price_usd_hm3": (
        "price of the undelivered Res. 105 irrigation [USD/hm3] instead of "
        "the one of maule_undelivered; 0 also removes the 1 USD/hm3 that "
        "breaks ties (default: unset)"
    ),
}

#: The numeric items that move a zone of the Laguna del Maule.
_ZONE_ITEMS = ("maule_extraordinary_hm3", "maule_ordinary_hm3", "maule_upper_min_hm3")

#: 1947 Convenio art. 1: lower portion 170 hm3, intermediate 500 hm3 at
#: the full 200 m3/s irrigation development (art. 2 reduces it by 4 hm3
#: per m3/s not developed).
DESIGN_1947_EXTRAORDINARY_HM3 = 170.0
DESIGN_1947_ORDINARY_HM3 = 500.0
#: Upper / intermediate boundary under the DGA capacity curve adopted in
#: January 2026 (JVRM Memoria Anual 2025-2026: the lake at 670 hm3 on
#: 31 Mar 2026 "coincides with" the boundary).  The agreement-model
#: default (owner 2026-12-22: a post-2012 document wins over PLP data);
#: the source is cited, not redistributed.
CURVE_2025_UPPER_MIN_HM3 = 670.0


@dataclass(frozen=True)
class MauleZoneThresholds:
    """Resolved Laguna del Maule zone thresholds [hm3, useful volume]."""

    extraordinary: float
    upper_min: float
    source: str

    @property
    def ordinary(self) -> float:
        """Size of the ordinary reserve (intermediate portion)."""
        return self.upper_min - self.extraordinary


def maule_zone_thresholds(
    variant: Mapping[str, str],
    data_extraordinary: float,
    data_ordinary: float,
) -> MauleZoneThresholds:
    """Resolve the zone thresholds from *variant* and the PLP data.

    ``maule_zone_thresholds`` picks the base pair (extraordinary top,
    ordinary size): ``plp`` the data, ``design1947`` 170 / 500 and
    ``curve2025`` the data extraordinary top with the upper boundary at
    670 hm3.  Then ``maule_extraordinary_hm3`` replaces the
    extraordinary top (the ordinary size of the base is kept, except
    under ``curve2025``, whose upper boundary is the fixed value),
    ``maule_upper_min_hm3`` the upper boundary, and
    ``maule_ordinary_hm3`` sets the upper boundary to extraordinary +
    ordinary.  Giving both upper and ordinary is accepted only when
    they agree.
    """
    mode = variant.get("maule_zone_thresholds", "plp")
    if mode == "design1947":
        ext = DESIGN_1947_EXTRAORDINARY_HM3
        size = DESIGN_1947_ORDINARY_HM3
    else:
        ext = float(data_extraordinary)
        size = float(data_ordinary)
    upper = CURVE_2025_UPPER_MIN_HM3 if mode == "curve2025" else ext + size
    overrides = {k: float(v) for k, v in variant.items() if k in _ZONE_ITEMS}
    if "maule_extraordinary_hm3" in overrides:
        ext = overrides["maule_extraordinary_hm3"]
        if mode != "curve2025":
            upper = ext + size
    if "maule_upper_min_hm3" in overrides:
        upper = overrides["maule_upper_min_hm3"]
    if "maule_ordinary_hm3" in overrides:
        from_ord = ext + overrides["maule_ordinary_hm3"]
        if "maule_upper_min_hm3" in overrides and abs(from_ord - upper) > 1e-9:
            raise ValueError(
                "irrigation options maule_ordinary_hm3 and maule_upper_min_hm3"
                f" disagree: {ext:g} + {overrides['maule_ordinary_hm3']:g}"
                f" != {upper:g}"
            )
        upper = from_ord
    if upper <= ext:
        raise ValueError(
            f"Laguna del Maule upper boundary {upper:g} hm3 must exceed the"
            f" extraordinary reserve {ext:g} hm3"
        )
    source = f"{mode}+overrides" if overrides else mode
    return MauleZoneThresholds(extraordinary=ext, upper_min=upper, source=source)


def normalize_model(value: Any) -> str:
    """Return the canonical model name of *value* (``None`` → agreement)."""
    if value is None:
        return AGREEMENT
    key = str(value).strip().lower()
    if key not in MODEL_ALIASES:
        raise ValueError(
            f"unknown irrigation_model {value!r}: expected one of "
            f"{sorted(MODEL_ALIASES)}"
        )
    return MODEL_ALIASES[key]


def parse_option(text: str) -> tuple[str, str]:
    """Parse one ``ITEM=VALUE`` override and validate it."""
    if "=" not in text:
        raise ValueError(f"irrigation option {text!r} is not ITEM=VALUE")
    item, value = (part.strip() for part in text.split("=", 1))
    validate_option(item, value)
    return item, value


def validate_option(item: str, value: str) -> None:
    """Raise ``ValueError`` unless *value* is a valid choice of *item*."""
    if item in NUMERIC_ITEMS:
        try:
            number = float(value)
        except ValueError:
            number = math.nan
        if not math.isfinite(number) or number < 0.0:
            raise ValueError(
                f"irrigation option {item}={value!r}: expected a finite value >= 0"
            )
        return
    spec = ITEMS.get(item)
    if spec is None:
        raise ValueError(
            f"unknown irrigation option {item!r}: expected one of "
            f"{sorted([*ITEMS, *NUMERIC_ITEMS])}"
        )
    if value not in spec.choices:
        raise ValueError(
            f"irrigation option {item}={value!r}: expected one of {list(spec.choices)}"
        )


def resolve(cfg: Mapping[str, Any]) -> dict[str, str]:
    """Resolve every item for *cfg*: model defaults plus overrides."""
    model = normalize_model(cfg.get("irrigation_model"))
    overrides = cfg.get("irrigation_options") or {}
    if not isinstance(overrides, Mapping):
        raise ValueError(
            f"irrigation_options must be an object, got {type(overrides).__name__}"
        )
    resolved = {
        name: (spec.agreement if model == AGREEMENT else spec.plp)
        for name, spec in ITEMS.items()
    }
    for item, value in overrides.items():
        validate_option(str(item), str(value))
        resolved[str(item)] = str(value)
    return resolved


def help_text() -> str:
    """One-line-per-item description for CLI ``--help`` epilogs."""
    return "; ".join(
        [
            f"{spec.name} = {'|'.join(spec.choices)} "
            f"(agreement: {spec.agreement}, plp: {spec.plp})"
            for spec in ITEMS.values()
        ]
        + [f"{name} = <hm3> ({text})" for name, text in NUMERIC_ITEMS.items()]
    )
