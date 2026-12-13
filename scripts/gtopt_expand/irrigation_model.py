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
:data:`NUMERIC_ITEMS` (Laguna del Maule zone thresholds in hm3) take a
volume instead of a choice and are unset unless given.  The difference table that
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
                "agreement terms) | apply (cap El Toro, drop the riego "
                "cap in those stages, genpdlajam.f:290/761)"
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
            "maule_flow_caps",
            agreement="agreement",
            plp="plp",
            choices=("agreement", "plp"),
            summary=(
                "Maule rights flow caps: agreement (compensation <= "
                "GastoElecDiaMax, art. 4; irrigation <= monthly curve x "
                "GastoRiegoMax, art. 2) | plp (DINFTY in season / in the "
                "normal regime, FijaMaule)"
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
            agreement="plp",
            plp="plp",
            choices=("plp", "design1947", "curve2025"),
            summary=(
                "Laguna del Maule zone thresholds: plp (plpmaulen.dat "
                "VReservaExtraord / VReservaOrdinaria, 170 + 460 = 630 hm3 "
                "in 2026-10) | design1947 (1947 art. 1 volumes at full "
                "irrigation development: 170 + 500 = 670 hm3) | curve2025 "
                "(upper / intermediate boundary 670 hm3 under the 2026 DGA "
                "capacity curve, JVRM Memoria 2025-26; extraordinary "
                "reserve from the data).  Per-threshold overrides: "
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
}

#: 1947 Convenio art. 1: lower portion 170 hm3, intermediate 500 hm3 at
#: the full 200 m3/s irrigation development (art. 2 reduces it by 4 hm3
#: per m3/s not developed).
DESIGN_1947_EXTRAORDINARY_HM3 = 170.0
DESIGN_1947_ORDINARY_HM3 = 500.0
#: Upper / intermediate boundary under the DGA capacity curve adopted in
#: January 2026 (JVRM Memoria Anual 2025-2026: the lake at 670 hm3 on
#: 31 Mar 2026 "coincides with" the boundary).  Opt-in only: the sole
#: source is a private association's report (cited, not redistributed).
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
    overrides = {k: float(v) for k, v in variant.items() if k in NUMERIC_ITEMS}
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
                f"irrigation option {item}={value!r}: expected a finite"
                " volume >= 0 [hm3]"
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
