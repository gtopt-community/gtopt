"""Write the cells as gtopt case directories with a README each.

``cases/<cell>/<cell>.json`` (monolithic, the e2e input),
``<cell>_sddp.json`` (one phase per stage), ``<cell>_<variant>.json``,
``<cell>_stoch_sddp.json`` and ``README.md`` (data, hand solution, the
scipy reference table, the plausibility assertions and how to run).
"""

from __future__ import annotations

import json
import textwrap
from pathlib import Path
from typing import Any

from gtopt_lng_econ import MMBTU_PER_M3_LNG
from gtopt_lng_econ.cells import Cell
from gtopt_lng_econ.checks import chain_recovery, lmp_floor, violations
from gtopt_lng_econ.lp_ref import Result, solve
from gtopt_lng_econ.marginal import marginal, readme_lines
from gtopt_lng_econ.model import Case, to_planning


def _fmt(v: float | None, nd: int = 2) -> str:
    if v is None:
        return "—"
    if abs(v) < 0.5 * 10.0**-nd:
        v = 0.0
    return f"{v:,.{nd}f}".replace(",", " ")


def _data_lines(case: Case) -> list[str]:
    lines = [
        f"- time: {len(case.stages)} stages, block durations "
        f"{', '.join(_fmt(d, 0) for d in case.durations)} h",
        f"- load b1: {', '.join(_fmt(v, 0) for v in case.demand_of('b1'))} MW;"
        f" VOLL {_fmt(case.voll, 0)} USD/MWh",
    ]
    for g in case.gens:
        caps = case.per_block(g.cap)
        cap = (
            _fmt(caps[0], 0)
            if len(set(caps)) == 1
            else "/".join(_fmt(c, 0) for c in caps)
        )
        lines.append(
            f"- `{g.name}` (bus {g.bus}): {cap} MW, {_fmt(g.gcost)} USD/MWh"
            + (f", {g.co2_rate} tCO₂/MWh" if case.co2_price else "")
        )
    for t in case.terminals:
        kind = "reservoir twin" if t.as_reservoir else "LNG terminal"
        parts = [
            f"emax {_fmt(t.emax, 0)} m³",
            f"eini {_fmt(t.eini, 0)} m³",
            f"delivery {[round(d) for d in t.delivery]} m³ ({t.delivery_mode})",
            f"surplus_mode {t.surplus_mode}",
        ]
        if t.delivery_cost:
            parts.append(f"delivery_cost {_fmt(t.delivery_cost)} USD/m³")
        if t.annual_standing_loss:
            parts.append(f"boil-off {t.annual_standing_loss} p.u./year")
        if t.sendout_max is not None:
            parts.append(f"sendout_max {_fmt(t.sendout_max, 0)} m³/h")
        if t.spot_volume:
            parts.append(
                f"spot {_fmt(t.spot_volume, 0)} m³ × {t.spot_max} at "
                f"{_fmt(t.spot_cost)} USD/m³"
            )
        if t.efin is not None:
            parts.append(f"efin {_fmt(t.efin, 0)} m³ at {t.efin_cost} USD/m³")
        if t.gas_node:
            parts.append(f"gas_node {t.gas_node} (regas {t.regas_factor} km³/m³)")
        links = ", ".join(f"{lk.gen} {lk.hr} m³/MWh" for lk in t.links)
        lines.append(f"- {kind} `{t.name}`: {'; '.join(parts)}; links {links}")
    if case.co2_price:
        lines.append(f"- CO₂ price {_fmt(case.co2_price)} USD/t (emission zone)")
    for p in case.gas_pipes:
        lines.append(f"- pipe `{p.name}` {p.a} → {p.b}, fmax {_fmt(p.fmax, 0)} km³/h")
    for d in case.gas_demands:
        lines.append(
            f"- gas demand `{d.name}` at {d.node}: {_fmt(d.load, 0)} km³/h, "
            f"shedding {_fmt(d.fail_cost, 0)} USD/km³"
        )
    for s in case.gas_supplies:
        lines.append(
            f"- gas supply `{s.name}` at {s.node}: ≤ {_fmt(s.fmax, 0)} km³/h at "
            f"{_fmt(s.cost)} USD/km³"
        )
    for gt in case.gas_turbines:
        lines.append(f"- `{gt.gen}` burns {gt.hr} km³/MWh from {gt.node}")
    for ln in case.lines:
        lines.append(
            f"- line `{ln.name}` {ln.a}–{ln.b}: {ln.kv} kV, R {ln.r} Ω, "
            f"X {ln.x} Ω, {_fmt(ln.tmax, 0)} MW"
        )
    if case.loss_options:
        lines.append(f"- loss options: `{json.dumps(case.loss_options)}`")
    return lines


def _table(case: Case, res: Result) -> list[str]:
    head = ["block", "h"]
    head += [f"LMP {b} [USD/MWh]" for b in case.buses]
    head += [f"{g.name} [MW]" for g in case.gens]
    for t in case.terminals:
        head += [f"{t.name} vol [m³]", f"{t.name} value [USD/m³]"]
        if res.flare.get(t.name):
            head.append(f"{t.name} flare [m³/h]")
    for n in res.gas_price:
        head.append(f"{n} [USD/km³]")
    rows = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    for b, d in enumerate(case.durations):
        row = [str(b + 1), _fmt(d, 0)]
        row += [_fmt(res.lmp[bus][b], 4) for bus in case.buses]
        row += [_fmt(res.gen[g.name][b], 3) for g in case.gens]
        for t in case.terminals:
            row += [_fmt(res.volume[t.name][b], 1), _fmt(res.value[t.name][b], 4)]
            if res.flare.get(t.name):
                row.append(_fmt(res.flare[t.name][b], 4))
        for n in res.gas_price:
            row.append(_fmt(res.gas_price[n][b], 3))
        rows.append("| " + " | ".join(row) + " |")
    return rows


def _stage_lines(case: Case, res: Result) -> list[str]:
    out = []
    for t in case.terminals:
        for key, label, unit in (
            ("room", "room dual", "USD/m³"),
            ("release", "released share", "p.u."),
            ("spot", "spot cargoes", "cargoes"),
        ):
            vals = getattr(res, key).get(t.name, [])
            if any(v not in (None, 0.0) and abs(v) > 1e-9 for v in vals):
                out.append(
                    f"- `{t.name}` {label} per stage: "
                    + ", ".join(_fmt(v, 4) for v in vals)
                    + f" {unit}"
                )
    return out


def _wrap_markdown(lines: list[str], width: int = 80) -> list[str]:
    """Wrap prose / bullet lines at ``width`` (tables, headers, code kept).

    Consecutive blank lines collapse to one (markdownlint MD012 / MD013).
    """
    out: list[str] = []
    fence = False
    for raw in "\n".join(lines).split("\n"):
        if raw.startswith("```"):
            fence = not fence
        if not raw.strip():
            if out and not out[-1].strip():
                continue
            out.append("")
            continue
        if fence or raw.startswith(("|", "#")) or len(raw) <= width:
            out.append(raw)
            continue
        bullet = raw.startswith(("- ", "* "))
        out += textwrap.wrap(
            raw,
            width=width,
            subsequent_indent="  " if bullet else "",
            break_long_words=False,
            break_on_hyphens=False,
        )
    return out


def readme(cell: Cell) -> str:
    """The README.md text of ``cell``."""
    case = cell.case
    res = solve(case)
    lines = [
        f"# {cell.name} — {cell.title}",
        "",
        f"Group **{cell.group}** of the LNG economics matrix "
        "([docs/methods/lng-economics.md](../../docs/methods/lng-economics.md)).",
        "Synthetic data with realistic magnitudes (LNG 10 USD/MMBtu = "
        "214 USD/m³, CCGT 0.3 m³/MWh ≈ 6.4 MMBtu/MWh).",
        "",
        "## Data",
        "",
        *_data_lines(case),
        "",
        "## Hand solution",
        "",
        cell.hand,
        "",
        "## Reference LP (scipy HiGHS, `gtopt_lng_econ.lp_ref`)",
        "",
    ]
    if res.status != "optimal":
        lines += [f"Status: **{res.status}**.", ""]
    else:
        lines += [f"Objective {_fmt(res.objective)} USD.", ""]
        lines += _table(case, res)
        lines += ["", *_stage_lines(case, res)]
        rec = chain_recovery(case, res)
        for name, r in rec.items():
            if any(abs(v) > 1e-6 for v in r.values()):
                lines.append(
                    f"- `{name}` chain: power revenue {_fmt(r['revenue'])} USD"
                    f" + gas sales {_fmt(r['gas_sales'])} USD + resale net-back "
                    f"{_fmt(r['resale'])} USD − VOM {_fmt(r['vom'])} USD − flare "
                    f"{_fmt(r['flare'])} USD − cargo {_fmt(r['cargo'])} USD = "
                    f"rent {_fmt(r['rent'])} USD"
                )
        bad = violations(case, res)
        lines += [
            "",
            "Plausibility (`gtopt_lng_econ.checks`): "
            + ("all rules hold" if not bad else "; ".join(bad))
            + f"; LMP floor {_fmt(lmp_floor(case), 4)} USD/MWh.",
            "",
            *readme_lines(case, marginal(case)),
        ]
    lines += ["", "## Files and run", ""]
    lines.append(f"- `{cell.name}.json`: monolithic (e2e input).")
    if cell.sddp:
        lines.append(f"- `{cell.name}_sddp.json`: SDDP, one phase per stage.")
    if cell.stochastic:
        lines.append(
            f"- `{cell.name}_stoch_sddp.json`: SDDP, "
            f"{len(next(iter(cell.stochastic.values())))} equiprobable scenes "
            "(solar availability), forward/backward behaviour only."
        )
    for key in cell.variants:
        lines.append(f"- `{cell.name}_{key}.json`: variant `{key}`.")
    lines += [
        "",
        "```bash",
        "ulimit -c unlimited",
        f"gtopt {cell.name}.json --solver highs",
        f"python -m gtopt_lng_econ check {cell.name} output",
        "```",
        "",
        "The JSON files and this README are generated by "
        "`python -m gtopt_lng_econ write cases/`.",
        "",
    ]
    return "\n".join(_wrap_markdown(lines)).rstrip("\n") + "\n"


def _dump(path: Path, data: dict[str, Any]) -> None:
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def write_cell(cell: Cell, cases_dir: Path) -> Path:
    """Write ``cases_dir/<cell>/`` and return it."""
    out = cases_dir / cell.name
    out.mkdir(parents=True, exist_ok=True)
    _dump(out / f"{cell.name}.json", to_planning(cell.case))
    if cell.sddp:
        _dump(out / f"{cell.name}_sddp.json", to_planning(cell.case, "sddp"))
    if cell.stochastic:
        _dump(
            out / f"{cell.name}_stoch_sddp.json",
            to_planning(cell.case, "sddp", scenario_caps=cell.stochastic),
        )
    for key, case in cell.variants.items():
        _dump(out / f"{cell.name}_{key}.json", to_planning(case))
        if cell.sddp and key in ("bog", "ecost", "nobog", "infeasible"):
            _dump(out / f"{cell.name}_{key}_sddp.json", to_planning(case, "sddp"))
    (out / "README.md").write_text(readme(cell), encoding="utf-8")
    return out


def recovery_table(cells: list[Cell]) -> str:
    """Markdown cost recovery of the LNG chains with a purchased cargo.

    One row per terminal that pays for its gas (contract or spot), and
    the equal-weight means (per group and overall) of the rent per m³
    purchased [USD/m³].
    """
    rows = [
        "| case | terminal | cargo bought [m³] | cargo cost [USD] | "
        "rent [USD] | rent [USD/m³] |",
        "|---|---|---|---|---|---|",
    ]
    per_m3: list[float] = []
    by_group: dict[str, list[float]] = {}
    for c in cells:
        res = solve(c.case)
        if res.status != "optimal":
            continue
        rec = chain_recovery(c.case, res)
        for t in c.case.terminals:
            bought = sum(t.delivery) if t.delivery_cost else 0.0
            bought += t.spot_volume * sum(res.spot.get(t.name, []))
            r = rec[t.name]
            if bought <= 0 or r["cargo"] <= 0:
                continue
            per_m3.append(r["rent"] / bought)
            by_group.setdefault(c.group, []).append(per_m3[-1])
            rows.append(
                f"| {c.name} | {t.name} | {_fmt(bought, 0)} | {_fmt(r['cargo'])} "
                f"| {_fmt(r['rent'])} | {_fmt(per_m3[-1])} |"
            )
    for group, vals in by_group.items():
        rows.append(
            f"| mean of group {group} ({len(vals)} regimes) | | | | | "
            f"{_fmt(sum(vals) / len(vals))} |"
        )
    mean = sum(per_m3) / len(per_m3) if per_m3 else 0.0
    rows.append(f"| **mean over {len(per_m3)} regimes** | | | | | {_fmt(mean)} |")
    return "\n".join(rows) + "\n"


def price_table(cells: list[Cell]) -> str:
    """Markdown summary: cargo price, tank value, expected LMP."""
    rows = [
        "| case | cargo price [USD/MMBtu] | tank value [USD/m³] | "
        "tank value [USD/MMBtu] | VOM + HR × value [USD/MWh] | LMP [USD/MWh] |",
        "|---|---|---|---|---|---|",
    ]
    for c in cells:
        if c.price is None:
            continue
        tname, cargo, b = c.price
        res = solve(c.case)
        t = next(t for t in c.case.terminals if t.name == tname)
        value = res.value[tname][b]
        lk = t.links[0] if t.links else None
        if lk is not None:
            g = c.case.gen(lk.gen)
            mc = g.gcost + c.case.co2_price * g.co2_rate + lk.hr * value
        else:
            gt = c.case.gas_turbines[0]
            g = c.case.gen(gt.gen)
            mc = g.gcost + gt.hr * value / t.regas_factor
        rows.append(
            f"| {c.name} (block {b + 1}) | {_fmt(cargo / MMBTU_PER_M3_LNG)} | "
            f"{_fmt(value)} | {_fmt(value / MMBTU_PER_M3_LNG)} | {_fmt(mc)} | "
            f"{_fmt(res.lmp['b1'][b])} |"
        )
    return "\n".join(rows) + "\n"
