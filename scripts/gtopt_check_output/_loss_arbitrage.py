# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Loss-arbitrage detector for gtopt solution outputs.

Flags per-(line, block) symptoms of fictitious transmission losses —
the LP exploiting the loss model as an energy sink when a bus-dual
pair-sum goes negative (see ``include/gtopt/line_enums.hpp`` and
``source/line_losses.cpp`` for the channel taxonomy):

* **Phantom circulation** (channel A): both directional flows are
  simultaneously positive and their sum dwarfs the net transfer.
  Requires the directional split (``Line/flown_sol`` — emitted with
  ``--write-out ...,extras:Line`` — or the legacy
  ``Line/flowp_sol``/``Line/flown_sol`` pair).
* **Loss inflation** (channels B/C/D): booked loss is above the loss
  model of the line at the net flow (:mod:`._loss_model`), where the pair
  of prices is negative.
* **Idle-line loss** (channel D at f=0 / channel E): booked loss on a
  line carrying (near-)zero flow.

For every flagged line the detector also reports the worst bus-dual
pair-sum ``π_a + π_b`` across the flagged blocks — the sizing input
for the ``loss_thermal_cost`` counter-measure: the loss sink is profitable
only while ``ε < −(π_a + π_b)/2``, so an override of
``ceil(|worst pair-sum| / 2 × safety)`` closes the channel on that
line.

.. warning::
   The sink **MIGRATES**: pricing the flagged lines pushes the LP to
   the next-cheapest lossy line.  Merge the overrides, re-solve, and
   re-run this check until no new lines are flagged.
"""

from __future__ import annotations

import math
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

import pandas as pd

from ._loss_model import (
    bus_uid_map,
    expected_loss,
    resolve_bus,
    resolve_line_specs,
)
from ._price_tol import PriceTol
from ._reader import BlockWeights, dataset_layout, open_dataset, row_weights
from ._resolve import fields_of

# Symptom labels (row precedence: phantom > idle > inflation).
SYMPTOM_PHANTOM = "phantom-circulation"
SYMPTOM_IDLE = "idle-line-loss"
SYMPTOM_INFLATION = "loss-inflation"

MIGRATION_NOTE = (
    "the fictitious-loss sink MIGRATES to the next-cheapest line: "
    "merge the loss_thermal_cost overrides into the case, re-solve, and "
    "re-run this check until no new lines are flagged"
)

#: A pair of prices is negative below ``-PAIR_TOL`` [USD/MWh].
PAIR_TOL = 1e-6

_KEY = ["scenario", "stage", "block", "uid"]


@dataclass
class LineDiagnosis:
    """Per-line loss-arbitrage diagnosis."""

    uid: int
    name: str
    worst_symptom: str
    arbitrage_mwh: float
    worst_pair_sum: float | None
    n_flagged: int


@dataclass
class LossArbitrageReport:
    """Aggregated loss-arbitrage report."""

    diagnoses: list[LineDiagnosis] = field(default_factory=list)
    total_fictitious_mwh: float = 0.0
    #: What the negative prices pay for it: ``-(λ_a + λ_b)/2`` per MWh.
    total_usd: float = 0.0
    notes: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """True when no line shows arbitrage symptoms."""
        return not self.diagnoses

    def summary(self, top_n: int = 10) -> dict[str, Any]:
        """JSON form: totals and the *top_n* lines."""
        return {
            "status": "OK" if self.ok else "WARN",
            "lines": len(self.diagnoses),
            "line_blocks": sum(d.n_flagged for d in self.diagnoses),
            "fictitious_mwh": self.total_fictitious_mwh,
            "usd": self.total_usd,
            "top_lines": [asdict(d) for d in self.diagnoses[:top_n]],
        }


def _load_long(results_dir: Path, stem: str) -> pd.DataFrame | None:
    """Load an output stream as a long-form ``(scenario, stage, block,
    uid, value)`` DataFrame regardless of the on-disk layout.

    Wide datasets (one ``uid:N`` column per element) are melted; long
    datasets pass through.  Line-class streams are small (lines ×
    blocks), so materialising them is fine — this is NOT for the wide
    Generator streams.
    """
    dataset = open_dataset(results_dir, stem)
    if dataset is None:
        return None
    names = set(dataset.schema.names)
    id_cols = [c for c in ("scenario", "stage", "block") if c in names]
    if dataset_layout(dataset) == "long":
        df = dataset.to_table(columns=id_cols + ["uid", "value"]).to_pandas()
    else:
        uid_cols = [n for n in dataset.schema.names if n.startswith("uid:")]
        if not uid_cols:
            return None
        df = dataset.to_table(columns=id_cols + uid_cols).to_pandas()
        df = df.melt(
            id_vars=id_cols,
            value_vars=uid_cols,
            var_name="uid",
            value_name="value",
        )
        df["uid"] = df["uid"].str.split(":").str[1].astype("int64")
    for col in ("scenario", "stage", "block"):
        if col not in df.columns:
            df[col] = 1
    df["uid"] = pd.to_numeric(df["uid"], errors="coerce").fillna(0).astype("int64")
    df["value"] = pd.to_numeric(df["value"], errors="coerce").fillna(0.0)
    return df[_KEY + ["value"]]


def _load_flows(
    results_dir: Path,
) -> tuple[pd.DataFrame | None, bool, list[str]]:
    """Return ``(flows, has_directional, notes)``.

    ``flows`` carries columns ``scenario, stage, block, uid, flow`` and
    — when the directional split is available — ``flow_p`` / ``flow_n``.
    """
    notes: list[str] = []
    flow = _load_long(results_dir, "Line/flow_sol")
    flown = _load_long(results_dir, "Line/flown_sol")
    if flow is not None:
        flow = flow.rename(columns={"value": "flow"})
        if flown is not None:
            flown = flown.rename(columns={"value": "flow_n"})
            flow = flow.merge(flown, on=_KEY, how="outer")
            flow[["flow", "flow_n"]] = flow[["flow", "flow_n"]].fillna(0.0)
            flow["flow_p"] = flow["flow"] + flow["flow_n"]
            return flow, True, notes
        notes.append(
            "Line/flown_sol absent (rerun with --write-out ...,extras:Line) "
            "— phantom-circulation channel skipped"
        )
        return flow, False, notes
    # Legacy directional pair (pre-unified-flow outputs).
    flowp = _load_long(results_dir, "Line/flowp_sol")
    if flowp is None:
        return None, False, notes
    flowp = flowp.rename(columns={"value": "flow_p"})
    if flown is not None:
        flown = flown.rename(columns={"value": "flow_n"})
        flows = flowp.merge(flown, on=_KEY, how="outer")
    else:
        flows = flowp
        flows["flow_n"] = 0.0
    flows[["flow_p", "flow_n"]] = flows[["flow_p", "flow_n"]].fillna(0.0)
    flows["flow"] = flows["flow_p"] - flows["flow_n"]
    return flows, flown is not None, notes


def _attach_pair_sums(
    flagged: pd.DataFrame,
    duals: pd.DataFrame | None,
    bus_a_uid: dict[int, int | None],
    bus_b_uid: dict[int, int | None],
) -> pd.Series:
    """Per flagged row, the bus-dual pair-sum ``π_a + π_b``.

    Long-form dual outputs drop zero rows, so a missing dual at a
    flagged (scenario, stage, block) is a true zero — filled as such.
    Rows whose line has no resolvable bus mapping get NaN.
    """
    if duals is None:
        return pd.Series(float("nan"), index=flagged.index)
    stb = ["scenario", "stage", "block"]
    duals = duals.rename(columns={"uid": "bus_uid", "value": "pi"})
    duals = duals.drop_duplicates(subset=stb + ["bus_uid"], keep="last")
    duals["bus_uid"] = duals["bus_uid"].astype("float64")
    out = flagged[stb + ["uid"]].copy()
    # float64 keys so None-mapped buses become NaN (never merge-match).
    out["bus_a_uid"] = pd.to_numeric(out["uid"].map(bus_a_uid), errors="coerce")
    out["bus_b_uid"] = pd.to_numeric(out["uid"].map(bus_b_uid), errors="coerce")
    merged = out.merge(
        duals.rename(columns={"bus_uid": "bus_a_uid", "pi": "pi_a"}),
        on=stb + ["bus_a_uid"],
        how="left",
    ).merge(
        duals.rename(columns={"bus_uid": "bus_b_uid", "pi": "pi_b"}),
        on=stb + ["bus_b_uid"],
        how="left",
    )
    pi_a = merged["pi_a"].fillna(0.0)
    pi_b = merged["pi_b"].fillna(0.0)
    pair = pi_a + pi_b
    # No bus mapping at all → NaN (cannot size the override).
    no_map = merged["bus_a_uid"].isna() & merged["bus_b_uid"].isna()
    pair[no_map.to_numpy()] = float("nan")
    pair.index = flagged.index
    return pair


def detect_loss_arbitrage(
    results_dir: Path,
    planning: dict,
    *,
    tol: float = 1e-3,
    circulation_factor: float = 3.0,
) -> LossArbitrageReport:
    """Detect loss-arbitrage symptoms per (line, block).

    :param tol: flow / loss tolerance (MW per block; also the loss
        excess over the loss model of the line).
    :param circulation_factor: ``k`` in the phantom-circulation test
        ``flow_p + flow_n > k × |net flow|``.
    """
    report = LossArbitrageReport()

    flows, has_directional, notes = _load_flows(results_dir)
    report.notes.extend(notes)
    if flows is None:
        report.notes.append(
            "Line/flow_sol (and legacy flowp_sol) absent — check skipped"
        )
        return report

    loss = _load_long(results_dir, "Line/loss_sol")
    has_loss = loss is not None
    if loss is not None:
        loss = loss.rename(columns={"value": "loss"})
        df = flows.merge(loss, on=_KEY, how="outer")
    else:
        df = flows.copy()
        df["loss"] = 0.0
        report.notes.append(
            "Line/loss_sol absent — loss-inflation / idle-line channels "
            "skipped; fictitious energy uses the circulating-flow proxy"
        )
    num_cols = [c for c in ("flow", "flow_p", "flow_n", "loss") if c in df.columns]
    df[num_cols] = df[num_cols].fillna(0.0)

    lines = planning.get("system", {}).get("line_array", []) or []
    if not lines:
        report.notes.append("no line_array in the planning JSON — check skipped")
        return report
    name_of = {int(ln.get("uid", 0)): str(ln.get("name", "")) for ln in lines}
    specs = resolve_line_specs(planning, fields_of(planning, results_dir))
    # A line without losses in the planning should book none; a line whose
    # resistance is unknown (NaN) is not judged.
    known = df["uid"].isin(specs)
    df["analytic"] = expected_loss(df["flow"], df["uid"], specs).where(known, 0.0)
    df["allow"] = (
        df["uid"].map({u: s.allowance for u, s in specs.items()}).where(known, 0.0)
    )
    df["hours"] = row_weights(df, BlockWeights(planning))

    bus_map = bus_uid_map(planning)
    bus_a_uid, bus_b_uid = (
        {int(ln.get("uid", 0)): resolve_bus(ln.get(end), bus_map) for ln in lines}
        for end in ("bus_a", "bus_b")
    )
    duals = _load_long(results_dir, "Bus/balance_dual")
    if duals is None:
        report.notes.append(
            "Bus/balance_dual absent — pair-sums (and loss_thermal_cost "
            "override sizing) unavailable"
        )
    else:
        duals = PriceTol(planning).clean(duals)
    df = df.reset_index(drop=True)

    # ── Channels ────────────────────────────────────────────────────────
    if has_directional:
        min_dir = df[["flow_p", "flow_n"]].min(axis=1)
        phantom = (min_dir > tol) & (
            (df["flow_p"] + df["flow_n"]) > circulation_factor * df["flow"].abs()
        )
    else:
        min_dir = pd.Series(0.0, index=df.index)
        phantom = pd.Series(False, index=df.index)
    excess = df["loss"] - df["analytic"]
    if has_loss:
        above = excess > tol + df["allow"]
    else:
        # Circulating-flow proxy (phantom-only detection).
        excess = 2.0 * min_dir
        above = pd.Series(False, index=df.index)
    df["fictitious_mwh"] = excess.clip(lower=0.0) * df["hours"]

    # A loss above the model only pays where the pair of prices is
    # negative; elsewhere it is counted, but it is not arbitrage.
    df = df.assign(phantom=phantom, idle=df["flow"].abs() < tol)[phantom | above]
    if df.empty:
        return report
    df["pair_sum"] = _attach_pair_sums(df, duals, bus_a_uid, bus_b_uid)
    paid = df["phantom"] | ~(df["pair_sum"] >= -PAIR_TOL)
    if not paid.all():
        rest = df[~paid]
        report.notes.append(
            f"{len(rest)} line-block(s) on {rest['uid'].nunique()} line(s) book "
            f"{rest['fictitious_mwh'].sum():.3f} MWh above the loss model at prices "
            "that are not negative: not arbitrage (loss_thermal_cost = 0, or a "
            "solution that is not a vertex)"
        )
    flagged = df[paid].copy()
    if flagged.empty:
        return report
    # Symptom of each row: phantom > idle > inflation.
    flagged["symptom"] = SYMPTOM_INFLATION
    flagged.loc[flagged["idle"], "symptom"] = SYMPTOM_IDLE
    flagged.loc[flagged["phantom"], "symptom"] = SYMPTOM_PHANTOM

    for uid, grp in flagged.groupby("uid", sort=True):
        uid_i = int(uid)
        arbitrage_mwh = float(grp["fictitious_mwh"].sum())
        # Worst symptom: the channel that books the most fictitious
        # energy; count-based fallback when the excess ties at zero.
        by_symptom = grp.groupby("symptom")["fictitious_mwh"].agg(["sum", "size"])
        worst_symptom = str(
            by_symptom.sort_values(["sum", "size"], ascending=False).index[0]
        )
        pair_min = grp["pair_sum"].min()
        worst_pair: float | None = None if pd.isna(pair_min) else float(pair_min)
        report.diagnoses.append(
            LineDiagnosis(
                uid=uid_i,
                name=name_of.get(uid_i, f"uid:{uid_i}"),
                worst_symptom=worst_symptom,
                arbitrage_mwh=arbitrage_mwh,
                worst_pair_sum=worst_pair,
                n_flagged=int(len(grp)),
            )
        )

    report.diagnoses.sort(key=lambda d: -d.arbitrage_mwh)
    report.total_fictitious_mwh = float(flagged["fictitious_mwh"].sum())
    report.total_usd = float(
        (flagged["fictitious_mwh"] * (-0.5 * flagged["pair_sum"]).clip(lower=0.0)).sum()
    )
    report.notes.append(MIGRATION_NOTE)
    return report


def format_table_lines(report: LossArbitrageReport) -> list[str]:
    """Human table: one row per flagged line plus a footer with the
    total fictitious-loss energy."""
    if report.ok:
        return ["no loss-arbitrage symptoms detected"]
    header = (
        f"{'uid':>5}  {'name':<24} {'worst symptom':<20} "
        f"{'arbitrage MWh':>14}  {'worst pi_a+pi_b':>16}"
    )
    lines = [header, "-" * len(header)]
    for d in report.diagnoses:
        pair = (
            f"{d.worst_pair_sum:16.2f}"
            if d.worst_pair_sum is not None
            else (f"{'n/a':>16}")
        )
        lines.append(
            f"{d.uid:>5}  {d.name:<24.24} {d.worst_symptom:<20} "
            f"{d.arbitrage_mwh:>14.2f}  {pair}"
        )
    lines.append(f"total fictitious-loss energy: {report.total_fictitious_mwh:.2f} MWh")
    return lines


def build_overrides(
    report: LossArbitrageReport, *, safety: float = 1.3
) -> dict[str, list[dict[str, float]]]:
    """Build the ``{"line_array": [{"uid": N, "loss_thermal_cost": E}]}``
    JSON snippet, ready to merge into the case.

    ``E = ceil(|worst pair-sum| / 2 × safety)`` — the loss sink profits
    at a rate of ``−(π_a + π_b)/2`` per fictitious MWh, so any ε above
    that (plus margin) makes the arbitrage unprofitable on that line.
    Lines whose worst pair-sum is non-negative (or unavailable) are
    skipped: there is no negative-LMP driver to price against.
    """
    entries: list[dict[str, float]] = []
    for d in report.diagnoses:
        if d.worst_pair_sum is None or d.worst_pair_sum >= 0.0:
            continue
        thermal_cost = math.ceil(abs(d.worst_pair_sum) / 2.0 * safety)
        entries.append({"uid": d.uid, "loss_thermal_cost": thermal_cost})
    return {"line_array": entries}


# ---------------------------------------------------------------------------
# Loss-thermal-cost acceptance: bus-hours priced below −ε
# ---------------------------------------------------------------------------

#: Finding text prefix of :func:`detect_loss_thermal_cost_invalidated`.
THERMAL_COST_INVALIDATED = "loss thermal cost invalidated"


@dataclass(frozen=True)
class EpsViolation:
    """One bus-hour whose price is below ``−ε`` of its lossy lines.

    ``loss_thermal_cost`` (ε) makes every MWh of loss cost ε, so booking a
    fictitious loss only pays while the bus price is below ``−ε``: a
    price under ``−ε`` means the guard no longer rules out loss
    inflation there.  ``excess_mw`` is the booked loss beyond the
    loss model of the line, summed over the bus's incident lines (0 when
    the LP did not exploit it).
    """

    bus: str
    scenario: int
    stage: int
    block: int
    lam: float
    thermal_cost: float
    excess_mw: float
    lines: tuple[str, ...]


def detect_loss_thermal_cost_invalidated(
    results_dir: Path,
    planning: dict,
    *,
    tol: float = 1e-3,
) -> list[EpsViolation]:
    """Bus-hours where ``λ < −ε`` for the bus's lossy lines.

    ε of a bus is the smallest ``loss_thermal_cost`` among its lines with
    a loss column; buses without one carry no loss guard and are skipped,
    as is an ε of 0.  The excess loss attached to each violation is the
    booked loss above the loss model of the line (:mod:`._loss_model`),
    counted only beyond *tol*.
    """
    duals = _load_long(results_dir, "Bus/balance_dual")
    if duals is None:
        return []
    specs = resolve_line_specs(planning, fields_of(planning, results_dir))
    ends = pd.DataFrame(
        [
            (bus, uid, spec.thermal_cost, spec.name)
            for uid, spec in specs.items()
            if spec.thermal_cost > 0.0
            for bus in (spec.bus_a, spec.bus_b)
            if bus is not None
        ],
        columns=["bus", "line", "cost", "name"],
    )
    bus_cost = ends.groupby("bus")["cost"].min()
    duals = duals[duals["uid"].isin(bus_cost.index)].rename(
        columns={"uid": "bus", "value": "lam"}
    )
    duals["cost"] = duals["bus"].map(bus_cost).astype("float64")
    duals = duals[duals["lam"] < -duals["cost"] - 1e-9].reset_index(drop=True)
    if duals.empty:
        return []

    excess_mw = pd.Series(0.0, index=duals.index)
    lines_of: dict[int, list[str]] = {}
    flow = _load_long(results_dir, "Line/flow_sol")
    loss = _load_long(results_dir, "Line/loss_sol")
    if flow is not None and loss is not None:
        df = flow.rename(columns={"value": "flow"}).merge(
            loss.rename(columns={"value": "loss"}), on=_KEY, how="outer"
        )
        df = df[df["uid"].isin(specs)].fillna({"flow": 0.0, "loss": 0.0})
        df["excess"] = df["loss"] - expected_loss(df["flow"], df["uid"], specs)
        allow = df["uid"].map({u: s.allowance for u, s in specs.items()})
        df = df[df["excess"] > tol + allow].rename(columns={"uid": "line"})
        hits = (
            duals.reset_index()
            .merge(ends[["bus", "line", "name"]], on="bus")
            .merge(df[[*_KEY[:3], "line", "excess"]], on=[*_KEY[:3], "line"])
        )
        excess_mw = excess_mw.add(hits.groupby("index")["excess"].sum(), fill_value=0.0)
        for idx, name in zip(hits["index"], hits["name"]):
            lines_of.setdefault(int(idx), []).append(str(name))

    bus_name = {
        int(b.get("uid", 0)): str(b.get("name", b.get("uid")))
        for b in planning.get("system", {}).get("bus_array", [])
    }
    duals["excess"] = excess_mw
    out = [
        EpsViolation(
            bus=bus_name.get(int(r["bus"]), str(int(r["bus"]))),
            scenario=int(r["scenario"]),
            stage=int(r["stage"]),
            block=int(r["block"]),
            lam=float(r["lam"]),
            thermal_cost=float(r["cost"]),
            excess_mw=float(r["excess"]),
            lines=tuple(lines_of.get(idx, ())),
        )
        for idx, r in enumerate(duals.to_dict("records"))
    ]
    out.sort(key=lambda v: (v.lam, v.bus, v.block))
    return out
