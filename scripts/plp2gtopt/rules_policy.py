# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hard-first hydro rules (``--rules-mode hard_first``, the default).

Owner decision 2026-12-06: gtopt has SDDP feasibility cuts, so a binding
hydro rule is a HARD row and the dry states are handled by the cuts, not
by PSR-style penalties.  ``--rules-mode legacy`` keeps the earlier
plp2gtopt output (soft floors priced at the water-value anchor).

What changes under ``hard_first`` (every item screened first with
:mod:`gtopt_shared.rules_screen` over the hydrologies of the case):

* hydro ``pmin`` (soft since 2026-05 via ``pmin_fcost``): hard, as in
  PLP (a column bound);
* waterway minimum flows (``*_fmin_as_flow_right`` FlowRights, soft via
  ``fcost``): back to the waterway's own hard ``fmin`` as in PLP (a
  FlowRight is a consumptive extraction: forcing it would take the
  minimum flow out of the river instead of passing it downstream);
* hydro ``pmin`` that PLP uses to encode a minimum river flow
  (:data:`PMIN_CLASSES`, ``--pmin-min-flow on``, the default): a hard
  minimum-flow user constraint on turbine + spill to the same downstream
  junction (``<gen>_min_flow``, ``UserConstraint/pmin_min_flow``), so
  spilled water counts where it physically reaches the river, and the
  generator floor is dropped;
* plpminembh.dat floors (``soft_emin``, PLP ``vmh`` slack at
  ``EmbCostoH``): stay SOFT, one end-of-stage row as in PLP (the "h"
  is "holgura"); never merged into the hard ``emin`` schedule;
* the hard ``emin`` schedule (plpmanem) and a hard ``efin`` are screened
  too: a level no operation can reach is clipped;
* irrigation-diversion FlowRights with ``fmin = 0`` and no target lose
  their inert ``fcost`` (nothing to fail);
* ``model_options.battery_cost_eps`` / ``loss_thermal_cost`` default to
  0.1 USD/MWh (small real costs, wanted).

A rule perfect operation cannot meet in some hydrology is handled by
``--infeasible-rules``: ``adjust`` (default) clips it to the deliverable
level and keeps it hard; ``split`` keeps the hard row at the deliverable
level and prices the undeliverable remainder at ``--rule-split-cost``
(a tie-breaker, USD/hm³, on volume floors).  Hydro ``pmin``, minimum
flows and ``efin`` have no two-level form, so ``split`` acts as
``adjust`` on them (logged).

Spill is not touched here: plp2gtopt already emits free spill
(``spillway_cost = 0``); ``--plp-spill-costs`` is the PLP-parity opt-in.

Every decision is written to ``<output_dir>/rules_screen.json``.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any, Mapping

import numpy as np
import pandas as pd

from gtopt_shared.dataframe import write_parquet
from gtopt_shared.rules_screen import (
    ScreenCase,
    ScreenResult,
    nearest_reservoir,
    own_release,
    screen_flow_floor,
    screen_volume_floor,
)

_logger = logging.getLogger(__name__)

RULES_MODES = ("hard_first", "legacy")
INFEASIBLE_RULES = ("adjust", "split")
DEFAULT_RULES_MODE = "hard_first"
DEFAULT_INFEASIBLE_RULES = "adjust"
#: Tie-breaker on the undeliverable remainder under ``split``.
DEFAULT_RULE_SPLIT_COST = 0.1
#: Small real costs the hard-first build sets when not given [USD/MWh].
DEFAULT_COST_EPS = 0.1
#: Report file written next to the case JSON.
REPORT_FILE = "rules_screen.json"
_WATERWAY_FMIN_SUFFIX = "_fmin_as_flow_right"
PMIN_MIN_FLOW_MODES = ("on", "off")
DEFAULT_PMIN_MIN_FLOW = "on"
SOFT_EFIN_MODES = ("on", "off")
DEFAULT_SOFT_EFIN = "on"
INVERNADA_EMBALSAR_MODES = ("priced", "hard")
DEFAULT_INVERNADA_EMBALSAR = "priced"
#: First uid of the ``<gen>_min_flow`` user constraints.
_MIN_FLOW_UC_UID_START = 9500
#: Pmin classes of the Chilean SEN hydro plants whose PLP ``Pmin``
#: (plpcnfce.dat / plpmance.dat) is > 0, with the PLP evidence.  Classes:
#: ``ecological_flow`` (legal minimum flow, environmental permit),
#: ``disguised_min_flow`` (a river / irrigation minimum flow written as a
#: power floor) and ``cen_operating_min`` (a unit's operating minimum).
#: The first two become a minimum flow under ``--pmin-min-flow on``; an
#: operating minimum stays a hard generator ``pmin``.  Evidence read from
#: the CEN PLP medium-term base (plp_5y, 2025-10).
PMIN_CLASSES: dict[str, tuple[str, str]] = {
    "PALMUCHO": (
        "ecological_flow",
        "Ralco ecological flow (RCA) turbined at Palmucho: plpmance PotMin "
        "10.18-27.14 MW by month at PotMax 12-32 MW (the plant runs at its "
        "floor); Palmucho turbine and its spill both reach PANGUE",
    ),
    "PANGUE": (
        "disguised_min_flow",
        "plpmance PotMin 0-46.13 MW by month (7.33/11.43/20/23/46.13) at "
        "PotMax 225-450 MW: a seasonal flow schedule, not a unit minimum; "
        "Bio-Bio continuity to ANGOSTURA (turbine and spill)",
    ),
    "PILMAIQUEN": (
        "disguised_min_flow",
        "plpmance PotMin 0-4.38 MW by month (cnfce 7 MW) at PotMax "
        "27.5-35.2 MW: river Pilmaiquen continuity to RUCATAYO",
    ),
    "MACHICURA": (
        "disguised_min_flow",
        "plpmance PotMin 0-27 MW in 12+ monthly values at PotMax 0-90 MW: "
        "Maule irrigation deliveries through Machicura to the Maule Sur "
        "canal junction (RieSur123SCDZ), turbine or spill",
    ),
    "ABANICO": (
        "disguised_min_flow",
        "plpmance PotMin 0.69-2.76 MW by month (cnfce 0) at PotMax "
        "52-90 MW: Laja river minimum below the Abanico intake",
    ),
    "ANTUCO": (
        "cen_operating_min",
        "cnfce PotMin 20 MW constant, no plpmance entry: a unit operating minimum",
    ),
    "ANGOSTURA": (
        "cen_operating_min",
        "plpmance PotMin 0 or 40 MW (on/off step) at PotMax 188-328 MW: an "
        "operating minimum; no spill waterway in the PLP topology",
    ),
}
_FLOW_CLASSES = ("ecological_flow", "disguised_min_flow")
_BLOCK_COLS = ["stage", "block", "uid", "value"]
#: Right-hand-side table of the ``<gen>_min_flow`` user constraints.
_MIN_FLOW_RHS = "pmin_min_flow"
#: Clipped entries listed per rule in the report.
_MAX_LISTED = 24


def apply_cost_eps(model_options: dict[str, Any], rules_mode: str) -> None:
    """Default ``battery_cost_eps`` / ``loss_thermal_cost`` under hard_first."""
    if rules_mode != "hard_first":
        return
    model_options.setdefault("battery_cost_eps", DEFAULT_COST_EPS)
    model_options.setdefault("loss_thermal_cost", DEFAULT_COST_EPS)


class RulesPolicy:
    """Apply the hard-first policy to a plp2gtopt planning in place."""

    def __init__(self, planning: dict[str, Any], options: Mapping[str, Any]) -> None:
        self.planning = planning
        self.system: dict[str, Any] = planning.setdefault("system", {})
        self.output_dir = Path(options.get("output_dir") or ".")
        self.split = (
            str(options.get("infeasible_rules") or DEFAULT_INFEASIBLE_RULES) == "split"
        )
        cost = options.get("rule_split_cost")
        self.split_cost = float(DEFAULT_RULE_SPLIT_COST if cost is None else cost)
        compression = options.get("compression")
        self._pq_kw = (
            {"compression": compression}
            if compression and compression != "uncompressed"
            else {}
        )
        # ``--soft-storage-bounds`` is an explicit request for soft
        # storage floors: hard_first leaves every soft_emin alone then.
        self.keep_soft_storage = bool(options.get("soft_storage_bounds"))
        self.pmin_min_flow = (
            str(options.get("pmin_min_flow") or DEFAULT_PMIN_MIN_FLOW) == "on"
        )
        self.case = ScreenCase(planning, self.output_dir)
        self.report: list[dict[str, Any]] = []
        # Volume floors of the flow screen (hard emin only, as the flow
        # rules go first) and forced releases of the volume screen.
        self._release: dict[str, np.ndarray] = {}
        self._dropped_rights: set[str] = set()

    # ------------------------------------------------------------------
    def run(self) -> list[dict[str, Any]]:
        """Screen and rewrite every rule; return the decision log."""
        if self.case.num_blocks == 0:
            return []
        self._flow_rights()
        self._generator_pmin()
        self._volume_floors()
        self._efin()
        self._write_report()
        return self.report

    # ------------------------------------------------------------------
    # helpers
    # ------------------------------------------------------------------
    def _log(
        self,
        kind: str,
        element: str,
        res: ScreenResult | None,
        action: str,
        unit: str,
        note: str = "",
        **extra: str,
    ) -> None:
        entry: dict[str, Any] = {
            "kind": kind,
            "element": element,
            "action": action,
            "unit": unit,
        }
        entry.update({k: v for k, v in extra.items() if v})
        if res is not None:
            entry["rule_max"] = round(float(np.max(res.rule, initial=0.0)), 6)
            entry["max_gap"] = round(res.max_gap, 6)
            entry["clipped_count"] = len(res.clipped_positions())
            entry["worst_scenarios"] = sorted(set(res.worst.values()))
            entry["clipped"] = [
                {
                    "at": pos,
                    "rule": round(float(res.rule[pos]), 6),
                    "deliverable": round(float(res.deliverable[pos]), 6),
                    "scenario": res.worst.get(pos),
                }
                for pos in res.clipped_positions()[:_MAX_LISTED]
            ]
        if note:
            entry["note"] = note
        self.report.append(entry)
        if action in ("adjusted", "split"):
            _logger.info(
                "rules (hard_first): %s %s -> %s (gap up to %g %s)",
                kind,
                element,
                action,
                entry.get("max_gap", 0.0),
                unit,
            )

    def _write_table(
        self, cls: str, stem: str, rows: list[tuple[float, ...]], cols: list[str]
    ) -> None:
        if not rows:
            return
        out = self.output_dir / cls
        out.mkdir(parents=True, exist_ok=True)
        df = pd.DataFrame(rows, columns=cols)
        write_parquet(df, out / f"{stem}.parquet", **self._pq_kw)

    def _block_rows(self, uid: int, values: np.ndarray) -> list[tuple[float, ...]]:
        case = self.case
        return [
            (
                case.stage_uids[int(case.block_stage_pos[b])],
                case.block_uids[b],
                uid,
                float(values[b]),
            )
            for b in range(case.num_blocks)
        ]

    def _stage_series(self, cls: str, ref: Any, uid: int, default: float) -> np.ndarray:
        """Per-stage value (last block of the stage) of *ref*."""
        case = self.case
        series = case.series(
            cls, ref, uid, scenario=case.scenario_uids[0], default=default
        )
        out = np.full(case.num_stages, default)
        for b in range(case.num_blocks):
            out[case.block_stage_pos[b]] = series[b]
        return out

    # ------------------------------------------------------------------
    # flow floors
    # ------------------------------------------------------------------
    def _flow_rights(self) -> None:
        rows: list[tuple[float, ...]] = []
        for fr in self.system.get("flow_right_array", []) or []:
            if not isinstance(fr, dict):
                continue
            name = str(fr.get("name", ""))
            if (
                fr.get("fcost") is not None
                and fr.get("target") is None
                and fr.get("discharge") is None
                and not fr.get("fmin")
            ):
                # Nothing to fail: the fcost of a right without a target
                # and with fmin = 0 is inert.
                fr.pop("fcost")
                self._log("flow_right_fcost", name, None, "dropped_inert", "")
                continue
            if not name.endswith(_WATERWAY_FMIN_SUFFIX) or fr.get("fcost") is None:
                continue
            self._restore_waterway_fmin(fr, rows)
        self._write_table("Waterway", "fmin_rules", rows, _BLOCK_COLS)
        if self._dropped_rights:
            self.system["flow_right_array"] = [
                fr
                for fr in self.system.get("flow_right_array", []) or []
                if not (isinstance(fr, dict) and fr.get("name") in self._dropped_rights)
            ]

    def _restore_waterway_fmin(
        self, fr: dict[str, Any], rows: list[tuple[float, ...]]
    ) -> None:
        """Waterway minimum flow back on the waterway, hard and screened.

        The soft transform moved it to a consumptive FlowRight at the
        waterway's downstream junction: forced, that right would take the
        minimum flow out of the river.  PLP keeps it as a hard bound of
        the waterway flow column.
        """
        name = str(fr.get("name", ""))
        ww_name = name[: -len(_WATERWAY_FMIN_SUFFIX)]
        waterway = next(
            (
                w
                for w in self.system.get("waterway_array", []) or []
                if isinstance(w, dict) and w.get("name") == ww_name
            ),
            None,
        )
        if waterway is None:
            self._log("waterway_fmin", name, None, "kept_soft", "m3/s", "no waterway")
            return
        case = self.case
        target = fr.get("target", fr.get("discharge"))
        floor = case.series(
            "FlowRight", target, int(fr.get("uid", 0)), scenario=case.scenario_uids[0]
        )
        junction = str(waterway.get("junction_a"))
        res = screen_flow_floor(case, junction, floor)
        self._note_release(junction, res.deliverable)
        rows.extend(self._block_rows(int(waterway.get("uid", 0)), res.deliverable))
        waterway["fmin"] = "fmin_rules"
        self._dropped_rights.add(name)
        action = "adjusted" if res.clipped else "hard"
        note = "waterway fmin (FlowRight dropped)"
        if self.split and res.clipped:
            note += "; split has no two-level form for a waterway fmin: adjusted"
        self._log("waterway_fmin", ww_name, res, action, "m3/s", note)

    def _generator_pmin(self) -> None:
        turbines = {
            str(t.get("generator") or t.get("name")): t
            for t in self.system.get("turbine_array", []) or []
            if isinstance(t, dict)
        }
        rows: list[tuple[float, ...]] = []
        flow_rows: list[tuple[float, ...]] = []
        case = self.case
        summary: dict[str, list[str]] = {}
        for gen in self.system.get("generator_array", []) or []:
            if not isinstance(gen, dict):
                continue
            name = str(gen.get("name"))
            turbine = turbines.get(name)
            # every hydro pmin: soft ones (pmin_fcost) and hard ones
            # (--no-soft-min-flows) of a turbine-linked generator
            if gen.get("pmin_fcost") is None and (
                turbine is None or gen.get("pmin") in (None, 0, 0.0)
            ):
                continue
            gen.pop("pmin_fcost", None)
            pmin_class, evidence = PMIN_CLASSES.get(name, ("unclassified", ""))
            pf = turbine.get("production_factor") if turbine else None
            if not isinstance(pf, (int, float)) or pf <= 0 or turbine is None:
                summary.setdefault(f"pmin_kept:{pmin_class}", []).append(name)
                self._log(
                    "hydro_pmin",
                    name,
                    None,
                    "hard",
                    "MW",
                    "not screened (no scalar production factor)",
                    pmin_class=pmin_class,
                )
                continue
            uid = int(gen.get("uid", 0))
            pmin = case.series(
                "Generator", gen.get("pmin"), uid, scenario=case.scenario_uids[0]
            )
            if not np.any(pmin > 0):
                continue
            ends = self._turbine_ends(turbine)
            res = screen_flow_floor(case, ends[0], pmin / float(pf))
            self._note_release(ends[0], res.deliverable)
            note = (
                "split has no two-level form: adjusted"
                if self.split and res.clipped
                else ""
            )
            action = "adjusted" if res.clipped else "hard"
            if self.pmin_min_flow and pmin_class in _FLOW_CLASSES:
                uc_uid = self._min_flow_constraint(name, turbine, ends, evidence)
                flow_rows.extend(self._block_rows(uc_uid, res.deliverable))
                gen["pmin"] = 0.0
                summary.setdefault(f"min_flow:{pmin_class}", []).append(name)
                self._log(
                    "hydro_min_flow",
                    name,
                    res,
                    action,
                    "m3/s",
                    note,
                    pmin_class=pmin_class,
                    evidence=evidence,
                )
                continue
            mw = ScreenResult(
                rule=res.rule * pf,
                deliverable=res.deliverable * pf,
                worst=res.worst,
            )
            summary.setdefault(f"pmin_kept:{pmin_class}", []).append(name)
            if res.clipped:
                rows.extend(self._block_rows(uid, mw.deliverable))
                gen["pmin"] = "pmin_rules"
            self._log(
                "hydro_pmin",
                name,
                mw,
                action,
                "MW",
                note,
                pmin_class=pmin_class,
                evidence=evidence,
            )
        self._write_table("Generator", "pmin_rules", rows, _BLOCK_COLS)
        self._write_table("UserConstraint", _MIN_FLOW_RHS, flow_rows, _BLOCK_COLS)
        self._pmin_summary(summary)

    def _pmin_summary(self, summary: dict[str, list[str]]) -> None:
        """Log + report: no hydro pmin left that is a minimum flow.

        Every hydro ``pmin`` still in the output must be an operating
        minimum (:data:`PMIN_CLASSES`).  A minimum-flow class left as a
        ``pmin`` (``--pmin-min-flow off``, or no scalar production
        factor) and an unclassified plant are warned about: classify it
        in :data:`PMIN_CLASSES` with its PLP evidence.
        """
        if not summary:
            return
        kept = {
            k.split(":", 1)[1]: sorted(v)
            for k, v in summary.items()
            if k.startswith("pmin_kept:")
        }
        flows = sorted(
            n for k, v in summary.items() if k.startswith("min_flow:") for n in v
        )
        disguised = sorted(n for c in _FLOW_CLASSES for n in kept.get(c, []))
        unclassified = kept.get("unclassified", [])
        operating = kept.get("cen_operating_min", [])
        self.report.append(
            {
                "kind": "hydro_pmin_summary",
                "min_flows": flows,
                "operating_minimums": operating,
                "disguised_left_as_pmin": disguised,
                "unclassified": unclassified,
            }
        )
        _logger.info(
            "hydro pmin (hard_first): %d minimum flow(s) %s; %d operating "
            "minimum(s) kept as pmin %s; %d disguised minimum flow(s) left as "
            "pmin; %d unclassified",
            len(flows),
            flows,
            len(operating),
            operating,
            len(disguised),
            len(unclassified),
        )
        if disguised:
            _logger.warning(
                "hydro pmin: minimum flow(s) left as a generator pmin %s "
                "(--pmin-min-flow off or no scalar production factor)",
                disguised,
            )
        if unclassified:
            _logger.warning(
                "hydro pmin: unclassified plant(s) %s kept as a hard pmin: "
                "classify them in rules_policy.PMIN_CLASSES with the PLP "
                "evidence (operating minimum or minimum flow)",
                unclassified,
            )

    def _turbine_ends(self, turbine: Mapping[str, Any]) -> tuple[str, str, str]:
        """(upstream junction, downstream junction, flow term) of a turbine."""
        ww_name = turbine.get("waterway")
        if ww_name and not turbine.get("junction_a"):
            ww = next(
                (
                    w
                    for w in self.system.get("waterway_array", []) or []
                    if isinstance(w, dict) and w.get("name") == ww_name
                ),
                {},
            )
            return (
                str(ww.get("junction_a")),
                str(ww.get("junction_b")),
                f"waterway('{ww_name}').flow",
            )
        return (
            str(turbine.get("junction_a")),
            str(turbine.get("junction_b")),
            f"turbine('{turbine.get('name')}').flow",
        )

    def _min_flow_constraint(
        self,
        name: str,
        turbine: Mapping[str, Any],
        ends: tuple[str, str, str],
        evidence: str,
    ) -> int:
        """Append ``<name>_min_flow``: turbine + spill to the same river.

        Spill counts only where it reaches the turbine's downstream
        junction: a spill waterway between the same two junctions, or the
        reservoir's spillway when its ``spill_junction`` is that junction.
        Spill routed elsewhere (another branch, the sink) never serves
        this minimum flow.
        """
        up, down, turbine_term = ends
        terms = [turbine_term]
        for ww in self.system.get("waterway_array", []) or []:
            if (
                isinstance(ww, dict)
                and ww.get("junction_a") == up
                and ww.get("junction_b") == down
                and ww.get("name") != turbine.get("waterway")
            ):
                terms.append(f"waterway('{ww.get('name')}').flow")
        res = self.case.reservoir_at(up)
        # gtopt creates the drain (spillway) column only when the
        # reservoir has a spillway_cost (plp2gtopt writes 0: free spill)
        if (
            res is not None
            and down
            and res.get("spill_junction") == down
            and res.get("spillway_cost") is not None
        ):
            terms.append(f"reservoir('{res.get('name')}').drain")
        ucs = self.system.setdefault("user_constraint_array", [])
        uid = (
            max(
                [_MIN_FLOW_UC_UID_START - 1]
                + [int(u.get("uid", 0)) for u in ucs if isinstance(u, dict)]
            )
            + 1
        )
        ucs.append(
            {
                "uid": uid,
                "name": f"{name}_min_flow",
                "expression": " + ".join(terms) + " >= 0",
                "rhs": _MIN_FLOW_RHS,
                "constraint_type": "raw",
                "description": (
                    f"minimum river flow below {name} [m3/s] (PLP pmin / "
                    f"production factor, hard_first): {evidence}"
                ),
            }
        )
        return uid

    def _note_release(self, junction: str, floor: np.ndarray) -> None:
        """Record the release a single upstream reservoir owes *junction*."""
        name = nearest_reservoir(self.case, junction)
        if name is None:
            return
        rel = own_release(self.case, name, junction, floor)
        if rel is None:
            return
        prev = self._release.get(name)
        self._release[name] = rel if prev is None else np.maximum(prev, rel)

    # ------------------------------------------------------------------
    # volume floors
    # ------------------------------------------------------------------
    def _volume_floors(self) -> None:
        """Screen the hard ``emin`` schedule; leave ``soft_emin`` soft.

        plpminembh.dat floors are PLP's ``vmh`` slack ("holgura"): one
        soft end-of-stage row ``vf + vmh >= VMinH`` priced at
        ``EmbCostoH`` (genpdminh.f).  They are emitted as ``soft_emin`` /
        ``soft_emin_cost`` (gtopt's stage-end soft row, same form) and
        never merged into the hard per-block ``emin`` (owner 2026-12-10).
        """
        rows: list[tuple[float, ...]] = []
        case = self.case
        for name, res in case.reservoirs.items():
            if not isinstance(res, dict):
                continue
            uid = int(res.get("uid", 0))
            if res.get("soft_emin") is not None:
                reason = (
                    "--soft-storage-bounds"
                    if self.keep_soft_storage
                    else "plpminembh slack (stage end)"
                )
                self._log("soft_emin", name, None, "kept_soft", "hm3", reason)
                if self.keep_soft_storage:
                    continue
            emin = self._stage_series("Reservoir", res.get("emin"), uid, 0.0)
            if not np.any(emin > 0):
                continue
            scr = screen_volume_floor(
                case, name, emin, forced_release=self._release.get(name)
            )
            if not scr.clipped:
                continue  # hard emin, reachable: nothing to do
            rows.extend(
                (case.stage_uids[t], uid, float(scr.deliverable[t]))
                for t in range(case.num_stages)
            )
            res["emin"] = "emin_rules"
            self._log("emin", name, scr, "adjusted", "hm3")
        self._write_table("Reservoir", "emin_rules", rows, ["stage", "uid", "value"])

    def _efin(self) -> None:
        case = self.case
        for name, res in case.reservoirs.items():
            efin = res.get("efin")
            if not isinstance(efin, (int, float)) or efin <= 0:
                continue
            if res.get("efin_cost"):
                # Soft terminal target (--soft-efin, a water value): no
                # rule to screen, logged for the report.
                self._log(
                    "efin",
                    name,
                    None,
                    "soft",
                    "hm3",
                    f"efin_cost {float(res['efin_cost']):g} USD/hm3",
                )
                continue
            rule = np.zeros(case.num_stages)
            rule[-1] = float(efin)
            scr = screen_volume_floor(
                case, name, rule, forced_release=self._release.get(name)
            )
            if not scr.clipped:
                self._log("efin", name, scr, "hard", "hm3")
                continue
            res["efin"] = float(scr.deliverable[-1])
            note = (
                "split has no two-level form for efin: adjusted" if self.split else ""
            )
            self._log("efin", name, scr, "adjusted", "hm3", note)

    def _write_report(self) -> None:
        if not self.report:
            return
        self.output_dir.mkdir(parents=True, exist_ok=True)
        with open(self.output_dir / REPORT_FILE, "w", encoding="utf-8") as fh:
            json.dump(
                {
                    "rules_mode": "hard_first",
                    "infeasible_rules": "split" if self.split else "adjust",
                    "rule_split_cost": self.split_cost,
                    "pmin_min_flow": "on" if self.pmin_min_flow else "off",
                    "rules": self.report,
                },
                fh,
                indent=1,
            )


def apply_rules_policy(
    planning: dict[str, Any], options: Mapping[str, Any]
) -> list[dict[str, Any]]:
    """Entry point from ``GTOptWriter.to_json`` (no-op under ``legacy``)."""
    mode = str(options.get("rules_mode") or DEFAULT_RULES_MODE)
    if mode not in RULES_MODES:
        raise ValueError(f"unknown rules_mode {mode!r}; expected {RULES_MODES}")
    if mode == "legacy":
        return []
    return RulesPolicy(planning, options).run()
