# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""VAD cost stack of the área-típica study against the CNE VAD study.

The synthetic feeders of :mod:`.atd_study` give the VNR of the
electrical network.  The VAD of a CNE study (RE CNE 908/2022, VAD
2020-2024) is more than that: per voltage level ``X`` in (AT, BT; the
MV/LV transformers belong to BT) the annual cost is

    aVI_EM(X) + AEIR_EM(X) + COyM(X)

with aVI the annuity of the investment, AEIR the income-tax adjustment
and COyM the operation and maintenance cost; ``VADAT = cost(AT) / KWAT``,
``VADBT = cost(BT) / KWBT`` and ``VADSD = (cost(AT) + cost(BT)) / KWSD``
(Anexo 5, sheet ``VAD``, columns CC..CH).  The investment splits into the
base network (Tabla 3-3), the quality-of-supply works (Tabla 3-9),
metering and monitoring (Tabla 3-36) and the rest of the empresa modelo
(furniture and real estate, intangibles, working capital, the discount
for works not built: Tabla 3-60 minus the others).

:func:`re908_stack` rebuilds that stack from the RE 908 tables and checks
it against the published VAD; :func:`synthetic_stack` replaces only the
base-network items by the synthetic VNR, annualised with RE 908's own
factors (aVI and AEIR per CLP of base VNR of the same level), and keeps
every other item of the CNE study.  The difference of the two VADs is
therefore the effect of the network model alone.
"""

from __future__ import annotations

from typing import Any

#: Chilean CPI, Dec 2022 over Dec 2019 (INE, December 12-month
#: variations 2020 3.0 %, 2021 7.2 %, 2022 12.8 %): converts the CLP of Dec
#: 2022 of the 2024-2028 process to the CLP of Dec 2019 of RE 908.
CPI_DEC2022_OVER_DEC2019 = 1.030 * 1.072 * 1.128

LEVELS = ("AT", "BT")


def _level(row: dict[str, float], lvl: str) -> float:
    return float(row.get(f"{lvl}-A", 0.0)) + float(row.get(f"{lvl}-S", 0.0))


def re908_base_vnr(vnr: dict[str, float]) -> dict[str, float]:
    """Tabla 3-3 row -> base VNR by level (SD columns are BT)."""
    return {
        "AT": float(vnr["AT-A"]) + float(vnr["AT-S"]),
        "BT": sum(float(vnr[k]) for k in ("SD-A", "SD-S", "SD-O", "BT-A", "BT-S")),
    }


def re908_stack(
    stack: dict[str, dict[int, dict[str, float]]],
    vnr: dict[str, float],
    kw: dict[str, float],
    atd: int,
) -> dict[str, Any]:
    """Cost stack of ATD *atd* [CLP/yr of Dec 2019] from the RE 908
    tables (*stack*: :func:`.atd_data.parse_re908_stack`; *vnr*: Tabla
    3-3 row; *kw*: Anexo 5 KWAT / KWBT / KWSD of the same year)."""
    base = re908_base_vnr(vnr)
    out: dict[str, Any] = {"atd": atd, "kw": dict(kw), "levels": {}}
    for lvl in LEVELS:
        vq = _level(stack["vnr_quality"][atd], lvl)
        avi = _level(stack["avi_inst"][atd], lvl)
        aeir = _level(stack["aeir_inst"][atd], lvl)
        share = base[lvl] / (base[lvl] + vq) if base[lvl] + vq > 0 else 1.0
        meas = _level(stack["avi_meas"][atd], lvl)
        avi_em = _level(stack["avi_em"][atd], lvl)
        aeir_em = _level(stack["aeir_em"][atd], lvl)
        coym = _level(stack["coym"][atd], lvl)
        items = {
            "network_avi": avi * share,
            "network_aeir": aeir * share,
            "quality": (avi + aeir) * (1.0 - share),
            "metering": meas,
            "other_investment": (avi_em - avi - meas) + (aeir_em - aeir),
            "coym": coym,
        }
        out["levels"][lvl] = {
            "vnr_base": base[lvl],
            "vnr_quality": vq,
            "items": items,
            "total": sum(items.values()),
            "avi_per_vnr": avi * share / base[lvl] if base[lvl] > 0 else 0.0,
            "aeir_per_vnr": aeir * share / base[lvl] if base[lvl] > 0 else 0.0,
        }
    out["vad"] = vad_per_kw(out)
    out["fixed_costs"] = float(stack["cf"][atd]["total"])
    out["fep"] = dict(stack["fep"][atd])
    return out


def vad_per_kw(st: dict[str, Any]) -> dict[str, float]:
    """VADAT / VADBT / VADSD [CLP/kW-yr] of a stack."""
    kw = st["kw"]
    at = float(st["levels"]["AT"]["total"])
    bt = float(st["levels"]["BT"]["total"])
    return {
        "VADAT": at / max(float(kw["AT"]), 1.0),
        "VADBT": bt / max(float(kw["BT"]), 1.0),
        "VADSD": (at + bt) / max(float(kw["SD"]), 1.0),
    }


def comparison_level_vnr(comparison: dict[str, Any]) -> dict[str, float]:
    """Synthetic VNR by level of a :func:`.atd_study.compare` row: MV
    lines and devices -> AT; transformers and LV lines -> BT."""
    syn = comparison["synthetic"]
    return {
        "AT": float(syn["vnr_at"]),
        "BT": float(syn["vnr_sd"]) + float(syn["vnr_bt"]),
    }


def synthetic_stack(ref: dict[str, Any], vnr_syn: dict[str, float]) -> dict[str, Any]:
    """*ref* (:func:`re908_stack`) with the base-network aVI and AEIR of
    each level replaced by those of the synthetic VNR *vnr_syn* (by
    level), annualised with the RE 908 factors of the level."""
    out: dict[str, Any] = {
        "atd": ref["atd"],
        "kw": dict(ref["kw"]),
        "levels": {},
        "fixed_costs": ref["fixed_costs"],
        "fep": dict(ref["fep"]),
    }
    for lvl in LEVELS:
        r = ref["levels"][lvl]
        items = dict(r["items"])
        v = float(vnr_syn.get(lvl, 0.0))
        items["network_avi"] = v * r["avi_per_vnr"]
        items["network_aeir"] = v * r["aeir_per_vnr"]
        out["levels"][lvl] = dict(r, vnr_base=v, items=items, total=sum(items.values()))
    out["vad"] = vad_per_kw(out)
    return out


def network_share(st: dict[str, Any]) -> float:
    """Share of the base network (aVI + AEIR) in the VAD cost of a stack."""
    tot = sum(float(st["levels"][lvl]["total"]) for lvl in LEVELS)
    net = sum(
        float(st["levels"][lvl]["items"]["network_avi"])
        + float(st["levels"][lvl]["items"]["network_aeir"])
        for lvl in LEVELS
    )
    return net / tot if tot > 0 else 0.0


# --------------------------------------------------------------------------
# tables
# --------------------------------------------------------------------------
def composition_table(refs: list[dict[str, Any]]) -> str:
    """RE 908 VAD cost (AT + BT) by item, % of the total, per ATD."""
    keys = (
        "network_avi",
        "network_aeir",
        "quality",
        "metering",
        "other_investment",
        "coym",
    )
    out = [
        "| ATD | VAD cost [bn CLP/yr] | network aVI % | network AEIR % | quality % | "
        "metering % | other investment % | COyM % | fixed costs [bn CLP/yr] |",
        "|" + "---|" * 9,
    ]
    for st in refs:
        tot = sum(float(st["levels"][lvl]["total"]) for lvl in LEVELS)
        cells = []
        for k in keys:
            v = sum(float(st["levels"][lvl]["items"][k]) for lvl in LEVELS)
            cells.append(f"{100.0 * v / max(tot, 1.0):.1f}")
        out.append(
            f"| {st['atd']} | {tot / 1e9:,.2f} | "
            + " | ".join(cells)
            + f" | {st['fixed_costs'] / 1e9:,.2f} |"
        )
    return "\n".join(out)


def vad_table(
    pairs: list[tuple[dict[str, Any], dict[str, Any], dict[str, float]]],
) -> str:
    """Synthetic vs RE 908 VAD per kW; *pairs* = (re908 stack, synthetic
    stack, published VAD of Tabla Resumen 1)."""
    out = [
        "| ATD | VADAT pub / RE stack / synth | VADBT pub / RE stack / synth | "
        "VADSD pub / RE stack / synth | VADSD synth / RE | network share RE / synth % |",
        "|" + "---|" * 6,
    ]
    for ref, syn, pub in pairs:
        cells = []
        for k in ("VADAT", "VADBT", "VADSD"):
            cells.append(
                f"{float(pub.get(k, 0.0)):,.0f} / {ref['vad'][k]:,.0f} / {syn['vad'][k]:,.0f}"
            )
        ratio = syn["vad"]["VADSD"] / max(ref["vad"]["VADSD"], 1.0)
        out.append(
            f"| {ref['atd']} | "
            + " | ".join(cells)
            + f" | {ratio:.2f} | {100 * network_share(ref):.0f} / {100 * network_share(syn):.0f} |"
        )
    return "\n".join(out)


def loss_rows(
    comparison: dict[str, Any],
    balance: dict[str, dict[str, float]],
    fep: dict[str, float],
) -> dict[str, Any]:
    """Synthetic loss split vs the consultant balance (Cuadro 3-13), all
    as % of the energy into the AT network, and the RE 908 energy loss
    expansion factors."""
    at_in = max(float(balance["at_input"]["energy_mwh"]), 1e-9)

    def pct(key: str) -> float | None:
        row = balance.get(key)
        return None if row is None else 100.0 * float(row["energy_mwh"]) / at_in

    syn = comparison["synthetic"].get("loss_split_pct") or {}
    return {
        "atd": comparison["atd"],
        "synthetic": {
            "MT": syn.get("mt"),
            "SD": syn.get("sd"),
            "BT": syn.get("bt"),
            "total": comparison["synthetic"].get("loss_pct"),
        },
        "balance": {
            "MT": pct("at_losses"),
            "SD": pct("tx_losses"),
            "BT": pct("bt_line_losses"),
            "BT_total": pct("bt_losses"),
        },
        "PMEA": float(fep.get("PMEA", 0.0)),
        "PMEB": float(fep.get("PMEB", 0.0)),
    }


def _p(v: float | None) -> str:
    return "-" if v is None else f"{v:.2f}"


def loss_table(rows: list[dict[str, Any]]) -> str:
    """Markdown table of :func:`loss_rows`."""
    out = [
        "| ATD | MT synth / bal % | SD synth / bal % | BT lines synth / bal % | "
        "BT total bal % | total synth % | PMEA | PMEB |",
        "|" + "---|" * 8,
    ]
    for r in rows:
        s, b = r["synthetic"], r["balance"]
        out.append(
            f"| {r['atd']} | {_p(s['MT'])} / {_p(b['MT'])} | {_p(s['SD'])} / {_p(b['SD'])} | "
            f"{_p(s['BT'])} / {_p(b['BT'])} | {_p(b['BT_total'])} | {_p(s['total'])} | "
            f"{r['PMEA']:.4f} | {r['PMEB']:.4f} |"
        )
    return "\n".join(out)


def cross_process_table(
    rows: list[dict[str, Any]],
    itp: dict[str, dict[int, float]] | None,
    reference_2428: dict[int, tuple[int | None, str]],
    reference_2024: dict[int, tuple[int, str]],
) -> str:
    """Synthetic VNR of each reference company beside the base VNR of
    the same company in RE 908 (2020-2024, CLP Dec 2019) and in ITP v2
    (2024-2028, CLP Dec 2022 deflated to Dec 2019 by the CPI)."""
    by_name = {reference_2024[r["atd"]][1]: r for r in rows}
    out = [
        "| Company | ATD 20-24 / 24-28 | VNR synth | VNR RE 908 (2020) | "
        "VNR ITP v2 (2022, Dec-2019 CLP) | synth / RE 908 | synth / ITP v2 | "
        "VADSD RE 908 / ITP v2 (Dec-2019 CLP/kW-yr) |",
        "|" + "---|" * 8,
    ]
    for atd2, (_sid, name) in sorted(reference_2428.items()):
        r = by_name.get(name)
        itp_vnr = (
            float(itp["vnr_base"][atd2]) / CPI_DEC2022_OVER_DEC2019 if itp else None
        )
        itp_vad = float(itp["VADSD"][atd2]) / CPI_DEC2022_OVER_DEC2019 if itp else None
        if r is None:
            out.append(
                f"| {name} | - / {atd2} | - | - | "
                f"{'-' if itp_vnr is None else f'{itp_vnr / 1e9:,.1f}'} | - | - | "
                f"- / {'-' if itp_vad is None else f'{itp_vad:,.0f}'} |"
            )
            continue
        syn = float(r["synthetic"]["vnr_total"])
        re_v = float(r["re908"]["vnr_total"])
        re_vad = float(r["re908"].get("vad", {}).get("VADSD", 0.0))
        out.append(
            f"| {name} | {r['atd']} / {atd2} | {syn / 1e9:,.1f} | {re_v / 1e9:,.1f} | "
            f"{'-' if itp_vnr is None else f'{itp_vnr / 1e9:,.1f}'} | {syn / max(re_v, 1.0):.2f} | "
            f"{'-' if itp_vnr is None else f'{syn / max(itp_vnr, 1.0):.2f}'} | "
            f"{re_vad:,.0f} / {'-' if itp_vad is None else f'{itp_vad:,.0f}'} |"
        )
    return "\n".join(out)


def design_table(rows: list[dict[str, Any]]) -> str:
    """Base design (no optimisation) vs RE 908 base VNR, by level, with
    the MV cost per km split into conductor / civil + equipment."""
    out = [
        "| ATD | base VNR synth [bn CLP] | ratio total | AT s/r | SD s/r | BT s/r | "
        "MT km synth / modelo | MT conductor / civil+eq per km synth [M CLP] | "
        "MT conductor / civil+eq per km modelo [M CLP] | "
        "MT conductor per km SEC inventory [M CLP] |",
        "|" + "---|" * 10,
    ]
    for r in rows:
        out.append(
            f"| {r['atd']} | {r['vnr_total'] / 1e9:,.1f} | {r['ratio_total']:.2f} | "
            f"{r['ratio_at']:.2f} | {r['ratio_sd']:.2f} | {r['ratio_bt']:.2f} | "
            f"{r['km_mt']:,.0f} / {r['km_mt_modelo']:,.0f} | "
            f"{r['mt_conductor_per_km'] / 1e6:.2f} / {r['mt_civil_per_km'] / 1e6:.2f} | "
            f"{r['modelo_conductor_per_km'] / 1e6:.2f} / {r['modelo_civil_per_km'] / 1e6:.2f} | "
            f"{r.get('inventory_conductor_per_km', 0.0) / 1e6:.2f} |"
        )
    return "\n".join(out)


def design_row(
    atd: int,
    manifests: list[tuple[dict[str, Any], float]],
    re908_vnr: dict[str, float],
    modelo: dict[str, dict[str, float]],
    inventory_conductor_per_km: float = 0.0,
) -> dict[str, Any]:
    """Weighted base design of an ATD (*manifests*: (manifest, weight) of
    its representative feeders) against RE 908 Tabla 3-3 and the
    empresa modelo quantities (Cuadro 3-9, keys ``AT-A-km`` ...);
    *inventory_conductor_per_km* is the MT conductor VNR per km of the
    reference company's real network (SEC inventory)."""
    vnr = dict.fromkeys(("MT-A", "MT-S", "SD", "BT-A", "BT-S"), 0.0)
    km_mt = mt_cond = mt_civ = 0.0
    for man, w in manifests:
        for k in vnr:
            vnr[k] += w * float(man["base_vnr_clp"].get(k, 0.0))
        for sec in man["sections"].values():
            if str(sec["cls"]).startswith("MT"):
                km_mt += w * float(sec["km"])
                mt_cond += w * float(sec["conductor_clp"])
                mt_civ += w * float(sec["civil_clp"])
    total = sum(vnr.values())
    at = vnr["MT-A"] + vnr["MT-S"]
    bt = vnr["BT-A"] + vnr["BT-S"]
    re_at = float(re908_vnr["AT-A"]) + float(re908_vnr["AT-S"])
    re_sd = sum(float(re908_vnr[k]) for k in ("SD-A", "SD-S", "SD-O"))
    re_bt = float(re908_vnr["BT-A"]) + float(re908_vnr["BT-S"])

    def m(key: str, field: str = "vnr_clp") -> float:
        return float(modelo.get(key, {}).get(field, 0.0))

    km_mod = m("AT-A-km", "qty") + m("AT-S-km", "qty")
    civ_mod = sum(
        m(f"AT-{w}-{k}")
        for w in ("A", "S")
        for k in (
            "poles",
            "structures",
            "equipment",
            "grounding",
            "other",
            "vaults",
            "ducts_km",
        )
    )
    return {
        "atd": atd,
        "vnr_clp": vnr,
        "vnr_total": total,
        "ratio_total": total / max(float(re908_vnr["total"]), 1.0),
        "ratio_at": at / max(re_at, 1.0),
        "ratio_sd": vnr["SD"] / max(re_sd, 1.0),
        "ratio_bt": bt / max(re_bt, 1.0),
        "km_mt": km_mt,
        "km_mt_modelo": km_mod,
        "mt_conductor_per_km": mt_cond / max(km_mt, 1e-9),
        "mt_civil_per_km": mt_civ / max(km_mt, 1e-9),
        "modelo_conductor_per_km": (m("AT-A-km") + m("AT-S-km")) / max(km_mod, 1e-9),
        "modelo_civil_per_km": civ_mod / max(km_mod, 1e-9),
        "inventory_conductor_per_km": inventory_conductor_per_km,
    }
