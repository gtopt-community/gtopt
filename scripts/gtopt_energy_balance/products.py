# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Energy-product registry: carrier → statistical product and heating values.

Every value carries its source (docs/design/
carrier-energy-balance-vocabulary.md, section A.4):

- ``ncv``: net calorific value per gtopt physical unit [GJ/unit],
  IPCC 2006 Guidelines vol. 2 ch. 1 Table 1.2 (NCV in GJ/t) times the
  BNE 2020 Table 1 density where the gtopt unit is a volume.
- ``gcv``: gross calorific value per gtopt unit [GJ/unit], Balance
  Nacional de Energía 2020 Table 1 (kcal/kg, PCS) times the same
  density; 1 kcal = 4.1868 kJ.  The thermal-use fuels and the other BNE
  products below use the BNE 2024 table CUADROA1 (same values where the
  product existed in 2020).  The BNE itself converts with the
  thermochemical calorie (CUADROA2: 1 Tcal = 4.184 TJ,
  :data:`TJ_PER_TCAL_BNE`); the registry keeps 4.1868 for every
  product, a 0.07 % difference.

Firewood (leña) is counted in tonnes **as received** at a reference
moisture ``moisture_wb`` (wet basis).  Its NCV follows ISO 18125:
NCV_ar = NCV_dry · (1 − w) − 2.443 · w [MJ/kg] (:func:`firewood_ncv`).
Chilean moisture classes (NCh 2907) are on a **dry** basis u; convert
with :func:`moisture_wet_basis` (u = 0.25 dry basis is w = 0.20).
"""

from __future__ import annotations

import math
from dataclasses import dataclass

KCAL_KJ = 4.1868
"""kJ per kcal (IRES ch. 4)."""

TJ_PER_TCAL = 4.1868
"""TJ per Tcal."""

TJ_PER_TCAL_BNE = 4.184
"""TJ per Tcal used by the BNE (thermochemical calorie; BNE 2024 CUADROA2)."""

LATENT_HEAT_WATER_MJ_KG = 2.443
"""Latent heat of water at 25 °C [MJ/kg] (ISO 18125, the NCV correction)."""

TJ_PER_KTOE = 41.868
"""TJ per ktoe (1 toe = 41.868 GJ, IRES ch. 4)."""


@dataclass(frozen=True)
class Product:
    """A statistical energy product and its heating values per gtopt unit."""

    key: str
    unit: str
    siec: str
    iea: str
    bne: str
    ipcc: str
    ncv: float
    gcv: float
    source: str
    standard: bool = True
    biogenic: bool = False
    """Biogenic CO₂ (reported as a memo item, IPCC 2006)."""
    moisture_wb: float | None = None
    """Reference moisture, wet basis, of a solid biofuel unit."""
    density: float | None = None
    """Density [t/m³] used for the gtopt unit or the BNE table."""
    registry_only: bool = False
    """A BNE product with no gtopt carrier (report vocabulary only)."""


def _kcal_kg(kcal_per_kg: float, density_t_m3: float = 1.0) -> float:
    """GJ per gtopt unit from kcal/kg and a density [t/unit]."""
    return kcal_per_kg * KCAL_KJ * density_t_m3 / 1000.0


def moisture_wet_basis(moisture_db: float) -> float:
    """Wet-basis moisture w from a dry-basis moisture u: w = u / (1 + u)."""
    if moisture_db < 0.0:
        raise ValueError(f"dry-basis moisture must be >= 0, got {moisture_db}")
    return moisture_db / (1.0 + moisture_db)


def firewood_ncv(moisture_wb: float, ncv_dry: float) -> float:
    """NCV as received [GJ/t] of wood at wet-basis moisture ``moisture_wb``.

    ISO 18125 / FAO: NCV_ar = NCV_dry (1 − w) − 2.443 w, with NCV_dry the
    net calorific value of the dry matter [GJ/t].
    """
    if not 0.0 <= moisture_wb < 1.0:
        raise ValueError(f"wet-basis moisture must be in [0, 1), got {moisture_wb}")
    return ncv_dry * (1.0 - moisture_wb) - LATENT_HEAT_WATER_MJ_KG * moisture_wb


def implied_moisture_wb(ncv_ar: float, ncv_dry: float) -> float:
    """Wet-basis moisture that makes :func:`firewood_ncv` equal ``ncv_ar``."""
    return (ncv_dry - ncv_ar) / (ncv_dry + LATENT_HEAT_WATER_MJ_KG)


PRODUCTS: dict[str, Product] = {
    "diesel": Product(
        key="diesel",
        unit="m3",
        siec="4671",
        iea="GAS_DIESEL_OIL_NONBIO",
        bne="Petróleo Diésel",
        ipcc="Gas/Diesel Oil",
        ncv=43.0 * 0.840,
        gcv=_kcal_kg(10_900, 0.840),
        source="IPCC 2006 T1.2 43.0 GJ/t; BNE 2020 T1 10900 kcal/kg, 0.840 t/m3",
    ),
    "fuel_oil": Product(
        key="fuel_oil",
        unit="m3",
        siec="4680",
        iea="FUEL_OIL_RESIDUAL",
        bne="Petróleo Combustible 6",
        ipcc="Residual Fuel Oil",
        ncv=40.4 * 0.945,
        gcv=_kcal_kg(10_500, 0.945),
        source="IPCC 2006 T1.2 40.4 GJ/t; BNE 2020 T1 10500 kcal/kg, 0.945 t/m3",
    ),
    "crude": Product(
        key="crude",
        unit="m3",
        siec="4100",
        iea="CRUDE_OIL",
        bne="Petróleo Crudo",
        ipcc="Crude Oil",
        ncv=42.3 * 0.855,
        gcv=_kcal_kg(10_860, 0.855),
        source="IPCC 2006 T1.2 42.3 GJ/t; BNE 2020 T1 10860 kcal/kg, 0.855 t/m3",
    ),
    "coal_sub_bituminous": Product(
        key="coal_sub_bituminous",
        unit="t",
        siec="0210",
        iea="SUB_BITCOAL",
        bne="Carbón",
        ipcc="Sub-Bituminous Coal",
        ncv=18.9,
        gcv=_kcal_kg(7_000),
        source="IPCC 2006 T1.2 18.9 GJ/t; BNE 2020 T1 7000 kcal/kg (all coal)",
    ),
    "coal_bituminous": Product(
        key="coal_bituminous",
        unit="t",
        siec="0129",
        iea="OTH_BITCOAL",
        bne="Carbón",
        ipcc="Other Bituminous Coal",
        ncv=25.8,
        gcv=_kcal_kg(7_000),
        source="IPCC 2006 T1.2 25.8 GJ/t; BNE 2020 T1 7000 kcal/kg (all coal)",
    ),
    "coal": Product(
        key="coal",
        unit="t",
        siec="0129",
        iea="OTH_BITCOAL",
        bne="Carbón",
        ipcc="Other Bituminous Coal",
        ncv=25.8,
        gcv=_kcal_kg(7_000),
        source="ungraded coal taken as other bituminous (IPCC 2006 T1.2)",
    ),
    # gtopt "km3" of gas = 10^3 Sm3.  NCV 48.0 GJ/t (IPCC) at 0.74
    # kg/Sm3; GCV 9341 kcal/Sm3 (BNE 2020 T1).
    "gas": Product(
        key="gas",
        unit="10^3 Sm3",
        siec="3000",
        iea="NATURAL_GAS",
        bne="Gas Natural",
        ipcc="Natural Gas",
        ncv=48.0 * 0.74,
        gcv=9_341 * KCAL_KJ / 1000.0,
        source="IPCC 2006 T1.2 48.0 GJ/t at 0.74 kg/Sm3; BNE 2020 T1 9341 kcal/Sm3",
    ),
    # LNG in m3 of liquid: 0.6 x 10^3 Sm3 of gas per m3 (GIIGNL order
    # of magnitude, the gtopt LngRegasification default).
    "lng": Product(
        key="lng",
        unit="m3 LNG",
        siec="3000",
        iea="NATURAL_GAS",
        bne="Gas Natural (GNL)",
        ipcc="Natural Gas",
        ncv=0.6 * 48.0 * 0.74,
        gcv=0.6 * 9_341 * KCAL_KJ / 1000.0,
        source="0.6 10^3 Sm3/m3 (GIIGNL) x natural-gas values",
    ),
    # ── Thermal-use fuels (carriers; an internal design note) ──
    # Firewood: t as received.  NCV: IPCC 2006 T1.2 wood / wood waste
    # 15.6 GJ/t at unstated moisture (with NCV_dry 18.5 GJ/t it implies
    # w = 13.8 %; a case at another moisture sets its own value through
    # firewood_ncv).  GCV: BNE 2024 CUADROA1 "Biomasa" 3500 kcal/kg, basis
    # and moisture not stated by the BNE.
    "firewood": Product(
        key="firewood",
        unit="t",
        siec="5119",
        iea="PRIMSBIO",
        bne="Biomasa",
        ipcc="Wood/Wood Waste",
        ncv=15.6,
        gcv=_kcal_kg(3_500),
        source=(
            "IPCC 2006 T1.2 15.6 GJ/t (moisture unstated); BNE 2024 CUADROA1 "
            "3500 kcal/kg (basis unstated)"
        ),
        biogenic=True,
    ),
    # Pellets: ISO 17225-2 class A1 (NCV >= 16.5 MJ/kg as received,
    # moisture <= 10 %); BNE 2024 CUADROA1 3941 kcal/kg, 0.6 t/m3 bulk.
    "pellet": Product(
        key="pellet",
        unit="t",
        siec="5111",
        iea="PRIMSBIO",
        bne="Pellet de Biomasa",
        ipcc="Wood/Wood Waste",
        ncv=16.5,
        gcv=_kcal_kg(3_941),
        source=(
            "ISO 17225-2 A1 NCV >= 16.5 MJ/kg at w <= 10 %; BNE 2024 CUADROA1 "
            "3941 kcal/kg, 0.6 t/m3"
        ),
        biogenic=True,
        moisture_wb=0.10,
        density=0.6,
    ),
    "lpg": Product(
        key="lpg",
        unit="t",
        siec="4630",
        iea="LPG",
        bne="Gas Licuado",
        ipcc="Liquefied Petroleum Gases",
        ncv=47.3,
        gcv=_kcal_kg(12_100),
        source="IPCC 2006 T1.2 47.3 GJ/t; BNE 2024 CUADROA1 12100 kcal/kg, 0.55 t/m3",
        density=0.55,
    ),
    "kerosene": Product(
        key="kerosene",
        unit="m3",
        siec="4669",
        iea="OTHKERO",
        bne="Kerosene",
        ipcc="Other Kerosene",
        ncv=43.8 * 0.81,
        gcv=_kcal_kg(11_100, 0.81),
        source="IPCC 2006 T1.2 43.8 GJ/t; BNE 2024 CUADROA1 11100 kcal/kg, 0.81 t/m3",
        density=0.81,
    ),
    "electric": Product(
        key="electric",
        unit="MWh",
        siec="7000",
        iea="ELECTRICITY",
        bne="Electricidad",
        ipcc="-",
        ncv=3.6,
        gcv=3.6,
        source="1 MWh = 3.6 GJ (BNE 860 kcal/kWh)",
    ),
    "hydrogen": Product(
        key="hydrogen",
        unit="MWh_LHV",
        siec="4500",
        iea="-",
        bne="-",
        ipcc="-",
        ncv=3.6,
        gcv=3.6 * 141.8 / 120.0,
        source="LHV 120 MJ/kg, HHV 141.8 MJ/kg",
        standard=False,
    ),
    "ammonia": Product(
        key="ammonia",
        unit="MWh_LHV",
        siec="-",
        iea="-",
        bne="-",
        ipcc="-",
        ncv=3.6,
        gcv=3.6 * 22.5 / 18.6,
        source="LHV 18.6 MJ/kg, HHV 22.5 MJ/kg",
        standard=False,
    ),
    "thermal": Product(
        key="thermal",
        unit="MWh_th",
        siec="8000",
        iea="HEAT",
        bne="-",
        ipcc="-",
        ncv=3.6,
        gcv=3.6,
        source="1 MWh = 3.6 GJ",
    ),
}


def _registry(
    key: str,
    unit: str,
    siec: str,
    iea: str,
    bne: str,
    ipcc: str,
    ncv: float,
    gcv: float,
    source: str,
    **kw: object,
) -> Product:
    return Product(
        key=key,
        unit=unit,
        siec=siec,
        iea=iea,
        bne=bne,
        ipcc=ipcc,
        ncv=ncv,
        gcv=gcv,
        source=source,
        registry_only=True,
        **kw,  # type: ignore[arg-type]
    )


# Every other BNE 2024 product (report vocabulary; no gtopt carrier).
# NCV: IPCC 2006 vol. 2 ch. 1 Table 1.2 [GJ/t]; GCV and density: BNE
# 2024 CUADROA1.  NaN = no source found for that value.
_BNE_REGISTRY: tuple[Product, ...] = (
    _registry(
        "motor_gasoline",
        "m3",
        "4652",
        "MOTORGAS",
        "Gasolina Motor",
        "Motor Gasoline",
        44.3 * 0.73,
        _kcal_kg(11_200, 0.73),
        "IPCC 2006 T1.2 44.3 GJ/t; BNE 2024 11200 kcal/kg, 0.73 t/m3",
        density=0.73,
    ),
    _registry(
        "aviation_gasoline",
        "m3",
        "4651",
        "AVGAS",
        "Gasolina de Aviación",
        "Aviation Gasoline",
        44.3 * 0.70,
        _kcal_kg(11_400, 0.70),
        "IPCC 2006 T1.2 44.3 GJ/t; BNE 2024 11400 kcal/kg, 0.70 t/m3",
        density=0.70,
    ),
    _registry(
        "jet_kerosene",
        "m3",
        "4661",
        "JETKERO",
        "Kerosene de Aviación",
        "Jet Kerosene",
        44.1 * 0.81,
        _kcal_kg(11_100, 0.81),
        "IPCC 2006 T1.2 44.1 GJ/t; BNE 2024 11100 kcal/kg, 0.81 t/m3",
        density=0.81,
    ),
    _registry(
        "naphtha",
        "m3",
        "4640",
        "NAPHTHA",
        "Nafta",
        "Naphtha",
        44.5 * 0.70,
        _kcal_kg(11_500, 0.70),
        "IPCC 2006 T1.2 44.5 GJ/t; BNE 2024 11500 kcal/kg, 0.70 t/m3",
        density=0.70,
    ),
    _registry(
        "fuel_oil_5",
        "m3",
        "4680",
        "RESFUEL",
        "Petróleo Combustible 5",
        "Residual Fuel Oil",
        40.4 * 0.927,
        _kcal_kg(10_500, 0.927),
        "IPCC 2006 T1.2 40.4 GJ/t; BNE 2024 10500 kcal/kg, 0.927 t/m3",
        density=0.927,
    ),
    _registry(
        "fuel_oil_ifo180",
        "m3",
        "4680",
        "RESFUEL",
        "Petróleo Combustible IFO 180",
        "Residual Fuel Oil",
        40.4 * 0.936,
        _kcal_kg(10_500, 0.936),
        "IPCC 2006 T1.2 40.4 GJ/t; BNE 2024 10500 kcal/kg, 0.936 t/m3",
        density=0.936,
    ),
    _registry(
        "crude_national",
        "m3",
        "4100",
        "CRUDEOIL",
        "Petróleo Crudo Nacional",
        "Crude Oil",
        42.3 * 0.8245,
        _kcal_kg(10_963, 0.8245),
        "IPCC 2006 T1.2 42.3 GJ/t; BNE 2024 10963 kcal/kg, 0.8245 t/m3",
        density=0.8245,
    ),
    _registry(
        "petcoke",
        "t",
        "4694",
        "PETCOKE",
        "Coque de Petróleo",
        "Petroleum Coke",
        32.5,
        _kcal_kg(8_100),
        "IPCC 2006 T1.2 32.5 GJ/t; BNE 2024 8100 kcal/kg",
    ),
    _registry(
        "refinery_gas",
        "10^3 m3",
        "4610",
        "REFINGAS",
        "Gas de Refinería",
        "Refinery Gas",
        math.nan,
        4_260 * KCAL_KJ / 1000.0,
        "IPCC 2006 T1.2 49.5 GJ/t but no density: NCV per m3 no source "
        "found; BNE 2024 4260 kcal/m3",
    ),
    _registry(
        "coke_oven_coke",
        "t",
        "0311",
        "OVENCOKE",
        "Coque Mineral",
        "Coke Oven Coke",
        28.2,
        _kcal_kg(7_000),
        "IPCC 2006 T1.2 28.2 GJ/t; BNE 2024 7000 kcal/kg",
    ),
    _registry(
        "coke_oven_gas",
        "TJ",
        "0352",
        "COKEOVGS",
        "Gas Coque",
        "Coke Oven Gas",
        1000.0,
        math.nan,
        "BNE reports it in Tcal only; GCV per physical unit: no source found",
    ),
    _registry(
        "blast_furnace_gas",
        "TJ",
        "0353",
        "BLFURGS",
        "Gas de Alto Horno",
        "Blast Furnace Gas",
        1000.0,
        math.nan,
        "BNE reports it in Tcal only; GCV per physical unit: no source found",
    ),
    _registry(
        "coal_tar",
        "t",
        "0330",
        "COALTAR",
        "Alquitrán",
        "Coal Tar",
        28.0,
        math.nan,
        "IPCC 2006 T1.2 28.0 GJ/t; BNE GCV: no source found",
    ),
    _registry(
        "black_liquor",
        "t",
        "5140",
        "PRIMSBIO",
        "Licor Negro",
        "Sulphite Lyes (Black Liquor)",
        11.8,
        _kcal_kg(2_885),
        "IPCC 2006 T1.2 11.8 GJ/t; BNE 2024 2885 kcal/kg",
        biogenic=True,
    ),
    _registry(
        "biogas",
        "10^3 m3",
        "5300",
        "BIOGASES",
        "Biogás",
        "Biogas",
        math.nan,
        5_600 * KCAL_KJ / 1000.0,
        "IPCC 2006 T1.2 50.4 GJ/t but no density: NCV per m3 no source "
        "found; BNE 2024 5600 kcal/m3",
        biogenic=True,
    ),
    _registry(
        "methanol",
        "t",
        "-",
        "-",
        "Metanol",
        "-",
        math.nan,
        math.nan,
        "not in BNE 2024 CUADROA1 nor IPCC T1.2: no source found",
    ),
    _registry(
        "town_gas",
        "TJ",
        "0351",
        "GASWKSGS",
        "Gas Corriente",
        "Gas Works Gas",
        1000.0,
        math.nan,
        "zero in BNE 2024; GCV per physical unit: no source found",
    ),
)
PRODUCTS.update({p.key: p for p in _BNE_REGISTRY})


STATISTICAL_PRODUCT: dict[str, str] = {
    "lng": "gas",
}
"""Products merged into another column in energy units (LNG is natural gas)."""


def product_for(key: str) -> Product:
    """Return the product of a key, raising a clear error if unknown."""
    try:
        return PRODUCTS[key]
    except KeyError as exc:
        raise KeyError(
            f"unknown energy product '{key}' (known: {sorted(PRODUCTS)})"
        ) from exc


def coal_product_key(grade_type: str | None) -> str:
    """Map a ``CoalGrade.type`` to a product key."""
    if grade_type in ("sub_bituminous", "subbituminous"):
        return "coal_sub_bituminous"
    if grade_type in ("bituminous", "other_bituminous"):
        return "coal_bituminous"
    return "coal"
