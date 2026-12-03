# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Feeder design parameters of a Chilean área típica de distribución (ATD).

:func:`derive_params` turns the public CNE / SEC files read by
:mod:`.atd_data` into one :class:`ATDParams` per ATD (VAD 2020-2024,
reference company of RE CNE 908 Tabla 1-1).  Every field records its
source in ``ATDParams.sources``.

Two calibrations of the network quantities:

* ``sec`` (default): the reference company's real network, SEC data of
  31-12-2020 (``Longitud de redes.xlsx``; transformer count from the SEC
  installations inventory);
* ``modelo``: the empresa modelo of the consultant final report
  (Cuadro 3-9: km of AT / BT network, aéreo / subterráneo, number of
  distribution transformers).

Unit costs always come from the SEC installations inventory (VNR of
Dec 2020, the reference company's own codes, constructive units decoded
from the CUDN code letters; :func:`code_class`) and are expressed in
CLP of Dec 2019 (the RE 908 currency) with :data:`CPI_DEC2020_OVER_DEC2019`.
"""

from __future__ import annotations

import math
import re
from collections import defaultdict
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from . import atd_data

#: Chilean CPI, Dec 2020 over Dec 2019 (INE, 12-month variation 3.0 %):
#: deflates the inventory's Dec-2020 VNR to the RE 908 CLP of Dec 2019.
CPI_DEC2020_OVER_DEC2019 = 1.030

#: CLP per USD, average dólar observado of December 2019 (Banco Central
#: de Chile); converts the CLP valuation to the USD of the gtopt case.
CLP_PER_USD_DEC2019 = 770.39

#: Phase-conductor resistivity at 50 degC [ohm mm2 / km].
RHO_OHM_MM2_KM = {"CU": 17.24 * 1.12, "AL": 28.26 * 1.12}

#: First CUDN letter -> constructive-unit class (consultant reports,
#: Cuadro 3-10 "Vidas Útiles Redes Eléctricas"; M / A / U / R are not in
#: that table and are inferred from their quantities and voltage level).
CODE_CLASSES: dict[str, str] = {
    "B": "vaults",  # cámaras
    "C": "conductor",
    "D": "ducts",  # canalizaciones
    "E": "structures",  # estructuras portantes
    "F": "sd_structures",  # estructuras subestaciones
    "G": "sd_vaults",  # bóvedas y obras civiles
    "H": "structures",  # estructuras equipos
    "I": "structures",  # estructuras varios
    "J": "structures",  # bajadas
    "K": "structures",  # toma tierra
    "N": "structures",  # enmalles
    "P": "poles",  # postes
    "Q": "equipment",  # equipos eléctricos
    "R": "equipment",  # inferred: switching / protection units
    "S": "transformers",  # transformadores de distribución
    "T": "structures",  # tirantes
    "M": "service",  # inferred: empalmes / medidores (outside the network VNR)
    "A": "service",  # inferred: public-lighting / service accessories
    "U": "other",  # inferred: few HV/MV units (tipo de instalación 1)
}

#: Conductor catalogue: class -> (CUDN filter, material, reactance
#: ohm/km, ampacity law k * S^p [A], sections mm2).  Sections are the
#: common sizes of the inventory; reactance and ampacity are typical
#: values (ASSUMPTION, not in the public data).
CATALOGUE: dict[str, dict[str, Any]] = {
    "MT-A": {
        "filter": {
            "tension": 1,
            "kind": "D",
            "where": "A",
            "material": "AL",
            "wires": "3",
        },
        "material": "AL",
        "x_ohm_km": 0.38,
        "amp": (13.4, 0.716),
        "sections": (33, 70, 125, 236),
    },
    "MT-S": {
        "filter": {
            "tension": 1,
            "kind": None,
            "where": "S",
            "material": "CU",
            "wires": "3",
        },
        "material": "CU",
        "x_ohm_km": 0.12,
        "amp": (21.3, 0.553),
        "sections": (70, 120, 240),
    },
    "BT-A": {
        "filter": {
            "tension": 2,
            "kind": "L",
            "where": "A",
            "material": "AL",
            "wires": "6",
        },
        "material": "AL",
        "x_ohm_km": 0.09,
        "amp": (13.6, 0.63),
        "sections": (25, 35, 50, 95),
    },
    "BT-S": {
        "filter": {
            "tension": 2,
            "kind": "L",
            "where": "S",
            "material": "CU",
            "wires": "6",
        },
        "material": "CU",
        "x_ohm_km": 0.08,
        "amp": (21.3, 0.553),
        "sections": (35, 70, 120, 240),
    },
}

#: Typical MV voltage by density class (ASSUMPTION: the reports and the
#: SEC tables do not state the feeder voltage; see :func:`mv_kv`).
KV_DENSE, KV_MEDIUM, KV_RURAL = 12.0, 13.2, 23.0


@dataclass
class ATDParams:  # pylint: disable=too-many-instance-attributes
    """Design parameters of one área típica (values per whole ATD)."""

    atd: int
    company_id: int
    company: str
    calibration: str
    customers_bt: float
    customers_at: float
    kw_at: float  # kW coincident with the distribution peak, MT network input
    kw_bt: float  # kW coincident with the distribution peak, LV network input
    km_mt_a: float
    km_mt_s: float
    km_bt_a: float
    km_bt_s: float
    mt_3ph_share: float
    bt_3ph_share: float
    n_transformers: float
    avg_tx_kva: float
    lf_at: float  # distribution load factor of the MT input (balance)
    lf_bt: float
    loss_at_pct: float  # MT losses / MT input energy
    loss_bt_pct: float  # LV + transformer losses / LV input energy
    fc: dict[str, float]  # load-factor curve parameters (Cuadro 3-1)
    primary_substations: float
    kv: float
    unit_costs: dict[str, Any] = field(default_factory=dict)
    sources: dict[str, str] = field(default_factory=dict)

    # -- derived ----------------------------------------------------------
    @property
    def customers(self) -> float:
        """All customers (MT + LV)."""
        return self.customers_bt + self.customers_at

    @property
    def km_mt(self) -> float:
        """MT network km."""
        return self.km_mt_a + self.km_mt_s

    @property
    def km_bt(self) -> float:
        """LV network km."""
        return self.km_bt_a + self.km_bt_s

    @property
    def customers_per_km(self) -> float:
        """Customers per km of network (MT + LV), the ATD density index."""
        return self.customers / max(self.km_mt + self.km_bt, 1e-9)

    @property
    def kw_per_customer_bt(self) -> float:
        """Coincident kW per LV customer at the LV input."""
        return self.kw_bt / max(self.customers_bt, 1.0)

    @property
    def mt_underground_share(self) -> float:
        """Underground share of the MT km."""
        return self.km_mt_s / max(self.km_mt, 1e-9)

    @property
    def bt_underground_share(self) -> float:
        """Underground share of the LV km."""
        return self.km_bt_s / max(self.km_bt, 1e-9)

    @property
    def customers_per_tx(self) -> float:
        """LV customers per distribution transformer."""
        return self.customers_bt / max(self.n_transformers, 1.0)

    def to_dict(self) -> dict[str, Any]:
        """Plain dict with the derived values added."""
        d = asdict(self)
        for k in (
            "customers",
            "km_mt",
            "km_bt",
            "customers_per_km",
            "kw_per_customer_bt",
            "mt_underground_share",
            "bt_underground_share",
            "customers_per_tx",
        ):
            d[k] = getattr(self, k)
        return d


def fc_max_bt(params: dict[str, float], customers: float) -> float:
    """Maximum (non-coincident) load factor of a group of *customers* LV
    customers: ``b0 + b1 exp(-b2 x)``.

    The reports print the curve as a figure and the equation as an
    image; this exponential form is INFERRED from the figure (0.75 at a
    few customers, the b0 asymptote at several hundred).
    """
    return params["b0"] + params["b1"] * math.exp(-params["b2"] * customers)


def mv_kv(customers_per_km: float, km_per_feeder: float) -> float:
    """Typical feeder voltage (ASSUMPTION): 23 kV for long rural feeders
    (> 80 km of MT per feeder), 12 kV for dense urban areas (> 40
    customers per km of network), 13.2 kV otherwise."""
    if km_per_feeder > 80.0:
        return KV_RURAL
    if customers_per_km > 40.0:
        return KV_DENSE
    return KV_MEDIUM


# --------------------------------------------------------------------------
# SEC inventory: code classes and unit costs
# --------------------------------------------------------------------------
def code_class(cudn: str) -> str:
    """Constructive-unit class of a CUDN code (first letter)."""
    return CODE_CLASSES.get(cudn[:1].upper(), "other")


_COND_RE = re.compile(r"^C([A-Z])([AS])[A-Z](CU|AL)(\d)[A-Z](\d{3})(\d{3})$")
_TX_RE = re.compile(r"^S[A-Z](\d)[A-Z][A-Z]\d{3}(\d{4})$")


def conductor_code(cudn: str) -> dict[str, Any] | None:
    """Decoded conductor code ``C<kind><A|S><x><CU|AL><wires><x><phase
    mm2><neutral mm2>`` (kind D bare, L/P/U/E covered or insulated;
    INFERRED from the SEC inventory, whose km match the SEC network
    lengths), or None."""
    m = _COND_RE.match(cudn)
    if m is None:
        return None
    return {
        "kind": m.group(1),
        "where": m.group(2),
        "material": m.group(3),
        "wires": m.group(4),
        "section": int(m.group(5)),
    }


def transformer_code(cudn: str) -> dict[str, Any] | None:
    """Decoded transformer code ``S<x><phases digit><x><x><3 digits><kVA
    4 digits>`` (INFERRED), or None."""
    m = _TX_RE.match(cudn)
    if m is None:
        return None
    return {"phases": int(m.group(1)), "kva": int(m.group(2))}


def _linfit(points: list[tuple[float, float, float]]) -> tuple[float, float]:
    """Weighted least squares ``y = a + b x`` on (x, y, weight)."""
    sw = sum(w for _, _, w in points)
    if sw <= 0.0:
        raise ValueError("empty fit")
    mx = sum(x * w for x, _, w in points) / sw
    my = sum(y * w for _, y, w in points) / sw
    sxx = sum(w * (x - mx) ** 2 for x, _, w in points)
    if sxx <= 0.0:
        return my, 0.0
    b = sum(w * (x - mx) * (y - my) for x, y, w in points) / sxx
    return my - b * mx, b


def conductor_cost_fits(
    rows: list[dict[str, Any]], *, min_km: float = 5.0
) -> dict[str, tuple[float, float]]:
    """Conductor-only cost [CLP of Dec 2020 / km of line] = a + b * mm2 of
    each :data:`CATALOGUE` class, fitted (km-weighted) on the inventory
    codes that match the class filter."""
    agg: dict[str, dict[int, list[float]]] = defaultdict(
        lambda: defaultdict(lambda: [0.0, 0.0])
    )
    for r in rows:
        code = conductor_code(str(r["cudn"]))
        if code is None:
            continue
        for cls, cat in CATALOGUE.items():
            f = cat["filter"]
            same = (code["where"], code["material"], code["wires"]) == (
                f["where"],
                f["material"],
                f["wires"],
            )
            if (
                same
                and int(r["tipo_tension_id"]) == f["tension"]
                and (f["kind"] is None or code["kind"] == f["kind"])
            ):
                acc = agg[cls][code["section"]]
                acc[0] += float(r["Cantidad"] or 0.0)
                acc[1] += float(r["VNR"] or 0.0)
    fits: dict[str, tuple[float, float]] = {}
    for cls, by_s in agg.items():
        pts = [
            (float(s), v / q, q) for s, (q, v) in by_s.items() if q >= min_km and s > 0
        ]
        if len(pts) >= 2:
            fits[cls] = _linfit(pts)
    return fits


def transformer_cost_fit(rows: list[dict[str, Any]]) -> dict[int, tuple[float, float]]:
    """Transformer cost [CLP of Dec 2020 / unit] = a + b * kVA, by phase
    digit, unit-weighted over the inventory codes."""
    agg: dict[int, dict[int, list[float]]] = defaultdict(
        lambda: defaultdict(lambda: [0.0, 0.0])
    )
    for r in rows:
        code = transformer_code(str(r["cudn"]))
        if code is None or code["kva"] <= 0:
            continue
        acc = agg[code["phases"]][code["kva"]]
        acc[0] += float(r["Cantidad"] or 0.0)
        acc[1] += float(r["VNR"] or 0.0)
    out: dict[int, tuple[float, float]] = {}
    for ph, by_k in agg.items():
        pts = [
            (float(k), v / q, q) for k, (q, v) in by_k.items() if q >= 3 and k <= 1000
        ]
        if len(pts) >= 2:
            out[ph] = _linfit(pts)
    return out


def network_cost_classes(
    rows: list[dict[str, Any]],
) -> dict[tuple[str, str, str], dict[str, float]]:
    """VNR and quantity by (MT/BT, A/S/-, class) of inventory *rows*.

    Conductors split aéreo / subterráneo by their code; vaults and ducts
    are underground, poles and structures overhead; equipment,
    transformers and their structures are not split (``-``)."""
    out: dict[tuple[str, str, str], dict[str, float]] = defaultdict(
        lambda: {"qty": 0.0, "vnr": 0.0}
    )
    for r in rows:
        cudn = str(r["cudn"])
        cls = code_class(cudn)
        t = "MT" if int(r["tipo_tension_id"]) == 1 else "BT"
        if cls == "conductor":
            code = conductor_code(cudn)
            where = code["where"] if code else ("S" if cudn[2:3] == "S" else "A")
        elif cls in ("vaults", "ducts"):
            where = "S"
        elif cls in ("poles", "structures"):
            where = "A"
        else:
            where = "-"
        acc = out[(t, where, cls)]
        acc["qty"] += float(r["Cantidad"] or 0.0)
        acc["vnr"] += float(r["VNR"] or 0.0)
    return dict(out)


def unit_costs(
    company_rows: list[dict[str, Any]],
    all_rows: list[dict[str, Any]],
    km: dict[str, float],
) -> dict[str, Any]:
    """Unit costs [CLP of Dec 2019] of one reference company.

    * ``<MT|BT>-<A|S>_civil_per_km``: everything but conductor per km of
      overhead (poles, structures, guys, grounding) or underground
      (vaults, ducts) line of the company;
    * ``MT_equipment_per_km``: MT switching / protection equipment per
      km of MT line (Q / R codes);
    * ``conductor``: class -> (a, b) of the all-companies fit, CLP/km =
      a + b * mm2;
    * ``transformer``: phases digit -> (a, b), CLP/unit = a + b * kVA,
      all companies; ``sd_structures_per_tx``: transformer structures and
      vaults (F / G codes) per transformer of the company.
    """
    defl = 1.0 / CPI_DEC2020_OVER_DEC2019
    cc = network_cost_classes(company_rows)

    def vnr(t: str, where: str, *classes: str) -> float:
        return sum(cc.get((t, where, c), {}).get("vnr", 0.0) for c in classes)

    out: dict[str, Any] = {}
    for t in ("MT", "BT"):
        ka, ks = km[f"{t}-A"], km[f"{t}-S"]
        out[f"{t}-A_civil_per_km"] = (
            vnr(t, "A", "poles", "structures") * defl / max(ka, 1e-9)
        )
        out[f"{t}-S_civil_per_km"] = (
            vnr(t, "S", "vaults", "ducts") * defl / ks if ks > 1.0 else 0.0
        )
        out[f"{t}_equipment_per_km"] = (
            vnr(t, "-", "equipment") * defl / max(ka + ks, 1e-9)
        )
        out[f"{t}_conductor_per_km_inventory"] = (
            (vnr(t, "A", "conductor") + vnr(t, "S", "conductor"))
            * defl
            / max(ka + ks, 1e-9)
        )
    n_tx = sum(v["qty"] for (_, _, c), v in cc.items() if c == "transformers")
    out["n_transformers"] = n_tx
    out["sd_structures_per_tx"] = (
        sum(
            v["vnr"]
            for (_, _, c), v in cc.items()
            if c in ("sd_structures", "sd_vaults")
        )
        * defl
        / max(n_tx, 1.0)
    )
    out["conductor"] = {
        cls: (a * defl, b * defl)
        for cls, (a, b) in conductor_cost_fits(all_rows).items()
    }
    out["transformer"] = {
        ph: (a * defl, b * defl)
        for ph, (a, b) in transformer_cost_fit(all_rows).items()
    }
    kva = 0.0
    for r in company_rows:
        code = transformer_code(str(r["cudn"]))
        if code is not None:
            kva += code["kva"] * float(r["Cantidad"] or 0.0)
    out["avg_tx_kva"] = kva / max(n_tx, 1.0)
    out["inventory_vnr_total"] = (
        sum(v["vnr"] for (_, _, c), v in cc.items() if c not in ("service",)) * defl
    )
    return out


#: Cuadro 3-9 sub-items that make the per-km civil cost of a line class
#: (everything but the conductor km and the equipment), and the SD
#: sub-items that go with every transformer.
_MODELO_CIVIL = {
    "A": ("poles", "structures", "grounding", "other"),
    "S": ("vaults", "ducts_km", "grounding", "other"),
}
_MODELO_SD = ("structures", "equipment", "other", "vaults", "civil", "kiosk")


def modelo_unit_costs(
    costs: dict[str, Any], table: dict[tuple[str, str, str], dict[str, float]]
) -> dict[str, Any]:
    """*costs* with the civil, equipment and transformer-structure unit
    costs replaced by those of the empresa modelo (consultant report,
    Cuadro 3-9, CLP of Dec 2019): civil per km = (poles, structures,
    grounding, other | vaults, ducts, grounding, other) / km of the line
    class; equipment per km = equipment of the voltage level / its km;
    SD per transformer = (structures, equipment, other, vaults, civil
    works, kiosks) / transformers.  Conductor and transformer price
    curves are kept (their sizes are the study's decision)."""
    out = dict(costs)
    for t, nat in (("MT", "AT"), ("BT", "BT")):
        km_tot = 0.0
        eq = 0.0
        for w in ("A", "S"):
            km = table.get((nat, w, "km"), {}).get("qty", 0.0)
            km_tot += km
            eq += table.get((nat, w, "equipment"), {}).get("vnr_clp", 0.0)
            civ = sum(
                table.get((nat, w, k), {}).get("vnr_clp", 0.0) for k in _MODELO_CIVIL[w]
            )
            if km > 1.0:
                out[f"{t}-{w}_civil_per_km"] = civ / km
        out[f"{t}_equipment_per_km"] = eq / max(km_tot, 1e-9)
    n_tx = sum(table.get(("SD", w, "transformers"), {}).get("qty", 0.0) for w in "ASO")
    sd = sum(
        v.get("vnr_clp", 0.0)
        for (nat, _w, k), v in table.items()
        if nat == "SD" and k in _MODELO_SD
    )
    if n_tx > 0:
        out["sd_structures_per_tx"] = sd / n_tx
    out["source"] = "empresa modelo (consultant report, Cuadro 3-9)"
    return out


def conductor_cost_km(costs: dict[str, Any], cls: str, section: float) -> float:
    """Conductor-only cost [CLP/km] of *section* mm2 in class *cls*."""
    a, b = costs["conductor"][cls]
    return max(a + b * section, 0.0)


def transformer_cost(costs: dict[str, Any], kva: float, phases: int = 3) -> float:
    """Unit cost [CLP] of a *kva* transformer (with its structures)."""
    fits = costs["transformer"]
    a, b = fits.get(phases) or fits[max(fits)]
    return max(a + b * kva, 0.0) + costs["sd_structures_per_tx"]


def conductor_r_x(cls: str, section: float) -> tuple[float, float]:
    """(R, X) [ohm/km] of *section* mm2 in class *cls*."""
    cat = CATALOGUE[cls]
    return RHO_OHM_MM2_KM[cat["material"]] / section, float(cat["x_ohm_km"])


def conductor_amps(cls: str, section: float) -> float:
    """Ampacity [A] of *section* mm2 in class *cls* (k * S^p)."""
    k, p = CATALOGUE[cls]["amp"]
    return float(k) * section ** float(p)


# --------------------------------------------------------------------------
# derivation
# --------------------------------------------------------------------------
def _report_path(reports_dir: Path, atd: int) -> Path:
    hits = sorted(reports_dir.glob(f"*VAD-ATD{atd}.pdf"))
    if not hits:
        raise FileNotFoundError(f"consultant report of ATD {atd} not in {reports_dir}")
    return hits[0]


def _anexo5_path(anexo_dir: Path, atd: int) -> Path:
    hits = sorted(anexo_dir.glob(f"Anexo 5-VAD ATD{atd}.xlsx"))
    if not hits:
        raise FileNotFoundError(f"Anexo 5 of ATD {atd} not in {anexo_dir}")
    return hits[0]


def derive_params(  # pylint: disable=too-many-locals,too-many-arguments
    atd: int,
    paths: dict[str, Path],
    *,
    calibration: str = "sec",
    year: int = 2019,
    cache: dict[str, Any] | None = None,
    feeder_mw: float = 6.0,
    unit_cost_source: str = "sec",
    mt_3ph_share: float | None = None,
) -> ATDParams:
    """Design parameters of ATD *atd* from the files in *paths*
    (:func:`.atd_data.default_paths`).  *cache* (a dict) keeps the parsed
    country-wide files between calls.

    *unit_cost_source* ``"modelo"`` takes the civil / equipment / SD
    unit costs from the empresa modelo (:func:`modelo_unit_costs`)
    instead of the reference company's SEC inventory; *mt_3ph_share*
    overrides the three-phase share of the MT km (default: SEC lengths).
    """
    if calibration not in ("sec", "modelo"):
        raise ValueError(f"unknown calibration '{calibration}'")
    if unit_cost_source not in ("sec", "modelo"):
        raise ValueError(f"unknown unit-cost source '{unit_cost_source}'")
    if mt_3ph_share is not None and not 0.0 <= mt_3ph_share <= 1.0:
        raise ValueError("mt_3ph_share must be in [0, 1]")
    c = cache if cache is not None else {}
    company_id, company = atd_data.ATD_REFERENCE[atd]
    if "lengths" not in c:
        c["lengths"] = atd_data.read_network_lengths(paths["lengths_xlsx"])
        c["customers"] = atd_data.read_customers(paths["eyp_csv"])
        c["inventory"] = atd_data.read_inventory(paths["inventory"])
    report = atd_data.pdf_text(_report_path(paths["reports_dir"], atd))
    table = atd_data.parse_installations_table(report)
    fc = atd_data.parse_load_factor_params(report)
    bal = atd_data.parse_energy_balance(report)
    anexo = atd_data.read_anexo5(_anexo5_path(paths["anexo5_dir"], atd), year)
    lengths = c["lengths"][company_id]
    cust = c["customers"][company_id]
    rows = [r for r in c["inventory"] if int(r["empresa_id"]) == company_id]

    def sec_km(t: str, where: str) -> float:
        return sum(
            v
            for (tt, w, ph), v in lengths.items()
            if tt == t and w == where and ph != "neutral"
        )

    km_sec = {f"{t}-{w}": sec_km(t, w) for t in ("MT", "BT") for w in ("A", "S")}
    costs = unit_costs(rows, c["inventory"], km_sec)
    if unit_cost_source == "modelo":
        costs = modelo_unit_costs(costs, table)
    src: dict[str, str] = {
        "customers": "EyP2020.csv, Cantidad_clientes, Dec 2020, tariffs AT* vs BT*",
        "kw": f"Anexo 5-VAD ATD{atd}.xlsx, sheet VAD, KWAT / KWBT (cols CC/CD), year {year}",
        "load_factor": "consultant report, Cuadro 3-13 (balance), FACTOR DE CARGA Dx",
        "losses": "consultant report, Cuadro 3-13, losses / input energy",
        "fc_curve": "consultant report, Cuadro 3-1 (b0..b2, k0..k2, asymptotes)",
        "unit_costs": (
            "SEC installations inventory (VNR Dec 2020), CUDN classes"
            if unit_cost_source == "sec"
            else "conductor / transformer curves: SEC inventory; civil, "
            "equipment, SD structures: consultant report, Cuadro 3-9"
        ),
        "phases": (
            "Longitud de redes.xlsx, Resumen (km by phases, 31-12-2020)"
            if mt_3ph_share is None
            else f"ASSUMPTION: MT three-phase share set to {mt_3ph_share:g}"
        ),
        "kv": "ASSUMPTION: mv_kv() density / feeder-length rule",
    }
    if calibration == "sec":
        km = km_sec
        n_tx = costs["n_transformers"]
        src["km"] = "Longitud de redes.xlsx, Resumen (SEC, 31-12-2020)"
        src["n_transformers"] = "SEC inventory, S codes (units)"
    else:
        km = {
            "MT-A": table[("AT", "A", "km")]["qty"],
            "MT-S": table[("AT", "S", "km")]["qty"],
            "BT-A": table[("BT", "A", "km")]["qty"],
            "BT-S": table[("BT", "S", "km")]["qty"],
        }
        n_tx = sum(table[("SD", w, "transformers")]["qty"] for w in ("A", "S", "O"))
        src["km"] = "consultant report, Cuadro 3-9 (empresa modelo, base year)"
        src["n_transformers"] = "consultant report, Cuadro 3-9, SD transformers"
    mt3 = lengths.get(("MT", "A", "3ph"), 0.0) + lengths.get(("MT", "S", "3ph"), 0.0)
    bt3 = lengths.get(("BT", "A", "3ph"), 0.0) + lengths.get(("BT", "S", "3ph"), 0.0)
    at_in, bt_in = bal["at_input"], bal["bt_input"]
    loss_at = bal.get("at_losses", {}).get("energy_mwh", 0.0) / max(
        at_in["energy_mwh"], 1e-9
    )
    loss_bt = bal.get("bt_losses", {}).get("energy_mwh", 0.0) / max(
        bt_in["energy_mwh"], 1e-9
    )
    kw_at = anexo["kw"].get("AT", at_in["pmcd_mw"] * 1000.0)
    kw_bt = anexo["kw"].get("BT", bt_in["pmcd_mw"] * 1000.0)
    n_feeders = max(
        2.0 * cust["primary_substations"], math.ceil(kw_at / 1000.0 / feeder_mw)
    )
    km_mt = km["MT-A"] + km["MT-S"]
    density = (cust["customers"]) / max(km_mt + km["BT-A"] + km["BT-S"], 1e-9)
    return ATDParams(
        atd=atd,
        company_id=company_id,
        company=company,
        calibration=calibration,
        customers_bt=cust["customers_bt"],
        customers_at=cust["customers_at"],
        kw_at=kw_at,
        kw_bt=kw_bt,
        km_mt_a=km["MT-A"],
        km_mt_s=km["MT-S"],
        km_bt_a=km["BT-A"],
        km_bt_s=km["BT-S"],
        mt_3ph_share=(
            mt3 / max(km_sec["MT-A"] + km_sec["MT-S"], 1e-9)
            if mt_3ph_share is None
            else mt_3ph_share
        ),
        bt_3ph_share=bt3 / max(km_sec["BT-A"] + km_sec["BT-S"], 1e-9),
        n_transformers=n_tx,
        avg_tx_kva=costs["avg_tx_kva"],
        lf_at=at_in["load_factor"],
        lf_bt=bt_in["load_factor"],
        loss_at_pct=100.0 * loss_at,
        loss_bt_pct=100.0 * loss_bt,
        fc=fc,
        primary_substations=cust["primary_substations"],
        kv=mv_kv(density, km_mt / n_feeders),
        unit_costs=costs,
        sources=src,
    )


def reference_results(
    atd: int, paths: dict[str, Path], *, year: int = 2019, re908_text: str | None = None
) -> dict[str, Any]:
    """RE 908 numbers of ATD *atd* to compare a synthetic study with:
    Anexo 5 network VNR (base, NTD, SMMC), aVNR and COyM by AT/BT and
    A/S, kW, and the RE 908 Tabla 3-3 VNR split (AT, SD, BT) [CLP of Dec
    2019]."""
    anexo = atd_data.read_anexo5(_anexo5_path(paths["anexo5_dir"], atd), year)
    text = (
        re908_text if re908_text is not None else atd_data.pdf_text(paths["re908_pdf"])
    )
    vnr = atd_data.parse_re908_vnr(text, 2020 if year <= 2020 else year)
    vad = atd_data.parse_re908_vad(text, 2020 if year <= 2020 else year)
    report = atd_data.pdf_text(_report_path(paths["reports_dir"], atd))
    return {
        "anexo5": anexo,
        "re908_vnr": vnr[atd],
        "re908_vad": vad.get(atd, {}),
        "modelo": {
            f"{k[0]}-{k[1]}-{k[2]}": v
            for k, v in atd_data.parse_installations_table(report).items()
        },
        "balance": atd_data.parse_energy_balance(report),
    }
