# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Canonical per-array field metadata for the gtopt JSON contract.

Pure data — no executable logic.  Each entry in ``FIELD_META`` is a list of
``(field, json_type, required, description, example)`` tuples that drives the
header / help / example rows of the corresponding worksheet (e.g. the
``bus_array`` sheet uses ``FIELD_META["bus_array"]``).  Lifted to
``gtopt_shared/`` because it's the canonical source of truth for entity
field schemas across all five planning-writer converters, and will be
the schema source for the Phase 4 entity-builder unification work.

Lifted from ``igtopt/_field_meta.py`` to ``gtopt_shared/`` on 2026-06-06
as part of issue #507 Phase 1.  The original ``igtopt._field_meta``
module remains as a thin re-export shim for backward compatibility.
"""

from __future__ import annotations

from typing import Any

_J_INT = "integer"
_J_STR = "string"
_J_NUM = "number"
_J_BOOL = "boolean (true/false)"
_J_ID = "integer or string (uid or name)"
_J_SCHED = "number | array | filename"
_J_ISCHED = "integer | array | filename"
_J_ARR = "JSON array"
_J_INT_OR_STR = "integer or string"
_J_STR_OR_ARR = "string | array"
_J_BIT = "integer (0/1)"

# Each entry: (json_type, required, description, example_value_or_None)
_COMMON_ID_FIELDS: list[tuple[str, str, bool, str, Any]] = [
    ("uid", _J_INT, True, "Unique numeric identifier", 1),
    ("name", _J_STR, True, "Human-readable element name", "elem1"),
    (
        "active",
        _J_ISCHED,
        False,
        "1 = active, 0 = inactive (default: 1); per-stage array or filename",
        None,
    ),
]

#: Per-array field metadata.
#: Keys match the JSON array names (e.g. "bus_array").
#: Values are lists of (field, json_type, required, description, example).
FIELD_META: dict[str, list[tuple[str, str, bool, str, Any]]] = {
    # ------------------------------------------------------------------
    # Simulation
    # ------------------------------------------------------------------
    "block_array": [
        ("uid", _J_INT, True, "Unique block identifier", 1),
        ("name", _J_STR, False, "Optional block label", "b1"),
        (
            "duration",
            _J_NUM,
            True,
            "Block duration in hours (e.g. 1.0 for hourly) [h]",
            1.0,
        ),
        (
            "time",
            _J_NUM,
            False,
            "Node time inside the stage period (real hours) for "
            "ramp_formula=central2. Default: block midpoint [h].",
            None,
        ),
        (
            "commitment_cell",
            _J_INT,
            False,
            "Commitment cell label (block stages): consecutive blocks with "
            "the same label share one commitment status (refined blocks add "
            "continuous variables only). Default: per-block status.",
            None,
        ),
    ],
    "stage_array": [
        ("uid", _J_INT, True, "Unique stage identifier", 1),
        ("name", _J_STR, False, "Optional stage label", "s1"),
        ("active", _J_BIT, False, "1 = active stage (default: 1)", None),
        (
            "first_block",
            _J_INT,
            True,
            "0-based index of the first block belonging to this stage",
            0,
        ),
        ("count_block", _J_INT, True, "Number of blocks in this stage", 8760),
        (
            "discount_factor",
            _J_NUM,
            False,
            "Discount factor applied to this stage's costs (default: 1.0) [p.u.]",
            1.0,
        ),
        (
            "month",
            _J_STR,
            False,
            "Calendar month tag (jan, feb, …, dec). Drives seasonal "
            "parameter lookups (e.g. irrigation schedules, monthly user_param).",
            None,
        ),
        (
            "chronological",
            _J_BOOL,
            False,
            "When true, blocks in this stage are chronologically ordered and "
            "the full unit-commitment model is built (startup/shutdown, "
            "ramps, min up/down). False / unset = per-block commitment "
            "(u only); inter-block data is ignored and reported per "
            "model_options.uc_nonchronological_data.",
            None,
        ),
        (
            "dependent_hydrology",
            _J_BOOL,
            False,
            "Dependent-hydrology (snowmelt) stage, PLP FDesh = T: the SDDP "
            "backward apertures of this stage re-draw only the flows marked "
            "independent_hydrology; every other flow keeps the scene's own "
            "inflow. False / unset = every flow follows the aperture.",
            None,
        ),
        (
            "cycle_group",
            _J_INT,
            False,
            "Storage cycle group id: consecutive stages of one phase with the "
            "same id form one weighted storage cycle for daily_cycle storages "
            "(sum of weight x daily SoC change = 0). Unset = per-stage closure.",
            None,
        ),
        (
            "cycle_weight",
            _J_NUM,
            False,
            "Repetitions of this stage inside its cycle_group (e.g. days per "
            "typical week). Default: stage duration / period_hours (stage "
            "duration / 24 without period_hours) [count].",
            None,
        ),
        (
            "period_hours",
            _J_NUM,
            False,
            "Real length (h) of the chronological period sampled by the stage "
            "(168 typical week). Block durations become weights; real step = "
            "duration x period_hours / stage duration [h].",
            None,
        ),
        (
            "sampling",
            _J_STR,
            False,
            "Block values: 'block' (held constant over the block, default) or "
            "'point' (samples at Block.time, e.g. Chebyshev nodes; durations "
            "are quadrature weights).",
            None,
        ),
        (
            "periodic",
            _J_BOOL,
            False,
            "Circular typical period: intra-period couplings wrap (block N-1 "
            "-> block 0); only state variables are not periodic. Default: "
            "true when period_hours is set or sampling = 'point'.",
            None,
        ),
        (
            "start_hour",
            _J_NUM,
            False,
            "Clock time of the stage start [h] after midnight, taken modulo "
            "24, e.g. 12 for a typical week from Wednesday 12:00. Only read "
            "by the daily commitment grid (commitment_breaks). Default 0.",
            None,
        ),
        (
            "commitment_breaks",
            _J_ARR,
            False,
            "Daily commitment grid of this stage: cell boundaries in hours of "
            "the day, [0, 24), strictly increasing (e.g. a seasonal sunrise / "
            "sunset pattern). Overrides model_options.commitment_breaks for "
            "units without their own grid.",
            None,
        ),
        (
            "start_date",
            _J_STR,
            False,
            "Calendar date of the stage start, YYYY-MM-DD (the clock hour is "
            "start_hour). Only read by the week / month windows of user "
            "constraints.",
            None,
        ),
    ],
    "scenario_array": [
        ("uid", _J_INT, True, "Unique scenario identifier", 1),
        ("name", _J_STR, False, "Optional scenario label", "sc1"),
        ("active", _J_BIT, False, "1 = active scenario (default: 1)", None),
        (
            "probability_factor",
            _J_NUM,
            False,
            "Probability weight of this scenario (default: 1.0) [p.u.]",
            1.0,
        ),
        (
            "hydrology",
            _J_INT,
            False,
            "Optional 0-based PLP hydrology class index (metadata for "
            "provenance / post-processing; not consumed by the LP solver).",
            None,
        ),
        (
            "risk_index",
            _J_NUM,
            False,
            "Optional ranking index for an exogenous social-risk tail "
            "(model_options.risk_rank_by = index), e.g. a hydrology index "
            "wet -> dry; risk_tail picks the side [index].",
            None,
        ),
    ],
    "phase_array": [
        ("uid", _J_INT, True, "Unique phase identifier (SDDP)", 1),
        ("name", _J_STR, False, "Optional phase label", "ph1"),
        ("active", _J_BIT, False, "1 = active (default: 1)", None),
        (
            "first_stage",
            _J_INT,
            True,
            "0-based index of the first stage in this phase",
            0,
        ),
        ("count_stage", _J_INT, True, "Number of stages in this phase", 1),
        (
            "apertures",
            _J_ARR,
            False,
            "JSON array of aperture UIDs for this phase (empty = all global apertures)",
            None,
        ),
        (
            "aperture_probabilities",
            _J_ARR,
            False,
            (
                "JSON array of per-phase aperture weights [p.u.], parallel to "
                "apertures (same length). Replaces probability_factor x "
                "multiplicity for this phase; normalised over the selected "
                "entries (num_apertures renormalises). Empty = default weights."
            ),
            None,
        ),
        (
            "continuous",
            _J_BOOL,
            False,
            "If true, integer variables in this phase are relaxed to continuous "
            "(LP relaxation). Defaults to false; can also be set globally via "
            "model_options.continuous_phases.",
            None,
        ),
        (
            "aperture_system_file",
            _J_STR,
            False,
            (
                "Optional per-phase override of the SDDP backward-pass **aperture "
                "system**: a path to a Planning JSON whose `.system` (and its "
                "`.options.model_options`) replaces the regular system when solving "
                "this phase's apertures. Highest priority (Phase -> CascadeLevel -> "
                "sddp_options -> regular system); the reduced system must keep the "
                "same inter-phase state elements (matched by uid)."
            ),
            None,
        ),
        (
            "hydro_dependent",
            _J_BOOL,
            False,
            (
                "Snowmelt (hydro-dependent) phase, PLP FDesh = T on the phase's "
                "LAST stage: flags that stage as Stage.dependent_hydrology. Under "
                "sddp_options.dependent_hydrology_mode = persistent (multicut) the "
                "scene's phase LP prices only its own future-cost column (identity "
                "transition); its backward apertures re-draw only "
                "independent_hydrology flows. Default: false."
            ),
            None,
        ),
    ],
    "scene_array": [
        ("uid", _J_INT, True, "Unique scene identifier (SDDP)", 1),
        ("name", _J_STR, False, "Optional scene label", "sc1"),
        ("active", _J_BIT, False, "1 = active (default: 1)", None),
        (
            "first_scenario",
            _J_INT,
            True,
            "0-based index of the first scenario in this scene",
            0,
        ),
        (
            "count_scenario",
            _J_INT,
            True,
            "Number of scenarios in this scene",
            1,
        ),
        (
            "exchange_group",
            _J_INT,
            False,
            "SDDP cut-sharing group (one_phi / exchangeable): scenes with the "
            "same value share the same future from phase 1 on; unset on every "
            "scene = computed from the input",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — network
    # ------------------------------------------------------------------
    "bus_array": [
        ("uid", _J_INT, True, "Unique bus identifier", 1),
        ("name", _J_STR, True, "Bus name (used to reference this bus)", "b1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            "Element type tag (free-form metadata; not used by the LP).",
            None,
        ),
        ("voltage", _J_NUM, False, "Nominal voltage level [kV]", 220.0),
        (
            "reference_theta",
            _J_NUM,
            False,
            "Fixed voltage angle for the reference bus [rad] (default: none)",
            None,
        ),
        (
            "use_kirchhoff",
            _J_BOOL,
            False,
            "Override global Kirchhoff setting for this bus (true/false)",
            None,
        ),
        ("vmin_pu", _J_NUM, False, "LinDistFlow minimum voltage [p.u.]", None),
        ("vmax_pu", _J_NUM, False, "LinDistFlow maximum voltage [p.u.]", None),
        (
            "reference_voltage",
            _J_NUM,
            False,
            "LinDistFlow fixed voltage magnitude [p.u.] (slack bus; 1.0 when "
            "only reference_theta is set)",
            None,
        ),
        (
            "shunt_q",
            _J_NUM,
            False,
            "LinDistFlow shunt reactive injection at 1 p.u. [MVAr] "
            "(capacitive > 0; injects shunt_q·|V|²)",
            None,
        ),
        (
            "shunt_p",
            _J_NUM,
            False,
            "AC shunt active injection at 1 p.u. [MW] (the power flow "
            "consumes shunt_p·|V|²; a constant-conductance load; ignored "
            "by the DC LP)",
            None,
        ),
        (
            "ldf_radial",
            _J_BOOL,
            False,
            "LinDistFlow radial-zone membership for ldf_radiality (default "
            "true; false: a bus of a meshed sector)",
            None,
        ),
        (
            "network_model",
            _J_STR,
            False,
            "Mixed per-zone model (ldf_voltage_max set): dc or lindistflow "
            "for this bus (unset: by the voltage threshold)",
            None,
        ),
        ("description", _J_STR, False, "Optional free-text description", None),
    ],
    "line_array": [
        ("uid", _J_INT, True, "Unique line identifier", 1),
        ("name", _J_STR, True, "Line name", "l1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "bus_a",
            _J_ID,
            True,
            "Sending-end bus uid or name",
            "b1",
        ),
        (
            "bus_b",
            _J_ID,
            True,
            "Receiving-end bus uid or name",
            "b2",
        ),
        ("voltage", _J_SCHED, False, "Line voltage [kV]", None),
        ("resistance", _J_SCHED, False, "Series resistance [Ω] (for losses)", None),
        (
            "reactance",
            _J_SCHED,
            False,
            "Series reactance [p.u.] (Kirchhoff DC OPF); omit for a DC/HVDC"
            " link (no KVL); 0 or tiny = zero-impedance tie (equal angles)",
            None,
        ),
        (
            "type",
            _J_STR,
            False,
            'Element type tag; use "transformer" for tap-changing / PST branches',
            None,
        ),
        (
            "tap_ratio",
            _J_SCHED,
            False,
            "Off-nominal tap ratio τ [p.u.] (default 1.0); "
            "effective susceptance = B/τ (per-stage schedule supported)",
            None,
        ),
        (
            "phase_shift_deg",
            _J_SCHED,
            False,
            "Phase-shift angle φ [degrees] for PSTs (default 0); "
            "shifts Kirchhoff RHS by -σ_θ·φ_rad (per-stage schedule supported)",
            None,
        ),
        (
            "phase_shift_mode",
            _J_STR,
            False,
            "PST angle mode: 'fixed' (default, phase_shift_deg) or "
            "'controllable' (per-block LP angle within "
            "[phase_shift_min_deg, phase_shift_max_deg]; DC KVL only)",
            None,
        ),
        (
            "phase_shift_min_deg",
            _J_SCHED,
            False,
            "Controllable PST: lower bound of the angle α [degrees] "
            "(per-stage schedule supported; required in controllable mode)",
            None,
        ),
        (
            "phase_shift_max_deg",
            _J_SCHED,
            False,
            "Controllable PST: upper bound of the angle α [degrees] "
            "(per-stage schedule supported; required in controllable mode)",
            None,
        ),
        (
            "phase_shift_cost",
            _J_SCHED,
            False,
            "Controllable PST: optional tie-breaker cost on |α| "
            "[$/(deg·h)]; unset or 0 = no cost",
            None,
        ),
        (
            "tap_ratio_min",
            _J_NUM,
            False,
            "LinDistFlow optimised-tap lower bound [p.u.] (unset: tap_ratio)",
            None,
        ),
        (
            "tap_ratio_max",
            _J_NUM,
            False,
            "LinDistFlow optimised-tap upper bound [p.u.] (unset: tap_ratio)",
            None,
        ),
        (
            "tap_steps",
            _J_INT,
            False,
            "LinDistFlow discrete taps: tap_steps + 1 evenly spaced positions "
            "of [tap_ratio_min, tap_ratio_max] (unset/0: continuous tap)",
            None,
        ),
        (
            "ldf_drop_offset",
            _J_SCHED,
            False,
            "LinDistFlow AC correction: drop-row offset [p.u.^2] per (stage, "
            "block), the full-DistFlow (r^2+x^2)·l term (set by an AC SLP loop)",
            None,
        ),
        (
            "ldf_ploss_a",
            _J_SCHED,
            False,
            "LinDistFlow AC correction: fixed series loss [MW] withdrawn at bus_a",
            None,
        ),
        (
            "ldf_ploss_b",
            _J_SCHED,
            False,
            "LinDistFlow AC correction: fixed series loss [MW] withdrawn at bus_b",
            None,
        ),
        (
            "ldf_qloss_a",
            _J_SCHED,
            False,
            "LinDistFlow AC correction: fixed reactive loss [MVAr] at bus_a",
            None,
        ),
        (
            "ldf_qloss_b",
            _J_SCHED,
            False,
            "LinDistFlow AC correction: fixed reactive loss [MVAr] at bus_b",
            None,
        ),
        (
            "shunt_q",
            _J_NUM,
            False,
            "AC: total line charging [MVAr at nominal V], half at each end "
            "(AC checks; LinDistFlow reactive balance)",
            None,
        ),
        (
            "smax",
            _J_NUM,
            False,
            "AC: apparent-power rating [MVA] (AC check overloads; LinDistFlow "
            "MVA polygon with ldf_use_smax)",
            None,
        ),
        (
            "angle_max_deg",
            _J_NUM,
            False,
            "Max voltage-angle difference |theta_a - theta_b| [deg] (MATPOWER "
            "ANGMAX): DC flow cap V^2*delta/(x*tap) in both directions, moved by "
            "the phase shift",
            None,
        ),
        (
            "replaces",
            _J_ID,
            False,
            "LinDistFlow replacement alternative: this candidate line swaps "
            "the impedance and rating of the named existing line when built "
            "(at most one alternative per line); unset: a parallel line",
            None,
        ),
        (
            "switchable",
            _J_BOOL,
            False,
            "LinDistFlow reconfiguration: a binary status per stage opens or "
            "closes this existing line (default false)",
            None,
        ),
        (
            "ldf_v0_pu",
            _J_NUM,
            False,
            "LinDistFlow loop rows: voltage magnitude [p.u.] of the "
            "linearisation point of the angle drop (default 1)",
            None,
        ),
        (
            "kvl_big_m",
            _J_NUM,
            False,
            "Candidate line big-M [rad] of the disjunctive KVL row "
            "(model_options.candidate_line_kvl_disjunctive); unset = "
            "existing-path bound",
            None,
        ),
        (
            "ldf_phase",
            _J_STR,
            False,
            "Three-phase LinDistFlow (model_options.ldf_phase_model = "
            "coupled): phase conductor of this line, a, b or c",
            None,
        ),
        (
            "ldf_mutual_lines",
            _J_ARR,
            False,
            "Three-phase LinDistFlow: the other phase lines of the same "
            "section (uid or name), one per mutual impedance",
            None,
        ),
        (
            "ldf_mutual_resistance",
            _J_ARR,
            False,
            "Three-phase LinDistFlow: mutual resistance Re Z_phi,psi [Ω] "
            "to each ldf_mutual_lines entry (same base as resistance)",
            None,
        ),
        (
            "ldf_mutual_reactance",
            _J_ARR,
            False,
            "Three-phase LinDistFlow: mutual reactance Im Z_phi,psi [Ω] "
            "to each ldf_mutual_lines entry (same base as reactance)",
            None,
        ),
        (
            "ldf_rating_factor",
            _J_SCHED,
            False,
            "LinDistFlow per-block thermal derate of the MVA rating [p.u.] "
            "(scales the installed capacity; default 1)",
            None,
        ),
        (
            "lossfactor",
            _J_SCHED,
            False,
            "Linear loss factor [p.u.] (fraction of flow lost)",
            None,
        ),
        (
            "use_line_losses",
            _J_BOOL,
            False,
            "Enable resistive loss model for this line (default: global setting)",
            None,
        ),
        (
            "loss_segments",
            _J_INT,
            False,
            "Number of piecewise-linear loss segments (>1 enables quadratic model)",
            None,
        ),
        (
            "loss_allocation_mode",
            _J_STR,
            False,
            'How losses are allocated: "receiver", "sender", or "split" (50/50); '
            "unset inherits model_options.loss_allocation_mode, else split for "
            "tangent_signed_flow and receiver otherwise",
            None,
        ),
        ("tmax_ba", _J_SCHED, False, "Max power flow B→A [MW]", 500.0),
        ("tmax_ab", _J_SCHED, False, "Max power flow A→B [MW]", 500.0),
        (
            "tmax_normal_ba",
            _J_SCHED,
            False,
            "Soft (normal) flow threshold B→A [MW]. When set together with "
            "overload_penalty, flow above this threshold is priced (still "
            "capped at tmax_ba).",
            None,
        ),
        (
            "tmax_normal_ab",
            _J_SCHED,
            False,
            "Soft (normal) flow threshold A→B [MW] — analogous to tmax_normal_ba.",
            None,
        ),
        (
            "overload_penalty",
            _J_SCHED,
            False,
            "Overload penalty above tmax_normal_* [$/MWh] per-(stage, block).",
            None,
        ),
        (
            "max_flow",
            _J_SCHED,
            False,
            "PLEXOS Max Flow: alias of tmax_ab [MW].",
            None,
        ),
        (
            "min_flow",
            _J_SCHED,
            False,
            "PLEXOS Min Flow: alias of -tmax_ba, signed (<= 0) [MW].",
            None,
        ),
        (
            "max_rating",
            _J_SCHED,
            False,
            "PLEXOS Max Rating: normal rating A→B [MW].",
            None,
        ),
        (
            "min_rating",
            _J_SCHED,
            False,
            "PLEXOS Min Rating: normal rating B→A, signed (<= 0) [MW].",
            None,
        ),
        (
            "overload_max_rating",
            _J_SCHED,
            False,
            "PLEXOS Overload Max Rating: emergency rating A→B [MW]; hard cap "
            "when the overload band is priced.",
            None,
        ),
        (
            "overload_min_rating",
            _J_SCHED,
            False,
            "PLEXOS Overload Min Rating: emergency rating B→A, signed (<= 0) [MW].",
            None,
        ),
        (
            "outage_max_rating",
            _J_SCHED,
            False,
            "PLEXOS Outage Max Rating: A→B rating where units_out > 0 [MW].",
            None,
        ),
        (
            "outage_min_rating",
            _J_SCHED,
            False,
            "PLEXOS Outage Min Rating: B→A rating where units_out > 0, signed (<= 0) [MW].",
            None,
        ),
        (
            "units_out",
            _J_SCHED,
            False,
            "PLEXOS Units Out: > 0 applies the outage ratings in that block [count].",
            None,
        ),
        (
            "limit_penalty",
            _J_SCHED,
            False,
            "PLEXOS Limit Penalty: alias of overload_penalty [$/MWh].",
            None,
        ),
        (
            "conductor_rating_ab",
            _J_SCHED,
            False,
            "Conductor (thermal) rating A→B [MW]; replaced by a DLR rating by default.",
            None,
        ),
        (
            "conductor_rating_ba",
            _J_SCHED,
            False,
            "Conductor (thermal) rating B→A [MW]; replaced by a DLR rating by default.",
            None,
        ),
        (
            "equipment_rating_ab",
            _J_SCHED,
            False,
            "Series-equipment rating A→B (TTCC, CCSS, wave trap, breaker) [MW].",
            None,
        ),
        (
            "equipment_rating_ba",
            _J_SCHED,
            False,
            "Series-equipment rating B→A (TTCC, CCSS, wave trap, breaker) [MW].",
            None,
        ),
        (
            "security_limit_ab",
            _J_SCHED,
            False,
            "Security limit A→B (stability, N-1) [MW]; never weather-scaled.",
            None,
        ),
        (
            "security_limit_ba",
            _J_SCHED,
            False,
            "Security limit B→A (stability, N-1) [MW]; never weather-scaled.",
            None,
        ),
        (
            "ste_rating_ab",
            _J_SCHED,
            False,
            "Short-term emergency (post-contingency) rating A→B [MW]; default contingency rating.",
            None,
        ),
        (
            "ste_rating_ba",
            _J_SCHED,
            False,
            "Short-term emergency (post-contingency) rating B→A [MW].",
            None,
        ),
        (
            "lte_rating_ab",
            _J_SCHED,
            False,
            "Long-term emergency (post-contingency) rating A→B [MW]; fallback of ste.",
            None,
        ),
        (
            "lte_rating_ba",
            _J_SCHED,
            False,
            "Long-term emergency (post-contingency) rating B→A [MW].",
            None,
        ),
        (
            "monitored",
            _J_BOOL,
            False,
            "Checked by the contingency screening (default true when a finite limit exists).",
            None,
        ),
        (
            "overload_slack_bound",
            _J_STR,
            False,
            (
                "Overload slack bound: 'thermal' (min(hard - normal, ratio x "
                "normal)), 'ratio' (max_overload_ratio x normal) or "
                "'unbounded'; unset inherits "
                "model_options (default 'thermal')."
            ),
            None,
        ),
        (
            "max_overload_ratio",
            _J_NUM,
            False,
            "Overload headroom as a fraction of the normal threshold (default 1.5) [p.u.].",
            None,
        ),
        (
            "line_losses_mode",
            _J_STR,
            False,
            "Per-line loss-model override: 'none', 'linear', 'piecewise', "
            "'bidirectional', 'adaptive', 'dynamic'. When unset, inherits "
            "from ModelOptions.",
            None,
        ),
        ("tcost", _J_SCHED, False, "Transmission cost [$/MWh]", None),
        ("capacity", _J_SCHED, False, "Initial installed capacity [MW]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [MW/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules (null = no expansion) [count]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "When true, restrict the expansion-module count to integer values "
            "(otherwise continuous; default: false).",
            None,
        ),
        (
            "overnight_capcost",
            _J_SCHED,
            False,
            "Overnight investment cost [$/MW]; annuity = overnight x "
            "CRF(wacc, economic_life) when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            _J_SCHED,
            False,
            "Economic life for the annuity [years]",
            None,
        ),
        (
            "wacc",
            _J_SCHED,
            False,
            "Private rate (WACC) of this element for the annuity [p.u./year]; "
            "default: simulation.annual_discount_rate",
            None,
        ),
        (
            "fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of the expansion capacity [$/MW-year], charged with the "
            "annuity on the capacity built",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [MW]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MW-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        ("description", _J_STR, False, "Optional free-text description", None),
        ("loss_pwl_layout", _J_STR, False, "Segment-layout strategy for the PWL", None),
        ("loss_envelope", _J_SCHED, False, "Upper envelope [MW]", None),
        (
            "in_service",
            _J_SCHED,
            False,
            (
                "Per-(stage, block) in-service flag mirroring PLEXOS ``Line.Units`` (the "
                "``Lin_Units.csv`` DataFile): ``1`` = line in service, ``0`` = line out "
                "(maintenance / forced outage): open circuit, no flow, loss or KVL row "
                "[0/1]"
            ),
            None,
        ),
        (
            "scenario_in_service",
            _J_SCHED,
            False,
            (
                "Per-(scenario, stage, block) in-service flag: ``0`` opens the line "
                "in that scenario and block only (true open circuit); investment "
                "stays shared across scenarios [0/1]"
            ),
            None,
        ),
        (
            "enforce_level",
            _J_INT,
            False,
            (
                "Thermal-limit enforcement mode, mirroring PLEXOS's ``Line.Enforce Limits`` "
                "property: * ``0`` — never enforce."
            ),
            None,
        ),
        (
            "loss_thermal_cost",
            _J_NUM,
            False,
            (
                "Loss thermal cost per MWh of losses: the cost of the heat the "
                "losses dissipate; also prevents fictitious losses under "
                "negative LMPs [$/MWh]."
            ),
            None,
        ),
        (
            "loss_flow_abs_cost",
            _J_NUM,
            False,
            (
                "Opt-in tangent_signed_flow |f| proxy: unset (default) = no proxy; "
                "set (0 allowed) = build the proxy with this cost on |f| "
                "(overrides model_options; 1e-6 = legacy) [$/MWh]."
            ),
            None,
        ),
        (
            "loss_overflow_cost",
            _J_NUM,
            False,
            (
                "Price per MWh of loss carried by the overflow tier past "
                "loss_envelope (default: demand_fail_cost; 0 disables); not charged "
                "on tangent_signed_flow lines with a finite tmax unless "
                "loss_flow_abs_cost or loss_use_sos2 is set [$/MWh]."
            ),
            None,
        ),
        (
            "loss_secant_segments",
            _J_INT,
            False,
            (
                "Number of L-secant segments for the ``tangent_signed_flow`` loss- upper-bound "
                "chord (issue #504)."
            ),
            None,
        ),
        (
            "loss_use_sos2",
            _J_BOOL,
            False,
            (
                "Enable SOS2 enforcement on the ``L`` secant-segment columns emitted when "
                "``loss_secant_segments > 1`` (issue #504)."
            ),
            None,
        ),
        (
            "line_thermal_limit_mode",
            _J_STR,
            False,
            (
                "How the thermal limit treats losses: 'flow' (flow only), "
                "'sending' (sending-end f + share·loss) or 'full' (f + loss); "
                "unset inherits model_options."
            ),
            None,
        ),
        (
            "line_losses_pwl",
            _J_STR,
            False,
            (
                "tangent_signed_flow loss-row PWL: 'tangent' (outer approximation, "
                "K tangents) or 'secant' (inner approximation, ceil(K/2) secants per "
                "direction, exact at 0, the nodes and the rating) or 'centered' "
                "(secants lowered by c*w^2/8, error +-c*F^2/(8m^2)) or 'mean_value' "
                "(secants lowered by c*w^2/6, zero mean error, pieces on the signed "
                "flow only); unset inherits model_options.  Deprecated alias: "
                "line_losses_lower_bound."
            ),
            None,
        ),
        (
            "line_losses_tangent_points",
            _J_STR,
            False,
            (
                "tangent_signed_flow tangent points (only with line_losses_pwl = "
                "'tangent'): 'midpoint', 'rating' (exact at "
                "0 and at the rating) or 'minimax' (equi-oscillating error); unset "
                "inherits model_options."
            ),
            None,
        ),
        (
            "line_losses_secant_nodes",
            _J_STR,
            False,
            (
                "tangent_signed_flow secant-family breakpoints (line_losses_pwl = "
                "'secant', 'centered' or 'mean_value'): 'uniform' (j*F/m) or "
                "'quadratic' (F*(j/m)^2); unset inherits model_options."
            ),
            None,
        ),
        (
            "flow_direction",
            _J_STR,
            False,
            (
                "Allowed flow direction: 'both' (default), 'ab' / 'ba' "
                "(one-way, reverse direction removed) or 'auto' (apply the "
                "radial certificate of model_options.line_direction_mode)."
            ),
            None,
        ),
        (
            "dlr",
            "JSON object",
            False,
            (
                "Dynamic line rating through critical spans (IEEE 738 from "
                "per-span weather, or precomputed per-span MW; see LineDlr)."
            ),
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — generation
    # ------------------------------------------------------------------
    "generator_array": [
        ("uid", _J_INT, True, "Unique generator identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "Generator name (used in profile and output files)",
            "g1",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "description",
            _J_STR,
            False,
            "Free-form label for UI/post-processing; not used by the LP solver.",
            None,
        ),
        (
            "type",
            _J_STR,
            False,
            "Element type tag (free-form metadata; not used by the LP).",
            None,
        ),
        ("bus", _J_ID, True, "Connected bus uid or name", "b1"),
        ("pmin", _J_SCHED, False, "Minimum active power output [MW]", 0.0),
        ("pmax", _J_SCHED, False, "Maximum active power output [MW]", 100.0),
        (
            "lossfactor",
            _J_SCHED,
            False,
            "Network loss factor [p.u.] (default: 0)",
            None,
        ),
        (
            "gcost",
            _J_SCHED,
            False,
            "Variable generation cost [$/MWh] per (stage, block); a "
            "[scenario][stage][block] array makes it scenario-indexed",
            30.0,
        ),
        (
            "fuel",
            _J_ID,
            False,
            "Optional FK to a Fuel element. When set with heat_rate, "
            "per-MWh fuel cost = Fuel.price × heat_rate.",
            None,
        ),
        (
            "heat_rate",
            _J_SCHED,
            False,
            "Per-(stage, block) heat-rate slope [<fuel_unit>/MWh]; combines "
            "with Fuel.price to produce a per-MWh generation cost.",
            None,
        ),
        (
            "pmax_segments",
            "JSON array",
            False,
            "Piecewise-linear cumulative power breakpoints [MW] for convex "
            "heat-rate functions. Mutually exclusive with heat_rate.",
            None,
        ),
        (
            "heat_rate_segments",
            "JSON array",
            False,
            "Piecewise-linear heat-rate per segment [<fuel_unit>/MWh].",
            None,
        ),
        (
            "emission_rate",
            _J_SCHED,
            False,
            "Direct CO2 emission rate [tCO2/MWh] per-(stage, block); "
            "additive with fuel-derived combustion+upstream emissions.",
            None,
        ),
        (
            "emissions",
            "JSON array",
            False,
            "Inline list of EmissionSource rows scoped to this generator "
            "(each with zone + emission FKs and per-MWh rate / upstream_rate).",
            None,
        ),
        (
            "emission_captures",
            "JSON array",
            False,
            "Inline list of EmissionCapture (CCS / abatement) rows scoped "
            "to this generator.",
            None,
        ),
        (
            "fuel_schedule",
            _J_ARR,
            False,
            "Declared fuel in use of a multi-fuel unit: switch points "
            '{stage, block?, fuel_carrier} ("coal", "diesel", "fuel_oil"); '
            "only that carrier's generator link draws fuel (input data, "
            "never optimised).",
            None,
        ),
        (
            "outage_fraction",
            _J_SCHED,
            False,
            "Maintenance outage fraction of the unit in [0, 1] per (stage, "
            "block): output bounds scale by 1 - f (default: no outage) [p.u.]",
            None,
        ),
        ("qmin", _J_NUM, False, "LinDistFlow minimum reactive output [MVAr]", None),
        ("qmax", _J_NUM, False, "LinDistFlow maximum reactive output [MVAr]", None),
        (
            "power_factor",
            _J_NUM,
            False,
            "LinDistFlow fixed signed power factor (Q = sign·tan(acos|pf|)·P; "
            "negative = absorbing); ignored when qmin/qmax are set [p.u.]",
            None,
        ),
        (
            "vset",
            _J_NUM,
            False,
            "AC: voltage set-point [p.u.] (PV bus in ac_check; LinDistFlow w = "
            "vset^2 with ldf_use_vset)",
            None,
        ),
        (
            "smax",
            _J_NUM,
            False,
            "AC: apparent-power capability [MVA] (Q range sqrt(smax^2 - P^2) "
            "without qmin/qmax; LinDistFlow polygon with ldf_use_smax)",
            None,
        ),
        (
            "vmin_pu",
            _J_NUM,
            False,
            "AC: minimum terminal voltage [p.u.] (ac_check report)",
            None,
        ),
        (
            "vmax_pu",
            _J_NUM,
            False,
            "AC: maximum terminal voltage [p.u.] (ac_check report)",
            None,
        ),
        (
            "inertia_constant",
            _J_NUM,
            False,
            "Stability: machine inertia constant H [s] on the rated_power "
            "base; an InertiaProvision of this unit inherits it when its own "
            "field is unset",
            None,
        ),
        (
            "rated_power",
            _J_NUM,
            False,
            "Stability: rated apparent power S [MVA], the machine base of "
            "inertia_constant; inherited by an InertiaProvision like H",
            None,
        ),
        (
            "q_capability_pu",
            _J_NUM,
            False,
            "LinDistFlow inverter reactive capability |Q| <= q * capacity "
            "(installed + expansion) [p.u.]",
            None,
        ),
        (
            "s_rating_pu",
            _J_NUM,
            False,
            "LinDistFlow inverter apparent-power rating sqrt(P^2+Q^2) <= "
            "s * capacity (polygon) [p.u.]",
            None,
        ),
        (
            "volt_var",
            "JSON object",
            False,
            "LinDistFlow volt-var droop {v_ref, slope [p.u. of capacity per "
            "p.u. V], deadband [p.u. V]}: Q = -slope*C*(w - v_ref^2)/(2 v_ref)",
            None,
        ),
        ("capacity", _J_SCHED, False, "Initial installed capacity [MW]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [MW/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "When true, restrict the expansion-module count to integer values "
            "(otherwise continuous; default: false).",
            None,
        ),
        (
            "overnight_capcost",
            _J_SCHED,
            False,
            "Overnight investment cost [$/MW]; annuity = overnight x "
            "CRF(wacc, economic_life) when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            _J_SCHED,
            False,
            "Economic life for the annuity [years]",
            None,
        ),
        (
            "wacc",
            _J_SCHED,
            False,
            "Private rate (WACC) of this element for the annuity [p.u./year]; "
            "default: simulation.annual_discount_rate",
            None,
        ),
        (
            "fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of the expansion capacity [$/MW-year], charged with the "
            "annuity on the capacity built",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [MW]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MW-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        ("pmin_fcost", _J_SCHED, False, "Optional penalty cost [$/MWh]", None),
        (
            "fuel_per_block",
            _J_SCHED,
            False,
            "Optional per-(stage, block) override of `fuel` [fuel uid].",
            None,
        ),
        (
            "uini",
            _J_NUM,
            False,
            "Initial number of units online at t = 0 [count].",
            None,
        ),
        (
            "initial_generation",
            _J_NUM,
            False,
            "Initial generation [MW] at t = 0- (generation_prev at the horizon start).",
            None,
        ),
        ("cogen_mode", _J_STR, False, "Cogeneration mode tag.", None),
    ],
    "generator_profile_array": [
        ("uid", _J_INT, True, "Unique generator-profile identifier", 1),
        ("name", _J_STR, True, "Profile name", "gp1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "generator",
            _J_ID,
            True,
            "Generator uid or name that this profile applies to",
            "g1",
        ),
        (
            "profile",
            _J_SCHED,
            True,
            "Capacity-factor values [0-1]: scalar, array, or filename "
            "(e.g. GeneratorProfile@profile sheet → 'profile')",
            "profile",
        ),
        (
            "scost",
            _J_SCHED,
            False,
            "Spilling cost when output is curtailed below profile [$/MWh]",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — capacity profiles (unified replacement for
    # generator_profile / demand_profile, owner-kind-tagged)
    # ------------------------------------------------------------------
    "capacity_profile_array": [
        ("uid", _J_INT, True, "Unique capacity-profile identifier", 1),
        ("name", _J_STR, True, "Profile name", "cp1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "owner_kind",
            _J_STR,
            True,
            "Owner element type: 'generator' or 'demand'.",
            "generator",
        ),
        (
            "owner",
            _J_ID,
            True,
            "FK to the owning element (generator or demand) by uid or name.",
            "g3",
        ),
        (
            "profile",
            _J_SCHED,
            True,
            "Capacity-factor profile [p.u.] — per-(scenario, stage, block); "
            "scalar, array, or filename.",
            "profile",
        ),
        (
            "scost",
            _J_SCHED,
            False,
            "Slack column unit cost override [$/MWh].",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — fuels (referenced by Generator.fuel / Commitment.fuel)
    # ------------------------------------------------------------------
    "fuel_array": [
        ("uid", _J_INT, True, "Unique fuel identifier", 1),
        ("name", _J_STR, True, "Fuel name (e.g. 'natgas', 'diesel')", "natgas"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "price",
            _J_SCHED,
            False,
            "Fuel price [$/<fuel_unit>], stage-schedulable.",
            None,
        ),
        (
            "heat_content",
            _J_SCHED,
            False,
            "Heat content [GJ/<fuel_unit>], stage-schedulable (optional; "
            "enables physical/energy fuel-consumption reporting).",
            None,
        ),
        (
            "combustion_emission_factor",
            _J_SCHED,
            False,
            "Legacy single-pollutant combustion CO2 factor "
            "[tCO2/<fuel_unit>]. Folded into emission_factors[] at parse time.",
            None,
        ),
        (
            "upstream_emission_factor",
            _J_SCHED,
            False,
            "Legacy single-pollutant upstream CO2 factor [tCO2/<fuel_unit>].",
            None,
        ),
        (
            "emission_factors",
            "JSON array",
            False,
            "Multi-pollutant per-fuel emission factors. JSON array of "
            "{emission, combustion [t/<fuel_unit>], upstream [t/<fuel_unit>]}.",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        (
            "subtype",
            _J_STR,
            False,
            "Optional fine-grained sub-classification of `type` — e.g.",
            None,
        ),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "max_offtake",
            _J_SCHED,
            False,
            "Maximum fuel consumption per stage [<fuel_unit>/stage]",
            None,
        ),
        (
            "max_offtake_cost",
            _J_SCHED,
            False,
            "Per-unit penalty for exceeding `max_offtake` [$/<fuel_unit>]",
            None,
        ),
        (
            "max_offtake_per_block",
            _J_BOOL,
            False,
            "When `true`, enforce the offtake cap **per block** instead of summed over the stage.",
            None,
        ),
        (
            "min_offtake",
            _J_SCHED,
            False,
            "Minimum fuel consumption per stage [<fuel_unit>/stage]",
            None,
        ),
        (
            "min_offtake_cost",
            _J_SCHED,
            False,
            "Per-unit penalty for SHORTFALL below `min_offtake` [$/<fuel_unit>]",
            None,
        ),
        (
            "min_offtake_per_block",
            _J_BOOL,
            False,
            "When `true`, enforce the floor **per block** instead of summed over the stage.",
            None,
        ),
        (
            "max_offtake_day",
            _J_SCHED,
            False,
            "Maximum fuel consumption per day [<fuel_unit>/day], per (stage, "
            "block): one row per day of a chronological stage or of a typical "
            "period, the mean day on a stage of load blocks.  A day cut by the "
            "stage gets its share of hours.",
            None,
        ),
        (
            "max_offtake_day_cost",
            _J_SCHED,
            False,
            "Per-unit penalty for exceeding `max_offtake_day` [$/<fuel_unit>]; "
            "unset = hard",
            None,
        ),
        (
            "offtake_day_start_hour",
            _J_NUM,
            False,
            "Clock hour at which the day of `max_offtake_day` starts [h], in "
            "[0, 24); 6 for a gas day (default: 0)",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — commitment (unit-commitment data linked to Generator)
    # ------------------------------------------------------------------
    "commitment_array": [
        ("uid", _J_INT, True, "Unique commitment identifier", 1),
        ("name", _J_STR, True, "Commitment name (e.g. 'thermal1_uc')", "uc1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "generator",
            _J_ID,
            False,
            "Generator uid or name (exactly one of generator / members / "
            "demand / battery)",
            "g1",
        ),
        (
            "members",
            _J_ARR,
            False,
            "Configuration commitment: generators (fuel / contract variants "
            "of one unit) sharing ONE status y; entries {generator, name, "
            "pmin, noload_cost, startup_cost}; Σ u_k = y, "
            "pmin_k·u_k ≤ p_k ≤ pmax_k·u_k.",
            None,
        ),
        (
            "status_sum",
            _J_ARR,
            False,
            "The status is a sum of other statuses, u = Σ coefficient·u_c; "
            "entries {commitment, coefficient}. Without a target: a machine "
            "commitment (gas / steam turbine shared by several "
            "configurations), no output of its own.",
            None,
        ),
        (
            "demand",
            _J_ID,
            False,
            "Dispatchable Demand uid or name: the served load is gated by u.",
            None,
        ),
        (
            "battery",
            _J_ID,
            False,
            "Battery uid or name: commits one operating mode (see ``mode``).",
            None,
        ),
        (
            "mode",
            _J_STR,
            False,
            "Battery mode with ``battery``: ``discharge`` (default) or ``charge``.",
            None,
        ),
        (
            "pmin",
            _J_SCHED,
            False,
            "Minimum output when committed [MW]. When set, the LP enforces "
            "generation >= pmin × u; otherwise the linked Generator's `pmin` "
            "is gated by u in the usual way.",
            None,
        ),
        (
            "startup_cost",
            _J_SCHED,
            False,
            "Startup cost [$/start], stage-schedulable.",
            None,
        ),
        (
            "shutdown_cost",
            _J_SCHED,
            False,
            "Shutdown cost [$/stop], stage-schedulable.",
            None,
        ),
        (
            "noload_cost",
            _J_NUM,
            False,
            "No-load cost when committed [$/h].",
            None,
        ),
        (
            "noload_fuel",
            _J_NUM,
            False,
            "No-load fuel burn when committed [fuel-unit/h] (PLEXOS Heat Rate "
            "Base); counted in fuel offtake and fuel-basis emissions, cost "
            "stays in noload_cost.",
            None,
        ),
        ("min_up_time", _J_NUM, False, "Minimum up time [h].", None),
        ("min_down_time", _J_NUM, False, "Minimum down time [h].", None),
        ("ramp_up", _J_SCHED, False, "Ramp-up limit while online [MW/h].", None),
        ("ramp_down", _J_SCHED, False, "Ramp-down limit while online [MW/h].", None),
        ("startup_ramp", _J_SCHED, False, "Max output in startup block [MW].", None),
        ("shutdown_ramp", _J_SCHED, False, "Max output in shutdown block [MW].", None),
        (
            "initial_status",
            _J_NUM,
            False,
            "Initial on/off status (1.0 = online, 0.0 = offline) [0/1].",
            None,
        ),
        (
            "initial_hours",
            _J_NUM,
            False,
            "Hours already spent in initial_status at t=0 (ON hours when 1, "
            "OFF hours when 0; the unit keeps that status for the rest of "
            "min_up_time / min_down_time) [h].",
            None,
        ),
        (
            "relax",
            _J_BOOL,
            False,
            "LP relaxation: u/v/w continuous in [0,1].",
            None,
        ),
        ("must_run", _J_BOOL, False, "Force committed: u = 1 always.", None),
        (
            "fast_start",
            _J_BOOL,
            False,
            "Fast-start unit for pricing_mode = fast_start (status relaxed in "
            "the pricing LP). Unset = auto rule: min_up_time and "
            "min_down_time <= model_options.fast_start_max_hours.",
            None,
        ),
        (
            "transition_integrality",
            _J_STR,
            False,
            "Startup/shutdown integrality: auto (binary), continuous, binary "
            "or selective (binary only where a ramp, tier, min-starts or user "
            "row or a negative cost needs it). "
            "Unset = model_options.transition_integrality (default auto).",
            None,
        ),
        (
            "startup_tier_integrality",
            _J_STR,
            False,
            "Hot/warm/cold start selector integrality: continuous or "
            "integer. Unset = model_options.startup_tier_integrality "
            "(default continuous).",
            None,
        ),
        (
            "transition_status_rows",
            _J_INT_OR_STR,
            False,
            "REMOVED 2026-11-26 (the rows v <= u, w <= 1 - u no longer "
            "exist): still parsed so old inputs load, ignored with a "
            "warning. Leave empty.",
            None,
        ),
        (
            "fixed_status",
            _J_SCHED,
            False,
            "Per-(stage, block) forced commitment status: 1.0 = committed, "
            "0.0 = not committed. Pins the u variable [0/1].",
            None,
        ),
        (
            "commitment_period",
            _J_INT_OR_STR,
            False,
            "Binary variable period [h] (number) or ``auto`` (max(block "
            "resolution, 0.5*min(min_up_time, min_down_time))). When set, "
            "u/v/w live at a coarser time resolution than the generation "
            "blocks; periods are unions of whole cells (blocks or point "
            "quadrature cells).",
            None,
        ),
        (
            "commitment_grid",
            _J_STR,
            False,
            "``block`` (one status per block/cell) or ``overlay`` (status "
            "per commitment_period laid over the blocks). Default: block "
            "without commitment_period, overlay with it. Point stages: "
            "default = uniform grid of max(commitment_period, 1 h) by node "
            "time; ``block`` / ``cells`` keep the previous per-node / "
            "quadrature-cell grids.",
            None,
        ),
        (
            "ramp_allowance",
            _J_STR,
            False,
            "Start-up / shut-down ramp allowance: ``boundary`` (default, "
            "only on ramp rows crossing a commitment-period boundary) or "
            "``period`` (every block of the commitment period).",
            None,
        ),
        (
            "reserve_ramp_minutes",
            _J_NUM,
            False,
            "Delivery time of the scheduled reserve [min]: the hourly ramp "
            "used within that time plus the reserve stay within the unit's "
            "ramp (``ramp_up`` / ``ramp_down``). Unset (default): no coupling "
            "beyond the ramp rows.",
            None,
        ),
        (
            "commitment_breaks",
            _J_ARR,
            False,
            "Daily commitment grid: cell boundaries in hours of the day, "
            "[0, 24), strictly increasing, e.g. [3.5, 7.5, 10.5, 14.5, 17.5, "
            "23.5] (cells wrap around midnight). u on these cells, v / w only "
            "at their boundaries. Exclusive with commitment_period; wins over "
            "Stage / model_options.commitment_breaks.",
            None,
        ),
        (
            "cycle",
            _J_STR,
            False,
            "Cyclic commitment: ``none`` (default) or ``stage`` (typical "
            "day/week: the first transition wraps to the last period, "
            "windows and ramps wrap, no initial state, start costs scaled "
            "by duration / period_hours).",
            None,
        ),
        (
            "long_transition",
            _J_STR,
            False,
            "Cyclic unit whose min up/down time or start window exceeds the "
            "typical period: ``on``, ``off`` or ``no_uc`` (required for such "
            "units; the long constraints are not emitted).",
            None,
        ),
        (
            "long_transition_schedule",
            _J_ARR,
            False,
            "Per-stage long_transition values (by stage position).",
            None,
        ),
        (
            "hot_start_cost",
            _J_NUM,
            False,
            "Startup cost when recently offline [$/start].",
            None,
        ),
        (
            "warm_start_cost",
            _J_NUM,
            False,
            "Startup cost at medium offline duration [$/start].",
            None,
        ),
        (
            "cold_start_cost",
            _J_NUM,
            False,
            "Startup cost when long offline [$/start].",
            None,
        ),
        (
            "hot_start_time",
            _J_NUM,
            False,
            "Max offline hours for hot start [h].",
            None,
        ),
        (
            "cold_start_time",
            _J_NUM,
            False,
            "Min offline hours for cold start [h].",
            None,
        ),
        (
            "hot_min_up_time",
            _J_NUM,
            False,
            "Minimum up time after a hot start [h]; unset = min_up_time. "
            "Needs hot_start_time and cold_start_time (not the tier costs).",
            None,
        ),
        (
            "warm_min_up_time",
            _J_NUM,
            False,
            "Minimum up time after a warm start [h]; unset = min_up_time.",
            None,
        ),
        (
            "cold_min_up_time",
            _J_NUM,
            False,
            "Minimum up time after a cold start [h]; unset = min_up_time.",
            None,
        ),
        (
            "initial_start_type",
            _J_STR,
            False,
            "Type of the start of a unit online at t=0: ``hot``, ``warm`` or "
            "``cold``; selects the minimum up time still to serve. Unset = "
            "unknown: the longest of the three.",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "ini_hours_up",
            _J_NUM,
            False,
            "Raw PLEXOS ``Gen_IniHoursUp.csv`` value [h]",
            None,
        ),
        (
            "ini_hours_down",
            _J_NUM,
            False,
            "Raw PLEXOS ``Gen_IniHoursDown.csv`` value [h]",
            None,
        ),
        ("initial_power", _J_NUM, False, "Initial power output [MW]", None),
        (
            "max_starts",
            _J_INT,
            False,
            (
                "@name Startup-count bounds (PLEXOS ``Max Starts {Hour|Day|Week|...}`` + symmetric"
                " ``Min Starts`` floor for forced-commitment)."
            ),
            None,
        ),
        ("min_starts", _J_NUM, False, "Min starts [count]", None),
        (
            "starts_scope",
            _J_INT_OR_STR,
            False,
            "Window-scope for ``max_starts``.",
            None,
        ),
        (
            "uc_formulation",
            _J_STR,
            False,
            "Per-unit UC formulation: ``energy_block`` or ``power_based`` "
            "(overrides ``model_options.uc_formulation``).",
            None,
        ),
        (
            "startup_trajectory",
            _J_ARR,
            False,
            "Power-based UC: start-up power trajectory [MW] at successive "
            "``trajectory_step`` instants before pmin is reached.",
            None,
        ),
        (
            "shutdown_trajectory",
            _J_ARR,
            False,
            "Power-based UC: shut-down power trajectory [MW] at successive "
            "``trajectory_step`` instants after leaving pmin.",
            None,
        ),
        (
            "trajectory_step",
            _J_NUM,
            False,
            "Power-based UC: spacing of the trajectory samples [h] (default 1).",
            None,
        ),
        (
            "startup_wear_cost",
            _J_SCHED,
            False,
            "Wear part of one start [$/start], kept apart from startup_cost "
            "(output startup_wear_cost); >= 0, default off",
            None,
        ),
        (
            "wear_hour_cost",
            _J_SCHED,
            False,
            "Operation wear a [$/h] per committed hour (term a·u); >= 0, default off",
            None,
        ),
        (
            "wear_load_cost",
            _J_SCHED,
            False,
            "Operation wear b [$/MWh] above the committed floor (term "
            "b·(p − Pmin·u)), any sign; a + b·(Pmax − Pmin) >= 0",
            None,
        ),
        (
            "startup_cost_mode",
            _J_STR,
            False,
            "Configuration commitments: ``configuration`` (default, "
            "startup_cost on the configuration start) or ``member`` "
            "(fuel-weighted start with the member startup_cost).",
            None,
        ),
        (
            "prohibited_zones",
            _J_ARR,
            False,
            "Prohibited (rough-running) operating zones [MW], entries "
            "{lower, upper}: the committed output never lies strictly inside "
            "(lower, upper); one band binary per allowed band and block, "
            "reserve headroom kept inside the band.  Integer commitments "
            "only (chronological, monolithic); "
            "model_options.use_prohibited_zones = false ignores them.",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — simple_commitment: DEPRECATED alias, folded into a
    # Commitment (dispatch_pmin -> pmin; Generator.pmin moves onto it).
    # ------------------------------------------------------------------
    "simple_commitment_array": [
        (
            "uid",
            _J_INT,
            True,
            "Unique identifier (deprecated: use commitment_array)",
            1,
        ),
        ("name", _J_STR, True, "SimpleCommitment name", "sc1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("generator", _J_ID, True, "Generator uid or name", "g1"),
        (
            "dispatch_pmin",
            _J_SCHED,
            False,
            "Minimum output when dispatched [MW] per-(stage, block); "
            "read as Commitment.pmin.",
            None,
        ),
        (
            "relax",
            _J_BOOL,
            False,
            "LP relaxation: u continuous in [0,1].",
            None,
        ),
        ("must_run", _J_BOOL, False, "Force committed: u = 1 always.", None),
    ],
    # ------------------------------------------------------------------
    # System — demand
    # ------------------------------------------------------------------
    "demand_array": [
        ("uid", _J_INT, True, "Unique demand identifier", 1),
        ("name", _J_STR, True, "Demand name (used in profile and output files)", "d1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            "Element type tag (free-form metadata; not used by the LP).",
            None,
        ),
        ("bus", _J_ID, True, "Connected bus uid or name", "b1"),
        (
            "lmax",
            _J_SCHED,
            False,
            "Maximum demand (load) [MW]: scalar, array, or filename",
            100.0,
        ),
        (
            "lmin",
            _J_SCHED,
            False,
            "Minimum served load [MW] per-(stage, block) — forces dispatch "
            ">= lmin every block.",
            None,
        ),
        (
            "lossfactor",
            _J_SCHED,
            False,
            "Network loss factor [p.u.] (default: 0)",
            None,
        ),
        (
            "fcost",
            _J_SCHED,
            False,
            "Failure cost for unserved load [$/MWh] (overrides global demand_fail_cost)",
            None,
        ),
        (
            "fail_segments",
            "JSON array",
            False,
            "Stepwise failure (VoLL) curve: JSON array of {fraction [p.u. of "
            "lmax], cost [$/MWh, scalar|per-stage array|filename]} objects in "
            "curtailment order; the last fraction may be omitted (open "
            "residual).  Takes precedence over fcost.  Example: "
            '[{"fraction":0.05,"cost":492.4},{"fraction":0.05,"cost":541.7},'
            '{"fraction":0.1,"cost":648.6},{"cost":742.1}]',
            None,
        ),
        (
            "forced",
            _J_BOOL,
            False,
            "When true, load is fixed at lmax (PLP-style forced load).",
            None,
        ),
        (
            "emin",
            _J_SCHED,
            False,
            "Minimum energy per stage (or per day with emin_period) [MWh]; "
            "formulation set by emin_mode",
            None,
        ),
        (
            "ecost",
            _J_SCHED,
            False,
            "Price of the emin shortfall [$/MWh] (served; unset = hard) or "
            "reward of the lman load (lman; unset = fcost)",
            None,
        ),
        ("capacity", _J_SCHED, False, "Initial installed demand capacity [MW]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Demand capacity per expansion module [MW/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "When true, restrict the expansion-module count to integer values "
            "(otherwise continuous; default: false).",
            None,
        ),
        (
            "overnight_capcost",
            _J_SCHED,
            False,
            "Overnight investment cost [$/MW]; annuity = overnight x "
            "CRF(wacc, economic_life) when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            _J_SCHED,
            False,
            "Economic life for the annuity [years]",
            None,
        ),
        (
            "wacc",
            _J_SCHED,
            False,
            "Private rate (WACC) for the annuity [p.u./year]; "
            "default: simulation.annual_discount_rate (public project)",
            None,
        ),
        (
            "fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of the expansion capacity [$/MW-year], charged with the "
            "annuity on the capacity built",
            None,
        ),
        (
            "lifetime",
            _J_NUM,
            False,
            "Lifetime of the capacity built [years]: a build leaves capainst "
            "and its annuity at that age (opt-in; default: never retires)",
            None,
        ),
        (
            "power_factor",
            _J_NUM,
            False,
            "LinDistFlow signed power factor of the served load "
            "(negative = leading); default unity [p.u.]",
            None,
        ),
        (
            "qload",
            _J_SCHED,
            False,
            "AC: reactive load [MVAr] at full lmax per (stage, block), scaled "
            "by the served share; overrides power_factor",
            None,
        ),
        (
            "zip",
            "JSON object",
            False,
            "ZIP voltage-dependency of the load {pz, pi, pp, qz, qi, qp} "
            "[p.u. each]: P = (pz|V|² + pi|V| + pp)P0, Q likewise; all-zero "
            "(or unset) = fixed PQ load; stability hand-off data, the LP "
            "keeps the demand as fixed P",
            None,
        ),
        (
            "sink_price",
            _J_SCHED,
            False,
            "Optional sink [$/MWh]: served load in [lmin, lmax] worth this per "
            "MWh (negative = a cost), no failure variable or fail_sol",
            None,
        ),
        (
            "emin_mode",
            _J_STR,
            False,
            "emin formulation: 'served' (floor on the served load, shortfall "
            "at ecost, hard without ecost) or 'lman' (legacy PLP extra load); "
            "unset = model_options.demand_emin_mode",
            None,
        ),
        (
            "emin_period",
            _J_STR,
            False,
            "Window of the served-load emin: 'stage' or 'day' (MWh/day, "
            "24 h windows); unset = stage",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum demand capacity after expansion [MW]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MW-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        ("description", _J_STR, False, "Optional free-text description", None),
    ],
    "demand_profile_array": [
        ("uid", _J_INT, True, "Unique demand-profile identifier", 1),
        ("name", _J_STR, True, "Profile name", "dp1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "demand",
            _J_ID,
            True,
            "Demand uid or name that this profile scales",
            "d1",
        ),
        (
            "profile",
            _J_SCHED,
            True,
            "Load-shape values [0-1]: scalar, array, or filename",
            "lmax",
        ),
        (
            "scost",
            _J_SCHED,
            False,
            "Curtailment cost [$/MWh]",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — storage
    # ------------------------------------------------------------------
    "battery_array": [
        ("uid", _J_INT, True, "Unique battery identifier", 1),
        ("name", _J_STR, True, "Battery name", "bat1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            "Element type tag (free-form metadata; not used by the LP).",
            None,
        ),
        ("bus", _J_ID, False, "Connected bus uid or name (optional)", None),
        (
            "source_generator",
            _J_ID,
            False,
            "Co-located generator uid or name for generation-coupled mode "
            "(solar+battery); when set, the generator feeds the battery directly",
            None,
        ),
        (
            "charge_source",
            _J_ID,
            False,
            "Co-located generator uid or name bounding the charge: charge ≤ its "
            "generation per block; the plant keeps its own bus",
            None,
        ),
        (
            "input_efficiency",
            _J_SCHED,
            False,
            "Charge efficiency [p.u.] (default: 1.0)",
            0.95,
        ),
        (
            "output_efficiency",
            _J_SCHED,
            False,
            "Discharge efficiency [p.u.] (default: 1.0)",
            0.95,
        ),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Annual self-discharge loss factor [p.u./year]",
            None,
        ),
        ("emin", _J_SCHED, False, "Minimum state-of-charge [MWh]", 0.0),
        ("emax", _J_SCHED, False, "Maximum state-of-charge [MWh]", 100.0),
        (
            "ecost",
            _J_SCHED,
            False,
            "Energy storage cost (terminal value) [$/MWh]",
            None,
        ),
        (
            "eini",
            _J_NUM,
            False,
            "Initial state-of-charge [MWh] (default: emin)",
            None,
        ),
        (
            "efin",
            _J_NUM,
            False,
            "Required final state-of-charge [MWh] (default: free)",
            None,
        ),
        (
            "efin_cost",
            _J_NUM,
            False,
            "Penalty cost per unit of efin shortfall [$/MWh] "
            "(soft end-of-horizon target; mirrors Reservoir.efin_cost)",
            None,
        ),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        (
            "soft_emin",
            _J_SCHED,
            False,
            "Soft minimum SoC [MWh] — allows SoC to drop below at a penalty cost",
            None,
        ),
        (
            "soft_emin_cost",
            _J_SCHED,
            False,
            "Penalty cost [$/MWh] for SoC below soft_emin",
            None,
        ),
        (
            "pmax_charge",
            _J_SCHED,
            False,
            "Maximum charging power [MW]",
            50.0,
        ),
        (
            "pmax_discharge",
            _J_SCHED,
            False,
            "Maximum discharging power [MW]",
            50.0,
        ),
        (
            "pmin_charge",
            _J_SCHED,
            False,
            "Minimum charging power [MW] per-(stage, block); HARD floor "
            "(gated by commitment when set). Mirrors UC.jl Min Charge Rate.",
            None,
        ),
        (
            "pmin_discharge",
            _J_SCHED,
            False,
            "Minimum discharging power [MW] per-(stage, block); HARD floor. "
            "Mirrors UC.jl Min Discharge Rate.",
            None,
        ),
        (
            "discharge_cost",
            _J_SCHED,
            False,
            "Per-MWh cost paid when discharging the battery [$/MWh] per-(stage, block)",
            None,
        ),
        (
            "charge_cost",
            _J_SCHED,
            False,
            "Per-MWh cost paid when charging the battery [$/MWh] "
            "per-(stage, block); counterpart to discharge_cost.",
            None,
        ),
        (
            "commitment",
            _J_BOOL,
            False,
            "When true, pmin_charge / pmin_discharge become per-mode floors "
            "gated by per-block binaries (converter u_charge; the "
            "uc_<bat>_gen commitment status for discharge).",
            None,
        ),
        (
            "exclusive_charge_discharge",
            _J_BOOL,
            False,
            "With commitment = true: add the charge/discharge exclusivity "
            "constraint u_charge + u_discharge <= 1 per block (default "
            "true when unset; ignored without commitment).",
            None,
        ),
        (
            "mode_binary",
            _J_BOOL,
            False,
            "One per-block charge/discharge mode binary z: p_discharge <= "
            "Pd*z, p_charge <= Pc*(1-z).  Exclusive with one integer; no "
            "pmin floors, not with commitment.  Unset: "
            "model_options.battery_mode_binary.",
            None,
        ),
        ("capacity", _J_SCHED, False, "Initial installed capacity [MWh]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [MWh/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "When true, restrict the expansion-module count to integer values "
            "(otherwise continuous; default: false).",
            None,
        ),
        (
            "overnight_capcost",
            _J_SCHED,
            False,
            "Overnight investment cost [$/MWh]; annuity = overnight x "
            "CRF(wacc, economic_life) when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            _J_SCHED,
            False,
            "Economic life for the annuity [years]",
            None,
        ),
        (
            "wacc",
            _J_SCHED,
            False,
            "Private rate (WACC) of this element for the annuity [p.u./year]; "
            "default: simulation.annual_discount_rate",
            None,
        ),
        (
            "fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of the expansion capacity [$/MWh-year], charged with the "
            "annuity on the capacity built",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum energy capacity [MWh]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MWh-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "use_state_variable",
            _J_BOOL,
            False,
            "Link SoC across planning stages/phases (true/false, default: false)",
            None,
        ),
        (
            "daily_cycle",
            _J_BOOL,
            False,
            "Reset SoC to eini at the start of each day (true/false)",
            None,
        ),
        (
            "cycle_close",
            _J_STR_OR_ARR,
            False,
            "Per-stage storage close: equal (default, efin == eini), le "
            "(efin <= eini) or none; one name or one per active stage",
            None,
        ),
        (
            "storage_integration",
            _J_STR,
            False,
            "Point-stage storage integration (block, trapezoid, lg4_pos, ...)",
            None,
        ),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "max_cycles_day",
            _J_NUM,
            False,
            "Daily energy-throughput limit — PLEXOS ``Battery.Max Cycles Day`` [cycles/day].",
            None,
        ),
        (
            "reserve_sustain_hours",
            _J_NUM,
            False,
            "Native BESS reserve rows: sustain duration T [h] for the "
            "power-headroom and SoC-sufficiency rows (unset = legacy)",
            None,
        ),
        (
            "reserve_discharge_credit",
            _J_BOOL,
            False,
            "Credit discharge in the BESS down-reserve headroom "
            "(default false = charge-side only)",
            None,
        ),
        (
            "reserve_energy_usage_up",
            _J_NUM,
            False,
            "Expected up-reserve deployment energy charged to the SoC [MWh/MW/h]",
            None,
        ),
        (
            "reserve_energy_usage_down",
            _J_NUM,
            False,
            "Expected down-reserve deployment energy charged to the SoC [MWh/MW/h]",
            None,
        ),
        ("power_capacity", _J_SCHED, False, "Installed power capacity [MW]", None),
        ("power_expcap", _J_SCHED, False, "Power per expansion module [MW]", None),
        ("power_expmod", _J_SCHED, False, "Max number of power modules [count]", None),
        ("power_capmax", _J_SCHED, False, "Absolute maximum power [MW]", None),
        (
            "power_annual_capcost",
            _J_SCHED,
            False,
            "Annualized power investment cost [$/MW-year]",
            None,
        ),
        (
            "power_annual_derating",
            _J_SCHED,
            False,
            "Annual power derating factor [p.u./year]",
            None,
        ),
        (
            "power_overnight_capcost",
            _J_SCHED,
            False,
            "Overnight power investment cost [$/MW] (converter annuity)",
            None,
        ),
        (
            "power_fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of expansion power [$/MW-year] (converter)",
            None,
        ),
        (
            "energy_power_ratio",
            _J_NUM,
            False,
            "Fixed duration [h]: installed energy = ratio × installed power",
            None,
        ),
        (
            "offtake",
            _J_SCHED,
            False,
            "Exogenous energy withdrawn from the state of charge [MW] per "
            "(stage, block), e.g. EV driving",
            None,
        ),
        (
            "cost_eps",
            _J_NUM,
            False,
            "Throughput cost [$/MWh] on charge and discharge; unset = "
            "model_options.battery_cost_eps (default 0, off)",
            None,
        ),
        (
            "flow_mode",
            _J_STR,
            False,
            "Charge/discharge formulation: `split` or `single` (one signed "
            "flow, two SoC rows); unset = model_options.battery_flow_mode",
            None,
        ),
        (
            "cycle_window",
            _J_NUM,
            False,
            "Cyclic window [h] inside a closing stage: the level returns to the "
            "stage start level at every window boundary (e.g. 24 = daily)",
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh per stored unit]: prices "
            "the SDDP state slack and sets the carrier scale. Unset: "
            "the output efficiency (1 when none).",
            None,
        ),
    ],
    "capacitor_array": [
        ("uid", _J_INT, True, "Unique capacitor identifier", 1),
        ("name", _J_STR, True, "Capacitor bank name", "cap1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("bus", _J_ID, True, "Bus the bank is connected to", 1),
        (
            "q_step",
            _J_NUM,
            False,
            "Size of one switching step [MVAr at 1 p.u.]; negative = a shunt "
            "reactor (default: the whole bank as one step)",
            None,
        ),
        (
            "switched",
            _J_BOOL,
            False,
            "true: steps in service chosen per block; false (default): every "
            "installed step always in service",
            None,
        ),
        (
            "integer_steps",
            _J_BOOL,
            False,
            "Integer number of steps in service for a switched bank (default: true)",
            None,
        ),
        (
            "ldf_vsq",
            _J_SCHED,
            False,
            "LinDistFlow: |V|^2 [p.u.^2] the bank's Q is taken at, per (stage, "
            "block) (default: vmin_pu^2 of the bus; set by an AC SLP loop)",
            None,
        ),
        (
            "vmin_pu",
            _J_NUM,
            False,
            "AC check: switch steps to keep the bus |V| above this [p.u.] "
            "(switched banks)",
            None,
        ),
        (
            "vmax_pu",
            _J_NUM,
            False,
            "AC check: switch steps to keep the bus |V| below this [p.u.] "
            "(switched banks)",
            None,
        ),
        ("capacity", _J_SCHED, False, "Installed bank size [MVAr]", None),
        ("expcap", _J_SCHED, False, "Bank size per expansion module [MVAr]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        ("capmax", _J_SCHED, False, "Maximum bank size [MVAr]", None),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MVAr-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer expansion-module count (default: false)",
            None,
        ),
    ],
    "converter_array": [
        ("uid", _J_INT, True, "Unique converter identifier", 1),
        ("name", _J_STR, True, "Converter name", "conv1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "battery",
            _J_ID,
            True,
            "Battery uid or name linked by this converter",
            "bat1",
        ),
        (
            "generator",
            _J_ID,
            True,
            "Generator uid or name used for battery discharge",
            "g_bat1",
        ),
        (
            "demand",
            _J_ID,
            True,
            "Demand uid or name used for battery charge",
            "d_bat1",
        ),
        (
            "conversion_rate",
            _J_SCHED,
            False,
            "Grid-side per battery-side energy [MWh/MWh], same factor on "
            "charge and discharge: a rescaling, no loss (use Battery "
            "input_efficiency / output_efficiency) (default: 1.0)",
            None,
        ),
        (
            "commitment",
            _J_BOOL,
            False,
            "When true, add per-block u_charge / u_discharge binaries to gate "
            "pmin_charge / pmin_discharge on the linked Battery.",
            None,
        ),
        (
            "exclusive_charge_discharge",
            _J_BOOL,
            False,
            "With commitment = true: add u_charge + u_discharge <= 1 per "
            "block (row charge_discharge_exclusive; default true when unset).",
            None,
        ),
        (
            "mode_binary",
            _J_BOOL,
            False,
            "One per-block mode binary (column mode): gen <= Pd*z "
            "(mode_discharge), load <= Pc*(1-z) (mode_charge).  Not with "
            "commitment.  Unset: model_options.battery_mode_binary.",
            None,
        ),
        ("capacity", _J_SCHED, False, "Initial converter capacity [MW]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [MW/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "When true, restrict the expansion-module count to integer values "
            "(otherwise continuous; default: false).",
            None,
        ),
        (
            "overnight_capcost",
            _J_SCHED,
            False,
            "Overnight investment cost [$/MW]; annuity = overnight x "
            "CRF(wacc, economic_life) when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            _J_SCHED,
            False,
            "Economic life for the annuity [years]",
            None,
        ),
        (
            "wacc",
            _J_SCHED,
            False,
            "Private rate (WACC) of this element for the annuity [p.u./year]; "
            "default: simulation.annual_discount_rate",
            None,
        ),
        (
            "fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of the expansion capacity [$/MW-year], charged with the "
            "annuity on the capacity built",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum converter capacity [MW]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MW-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "energy_power_ratio",
            _J_NUM,
            False,
            "Fixed duration [h] of the linked battery (energy = ratio × power)",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — LNG terminals
    # ------------------------------------------------------------------
    "lng_terminal_array": [
        ("uid", _J_INT, True, "Unique LNG terminal identifier", 1),
        ("name", _J_STR, True, "Terminal name", "gnl1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("emin", _J_SCHED, False, "Minimum tank level [m³]", 0),
        ("emax", _J_SCHED, False, "Maximum tank level [m³]", 150000),
        ("eini", _J_NUM, False, "Initial tank level [m³]", 80000),
        ("efin", _J_NUM, False, "End-of-horizon minimum level [m³]", None),
        (
            "efin_cost",
            _J_NUM,
            False,
            "Penalty cost per unit of efin shortfall [$/m³]. "
            "When set (and > 0) the hard vol_end >= efin row becomes soft.",
            None,
        ),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("ecost", _J_SCHED, False, "Holding cost [$/m³]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Boil-off gas rate [p.u./year]",
            0.001,
        ),
        ("sendout_max", _J_NUM, False, "Max regasification rate [m³/h]", None),
        ("sendout_min", _J_NUM, False, "Min regasification rate [m³/h]", None),
        (
            "enforce_sendout",
            _J_BOOL,
            False,
            "Enforce sendout_min/sendout_max on the linked draw (default 1)",
            None,
        ),
        (
            "use_generator_fuel_curve",
            _J_BOOL,
            False,
            "Draw tank gas along each linked generator's own fuel curve",
            None,
        ),
        (
            "reserve_sustain_hours",
            _J_NUM,
            False,
            "Gas backing of the linked units' up reserve [h] (unset = off)",
            None,
        ),
        (
            "reserve_gas_usage",
            _J_NUM,
            False,
            "Expected up-reserve deployment burnt from the tank [MWh/MW/h]",
            None,
        ),
        ("delivery", _J_SCHED, False, "Scheduled LNG delivery [m³/stage]", None),
        (
            "delivery_cost",
            _J_SCHED,
            False,
            "Contract purchase price of the deliveries [$/m³]",
            None,
        ),
        (
            "delivery_mode",
            _J_STR,
            False,
            "When delivery lands: uniform (rate over the stage, default) or"
            " arrival (whole cargo at the stage start)",
            None,
        ),
        (
            "room_bound",
            _J_BOOL,
            False,
            "Hard room for an arriving cargo, V_start + cargo <= emax"
            " (arrival mode; default 1)",
            None,
        ),
        (
            "diversion_cost",
            _J_SCHED,
            False,
            "Optional separate reroute cost [$/m³], a component of the"
            " net-back split out as data (default 0); never the purchase"
            " price",
            None,
        ),
        (
            "diversion_value",
            _J_SCHED,
            False,
            "Net-back of a rerouted cargo [$/m³], required under"
            " surplus_mode reroute: resale price - freight/regas"
            " differential - seller profit share; must cover diversion_cost",
            None,
        ),
        (
            "diversion_max",
            _J_NUM,
            False,
            "Largest reroutable share of the stage delivery (default 1) [p.u.]",
            None,
        ),
        (
            "diversion_integer",
            _J_BOOL,
            False,
            "All-or-nothing cargo reroute (binary, MIP) when 1; continuous"
            " when 0 (default 0)",
            None,
        ),
        (
            "surplus_mode",
            _J_STR,
            False,
            "Outlet of the gas the plants cannot use before a ship: hard"
            " (default; take-or-pay, else infeasible), reroute (the cargo"
            " is sold elsewhere at diversion_value net of diversion_cost)"
            " or flare (gas-side flare at gas_node, flare_cost O&M)",
            None,
        ),
        ("spot_cargo_volume", _J_NUM, False, "Volume of one spot cargo [m³]", None),
        (
            "spot_cargo_max",
            _J_SCHED,
            False,
            "Spot cargo arrival slots per stage (0 = none) [cargoes/stage]",
            None,
        ),
        ("spot_cost", _J_SCHED, False, "Spot LNG purchase price [$/m³]", None),
        (
            "spot_integer",
            _J_BOOL,
            False,
            "Whole spot cargoes (MIP) when 1, continuous when 0 (default 0)",
            None,
        ),
        (
            "spot_annual_max",
            _J_NUM,
            False,
            "Maximum spot cargoes per planning year (8760 h) [cargoes/year]",
            None,
        ),
        (
            "flare_cost",
            _J_NUM,
            False,
            "Gas-side flare O&M cost [$/km³ gas] (default 1.83 = 1.1 $/m³"
            " LNG / 0.6); the gas itself is paid on delivery",
            None,
        ),
        (
            "flare_capacity",
            _J_NUM,
            False,
            "Sustained flaring rate at gas_node [km³ gas/h] (default 12 ="
            " 20 m³ LNG/h; 0 = no flare column)",
            None,
        ),
        (
            "flare_co2_factor",
            _J_NUM,
            False,
            "Flare CO2 [tCO2/km³ gas flared] (default 2.04); IPCC 56.1 "
            "t/TJ at 96.5 % combustion; reported (flare_co2_sol) in cost "
            "mode, counted in the emissions objective",
            None,
        ),
        (
            "flare_ch4_factor",
            _J_NUM,
            False,
            "Flare methane slip [tCH4/km³ gas flared] (default 0.0138); "
            "2 % unburnt at 98 % destruction; reported (flare_ch4_sol) in "
            "cost mode, counted in the emissions objective",
            None,
        ),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", 1),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh/m³]: prices the SDDP state "
            "slack (demand_fail_cost × factor) and sets the carrier "
            "scale. Unset: mean 1/heat_rate of the consuming units.",
            None,
        ),
        (
            "mean_production_factor",
            _J_NUM,
            False,
            "Deprecated alias of energy_equivalent_factor [MWh/m³]",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum tank level [m³]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft minimum penalty [$/m³]", None),
        (
            "flow_conversion_rate",
            _J_NUM,
            False,
            "Flow conversion factor [m³/(m³/h·h)] (default: 1.0)",
            None,
        ),
        (
            "generators",
            _J_ARR,
            False,
            'JSON array of {generator, heat_rate} links (e.g. [{"generator": 10, "heat_rate": '
            "0.18}])",
            None,
        ),
        (
            "gas_node",
            _J_ID,
            False,
            "GasNode fed by the regasified send-out (unset = no gas network)",
            None,
        ),
        (
            "regas_factor",
            _J_NUM,
            False,
            "Gas per m³ of LNG regasified [km³/m³] (default 0.6)",
            None,
        ),
        (
            "combustion_co2_factor",
            _J_NUM,
            False,
            "CO2 of burning one m³ of the tank LNG in a linked plant "
            "[tCO2/m³ LNG] (default 1.268 = 56.1 tCO2/TJ x 22.6 GJ/m³); a "
            "linked plant without emission data of its own emits link "
            "heat_rate x this factor (no fuel price needed)",
            None,
        ),
        (
            "regas_fuel_share",
            _J_NUM,
            False,
            "Vaporizer own fuel gas, share of the gas regasified [p.u.]"
            " (default 0); seawater ORV 0, SCV 0.015-0.02 set explicitly;"
            " linked units draw heat_rate/(1 - share)",
            None,
        ),
        (
            "regas_co2_factor",
            _J_NUM,
            False,
            "Vaporizer fuel CO2 [tCO2/km³ fuel gas] (default 2.11); reported "
            "in cost mode, counted in the emissions objective",
            None,
        ),
        (
            "regas_ch4_factor",
            _J_NUM,
            False,
            "Vaporizer burner methane slip [tCH4/km³ fuel gas] (default"
            " 0.00097); reported in cost mode, counted in the emissions objective",
            None,
        ),
        (
            "regas_fugitive_factor",
            _J_NUM,
            False,
            "Terminal fugitive methane [tCH4/km³ gas regasified] (default"
            " 0.000124); 0.018 % of the throughput (Innocenti et al. 2023;"
            " liquefaction 0.070 %); reported in cost mode, counted in the emissions objective",
            None,
        ),
        (
            "boil_off_handling_cost",
            _J_NUM,
            False,
            "Boil-off handling cost [$/m³ LNG boiled off] (default 1.1 = the"
            " flare O&M flare_cost x regas_factor); charged on the BOG lost by"
            " annual_standing_loss (recondensed or flared at worst); 0 = free",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — gas network (radial, squared-pressure LP)
    # ------------------------------------------------------------------
    "gas_node_array": [
        ("uid", _J_INT, True, "Unique gas-node identifier", 1),
        ("name", _J_STR, True, "Gas-node name", "santiago"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("pmin", _J_SCHED, False, "Minimum pressure [bar abs]", 30),
        ("pmax", _J_SCHED, False, "Maximum pressure [bar abs]", 70),
        (
            "pressure_cost",
            _J_SCHED,
            False,
            "Cost on squared pressure [$/(bar²·h)]; tiny negative = "
            "highest-pressure tie-break",
            None,
        ),
        ("p_init", _J_NUM, False, "Initial pressure for line pack [bar]", None),
        ("elevation", _J_NUM, False, "Elevation above datum [m] (default 0)", None),
        (
            "combustion_co2_factor",
            _J_NUM,
            False,
            "CO2 of burning one km³ of this node's gas [tCO2/km³] (LHV; "
            "default 2.113 = 56.1 tCO2/TJ x 37.67 GJ/km³); a GasTurbine "
            "generator without emission data of its own emits heat_rate x "
            "this factor (no fuel price needed)",
            None,
        ),
    ],
    "gas_supply_array": [
        ("uid", _J_INT, True, "Unique gas-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "lng_regas"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. lng_regas / pipeline_import", None),
        ("gas_node", _J_ID, True, "FK into gas_node_array", "quintero"),
        ("fmin", _J_SCHED, False, "Minimum injection [km³/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [km³/h]", 1000),
        ("cost", _J_SCHED, False, "Gas cost [$/km³]", 300),
        (
            "volume",
            _J_NUM,
            False,
            "Volume per stage [km³]: Σ Δt·flow ≤ volume",
            None,
        ),
    ],
    "gas_demand_array": [
        ("uid", _J_INT, True, "Unique gas-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "city"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("gas_node", _J_ID, True, "FK into gas_node_array", "santiago"),
        ("load", _J_SCHED, False, "Gas load [km³/h]", 60),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/km³]; unset = hard load",
            3000,
        ),
    ],
    "gas_pipe_array": [
        ("uid", _J_INT, True, "Unique gas-pipe identifier", 1),
        ("name", _J_STR, True, "Pipe name", "qtr_qll"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("gas_node_a", _J_ID, True, "Inlet gas node (positive flow a → b)", "quintero"),
        ("gas_node_b", _J_ID, True, "Outlet gas node", "quillota"),
        (
            "weymouth_k",
            _J_NUM,
            False,
            "Weymouth constant [bar²/(km³/h)²]; default from geometry",
            None,
        ),
        ("length", _J_NUM, False, "Length [km]", 50),
        ("diameter", _J_NUM, False, "Inner diameter [mm]", 406),
        (
            "efficiency",
            _J_NUM,
            False,
            "Pipeline efficiency (default 0.92) [p.u.]",
            None,
        ),
        ("gravity", _J_NUM, False, "Gas specific gravity (default 0.6) [p.u.]", None),
        ("temperature", _J_NUM, False, "Flow temperature [K]", None),
        ("z", _J_NUM, False, "Compressibility factor (default 0.9) [p.u.]", None),
        (
            "elevation_exponent",
            _J_NUM,
            False,
            "Elevation exponent s (default from node elevations) [p.u.]",
            None,
        ),
        ("fmax", _J_SCHED, True, "Flow capacity [km³/h]", 300),
        ("segments", _J_INT, False, "Weymouth tangents (default 8)", None),
        (
            "tangent_layout",
            _J_STR,
            False,
            "uniform (default) or relative_pressure",
            None,
        ),
        (
            "weymouth_mode",
            _J_STR,
            False,
            "radial (default), linearized (meshed, SLP) or none (capacity arc)",
            None,
        ),
        (
            "bidirectional",
            _J_BOOL,
            False,
            "Signed flow in [-fmax, fmax], no reverse arc needed. Unset: "
            "one-way for none and radial, signed for linearized; radial "
            "rejects true",
            None,
        ),
        (
            "linearization",
            _J_STR,
            False,
            "secant (default) or tangent (linearized mode)",
            None,
        ),
        (
            "reference_flow",
            _J_NUM,
            False,
            "Signed reference flow f0 [km³/h] (linearized mode)",
            None,
        ),
        ("linepack", _J_BOOL, False, "Model line pack (default false)", None),
        ("linepack_coeff", _J_NUM, False, "Line pack per bar [km³/bar]", None),
        (
            "linepack_pressure_ref",
            _J_NUM,
            False,
            "Linearisation pressure [bar] (default: mean node band)",
            None,
        ),
        ("linepack_ini", _J_NUM, False, "Initial line pack [km³]", None),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor of the line pack [MWh/km³]: prices "
            "the SDDP state slack (demand_fail_cost × factor). Unset: mean "
            "1/heat_rate of the gas turbines.",
            None,
        ),
    ],
    "gas_compressor_array": [
        ("uid", _J_INT, True, "Unique compressor identifier", 1),
        ("name", _J_STR, True, "Station name", "quillota_cs"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. fuel_gas_booster", None),
        ("gas_node_in", _J_ID, True, "Suction gas node", "quillota"),
        ("gas_node_out", _J_ID, True, "Discharge gas node", "quillota_d"),
        ("fmax", _J_SCHED, False, "Throughput capacity [km³/h]", 400),
        ("max_ratio", _J_NUM, False, "Maximum pressure ratio [p.u.]", 1.35),
        (
            "fuel_model",
            _J_STR,
            False,
            "none / fixed_fraction / saldarriaga",
            "saldarriaga",
        ),
        ("fuel_fraction", _J_NUM, False, "Fixed fuel fraction of flow [p.u.]", None),
        ("gamma", _J_NUM, False, "Saldarriaga γ (default adiabatic) [p.u.]", None),
        ("alpha", _J_NUM, False, "(κ−1)/κ (default 0.2308) [p.u.]", None),
        ("efficiency", _J_NUM, False, "Isentropic efficiency (0.80) [p.u.]", None),
        ("driver_efficiency", _J_NUM, False, "Driver efficiency (0.33) [p.u.]", None),
        ("op_flow", _J_NUM, False, "Taylor operating flow [km³/h]", None),
        ("op_ratio", _J_ARR, False, "JSON array of operating compression ratios", None),
        ("op_suction_pressure", _J_NUM, False, "Operating suction [bar]", None),
        ("allow_bypass", _J_BOOL, False, "Allow p_out < p_in (regulator)", None),
        (
            "bidirectional",
            _J_BOOL,
            False,
            "Open valve: signed flow, p_out = p_in",
            None,
        ),
        ("drive", _J_STR, False, "gas (default) or electric", None),
        ("bus", _J_ID, False, "Electric bus of an electric drive", None),
        ("motor_efficiency", _J_NUM, False, "Motor efficiency (0.95) [p.u.]", None),
        ("power_max", _J_NUM, False, "Motor rating [MW]", None),
        (
            "vom_cost",
            _J_SCHED,
            False,
            "Maintenance per MWh of shaft work, >= 0 (default 0) [$/MWh]",
            0.1,
        ),
    ],
    "gas_turbine_array": [
        ("uid", _J_INT, True, "Unique gas-turbine link identifier", 1),
        ("name", _J_STR, True, "Link name", "nueva_renca_gas"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("generator", _J_ID, True, "FK into generator_array", "nueva_renca"),
        ("gas_node", _J_ID, True, "Fuel-gas delivery node", "renca"),
        ("heat_rate", _J_SCHED, False, "Fuel use [km³/MWh]", 0.21),
        ("min_pressure", _J_NUM, False, "Minimum fuel-gas pressure [bar]", None),
        ("pressure_band", _J_NUM, False, "Ramp band below it [bar] (0.5)", None),
        ("nominal_pressure", _J_NUM, False, "Full-output pressure [bar]", None),
        (
            "derate_min_output",
            _J_NUM,
            False,
            "Output share at min_pressure (default p_min/p_nom) [p.u.]",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — multi-carrier balance nodes (PR #483 / #484)
    # ------------------------------------------------------------------
    "thermal_node_array": [
        ("uid", _J_INT, True, "Unique thermal-node identifier", 1),
        ("name", _J_STR, True, "Thermal-node name", "tn1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "hydrogen_node_array": [
        ("uid", _J_INT, True, "Unique hydrogen-node identifier", 1),
        ("name", _J_STR, True, "Hydrogen-node name", "h2_node1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "ammonia_node_array": [
        ("uid", _J_INT, True, "Unique ammonia-node identifier", 1),
        ("name", _J_STR, True, "Ammonia-node name", "nh3_node1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    # ------------------------------------------------------------------
    # System — multi-carrier storage peers (PR #483)
    # ------------------------------------------------------------------
    "thermal_storage_array": [
        ("uid", _J_INT, True, "Unique thermal-storage identifier", 1),
        ("name", _J_STR, True, "Thermal storage name (e.g. molten-salt TES)", "tes1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, 'Optional tag (e.g. "molten_salt", "concrete")', None),
        (
            "thermal_node",
            _J_ID,
            False,
            "FK into thermal_node_array (NOT a Bus).",
            None,
        ),
        (
            "input_efficiency",
            _J_SCHED,
            False,
            "Charging efficiency [p.u.] per-(stage, block)",
            0.98,
        ),
        (
            "output_efficiency",
            _J_SCHED,
            False,
            "Discharging efficiency [p.u.] per-(stage, block)",
            0.98,
        ),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "TES self-discharge [p.u./year]",
            0.05,
        ),
        ("emin", _J_SCHED, False, "Minimum thermal SoC [MWh_th]", 0),
        ("emax", _J_SCHED, False, "Maximum thermal SoC [MWh_th]", 1500),
        ("ecost", _J_SCHED, False, "Holding cost [$/MWh_th]", None),
        ("eini", _J_NUM, False, "Initial thermal SoC [MWh_th]", 0),
        ("efin", _J_NUM, False, "Minimum terminal SoC [MWh_th]", None),
        ("efin_cost", _J_NUM, False, "Soft-cap shortfall penalty [$/MWh_th]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum SoC [MWh_th]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/MWh_th]", None),
        ("capacity", _J_SCHED, False, "Installed thermal capacity [MWh_th]", None),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", 1),
        (
            "daily_cycle",
            _J_BOOL,
            False,
            "PLP-style daily-cycle scaling (default 0 for CSP)",
            None,
        ),
        ("expcap", _J_SCHED, False, "Capacity per expansion module [MWh_th]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count].",
            None,
        ),
        ("capmax", _J_SCHED, False, "Absolute maximum capacity [MWh_th]", None),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualized investment cost [$/MWh_th-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh per stored unit]: prices "
            "the SDDP state slack and sets the carrier scale. Unset: "
            "the output efficiency (1 when none).",
            None,
        ),
    ],
    "hydrogen_storage_array": [
        ("uid", _J_INT, True, "Unique hydrogen-storage identifier", 1),
        ("name", _J_STR, True, "Hydrogen storage name", "salt_cavern"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("salt_cavern", "high_pressure", "lh2", "lohc")',
            None,
        ),
        (
            "hydrogen_node",
            _J_ID,
            False,
            "FK into hydrogen_node_array (NOT a Bus / NOT an AmmoniaNode).",
            None,
        ),
        (
            "input_efficiency",
            _J_SCHED,
            False,
            "Compression / liquefaction efficiency [p.u.]",
            0.95,
        ),
        ("output_efficiency", _J_SCHED, False, "Withdrawal efficiency [p.u.]", 0.99),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Self-discharge [p.u./year] (salt cavern ≈ 0.01; LH₂ ≈ 0.18)",
            0.005,
        ),
        ("emin", _J_SCHED, False, "Minimum stored energy [MWh_LHV]", 0),
        ("emax", _J_SCHED, False, "Maximum stored energy [MWh_LHV]", 200000),
        ("ecost", _J_SCHED, False, "Holding cost [$/MWh_LHV]", None),
        ("eini", _J_NUM, False, "Initial stored energy [MWh_LHV]", 0),
        ("efin", _J_NUM, False, "Minimum terminal stored energy [MWh_LHV]", None),
        ("efin_cost", _J_NUM, False, "Soft-cap shortfall penalty [$/MWh_LHV]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum SoC [MWh_LHV]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/MWh_LHV]", None),
        ("capacity", _J_SCHED, False, "Installed storage size [MWh_LHV]", None),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", 1),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [MWh_LHV/module].",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count].",
            None,
        ),
        ("capmax", _J_SCHED, False, "Absolute maximum capacity [MWh_LHV].", None),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/MWh_LHV-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual derating factor [p.u./year].",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh per stored unit]: prices "
            "the SDDP state slack and sets the carrier scale. Unset: "
            "the output efficiency (1 when none).",
            None,
        ),
    ],
    "hydrogen_demand_array": [
        ("uid", _J_INT, True, "Unique hydrogen-demand identifier", 1),
        ("name", _J_STR, True, "Hydrogen offtake name", "h2_offtake"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("domestic", "export", "commodity")',
            None,
        ),
        (
            "hydrogen_node",
            _J_ID,
            False,
            "FK into hydrogen_node_array (NOT a Bus).",
            None,
        ),
        ("lmax", _J_SCHED, False, "Maximum offtake rate [MW_LHV]", None),
        ("lmin", _J_SCHED, False, "Minimum offtake rate [MW_LHV]", None),
        (
            "min_energy",
            _J_SCHED,
            False,
            "Minimum hydrogen delivered per stage [MWh_LHV]",
            None,
        ),
        (
            "max_energy",
            _J_SCHED,
            False,
            "Maximum hydrogen delivered per stage [MWh_LHV]",
            None,
        ),
        (
            "min_energy_cost",
            _J_SCHED,
            False,
            "Shortfall penalty below min_energy [$/MWh_LHV]; unset = hard",
            None,
        ),
        ("price", _J_SCHED, False, "Value of the offtake [$/MWh_LHV]", None),
    ],
    # ------------------------------------------------------------------
    # System — generic commodities (OSeMOSYS-style fuels and services)
    # ------------------------------------------------------------------
    "commodity_node_array": [
        ("uid", _J_INT, True, "Unique commodity-node identifier", 1),
        ("name", _J_STR, True, "Commodity name (fuel or service)", "DSL"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("fuel", "service", "water"); metadata only',
            None,
        ),
    ],
    "commodity_storage_array": [
        ("uid", _J_INT, True, "Unique commodity-storage identifier", 1),
        ("name", _J_STR, True, "Commodity storage name", "dam"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("tank", "reservoir", "stockpile")',
            None,
        ),
        ("commodity_node", _J_ID, False, "FK into commodity_node_array", None),
        ("input_efficiency", _J_SCHED, False, "Charge efficiency [p.u.]", None),
        ("output_efficiency", _J_SCHED, False, "Discharge efficiency [p.u.]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Self-discharge [p.u./year]",
            None,
        ),
        ("emin", _J_SCHED, False, "Minimum stored energy [energy]", 0),
        ("emax", _J_SCHED, False, "Maximum stored energy [energy]", 1000),
        ("ecost", _J_SCHED, False, "Holding cost [$/energy]", None),
        ("eini", _J_NUM, False, "Initial stored energy [energy]", 0),
        ("efin", _J_NUM, False, "Minimum terminal stored energy [energy]", None),
        ("efin_cost", _J_NUM, False, "Soft-cap shortfall penalty [$/energy]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum level [energy]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/energy]", None),
        ("capacity", _J_SCHED, False, "Installed storage size [energy]", None),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", 1),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [energy/module].",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count].",
            None,
        ),
        ("capmax", _J_SCHED, False, "Absolute maximum capacity [energy].", None),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/energy-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual derating factor [p.u./year].",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh per stored unit]: prices "
            "the SDDP state slack and sets the carrier scale. Unset: "
            "the output efficiency (1 when none).",
            None,
        ),
    ],
    "commodity_demand_array": [
        ("uid", _J_INT, True, "Unique commodity-demand identifier", 1),
        ("name", _J_STR, True, "Commodity demand name", "rh_demand"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, 'Optional tag ("service", "export")', None),
        ("commodity_node", _J_ID, False, "FK into commodity_node_array", None),
        ("lmax", _J_SCHED, False, "Maximum offtake rate [power]", None),
        ("lmin", _J_SCHED, False, "Minimum offtake rate [power]", None),
        (
            "min_energy",
            _J_SCHED,
            False,
            "Minimum energy delivered per stage [energy]",
            None,
        ),
        (
            "max_energy",
            _J_SCHED,
            False,
            "Maximum energy delivered per stage [energy]",
            None,
        ),
        (
            "min_energy_cost",
            _J_SCHED,
            False,
            "Shortfall penalty below min_energy [$/energy]; unset = hard",
            None,
        ),
        ("price", _J_SCHED, False, "Value of the offtake [$/energy]", None),
    ],
    "ammonia_storage_array": [
        ("uid", _J_INT, True, "Unique ammonia-storage identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "Ammonia storage name (e.g. refrigerated tank)",
            "nh3_tank",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("refrigerated", "pressurised", "underground")',
            None,
        ),
        (
            "ammonia_node",
            _J_ID,
            False,
            "FK into ammonia_node_array (NOT a HydrogenNode / NOT a Bus).",
            None,
        ),
        ("input_efficiency", _J_SCHED, False, "Charging efficiency [p.u.]", None),
        ("output_efficiency", _J_SCHED, False, "Withdrawal efficiency [p.u.]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Boil-off [p.u./year] (refrigerated NH₃ ≈ 0.025)",
            0.025,
        ),
        ("emin", _J_SCHED, False, "Minimum stored energy [MWh_LHV]", 0),
        ("emax", _J_SCHED, False, "Maximum stored energy [MWh_LHV]", 310000),
        ("ecost", _J_SCHED, False, "Holding cost [$/MWh_LHV]", None),
        ("eini", _J_NUM, False, "Initial stored energy [MWh_LHV]", 0),
        ("efin", _J_NUM, False, "Minimum terminal stored energy [MWh_LHV]", None),
        ("efin_cost", _J_NUM, False, "Soft-cap shortfall penalty [$/MWh_LHV]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum SoC [MWh_LHV]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/MWh_LHV]", None),
        ("capacity", _J_SCHED, False, "Installed storage size [MWh_LHV]", None),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", 1),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [MWh_LHV/module].",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count].",
            None,
        ),
        ("capmax", _J_SCHED, False, "Absolute maximum capacity [MWh_LHV].", None),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/MWh_LHV-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual derating factor [p.u./year].",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh per stored unit]: prices "
            "the SDDP state slack and sets the carrier scale. Unset: "
            "the output efficiency (1 when none).",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — multi-carrier converter (PR #485)
    # ------------------------------------------------------------------
    # Diesel carrier (an internal design note): m³ at 15 °C, m³/h.
    # References resolve only to diesel_node_array (never a gas node,
    # LNG terminal or bus).
    "diesel_node_array": [
        ("uid", _J_INT, True, "Unique diesel-node identifier", 1),
        ("name", _J_STR, True, "Diesel-node name", "terminal"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "diesel_tank_array": [
        ("uid", _J_INT, True, "Unique diesel-tank identifier", 1),
        ("name", _J_STR, True, "Diesel tank name", "terminal_tank"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("terminal", "plant_tank", "berth_cargo")',
            None,
        ),
        (
            "diesel_node",
            _J_ID,
            False,
            "FK into diesel_node_array (NOT a GasNode / NOT a Bus)",
            None,
        ),
        ("input_efficiency", _J_SCHED, False, "Filling efficiency [p.u.]", None),
        ("output_efficiency", _J_SCHED, False, "Withdrawal efficiency [p.u.]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Stock loss [p.u./year] (default 0)",
            None,
        ),
        ("emin", _J_SCHED, False, "Minimum stock (heel) [m³]", 0),
        ("emax", _J_SCHED, False, "Maximum stock [m³]", 6700),
        ("ecost", _J_SCHED, False, "Holding cost [$/m³]", None),
        ("eini", _J_NUM, False, "Initial stock [m³]", 3000),
        ("efin", _J_NUM, False, "Minimum terminal stock [m³]", None),
        ("efin_cost", _J_NUM, False, "Terminal shortfall penalty [$/m³]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum stock [m³]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/m³]", None),
        ("capacity", _J_SCHED, False, "Installed tank size [m³]", None),
        ("expcap", _J_SCHED, False, "Capacity per expansion module [m³/module]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [m³]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/m³-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", None),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh/m³]: prices the SDDP state "
            "slack and sets the energy scale. Unset: the mean "
            "1 / heat_rate of the diesel generator links.",
            None,
        ),
    ],
    "diesel_route_array": [
        ("uid", _J_INT, True, "Unique diesel-route identifier", 1),
        ("name", _J_STR, True, "Route name", "terminal_to_plant"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("truck", "pipeline", "ship", "rack")',
            None,
        ),
        ("diesel_node_a", _J_ID, True, "Origin diesel node (flow a → b)", "terminal"),
        ("diesel_node_b", _J_ID, True, "Destination diesel node", "plant"),
        ("fmin", _J_SCHED, False, "Minimum flow [m³/h]", None),
        ("fmax", _J_SCHED, False, "Maximum flow [m³/h]", 20),
        ("cost", _J_SCHED, False, "Freight cost [$/m³]", None),
        (
            "efficiency",
            _J_SCHED,
            False,
            "Delivered / shipped [p.u.] (default 1)",
            None,
        ),
        ("capacity", _J_SCHED, False, "Installed route capacity [m³/h]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [m³/h/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [m³/h]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/m³/h-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
    ],
    "diesel_supply_array": [
        ("uid", _J_INT, True, "Unique diesel-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "ship_import"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. ship / import / refinery", None),
        ("diesel_node", _J_ID, True, "FK into diesel_node_array", "terminal"),
        ("fmin", _J_SCHED, False, "Minimum injection [m³/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [m³/h]", 100),
        ("cost", _J_SCHED, False, "Diesel cost [$/m³]", 800),
        (
            "volume",
            _J_NUM,
            False,
            "Volume per stage [m³]: Σ Δt·flow ≤ volume",
            None,
        ),
        (
            "arrivals",
            _J_ARR,
            False,
            "Scheduled ship cargoes {cargo, arrival [h], unloading_rate, "
            "berth?, price?, delay[{scenario, hours}], cancelled[]}",
            None,
        ),
    ],
    "diesel_demand_array": [
        ("uid", _J_INT, True, "Unique diesel-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "transport"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("diesel_node", _J_ID, True, "FK into diesel_node_array", "terminal"),
        ("load", _J_SCHED, False, "Non-power diesel load [m³/h]", 5),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/m³]; unset = hard load",
            None,
        ),
        (
            "elastic",
            "JSON object",
            False,
            "Stepwise demand curve (TIMES elastic demand); unset = fail-priced",
            None,
        ),
    ],
    "diesel_generator_link_array": [
        ("uid", _J_INT, True, "Unique diesel-generator-link identifier", 1),
        ("name", _J_STR, True, "Link name", "g1_diesel"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("generator", _J_ID, True, "FK into generator_array", "g1"),
        ("diesel_node", _J_ID, True, "FK into diesel_node_array", "plant"),
        (
            "heat_rate",
            _J_NUM,
            False,
            "Diesel per MWh [m³/MWh]; unset = the generator's own fuel curve",
            0.27,
        ),
        (
            "fuel",
            _J_ID,
            False,
            "FK into fuel_array: emission factors [t/m³] of the draw",
            None,
        ),
    ],
    # Fuel-oil carrier (an internal design note §0): m³ of fuel oil
    # N°6, m³/h.  References resolve only to fuel_oil_node_array (never a
    # diesel node, gas node, LNG terminal or bus).
    "fuel_oil_node_array": [
        ("uid", _J_INT, True, "Unique fuel-oil-node identifier", 1),
        ("name", _J_STR, True, "Fuel-oil-node name", "refinery"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "fuel_oil_tank_array": [
        ("uid", _J_INT, True, "Unique fuel-oil-tank identifier", 1),
        ("name", _J_STR, True, "Fuel-oil tank name", "refinery_tank"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("refinery", "port", "plant")',
            None,
        ),
        (
            "fuel_oil_node",
            _J_ID,
            False,
            "FK into fuel_oil_node_array (NOT a DieselNode / NOT a Bus)",
            None,
        ),
        ("input_efficiency", _J_SCHED, False, "Filling efficiency [p.u.]", None),
        ("output_efficiency", _J_SCHED, False, "Withdrawal efficiency [p.u.]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Stock loss [p.u./year] (default 0)",
            None,
        ),
        ("emin", _J_SCHED, False, "Minimum stock (heel) [m³]", 0),
        ("emax", _J_SCHED, False, "Maximum stock [m³]", 6700),
        ("ecost", _J_SCHED, False, "Holding cost (incl. heating) [$/m³]", None),
        ("eini", _J_NUM, False, "Initial stock [m³]", 3000),
        ("efin", _J_NUM, False, "Minimum terminal stock [m³]", None),
        ("efin_cost", _J_NUM, False, "Terminal shortfall penalty [$/m³]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum stock [m³]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/m³]", None),
        ("capacity", _J_SCHED, False, "Installed tank size [m³]", None),
        ("expcap", _J_SCHED, False, "Capacity per expansion module [m³/module]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [m³]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/m³-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", None),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh/m³]: prices the SDDP state "
            "slack and sets the energy scale. Unset: the mean "
            "1 / heat_rate of the fuel-oil generator links.",
            None,
        ),
    ],
    "fuel_oil_route_array": [
        ("uid", _J_INT, True, "Unique fuel-oil-route identifier", 1),
        ("name", _J_STR, True, "Route name", "refinery_to_terminal"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("truck", "pipeline", "ship")',
            None,
        ),
        (
            "fuel_oil_node_a",
            _J_ID,
            True,
            "Origin fuel-oil node (flow a → b)",
            "refinery",
        ),
        ("fuel_oil_node_b", _J_ID, True, "Destination fuel-oil node", "terminal"),
        ("fmin", _J_SCHED, False, "Minimum flow [m³/h]", None),
        ("fmax", _J_SCHED, False, "Maximum flow [m³/h]", 20),
        ("cost", _J_SCHED, False, "Freight cost [$/m³]", None),
        (
            "efficiency",
            _J_SCHED,
            False,
            "Delivered / shipped [p.u.] (default 1)",
            None,
        ),
        ("capacity", _J_SCHED, False, "Installed route capacity [m³/h]", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Capacity per expansion module [m³/h/module]",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [m³/h]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/m³/h-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
    ],
    "fuel_oil_supply_array": [
        ("uid", _J_INT, True, "Unique fuel-oil-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "refinery_out"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. ship / import / refinery", None),
        ("fuel_oil_node", _J_ID, True, "FK into fuel_oil_node_array", "refinery"),
        ("fmin", _J_SCHED, False, "Minimum injection [m³/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [m³/h]", 100),
        ("cost", _J_SCHED, False, "Fuel-oil cost [$/m³]", 800),
        (
            "volume",
            _J_NUM,
            False,
            "Volume per stage [m³]: Σ Δt·flow ≤ volume",
            None,
        ),
        (
            "arrivals",
            _J_ARR,
            False,
            "Scheduled ship cargoes {cargo, arrival [h], unloading_rate, "
            "berth?, price?, delay[{scenario, hours}], cancelled[]}",
            None,
        ),
    ],
    "fuel_oil_demand_array": [
        ("uid", _J_INT, True, "Unique fuel-oil-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "industry"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("fuel_oil_node", _J_ID, True, "FK into fuel_oil_node_array", "terminal"),
        ("load", _J_SCHED, False, "Non-power fuel-oil load [m³/h]", 5),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/m³]; unset = hard load",
            None,
        ),
        (
            "elastic",
            "JSON object",
            False,
            "Stepwise demand curve (TIMES elastic demand); unset = fail-priced",
            None,
        ),
    ],
    "fuel_oil_generator_link_array": [
        ("uid", _J_INT, True, "Unique fuel-oil-generator-link identifier", 1),
        ("name", _J_STR, True, "Link name", "g1_fuel_oil"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("generator", _J_ID, True, "FK into generator_array", "g1"),
        ("fuel_oil_node", _J_ID, True, "FK into fuel_oil_node_array", "plant"),
        (
            "heat_rate",
            _J_NUM,
            False,
            "Fuel oil per MWh [m³/MWh]; unset = the generator's own fuel curve",
            0.27,
        ),
        (
            "fuel",
            _J_ID,
            False,
            "FK into fuel_array: emission factors [t/m³] of the draw",
            None,
        ),
    ],
    "firewood_node_array": [
        ("uid", _J_INT, True, "Unique firewood-node identifier", 1),
        ("name", _J_STR, True, "Node name", "araucania"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "firewood_supply_array": [
        ("uid", _J_INT, True, "Unique firewood-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "regional"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. forest / import / retail", None),
        ("firewood_node", _J_ID, True, "FK into firewood_node_array", "araucania"),
        ("fmin", _J_SCHED, False, "Minimum injection [t/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [t/h]", 10),
        ("cost", _J_SCHED, False, "Firewood price [$/t]", 100),
        (
            "volume",
            _J_NUM,
            False,
            "Quantity per stage [t]: Σ Δt·flow ≤ volume",
            None,
        ),
    ],
    "firewood_demand_array": [
        ("uid", _J_INT, True, "Unique firewood-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "industry"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. residential / commercial / industry", None),
        ("firewood_node", _J_ID, True, "FK into firewood_node_array", "araucania"),
        ("load", _J_SCHED, False, "Reference firewood load [t/h]", 1),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/t]; unset = hard load",
            None,
        ),
        (
            "elastic",
            "JSON object",
            False,
            "Stepwise demand curve {reference_price, elasticity, "
            "elasticity_up, steps, steps_up, max_down, max_up, down_shares, "
            "down_prices, up_shares, up_prices} (TIMES elastic demand); "
            "unset = fail-priced",
            None,
        ),
    ],
    "lpg_node_array": [
        ("uid", _J_INT, True, "Unique lpg-node identifier", 1),
        ("name", _J_STR, True, "Node name", "araucania"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "lpg_supply_array": [
        ("uid", _J_INT, True, "Unique lpg-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "regional"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. forest / import / retail", None),
        ("lpg_node", _J_ID, True, "FK into lpg_node_array", "araucania"),
        ("fmin", _J_SCHED, False, "Minimum injection [t/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [t/h]", 10),
        ("cost", _J_SCHED, False, "LPG price [$/t]", 100),
        (
            "volume",
            _J_NUM,
            False,
            "Quantity per stage [t]: Σ Δt·flow ≤ volume",
            None,
        ),
    ],
    "lpg_demand_array": [
        ("uid", _J_INT, True, "Unique lpg-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "industry"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. residential / commercial / industry", None),
        ("lpg_node", _J_ID, True, "FK into lpg_node_array", "araucania"),
        ("load", _J_SCHED, False, "Reference LPG load [t/h]", 1),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/t]; unset = hard load",
            None,
        ),
        (
            "elastic",
            "JSON object",
            False,
            "Stepwise demand curve {reference_price, elasticity, "
            "elasticity_up, steps, steps_up, max_down, max_up, down_shares, "
            "down_prices, up_shares, up_prices} (TIMES elastic demand); "
            "unset = fail-priced",
            None,
        ),
    ],
    "kerosene_node_array": [
        ("uid", _J_INT, True, "Unique kerosene-node identifier", 1),
        ("name", _J_STR, True, "Node name", "araucania"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "kerosene_supply_array": [
        ("uid", _J_INT, True, "Unique kerosene-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "regional"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. forest / import / retail", None),
        ("kerosene_node", _J_ID, True, "FK into kerosene_node_array", "araucania"),
        ("fmin", _J_SCHED, False, "Minimum injection [m³/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [m³/h]", 10),
        ("cost", _J_SCHED, False, "Kerosene price [$/m³]", 100),
        (
            "volume",
            _J_NUM,
            False,
            "Quantity per stage [m³]: Σ Δt·flow ≤ volume",
            None,
        ),
    ],
    "kerosene_demand_array": [
        ("uid", _J_INT, True, "Unique kerosene-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "industry"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. residential / commercial / industry", None),
        ("kerosene_node", _J_ID, True, "FK into kerosene_node_array", "araucania"),
        ("load", _J_SCHED, False, "Reference kerosene load [m³/h]", 1),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/m³]; unset = hard load",
            None,
        ),
        (
            "elastic",
            "JSON object",
            False,
            "Stepwise demand curve {reference_price, elasticity, "
            "elasticity_up, steps, steps_up, max_down, max_up, down_shares, "
            "down_prices, up_shares, up_prices} (TIMES elastic demand); "
            "unset = fail-priced",
            None,
        ),
    ],
    "firewood_generator_link_array": [
        ("uid", _J_INT, True, "Unique firewood-generator-link identifier", 1),
        ("name", _J_STR, True, "Link name", "bio1_burn"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("generator", _J_ID, True, "FK into generator_array", "bio1"),
        ("firewood_node", _J_ID, True, "FK into firewood_node_array", "araucania"),
        (
            "heat_rate",
            _J_NUM,
            False,
            "Firewood per MWh [t/MWh]; unset = the generator's own fuel curve",
            None,
        ),
        ("fuel", _J_ID, False, "FK into fuel_array (emission factors [t/t])", None),
    ],
    "thermal_demand_array": [
        ("uid", _J_INT, True, "Unique thermal-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "heat_res_araucania"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. space_heating", None),
        ("thermal_node", _J_ID, True, "FK into thermal_node_array", "heat_araucania"),
        ("load", _J_SCHED, False, "Reference useful-heat load [MW_th]", 10),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Unserved-heat cost [$/MWh_th]; unset = hard load",
            None,
        ),
        (
            "elastic",
            "JSON object",
            False,
            "Stepwise demand curve {reference_price, elasticity, "
            "elasticity_up, steps, steps_up, max_down, max_up, down_shares, "
            "down_prices, up_shares, up_prices} (TIMES elastic demand); "
            "unset = fail-priced",
            None,
        ),
        (
            "sector",
            _J_STR,
            False,
            "Sector (LEAP / TIMES demand tree): residential, commercial, ...",
            "residential",
        ),
        ("end_use", _J_STR, False, "End use: space_heating, water_heating, ...", None),
        ("region", _J_STR, False, "Region tag (report metadata)", None),
    ],
    # Coal carrier (an internal design note §7.3c): t, t/h; one
    # grade per coal node, grades blend only at the burner.
    "coal_grade_array": [
        ("uid", _J_INT, True, "Unique coal-grade identifier", 1),
        ("name", _J_STR, True, "Grade name", "bituminous"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "bituminous / sub_bituminous / lignite", None),
        ("heating_value", _J_NUM, False, "Net heating value [GJ/t]", 25.8),
        ("sulfur", _J_NUM, False, "Sulfur content [p.u. by mass]", 0.008),
        (
            "emission_factors",
            _J_ARR,
            False,
            "Per-pollutant factors [t/t]: {emission, combustion, upstream}",
            None,
        ),
    ],
    "coal_node_array": [
        ("uid", _J_INT, True, "Unique coal-node identifier", 1),
        ("name", _J_STR, True, "Coal-node name", "port"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "grade",
            _J_ID,
            False,
            "FK into coal_grade_array (one grade per node); unset = plain t",
            None,
        ),
    ],
    "coal_stockpile_array": [
        ("uid", _J_INT, True, "Unique coal-stockpile identifier", 1),
        ("name", _J_STR, True, "Coal stockpile name", "port_yard"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("port", "plant")',
            None,
        ),
        (
            "coal_node",
            _J_ID,
            False,
            "FK into coal_node_array (NOT a GasNode / NOT a Bus)",
            None,
        ),
        ("input_efficiency", _J_SCHED, False, "Filling efficiency [p.u.]", None),
        ("output_efficiency", _J_SCHED, False, "Withdrawal efficiency [p.u.]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Stock loss [p.u./year] (default 0)",
            None,
        ),
        ("emin", _J_SCHED, False, "Minimum stock (heel) [t]", 0),
        ("emax", _J_SCHED, False, "Maximum stock [t]", 200000),
        ("ecost", _J_SCHED, False, "Holding cost [$/t]", None),
        ("eini", _J_NUM, False, "Initial stock [t]", 50000),
        ("efin", _J_NUM, False, "Minimum terminal stock [t]", None),
        ("efin_cost", _J_NUM, False, "Terminal shortfall penalty [$/t]", None),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum stock [t]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/t]", None),
        ("capacity", _J_SCHED, False, "Installed yard size [t]", None),
        ("expcap", _J_SCHED, False, "Capacity per expansion module [t/module]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [t]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/t-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", None),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh/t]: prices the SDDP state "
            "slack and sets the energy scale. Unset: the mean "
            "heating_value / heat_rate of the coal generator links.",
            None,
        ),
    ],
    "coal_route_array": [
        ("uid", _J_INT, True, "Unique coal-route identifier", 1),
        ("name", _J_STR, True, "Route name", "port_to_plant"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Optional tag ("conveyor", "rail", "truck", "ship")',
            None,
        ),
        ("coal_node_a", _J_ID, True, "Origin coal node (flow a → b)", "port"),
        ("coal_node_b", _J_ID, True, "Destination coal node", "plant"),
        ("fmin", _J_SCHED, False, "Minimum flow [t/h]", None),
        ("fmax", _J_SCHED, False, "Maximum flow [t/h]", 20),
        ("cost", _J_SCHED, False, "Freight cost [$/t]", None),
        (
            "efficiency",
            _J_SCHED,
            False,
            "Delivered / shipped [p.u.] (default 1)",
            None,
        ),
        ("capacity", _J_SCHED, False, "Installed route capacity [t/h]", None),
        ("expcap", _J_SCHED, False, "Capacity per expansion module [t/h/module]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Absolute maximum capacity after expansion [t/h]",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/t/h-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual capacity derating factor [p.u./year]",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Integer-constrain the expmod variable.",
            None,
        ),
    ],
    "coal_supply_array": [
        ("uid", _J_INT, True, "Unique coal-supply identifier", 1),
        ("name", _J_STR, True, "Supply name", "ships"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Tag, e.g. ship / rail / mine", None),
        ("coal_node", _J_ID, True, "FK into coal_node_array", "port"),
        ("fmin", _J_SCHED, False, "Minimum injection [t/h]", None),
        ("fmax", _J_SCHED, False, "Maximum injection [t/h]", 100),
        ("cost", _J_SCHED, False, "Coal cost [$/t]", 800),
        (
            "volume",
            _J_NUM,
            False,
            "Volume per stage [t]: Σ Δt·flow ≤ volume",
            None,
        ),
        (
            "arrivals",
            _J_ARR,
            False,
            "Scheduled ship cargoes {cargo, arrival [h], unloading_rate, "
            "berth?, price?, delay[{scenario, hours}], cancelled[]}",
            None,
        ),
    ],
    "coal_demand_array": [
        ("uid", _J_INT, True, "Unique coal-demand identifier", 1),
        ("name", _J_STR, True, "Demand name", "cement"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("coal_node", _J_ID, True, "FK into coal_node_array", "port"),
        ("load", _J_SCHED, False, "Non-power coal load [t/h]", 5),
        (
            "fail_cost",
            _J_SCHED,
            False,
            "Shedding cost [$/t]; unset = hard load",
            None,
        ),
    ],
    "coal_generator_link_array": [
        ("uid", _J_INT, True, "Unique coal-generator-link identifier", 1),
        ("name", _J_STR, True, "Link name", "u1_coal"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("generator", _J_ID, True, "FK into generator_array", "u1"),
        (
            "coal_node",
            _J_ID,
            False,
            "FK into coal_node_array (one node; exclusive with blend)",
            "plant",
        ),
        (
            "blend",
            _J_ARR,
            False,
            "Grade nodes burnt together: {coal_node, min_share?, max_share?}",
            None,
        ),
        (
            "heat_rate",
            _J_NUM,
            False,
            "Heat per MWh [GJ/MWh] on graded nodes ([t/MWh] on one "
            "ungraded node); unset = the generator's own fuel curve",
            9.5,
        ),
        ("max_sulfur", _J_NUM, False, "Blend sulfur limit [p.u.]", None),
        (
            "min_heating_value",
            _J_NUM,
            False,
            "Minimum blend heating value [GJ/t]",
            None,
        ),
        (
            "fuel",
            _J_ID,
            False,
            "FK into fuel_array: factors [t/t] for nodes without grade factors",
            None,
        ),
    ],
    "carrier_converter_array": [
        ("uid", _J_INT, True, "Unique converter identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "Converter name (e.g. electrolyser, fuel_cell, haber_bosch, "
            "nh3_cracker, power_block)",
            "pem_100mw",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional tag", None),
        (
            "from_carrier",
            _J_STR,
            True,
            'Source carrier — one of "electric", "water", "hydrogen", '
            '"thermal", "ammonia", "diesel", "coal", "firewood", "lpg", '
            '"kerosene", "commodity"',
            "electric",
        ),
        (
            "to_carrier",
            _J_STR,
            True,
            "Destination carrier (same values as from_carrier)",
            "hydrogen",
        ),
        (
            "from_node",
            _J_ID,
            False,
            "FK into the carrier-matching node array (Bus, ThermalNode, "
            "HydrogenNode, AmmoniaNode, or Junction)",
            None,
        ),
        ("to_node", _J_ID, False, "FK into the destination-carrier node array", None),
        (
            "efficiency",
            _J_SCHED,
            False,
            "Conversion efficiency η (output per input). PEM ≈ 0.7; fuel "
            "cell ≈ 0.5; Haber-Bosch ≈ 0.7; CSP power block ≈ 0.4 [p.u.]",
            0.7,
        ),
        ("ocost", _J_SCHED, False, "Operating cost per unit input [$/unit]", None),
        (
            "capacity",
            _J_SCHED,
            False,
            "Installed input capacity (per-block MW) [MW]",
            None,
        ),
        ("expcap", _J_SCHED, False, "Capacity per expansion module [MW/module]", None),
        (
            "expmod",
            _J_SCHED,
            False,
            "Maximum number of expansion modules [count]",
            None,
        ),
        ("capmax", _J_SCHED, False, "Absolute maximum capacity [MW]", None),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Annualised investment cost [$/MW-year]",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Annual derating factor [p.u./year]",
            None,
        ),
        ("integer_expmod", _J_BOOL, False, "Integer-constrain expmod (1=yes)", None),
        (
            "overnight_capcost",
            _J_SCHED,
            False,
            "Overnight investment cost [$/MW]; annuity = overnight x "
            "CRF(wacc, economic_life) when annual_capcost is unset",
            None,
        ),
        (
            "economic_life",
            _J_SCHED,
            False,
            "Economic life for the annuity [years]",
            None,
        ),
        (
            "wacc",
            _J_SCHED,
            False,
            "Private rate (WACC) for the annuity [p.u./year]; "
            "default: simulation.annual_discount_rate (public project)",
            None,
        ),
        (
            "fixed_om_cost",
            _J_SCHED,
            False,
            "Fixed O&M of the expansion capacity [$/MW-year], charged with the "
            "annuity on the capacity built",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — CO₂ cap-and-trade allowance pool (PR #495 / #496)
    # ------------------------------------------------------------------
    "allowance_pool_array": [
        ("uid", _J_INT, True, "Unique allowance-pool identifier", 1),
        (
            "name",
            _J_STR,
            True,
            'Pool name (e.g. "EU_ETS", "CA_CapTrade", "RGGI")',
            "EU_ETS",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "type",
            _J_STR,
            False,
            'Regulatory regime tag (e.g. "eu_ets", "california_capntrade")',
            None,
        ),
        ("emission", _J_ID, False, 'FK into emission_array (typically "co2")', "co2"),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Allowance-decay rate [p.u./year] (e.g. EU ETS MSR ≈ 0.12 above "
            "threshold; default unset = no decay)",
            None,
        ),
        (
            "emin",
            _J_SCHED,
            False,
            "Minimum banked allowances [tCO₂] (set < 0 to permit borrowing)",
            0,
        ),
        ("emax", _J_SCHED, False, "Maximum banked allowances [tCO₂]", None),
        ("ecost", _J_SCHED, False, "Holding cost [$/tCO₂]", None),
        ("eini", _J_NUM, False, "Initial banked allowances [tCO₂]", 0),
        ("efin", _J_NUM, False, "Minimum terminal banked allowances [tCO₂]", None),
        (
            "efin_cost",
            _J_NUM,
            False,
            "Per-unit penalty on efin shortfall [$/tCO₂]",
            None,
        ),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        ("soft_emin", _J_SCHED, False, "Soft minimum banked level [tCO₂]", None),
        ("soft_emin_cost", _J_SCHED, False, "Soft-emin penalty [$/tCO₂]", None),
        (
            "delivery",
            _J_SCHED,
            False,
            "Free-allocation per stage [tCO₂/stage] (grandfathering / benchmarking)",
            None,
        ),
        (
            "auction_price",
            _J_SCHED,
            False,
            "[Phase 4 hook] Secondary-market purchase price [$/tCO₂]",
            None,
        ),
        (
            "auction_cap",
            _J_SCHED,
            False,
            "[Phase 4 hook] Per-block purchase cap [tCO₂]",
            None,
        ),
        (
            "capacity",
            _J_SCHED,
            False,
            "Unsupported, an error when set: Installed pool size [tCO₂]",
            None,
        ),
        ("use_state_variable", _J_BOOL, False, "SDDP state (1=yes, 0=no)", 1),
        ("daily_cycle", _J_BOOL, False, "PLP-style daily-cycle scaling", None),
        (
            "expcap",
            _J_SCHED,
            False,
            "Unsupported, an error when set: Per-expansion-module capacity [tCO₂/module].",
            None,
        ),
        (
            "expmod",
            _J_SCHED,
            False,
            "Unsupported, an error when set: Maximum expansion modules [count].",
            None,
        ),
        (
            "capmax",
            _J_SCHED,
            False,
            "Unsupported, an error when set: Absolute maximum capacity [tCO₂].",
            None,
        ),
        (
            "annual_capcost",
            _J_SCHED,
            False,
            "Unsupported, an error when set: Annualised investment cost [$/tCO₂-year].",
            None,
        ),
        (
            "annual_derating",
            _J_SCHED,
            False,
            "Unsupported, an error when set: Annual derating factor [p.u./year].",
            None,
        ),
        (
            "integer_expmod",
            _J_BOOL,
            False,
            "Unsupported, an error when set: Integer-constrain expansion modules.",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — reserves
    # ------------------------------------------------------------------
    "reserve_zone_array": [
        ("uid", _J_INT, True, "Unique reserve zone identifier", 1),
        ("name", _J_STR, True, "Reserve zone name", "rz1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "urreq",
            _J_SCHED,
            False,
            "Up-spinning reserve requirement [MW]",
            None,
        ),
        (
            "drreq",
            _J_SCHED,
            False,
            "Down-spinning reserve requirement [MW]",
            None,
        ),
        (
            "urcost",
            _J_SCHED,
            False,
            "Up-reserve failure cost [$/MW] (overrides global reserve_fail_cost)",
            None,
        ),
        (
            "drcost",
            _J_SCHED,
            False,
            "Down-reserve failure cost [$/MW]",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        ("urmin", _J_SCHED, False, "Up-reserve Min-Provision floor [MW]", None),
        ("drmin", _J_SCHED, False, "Down-reserve Min-Provision floor [MW]", None),
        (
            "urreq_planes",
            "JSON array",
            False,
            "Dynamic up requirement R >= max_k plane_k (CEN CPF, minuta "
            "Anexo B): JSON array of {alpha [MW], demand_coef [MW/MW], "
            "inertia_coef [MW/MWs], contingency_coef [MW/MW], flow_coef "
            "[MW/MW]} objects; each coefficient is a scalar|array|filename "
            'schedule.  Example: [{"alpha":516,"demand_coef":-0.0366,'
            '"inertia_coef":-0.0123,"contingency_coef":1.25}]',
            None,
        ),
        (
            "drreq_planes",
            "JSON array",
            False,
            "Dynamic down requirement planes (same shape as urreq_planes)",
            None,
        ),
        (
            "load_term",
            _J_STR,
            False,
            "System-load term of the planes: 'exogenous' (default, a "
            "parameter on the RHS) or 'endogenous_generation' (PLEXOS-compat "
            "only: sum of generation as a variable; creates negative LMPs)",
            None,
        ),
        (
            "system_load",
            _J_SCHED,
            False,
            "Given system load D [MW] for the planes (overrides the demand sum)",
            None,
        ),
        (
            "demand_load_factor",
            _J_NUM,
            False,
            "D = factor x sum of demand lmax (default 1.05, conservative; "
            "CEN ratio 1.025-1.05) [p.u.]",
            None,
        ),
        (
            "demands",
            _J_ARR,
            False,
            "JSON array of demand uids or names summed into D (default: all except battery charge)",
            None,
        ),
        (
            "inertia_zone",
            _J_ID,
            False,
            "InertiaZone whose provisions give the plane inertia I [MWs]",
            None,
        ),
        (
            "inertia_term",
            _J_STR,
            False,
            "Plane inertia term I: 'commitment' (default: sum of I_c x u_c, "
            "I_c = provision_factor x min(provision_max, pmax); a relaxed "
            "Commitment can price negative, see reserve_coupling), "
            "'exogenous' (the system_inertia schedule, or the must-run "
            "units) or 'endogenous' (dispatch-based provisions, "
            "PLEXOS-compat)",
            None,
        ),
        (
            "system_inertia",
            _J_SCHED,
            False,
            "Given system inertia I [MWs] for inertia_term 'exogenous'",
            None,
        ),
        (
            "contingency_generators",
            _J_ARR,
            False,
            "JSON array of generator uids or names: C_up >= generation of each listed generator",
            None,
        ),
        (
            "contingency_demands",
            _J_ARR,
            False,
            "JSON array of demand uids or names: C_dn >= load of each listed demand",
            None,
        ),
        (
            "flow_lines",
            _J_ARR,
            False,
            "JSON array of line uids or names whose flow enters the requirement",
            None,
        ),
        (
            "urcontingencies",
            "JSON array",
            False,
            "Up contingency candidates (PLEXOS *_Comparison): JSON array of "
            "{name, generators, generator_coefs, demands, demand_coefs, lines, "
            "line_coefs, offset}; C >= sum coef*term + offset per candidate",
            None,
        ),
        (
            "drcontingencies",
            "JSON array",
            False,
            "Down contingency candidates (same shape as urcontingencies)",
            None,
        ),
        (
            "contingency_includes_reserve",
            _J_BOOL,
            False,
            "C >= a*(p + r): the lost unit's own provision into this zone "
            "counts in the contingency (default false = PLEXOS PCP)",
            None,
        ),
        (
            "requirement_sense",
            _J_STR,
            False,
            "Provision balance sense: 'ge' (default) or 'eq' (PLEXOS "
            "*MinProvision Sense 0)",
            None,
        ),
        (
            "ursurplus_cost",
            _J_SCHED,
            False,
            "Up surplus penalty of an 'eq' balance [$/MW]",
            None,
        ),
        (
            "drsurplus_cost",
            _J_SCHED,
            False,
            "Down surplus penalty of an 'eq' balance [$/MW]",
            None,
        ),
        (
            "reactive_req",
            _J_SCHED,
            False,
            "Reactive (injection) reserve requirement [MVAr]",
            None,
        ),
        (
            "reactive_absorb_req",
            _J_SCHED,
            False,
            "Reactive absorption reserve requirement [MVAr]",
            None,
        ),
        (
            "reactive_cost",
            _J_SCHED,
            False,
            "Reactive reserve shortage penalty [$/MVAr-h] (both directions)",
            None,
        ),
        (
            "reactive_kind",
            _J_STR,
            False,
            "'static' (default) or 'dynamic' (capacitor banks do not count)",
            None,
        ),
        (
            "fault_level_req",
            _J_SCHED,
            False,
            "Minimum fault level (short-circuit MVA) of the zone [MVA]",
            None,
        ),
        (
            "fault_level_cost",
            _J_SCHED,
            False,
            "Fault-level shortage penalty [$/MVA-h]",
            None,
        ),
        (
            "scr_min",
            _J_SCHED,
            False,
            "Minimum short-circuit ratio: adds scr_min * installed IBR "
            "capacity to the fault-level requirement [p.u.]",
            None,
        ),
        (
            "ibr_generators",
            _J_ARR,
            False,
            "Inverter-based generators of the zone (SCR term)",
            None,
        ),
        (
            "fault_level_base",
            _J_SCHED,
            False,
            "Fault level S0 from sources outside the provisions [MVA]",
            None,
        ),
        (
            "buses",
            _J_ARR,
            False,
            "Buses of the zone (AC-check calibration; default: provision buses)",
            None,
        ),
        (
            "pilot_bus",
            _J_ID,
            False,
            "Pilot bus of the zone (AC-check calibration)",
            None,
        ),
        (
            "auto_calibrate",
            _J_BOOL,
            False,
            "Let ac_check_calibrate raise the reactive requirement and set "
            "unset factors (default false)",
            None,
        ),
    ],
    "reserve_provision_array": [
        ("uid", _J_INT, True, "Unique reserve provision identifier", 1),
        ("name", _J_STR, True, "Provision name", "rp1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "generator",
            _J_ID,
            False,
            "Generator uid or name that provides the reserve "
            "(one of generator / battery / capacitor / demand)",
            "g1",
        ),
        (
            "capacitor",
            _J_ID,
            False,
            "Capacitor bank providing static reactive reserve (no generator)",
            None,
        ),
        (
            "battery",
            _J_ID,
            False,
            "Battery providing reactive / fault-level reserve through its "
            "discharge generator (grid-forming)",
            None,
        ),
        (
            "demand",
            _J_ID,
            False,
            "Dispatchable Demand uid or name providing active-power reserve "
            "(up bounded by served load, down by lmax headroom)",
            None,
        ),
        (
            "reserve_zones",
            _J_ARR,
            True,
            'JSON array of reserve zone uids or names (e.g. ["rz1", "rz2"])',
            '["rz1"]',
        ),
        ("urmax", _J_SCHED, False, "Maximum up-reserve contribution [MW]", None),
        ("drmax", _J_SCHED, False, "Maximum down-reserve contribution [MW]", None),
        (
            "urmin",
            _J_SCHED,
            False,
            "Minimum up-reserve contribution [MW] (hard floor).",
            None,
        ),
        (
            "drmin",
            _J_SCHED,
            False,
            "Minimum down-reserve contribution [MW] (hard floor).",
            None,
        ),
        (
            "output_min",
            _J_SCHED,
            False,
            "Lowest output of the generator at which it gives this reserve [MW] "
            "(unset = no limit)",
            None,
        ),
        (
            "output_max",
            _J_SCHED,
            False,
            "Highest output of the generator, with its up reserve, at which it "
            "gives this reserve [MW] (unset = no limit)",
            None,
        ),
        (
            "ur_capacity_factor",
            _J_SCHED,
            False,
            "Fraction of installed capacity available for up-reserve [p.u.]",
            None,
        ),
        (
            "dr_capacity_factor",
            _J_SCHED,
            False,
            "Fraction of installed capacity available for down-reserve [p.u.]",
            None,
        ),
        (
            "ur_provision_factor",
            _J_SCHED,
            False,
            "Fraction of urmax actually provided as reserve [p.u.]; "
            "default 1 when urmax is set, else the up direction is unwired",
            None,
        ),
        (
            "dr_provision_factor",
            _J_SCHED,
            False,
            "Fraction of drmax actually provided as reserve [p.u.]; "
            "default 1 when drmax is set, else the down direction is unwired",
            None,
        ),
        ("urcost", _J_SCHED, False, "Up-reserve provision cost [$/MW]", None),
        ("drcost", _J_SCHED, False, "Down-reserve provision cost [$/MW]", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "ur_zone_factors",
            "JSON array",
            False,
            "Per-zone up effectiveness factors, parallel to reserve_zones "
            "(one up column, factor per requirement; default 1.0)",
            None,
        ),
        (
            "dr_zone_factors",
            "JSON array",
            False,
            "Per-zone down effectiveness factors, parallel to reserve_zones",
            None,
        ),
        (
            "shared_headroom",
            _J_BOOL,
            False,
            "Share one headroom row p + sum(r) <= Pmax with the generator's "
            "other shared provisions (CPF + CSF + CTF)",
            None,
        ),
        (
            "offline",
            _J_BOOL,
            False,
            "Offline (cold) up reserve: no headroom, r <= urmax*(1-u)",
            None,
        ),
        ("symmetric", _J_BOOL, False, "Symmetric provision: r_up = r_dn", None),
        (
            "allow_negative_cost",
            _J_BOOL,
            False,
            "Opt-in: accept a negative urcost/drcost (CEN activation "
            "credit); needs urmax/drmax on each priced side",
            None,
        ),
        (
            "urmax_response",
            _J_SCHED,
            False,
            "Native BESS: cap on the discharge-side up reserve [MW]",
            None,
        ),
        (
            "urmax_charge_response",
            _J_SCHED,
            False,
            "Native BESS: cap on the charge-side up reserve [MW]",
            None,
        ),
        (
            "drmax_response",
            _J_SCHED,
            False,
            "Native BESS: cap on the discharge-side down reserve [MW]",
            None,
        ),
        (
            "drmax_charge_response",
            _J_SCHED,
            False,
            "Native BESS: cap on the charge-side down reserve [MW]",
            None,
        ),
        (
            "ur_energy_usage",
            _J_SCHED,
            False,
            "Native BESS: up deployment energy of this provision charged to "
            "the SoC [MWh/MW/h]; overrides Battery.reserve_energy_usage_up",
            None,
        ),
        (
            "dr_energy_usage",
            _J_SCHED,
            False,
            "Native BESS: down deployment energy of this provision charged to "
            "the SoC [MWh/MW/h]; overrides Battery.reserve_energy_usage_down",
            None,
        ),
        (
            "ur_partload_cost",
            _J_SCHED,
            False,
            "SSCC: part-load efficiency penalty of holding up reserve "
            "[$/MW·h], added to the provision cost (default off)",
            None,
        ),
        (
            "dr_partload_cost",
            _J_SCHED,
            False,
            "SSCC: part-load penalty of holding down reserve [$/MW·h]",
            None,
        ),
        (
            "ur_activation_factor",
            _J_SCHED,
            False,
            "SSCC: activation factor γ in [0, 1] — MWh deployed per MW·h of "
            "up reserve held (default 0) [MWh/MWh]",
            None,
        ),
        (
            "dr_activation_factor",
            _J_SCHED,
            False,
            "SSCC: activation factor γ in [0, 1] of down reserve [MWh/MWh]",
            None,
        ),
        (
            "ur_activation_cost",
            _J_SCHED,
            False,
            "SSCC: cost of the deployed up energy [$/MWh] (default: generator "
            "SRMC); adds γ·cost to the provision cost",
            None,
        ),
        (
            "dr_activation_cost",
            _J_SCHED,
            False,
            "SSCC: cost of the deployed down energy [$/MWh] (default 0)",
            None,
        ),
        (
            "ur_degradation_cost",
            _J_SCHED,
            False,
            "SSCC: degradation cost of deployed up throughput [$/MWh] (BESS); "
            "adds γ·cost to the provision cost",
            None,
        ),
        (
            "dr_degradation_cost",
            _J_SCHED,
            False,
            "SSCC: degradation cost of deployed down throughput [$/MWh]",
            None,
        ),
        (
            "reactive_max",
            _J_SCHED,
            False,
            "Reactive injection capability [MVAr] (default Generator.qmax, "
            "smax, capacity; capacitor: size at vmin^2)",
            None,
        ),
        (
            "reactive_absorb_max",
            _J_SCHED,
            False,
            "Reactive absorption capability [MVAr] (default |Generator.qmin|)",
            None,
        ),
        (
            "reactive_factor",
            _J_SCHED,
            False,
            "Effectiveness w in the reactive rows (default 1; 0 disables) [p.u.]",
            None,
        ),
        (
            "reactive_cost",
            _J_SCHED,
            False,
            "Reactive provision cost [$/MVAr-h]",
            None,
        ),
        (
            "fault_level_max",
            _J_SCHED,
            False,
            "Online short-circuit MVA [MVA] (default Generator.smax, capacity)",
            None,
        ),
        (
            "fault_level_factor",
            _J_SCHED,
            False,
            "Fault-level contribution per MVA online (default 1/xdpp; "
            "battery 1.5; 0 disables) [p.u.]",
            None,
        ),
        (
            "xdpp",
            _J_NUM,
            False,
            "Subtransient reactance x''d [p.u. machine base] (default 0.2)",
            None,
        ),
        (
            "fault_level_cost",
            _J_SCHED,
            False,
            "Fault-level provision cost [$/MVA-h]",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — inertia (system-inertia requirements + provision links)
    # ------------------------------------------------------------------
    "inertia_zone_array": [
        ("uid", _J_INT, True, "Unique inertia-zone identifier", 1),
        ("name", _J_STR, True, "InertiaZone name", "iz1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "requirement",
            _J_SCHED,
            False,
            "Minimum inertia requirement [MWs] per-(stage, block).",
            None,
        ),
        (
            "cost",
            _J_SCHED,
            False,
            "Inertia shortage penalty [$/MWs] per-(stage, block).",
            None,
        ),
        (
            "requirement_credits",
            "JSON array",
            False,
            "Commitment-dependent relief: JSON array of {name, generators, "
            "units, credit [MWs], integer}; requirement drops by credit*y "
            "with units*y <= sum u (y binary when integer, else continuous "
            "as PLEXOS)",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — distribution reliability (EENS / SAIDI / SAIFI)
    # ------------------------------------------------------------------
    "reliability_zone_array": [
        ("uid", _J_INT, True, "Unique reliability-zone identifier", 1),
        ("name", _J_STR, True, "ReliabilityZone name", "rz1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "eens_cost",
            _J_SCHED,
            False,
            "Value of the energy not supplied [$/MWh] per stage; "
            "yearly cost eens_cost * EENS [MWh/yr]",
            None,
        ),
        (
            "saidi_benchmark",
            _J_SCHED,
            False,
            "Linear scheme: regulator benchmark of SAIDI [h/(cust*yr)] per stage",
            None,
        ),
        (
            "saidi_incentive_rate",
            _J_SCHED,
            False,
            "Linear scheme: incentive rate [$/yr per h/(cust*yr)]; "
            "yearly cost rate * (SAIDI - benchmark)",
            None,
        ),
        (
            "saidi_reward_rate",
            _J_SCHED,
            False,
            "Five-zone scheme: reward rate IRR [$/yr per h/(cust*yr)]",
            None,
        ),
        (
            "saidi_penalty_rate",
            _J_SCHED,
            False,
            "Five-zone scheme: penalty rate IPR [$/yr per h/(cust*yr)]",
            None,
        ),
        (
            "saidi_reward_cap_point",
            _J_SCHED,
            False,
            "Five-zone scheme: reward cap point RCP [h/(cust*yr)]",
            None,
        ),
        (
            "saidi_reward_point",
            _J_SCHED,
            False,
            "Five-zone scheme: reward point RP [h/(cust*yr)]",
            None,
        ),
        (
            "saidi_penalty_point",
            _J_SCHED,
            False,
            "Five-zone scheme: penalty point PP [h/(cust*yr)]",
            None,
        ),
        (
            "saidi_penalty_cap_point",
            _J_SCHED,
            False,
            "Five-zone scheme: penalty cap point PCP [h/(cust*yr)]",
            None,
        ),
        (
            "saifi_benchmark",
            _J_SCHED,
            False,
            "Linear scheme: regulator benchmark of SAIFI [int./(cust*yr)] per stage",
            None,
        ),
        (
            "saifi_incentive_rate",
            _J_SCHED,
            False,
            "Linear scheme: incentive rate [$/yr per int./(cust*yr)]; "
            "yearly cost rate * (SAIFI - benchmark)",
            None,
        ),
        (
            "saifi_reward_rate",
            _J_SCHED,
            False,
            "Five-zone scheme: reward rate IRR [$/yr per int./(cust*yr)]",
            None,
        ),
        (
            "saifi_penalty_rate",
            _J_SCHED,
            False,
            "Five-zone scheme: penalty rate IPR [$/yr per int./(cust*yr)]",
            None,
        ),
        (
            "saifi_reward_cap_point",
            _J_SCHED,
            False,
            "Five-zone scheme: reward cap point RCP [int./(cust*yr)]",
            None,
        ),
        (
            "saifi_reward_point",
            _J_SCHED,
            False,
            "Five-zone scheme: reward point RP [int./(cust*yr)]",
            None,
        ),
        (
            "saifi_penalty_point",
            _J_SCHED,
            False,
            "Five-zone scheme: penalty point PP [int./(cust*yr)]",
            None,
        ),
        (
            "saifi_penalty_cap_point",
            _J_SCHED,
            False,
            "Five-zone scheme: penalty cap point PCP [int./(cust*yr)]",
            None,
        ),
    ],
    # TODO(unit-audit): reconcile InertiaProvision.cost vs InertiaZone.cost ($/MW vs $/MWs)
    "inertia_provision_array": [
        ("uid", _J_INT, True, "Unique inertia-provision identifier", 1),
        ("name", _J_STR, True, "InertiaProvision name", "ip1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "generator",
            _J_ID,
            True,
            "FK to the providing generator (uid or name).",
            "g1",
        ),
        (
            "inertia_zones",
            _J_ARR,
            False,
            "JSON array of inertia zone uids or names",
            None,
        ),
        (
            "inertia_constant",
            _J_NUM,
            False,
            "Machine inertia constant H [s].",
            None,
        ),
        (
            "rated_power",
            _J_NUM,
            False,
            "Rated apparent power S [MVA].",
            None,
        ),
        (
            "provision_max",
            _J_SCHED,
            False,
            "Max inertia provision [MW] per-(stage, block).",
            None,
        ),
        (
            "provision_factor",
            _J_SCHED,
            False,
            "Effectiveness factor FE [MWs/MW] per-(stage, block).",
            None,
        ),
        (
            "cost",
            _J_SCHED,
            False,
            "Provision cost [$/MW] per-(stage, block). "
            "(see TODO above — unit may be $/MWs after audit.)",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — emissions (pollutant registry + zones + sources)
    # ------------------------------------------------------------------
    "emission_array": [
        # Pollutant registry: minimal (uid/name/active). Required when any
        # emission_zone is defined.
        ("uid", _J_INT, True, "Unique pollutant identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "Pollutant name (e.g. 'co2', 'ch4', 'n2o', 'sf6').",
            "co2",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
    ],
    "emission_zone_array": [
        ("uid", _J_INT, True, "Unique emission-zone identifier", 1),
        ("name", _J_STR, True, "EmissionZone name", "global_co2"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "emission",
            _J_ID,
            False,
            "Legacy single-pollutant shortcut: Emission uid or name, "
            "auto-promoted to a 1-element `emissions=[{emission, weight=1}]`.",
            None,
        ),
        (
            "emissions",
            "JSON array",
            False,
            "List of pollutants covered by this zone, each with a GWP weight. "
            "JSON array of {emission, weight [p.u.]}. Example: "
            '[{"emission":"co2","weight":1.0},{"emission":"ch4","weight":27.9}].',
            None,
        ),
        (
            "cap",
            _J_SCHED,
            False,
            "Per-stage cap on total emissions [CO2-eq t / stage] across "
            "all sources in this zone. Hard by default; soft if cap_cost set.",
            None,
        ),
        (
            "cap_cost",
            _J_SCHED,
            False,
            "Slack penalty above cap [$/t] (converts cap from hard to soft).",
            None,
        ),
        (
            "price",
            _J_SCHED,
            False,
            "Per-ton tax / permit price [$/t], stage-schedulable.",
            None,
        ),
        (
            "allowance_pool",
            _J_ID,
            False,
            "FK to an AllowancePool that banks this zone's allowances "
            "(cap-and-trade w/ banking). When set, production is drawn "
            "from the pool's bank and the standalone `cap` row is skipped.",
            None,
        ),
        (
            "buses",
            "JSON array",
            False,
            "Bus scope (uids or names) of the fuel-derived sources: only "
            "generators on these buses get a source in this zone (empty = all).",
            None,
        ),
        (
            "cap_window",
            _J_ID,
            False,
            "Window of a multi-stage cap: annual, monthly, horizon or a stage "
            "count N. cap then bounds the cumulative emissions of each window "
            "[CO2-eq t / window] (SDDP state variable; exclusive with "
            "allowance_pool).",
            "annual",
        ),
    ],
    # NOTE: `emission_capture` does not have a top-level array — instances
    # live inline only on `Generator.emission_captures[]`.
    "emission_source_array": [
        ("uid", _J_INT, False, "Unique emission-source identifier", 1),
        ("name", _J_STR, False, "EmissionSource name", "ngcc_co2"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "generator",
            _J_ID,
            False,
            "FK to the contributing generator. Required for the canonical "
            "top-level form; omitted (and auto-filled) in the inline "
            "Generator.emissions[] shorthand.",
            None,
        ),
        (
            "zone",
            _J_ID,
            True,
            "FK to the EmissionZone the source contributes to.",
            "global_co2",
        ),
        (
            "emission",
            _J_ID,
            True,
            "FK to the Emission pollutant kind.",
            "co2",
        ),
        (
            "rate",
            _J_SCHED,
            False,
            "Combustion / tank-to-stack (TTW) emission rate [t/MWh], "
            "stage-schedulable.",
            None,
        ),
        (
            "upstream_rate",
            _J_SCHED,
            False,
            "Upstream / well-to-tank (WTT) emission rate [t/MWh], stage-schedulable.",
            None,
        ),
        (
            "fuel_rate",
            _J_SCHED,
            False,
            "Combustion emission factor on a fuel basis [t per fuel-unit], "
            "applied to the generator's fuel burn (per-block or piecewise "
            "heat rate).  Additive with `rate`.",
            None,
        ),
        (
            "upstream_fuel_rate",
            _J_SCHED,
            False,
            "Upstream (WTT) emission factor on a fuel basis [t per fuel-unit].",
            None,
        ),
        (
            "diesel_generator_link",
            _J_ID,
            False,
            "FK into diesel_generator_link_array: legs = the link's diesel "
            "draw at its fuel's factors (synthesized).",
            None,
        ),
        (
            "fuel_oil_generator_link",
            _J_ID,
            False,
            "FK into fuel_oil_generator_link_array: legs = the link's "
            "fuel-oil draw at its fuel's factors (synthesized).",
            None,
        ),
        (
            "coal_generator_link",
            _J_ID,
            False,
            "FK into coal_generator_link_array: legs = tonnes per grade at "
            "the grade factors (synthesized).",
            None,
        ),
        (
            "firewood_generator_link",
            _J_ID,
            False,
            "FK into firewood_generator_link_array: legs = the link's firewood "
            "draw at its fuel's factors (synthesized).",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — hydro
    # ------------------------------------------------------------------
    "junction_array": [
        ("uid", _J_INT, True, "Unique junction identifier", 1),
        ("name", _J_STR, True, "Junction name (hydraulic node)", "j1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "drain",
            _J_BOOL,
            False,
            "If true, excess water drains freely (spills without cost)",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        ("drain_capacity", _J_NUM, False, "Upper bound [m³/s]", None),
        (
            "drain_cost",
            _J_NUM,
            False,
            "Per-(m³/s)·h cost on the drain column [$/(m³/s)/h]",
            None,
        ),
    ],
    "waterway_array": [
        ("uid", _J_INT, True, "Unique waterway identifier", 1),
        ("name", _J_STR, True, "Waterway name (channel between junctions)", "ww1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "junction_a",
            _J_ID,
            True,
            "Upstream junction uid or name",
            "j1",
        ),
        (
            "junction_b",
            _J_ID,
            False,
            "Downstream junction uid or name.  OPTIONAL: when unset the "
            "waterway is an outflow that debits ``junction_a`` and drains "
            "its flow out of the system (no downstream credit, no synthetic "
            "ocean/sink junction needed).  Mirrors ``Turbine.junction_b`` "
            "built-in waterway drain mode.",
            "j2",
        ),
        ("capacity", _J_SCHED, False, "Maximum flow capacity [m³/s]", None),
        (
            "lossfactor",
            _J_SCHED,
            False,
            "Water loss factor [p.u.] (fraction of flow lost in transit)",
            None,
        ),
        (
            "fmin",
            _J_SCHED,
            False,
            "Minimum flow rate [m³/s] (environmental constraint)",
            None,
        ),
        ("fmax", _J_SCHED, False, "Maximum flow rate [m³/s]", None),
        (
            "fcost",
            _J_SCHED,
            False,
            "Per-unit flow cost [$/m³/s/h] charged on the waterway flow column.",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        ("fmin_fcost", _J_SCHED, False, "Optional penalty cost [$/(m³/s)/h]", None),
        (
            "travel_time",
            _J_NUM,
            False,
            "Water travel time junction_a → junction_b [h] (unset/0 = instantaneous)",
            None,
        ),
        (
            "travel_mode",
            _J_STR,
            False,
            "Routing model: none, lag (pure delay) or buffer (linear reservoirs); "
            "unset = lag when travel_time > 0",
            None,
        ),
        (
            "travel_buffers",
            _J_INT,
            False,
            "Number of linear-reservoir buffers of travel_mode = buffer (1..8, default 1)",
            None,
        ),
        (
            "initial_transit_flow",
            _J_NUM,
            False,
            "Steady flow released before the horizon start [m³/s] "
            "(water in transit at t = 0; unset = empty channel)",
            None,
        ),
        (
            "fmin_rule",
            "JSON object",
            False,
            "Hydrology-dependent minimum flow: bound_rule with axis='inflow' "
            "mapping the same-stage inflow of 'flows' to fmin (replaces fmin; "
            "combine='max' raises it instead; segment 'months' limit it to "
            "some calendar months).",
            None,
        ),
        (
            "flow_ramp",
            "JSON object",
            False,
            "Hydropeaking limits of the flow (chronological stages only; "
            "model_options.use_flow_ramp): ramp_up / ramp_down (m³/s per h) "
            "between consecutive blocks, daily_band (m³/s) max−min per 24 h "
            "day, initial_flow (m³/s) before the horizon, soft / penalty "
            "($ per m³/s·h; soft without penalty: VOLL × energy_factor), "
            "energy_factor (MW per m³/s).",
            None,
        ),
    ],
    "flow_array": [
        ("uid", _J_INT, True, "Unique flow identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "Flow name (exogenous inflow or outflow at a junction)",
            "f1",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "direction",
            _J_INT,
            False,
            "Flow direction: 1 = inflow (positive), -1 = outflow (negative)",
            1,
        ),
        (
            "junction",
            _J_ID,
            True,
            "Junction uid or name where this flow is applied",
            "j1",
        ),
        (
            "discharge",
            _J_SCHED,
            True,
            "Flow discharge [m³/s]: scalar, array, or filename",
            10.0,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "fcost",
            _J_SCHED,
            False,
            "Optional per-(stage, block) flow cost [$/(m³/s)/h]",
            None,
        ),
        (
            "inflow_model",
            "JSON object",
            False,
            "Opt-in AR(1) inflow model (see InflowModel).",
            None,
        ),
        (
            "independent_hydrology",
            _J_BOOL,
            False,
            "Independent (rain-fed) hydrology, PLP Hid_Indep = T: the SDDP "
            "backward apertures re-draw this inflow also in stages flagged "
            "dependent_hydrology. No effect in other stages.",
            None,
        ),
    ],
    "reservoir_array": [
        ("uid", _J_INT, True, "Unique reservoir identifier", 1),
        ("name", _J_STR, True, "Reservoir name", "res1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "junction",
            _J_ID,
            True,
            "Hydraulic junction uid or name associated with this reservoir",
            "j1",
        ),
        (
            "spill_junction",
            _J_ID,
            False,
            "Optional downstream junction uid or name for spill routing. "
            "When set, spilled water flows downstream instead of vanishing "
            "(mirrors PLP SerVer chaining).",
            None,
        ),
        (
            "spillway_capacity",
            _J_NUM,
            False,
            "Maximum spillway flow capacity [m³/s]",
            None,
        ),
        (
            "spillway_cost",
            _J_NUM,
            False,
            "Penalty cost per unit of spillway flow [$/(m³/s)/h] "
            "— LP pays spillway_cost · q · duration per block "
            "(same convention as Waterway.fcost)",
            None,
        ),
        (
            "spill_mode",
            _J_STR,
            False,
            "Use of the spill (drain) column: free (any storage level, up to "
            "spillway_capacity), overflow (uncontrolled overflow spillway: "
            "storage capped at spill_crest, spill bounded by the LP hull of "
            "'no spill below the crest', no cost) or overflow_mip (exact, one "
            "binary per block).  Unset: model_options.reservoir_spill_mode "
            "(default free).",
            None,
        ),
        (
            "spill_profile",
            _J_STR,
            False,
            "Spill over the blocks of a stage: auto (one flow on a "
            "non-chronological stage; free by block on a chronological one, with "
            "daily_cycle or cycle_window, in a regulation pond, and when the usable "
            "volume cannot absorb the inflow changes between blocks), "
            "uniform or free.  Covers the reservoir's "
            "drain, the drain of its junction and its _ver arcs; "
            "the overflow spill modes keep the drain per block.  Unset: "
            "model_options.reservoir_spill_profile (default auto).",
            None,
        ),
        (
            "spill_crest",
            _J_NUM,
            False,
            "Storage level where the overflow spillway starts [hm³] "
            "(overflow modes only; default emax; PLP VolReb).",
            None,
        ),
        (
            "spill_om_cost",
            _J_NUM,
            False,
            "Spill O&M cost of the reservoir's own spill [$/hm³] (gates, "
            "tunnel); added to its drain, junction drain and _ver arcs. "
            "Unset: model_options.spill_om_cost (1), capped at "
            "0.01 $/MWh of energy equivalent; 0 disables",
            None,
        ),
        ("capacity", _J_SCHED, False, "Reservoir storage capacity [hm³]", None),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Annual evaporation/seepage loss factor [p.u./year]",
            None,
        ),
        ("emin", _J_SCHED, False, "Minimum reservoir volume [hm³]", None),
        ("emax", _J_SCHED, False, "Maximum reservoir volume [hm³]", None),
        (
            "ecost",
            _J_SCHED,
            False,
            "Terminal energy value (water value) [$/hm³]",
            None,
        ),
        ("eini", _J_NUM, False, "Initial reservoir volume [hm³]", None),
        ("efin", _J_NUM, False, "Required final reservoir volume [hm³]", None),
        (
            "efin_cost",
            _J_NUM,
            False,
            "Penalty cost per unit of efin shortfall [$/hm³]. "
            "When set (and > 0) the hard vol_end >= efin row becomes soft.",
            None,
        ),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        (
            "soft_emin",
            _J_SCHED,
            False,
            "Soft minimum volume [hm³] — allows volume to drop below at a penalty cost",
            None,
        ),
        (
            "soft_emin_cost",
            _J_SCHED,
            False,
            "Penalty cost [$/hm³] for volume below soft_emin",
            None,
        ),
        (
            "emin_ramp",
            _J_STR,
            False,
            "emin ramp: none (default) or from_eini — with strict_storage_emin "
            "the hard floor is min(emin, deliverable level from eini)",
            None,
        ),
        (
            "emin_ramp_mode",
            _J_STR,
            False,
            "Ramp growth: rate (eini + emin_ramp_rate·hours) or inflow "
            "(scenario-minimum junction inflow − fmin − seepage)",
            None,
        ),
        (
            "emin_ramp_rate",
            _J_NUM,
            False,
            "Ramp rate of mode rate [hm³/h], > 0",
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh/hm³]: converts demand_fail_cost "
            "($/MWh) into the SDDP state-slack price [$/hm³] and sets the "
            "volume scale. Unset: sum of the plant production factors down the "
            "hydro chain (max branch at bifurcations).",
            None,
        ),
        (
            "mean_production_factor",
            _J_NUM,
            False,
            "Deprecated alias of energy_equivalent_factor [MWh/hm³]",
            None,
        ),
        (
            "fmin",
            _J_NUM,
            False,
            "Minimum turbine discharge [m³/s]",
            None,
        ),
        (
            "fmax",
            _J_NUM,
            False,
            "Maximum turbine discharge [m³/s]",
            None,
        ),
        (
            "flow_conversion_rate",
            _J_NUM,
            False,
            "Conversion factor from flow [m³/s] to volume [hm³/block]",
            None,
        ),
        (
            "use_state_variable",
            _J_BOOL,
            False,
            "Link reservoir volume across planning stages/phases (true/false)",
            None,
        ),
        (
            "daily_cycle",
            _J_BOOL,
            False,
            "Reset reservoir to eini at the start of each day",
            None,
        ),
        (
            "cycle_close",
            _J_STR_OR_ARR,
            False,
            "Per-stage close without a state variable: equal (default), le "
            "or none; one name or one per active stage",
            None,
        ),
        (
            "periodic_bounds",
            _J_STR_OR_ARR,
            False,
            "Cycles of a periodic stage that hold the volume limits: "
            "first_last, last or none; one name or one per active stage",
            None,
        ),
        (
            "storage_integration",
            _J_STR,
            False,
            "Point-stage storage integration (default lg4_pos)",
            None,
        ),
        (
            "seepage",
            "JSON array",
            False,
            "Inline list of ReservoirSeepage rows scoped to this reservoir "
            "(folded into the top-level `reservoir_seepage_array` at parse time).",
            None,
        ),
        (
            "discharge_limit",
            "JSON array",
            False,
            "Inline list of ReservoirDischargeLimit rows scoped to this "
            "reservoir (folded into the top-level "
            "`reservoir_discharge_limit_array` at parse time).",
            None,
        ),
        (
            "production_factor",
            "JSON array",
            False,
            "Inline list of ReservoirProductionFactor rows scoped to this "
            "reservoir (folded into the top-level "
            "`reservoir_production_factor_array` at parse time).",
            None,
        ),
        (
            "water_value_hint",
            _J_NUM,
            False,
            "Expected |water value| [$/hm³] used to condition the energy-"
            "balance row when `lp_matrix_options.water_dual_target > 0` "
            "(experimental; unset = state-violation cost).",
            None,
        ),
        (
            "dual_scale",
            _J_NUM,
            False,
            "Explicit post-equilibration factor c of the energy-balance row "
            "(LP dual = y / c; physical duals unchanged; experimental, "
            "unset/1 = off) [p.u.].",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "spill_travel_time",
            _J_NUM,
            False,
            "Water travel time of the spill to spill_junction [h] "
            "(unset/0 = instantaneous)",
            None,
        ),
        (
            "spill_travel_mode",
            _J_STR,
            False,
            "Routing model: none, lag (pure delay) or buffer (linear reservoirs); "
            "unset = lag when spill_travel_time > 0",
            None,
        ),
        (
            "spill_travel_buffers",
            _J_INT,
            False,
            "Number of linear-reservoir buffers of spill_travel_mode = buffer "
            "(1..8, default 1)",
            None,
        ),
        (
            "spill_initial_transit_flow",
            _J_NUM,
            False,
            "Steady flow released before the horizon start [m³/s] "
            "(water in transit at t = 0; unset = empty channel)",
            None,
        ),
        (
            "cycle_window",
            _J_NUM,
            False,
            "Cyclic window [h] inside a closing stage: the level returns to the "
            "stage start level at every window boundary (e.g. 24 = daily)",
            None,
        ),
        (
            "no_spill_reason",
            _J_STR,
            False,
            "Reason why the reservoir has NO spill route on purpose (e.g. a "
            "natural lake that cannot fill); metadata only, no LP effect. "
            "hydro-check reports it as info instead of a missing spill route",
            None,
        ),
    ],
    "reservoir_seepage_array": [
        ("uid", _J_INT, True, "Unique seepage identifier", 1),
        ("name", _J_STR, True, "ReservoirSeepage name", "filt1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "waterway",
            _J_ID,
            True,
            "Waterway uid or name that loses water via seepage",
            "ww1",
        ),
        (
            "reservoir",
            _J_ID,
            True,
            "Reservoir uid or name that receives the filtered water",
            "res1",
        ),
        (
            "slope",
            _J_SCHED,
            False,
            "Seepage slope [m³/s per hm³] — scalar, per-stage array, or filename. "
            "Used when segments is empty or as the initial value before the "
            "first volume-dependent update.",
            None,
        ),
        (
            "constant",
            _J_SCHED,
            False,
            "Constant seepage rate [m³/s] — scalar, per-stage array, or filename. "
            "Used when segments is empty or as the initial value before the "
            "first volume-dependent update.",
            None,
        ),
        (
            "segments",
            "JSON array",
            False,
            "Piecewise-linear seepage curve (plpfilemb.dat model): JSON array "
            "of {volume [hm³], slope [m³/s per hm³], constant [m³/s]} objects. "
            "When present, the active segment is selected at each phase based on "
            "the current reservoir volume and the LP constraint coefficients "
            "(slope on eini/efin and the RHS) are updated directly in the LP. "
            'Example: [{"volume":0,"slope":0.00016,"constant":2.19},'
            '{"volume":500000,"slope":0.0001,"constant":4.8}]',
            None,
        ),
    ],
    "reservoir_discharge_limit_array": [
        ("uid", _J_INT, True, "Unique discharge-limit identifier", 1),
        ("name", _J_STR, True, "ReservoirDischargeLimit name", "ddl1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "waterway",
            _J_ID,
            False,
            "Waterway uid or name whose discharge is limited.  Exactly one "
            "of ``waterway`` / ``turbine`` must be set: ``waterway`` is the "
            "legacy reference for the classic Reservoir → Waterway → drain "
            "topology; ``turbine`` is the new reference for built-in "
            "waterway turbines (``Turbine.junction_a/b``) that own their "
            "own flow column instead of going through a Waterway.",
            "ww1",
        ),
        (
            "turbine",
            _J_ID,
            False,
            "Turbine uid or name whose built-in waterway flow is limited.  "
            "Alternative to ``waterway`` — exactly one of the two must be "
            "set.  Use this when the cascade plant carries its flow via the "
            "Turbine itself (``junction_a/junction_b``) rather than through "
            "a separate Waterway element.",
            None,
        ),
        (
            "reservoir",
            _J_ID,
            True,
            "Reservoir uid or name providing the volume reference",
            "res1",
        ),
        (
            "applies_to",
            _J_STR,
            False,
            "What the cap limits: turbine (default; the per-block flow of "
            "waterway / turbine), net_drawdown (net storage drawdown [m³/s] = "
            "turbine + spill net of inflows, PLP genpdralco qe) or net_rise "
            "(the opposite: how fast the reservoir fills [m³/s]); the last two "
            "need no waterway / turbine reference.",
            None,
        ),
        (
            "period",
            _J_STR,
            False,
            "Over which time the cap holds: stage (default; the rows of "
            "applies_to as they are; the stage mean for net_drawdown and "
            "net_rise), day (the mean flow of each day; the stage mean on a "
            "stage of load blocks) or block (the flow of each block, e.g. a "
            "limit in hm³/h; 1 hm³/h = 277.78 m³/s).",
            None,
        ),
        (
            "segments",
            "JSON array",
            False,
            "Piecewise-linear discharge-limit curve: JSON array of "
            "{volume [hm³], slope [m³/s per hm³], intercept [m³/s]} objects. "
            "The active segment is selected based on reservoir volume. "
            'Example: [{"volume":0,"slope":6.9868e-5,"intercept":15.787},'
            '{"volume":757000,"slope":1.3985e-4,"intercept":57.454}]',
            None,
        ),
    ],
    "turbine_array": [
        ("uid", _J_INT, True, "Unique turbine identifier", 1),
        ("name", _J_STR, True, "Turbine name", "turb1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "waterway",
            _J_ID,
            False,
            "Waterway uid or name associated with this turbine (optional if flow set)",
            "ww1",
        ),
        (
            "flow",
            _J_ID,
            False,
            "Flow uid or name (alternative to waterway for pasada/run-of-river mode)",
            None,
        ),
        (
            "junction_a",
            _J_ID,
            False,
            "Upstream/intake junction uid or name.  Setting this enables "
            "the built-in waterway mode: the turbine owns its own flow "
            "column, debits ``junction_a``, credits ``junction_b`` (when "
            "set), and converts the carried flow to power — replacing the "
            "separate penstock Waterway.  Mode priority: flow > junctions "
            "> waterway.",
            None,
        ),
        (
            "junction_b",
            _J_ID,
            False,
            "Downstream junction uid or name.  Optional companion to "
            "``junction_a`` in built-in waterway mode.  When unset, the "
            "turbined flow drains out of the system (run-to-sea plants — "
            "no synthetic ocean junction needed).",
            None,
        ),
        (
            "generator",
            _J_ID,
            True,
            "Generator uid or name that represents this turbine's output",
            "g_hydro",
        ),
        (
            "drain",
            _J_BOOL,
            False,
            "If true, excess water bypasses the turbine (spills)",
            None,
        ),
        (
            "production_factor",
            _J_SCHED,
            False,
            "Water-to-power production factor [MW/(m³/s)]",
            1.0,
        ),
        (
            "efficiency",
            _J_SCHED,
            False,
            "Turbine efficiency [p.u.] (default 1.0). Effective conversion "
            "rate = efficiency × production_factor.",
            None,
        ),
        (
            "capacity",
            _J_SCHED,
            False,
            "Maximum turbine flow [m³/s]",
            None,
        ),
        (
            "main_reservoir",
            _J_ID,
            False,
            "Reservoir uid or name that is the primary head source",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "travel_time",
            _J_NUM,
            False,
            "Water travel time of the turbined water to junction_b (built-in mode) [h] "
            "(unset/0 = instantaneous)",
            None,
        ),
        (
            "travel_mode",
            _J_STR,
            False,
            "Routing model: none, lag (pure delay) or buffer (linear reservoirs); "
            "unset = lag when travel_time > 0",
            None,
        ),
        (
            "travel_buffers",
            _J_INT,
            False,
            "Number of linear-reservoir buffers of travel_mode = buffer "
            "(1..8, default 1)",
            None,
        ),
        (
            "initial_transit_flow",
            _J_NUM,
            False,
            "Steady flow released before the horizon start [m³/s] "
            "(water in transit at t = 0; unset = empty channel)",
            None,
        ),
        (
            "regulation_volume",
            _J_NUM,
            False,
            "Regulation pond volume at the plant intake [hm³] (data; used with "
            "model_options.regulation_ponds = cyclic)",
            None,
        ),
        ("regulation_vmin", _J_NUM, False, "Minimum pond volume [hm³] (default 0)", 0),
        (
            "regulation_cycle",
            _J_STR,
            False,
            "Pond cycle: daily (default), weekly or stage",
            "daily",
        ),
        (
            "regulation_energy",
            _J_NUM,
            False,
            "Pond energy [MWh] (unset: volume × efficiency × production_factor "
            "/ 0.0036)",
            None,
        ),
        ("regulation_source", _J_STR, False, "Source of the pond data (notes)", None),
        (
            "regulation_hours",
            _J_NUM,
            False,
            "Pond size in hours of the turbine flow capacity [h] (volume = "
            "hours × capacity × 0.0036; with regulation_volume both must agree)",
            None,
        ),
        (
            "flow_ramp",
            "JSON object",
            False,
            "Hydropeaking limits of the turbined flow (own flow, or its "
            "Waterway's) (chronological stages only; "
            "model_options.use_flow_ramp): ramp_up / ramp_down (m³/s per h) "
            "between consecutive blocks, daily_band (m³/s) max−min per 24 h "
            "day, initial_flow (m³/s) before the horizon, soft / penalty "
            "($ per m³/s·h; soft without penalty: VOLL × energy_factor), "
            "energy_factor (MW per m³/s).",
            None,
        ),
    ],
    "reservoir_production_factor_array": [
        ("uid", _J_INT, True, "Unique reservoir-efficiency identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "Reservoir efficiency name",
            "re1",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "turbine",
            _J_ID,
            True,
            "Turbine uid or name that this efficiency curve applies to",
            "turb1",
        ),
        (
            "reservoir",
            _J_ID,
            True,
            "Reservoir uid or name providing the hydraulic head",
            "res1",
        ),
        (
            "mean_production_factor",
            _J_NUM,
            False,
            "Mean productivity [MW/(m³/s)] averaged over operating range",
            None,
        ),
        (
            "segments",
            "JSON array",
            False,
            "Piecewise-linear efficiency segments: JSON array of "
            "{volume, slope, constant} objects",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — pumps (electrical-to-water conversion)
    # ------------------------------------------------------------------
    "pump_array": [
        ("uid", _J_INT, True, "Unique pump identifier", 1),
        ("name", _J_STR, True, "Pump name", "pmp1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "waterway",
            _J_ID,
            True,
            "Pumping waterway uid or name (junction_a = downstream intake, "
            "junction_b = upstream discharge).",
            "ww_pump1",
        ),
        (
            "demand",
            _J_ID,
            True,
            "Electrical demand uid or name (the pump load).",
            "d_pump1",
        ),
        (
            "pump_factor",
            _J_SCHED,
            False,
            "Power consumed per unit flow [MW/(m³/s)], stage-schedulable.",
            None,
        ),
        (
            "efficiency",
            _J_SCHED,
            False,
            "Pump efficiency [p.u.] (default 1.0), stage-schedulable.",
            None,
        ),
        (
            "capacity",
            _J_SCHED,
            False,
            "Maximum pump flow [m³/s], stage-schedulable.",
            None,
        ),
        (
            "main_reservoir",
            _J_ID,
            False,
            "Optional reservoir uid or name whose volume drives the pump's "
            "conversion rate (future SDDP dynamic update).",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — water rights (flow-based and volume-based)
    # ------------------------------------------------------------------
    "flow_right_array": [
        ("uid", _J_INT, True, "Unique flow-right identifier", 1),
        ("name", _J_STR, True, "FlowRight name", "fr1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "purpose",
            _J_STR,
            False,
            "Use case: 'irrigation', 'generation', 'environmental', etc. "
            "Metadata only — does not affect LP.",
            None,
        ),
        (
            "junction_a",
            _J_ID,
            False,
            "Reference junction uid or name where the right is exercised. "
            "When set, the flow is subtracted from the junction's balance.",
            None,
        ),
        (
            "junction_b",
            _J_ID,
            False,
            "Optional bypass / pressure-release junction uid or name. When "
            "set, excess flow above the consumptive cap is routed here "
            "instead of through a synthetic parallel waterway.",
            None,
        ),
        (
            "direction",
            _J_INT,
            False,
            "Direction sign: +1 = supply (inflow), -1 = withdrawal "
            "(consumptive extraction).",
            None,
        ),
        (
            "fmin",
            _J_SCHED,
            False,
            "Hard lower bound on the served flow [m³/s] per-(stage, block). Default 0.",
            None,
        ),
        (
            "fmax",
            _J_SCHED,
            False,
            "Hard upper bound on the served flow [m³/s] per-(stage, block). "
            "When unset, defaults to target (or fmin).",
            None,
        ),
        (
            "target",
            _J_SCHED,
            False,
            "Soft kink point [m³/s] per-(stage, block). Below target: fcost "
            "penalty; above target: uvalue bonus/penalty. "
            "Aliases legacy `discharge`.",
            None,
        ),
        (
            "discharge",
            _J_SCHED,
            False,
            "Legacy alias for `target`; normalized to `target` by the AMPL "
            "naming-registry before LP build [m³/s].",
            None,
        ),
        (
            "flow_mode",
            _J_STR,
            False,
            "Time-resolution mode: 'per_block' (default), 'stage_average', "
            "or 'stage_uniform'.",
            None,
        ),
        (
            "use_average",
            _J_BOOL,
            False,
            "Deprecated: true → flow_mode='stage_average'; false → "
            "'per_block'. Ignored when flow_mode is set explicitly.",
            None,
        ),
        (
            "fcost",
            _J_SCHED,
            False,
            "Penalty cost for unmet flow below target [$/m³/s/h] per-(stage, block).",
            None,
        ),
        (
            "uvalue",
            _J_SCHED,
            False,
            "Value of exercising the right above target [$/m³/s/h] "
            "per-(stage, block). Positive = incentivize; negative = penalize.",
            None,
        ),
        (
            "priority",
            _J_NUM,
            False,
            "Priority level for allocation ordering [dimensionless].",
            None,
        ),
        (
            "bound_rule",
            "JSON object",
            False,
            "Volume-dependent piecewise-linear bound rule for dynamic fmax "
            "(reservoir-volume-driven cushion zones; 'reservoirs' sums the "
            "volumes of several reservoirs).",
            None,
        ),
        (
            "use_bypass",
            _J_BOOL,
            False,
            "Opt-in pass-through bypass arc junction_a -> junction_b "
            "(reported as bypass_sol).",
            None,
        ),
        (
            "bypass_cost",
            _J_NUM,
            False,
            "Per-unit cost on the bypass column [$/(m³/s)/h].",
            None,
        ),
        (
            "bypass_fmax",
            _J_NUM,
            False,
            "Upper bound on the bypass column [m³/s] (unset = unbounded).",
            None,
        ),
        (
            "consumptive",
            _J_BOOL,
            False,
            "Consumptive flag for the SERVED flow (``flow_b`` / ``qeh``).",
            None,
        ),
        (
            "travel_time",
            _J_NUM,
            False,
            "Water travel time of the water credited to junction_b (return + bypass) [h] "
            "(unset/0 = instantaneous)",
            None,
        ),
        (
            "travel_mode",
            _J_STR,
            False,
            "Routing model: none, lag (pure delay) or buffer (linear reservoirs); "
            "unset = lag when travel_time > 0",
            None,
        ),
        (
            "travel_buffers",
            _J_INT,
            False,
            "Number of linear-reservoir buffers of travel_mode = buffer "
            "(1..8, default 1)",
            None,
        ),
        (
            "initial_transit_flow",
            _J_NUM,
            False,
            "Steady flow released before the horizon start [m³/s] "
            "(water in transit at t = 0; unset = empty channel)",
            None,
        ),
        (
            "fmin_rule",
            "JSON object",
            False,
            "Hydrology-dependent hard minimum: bound_rule with axis='inflow' "
            "mapping the same-stage inflow of 'flows' to fmin (replaces fmin; "
            "combine='max' raises it instead; segment 'months' limit it to "
            "some calendar months).",
            None,
        ),
        (
            "fmax_rule",
            "JSON object",
            False,
            "Hydrology-dependent cap: bound_rule with axis='inflow' mapping "
            "the same-stage inflow of 'flows' to a cap min(fmax, rule) "
            "(the own fmax always stays a bound; segment 'months' limit it "
            "to some calendar months; combine is refused).",
            None,
        ),
        (
            "fmin_table",
            _J_STR,
            False,
            "Operation-table output (`table.output`) that sets fmin of the stage "
            "[m³/s]",
            None,
        ),
        (
            "fmax_table",
            _J_STR,
            False,
            "Operation-table output (`table.output`) that sets fmax of the stage "
            "[m³/s]",
            None,
        ),
    ],
    "volume_right_array": [
        ("uid", _J_INT, True, "Unique volume-right identifier", 1),
        ("name", _J_STR, True, "VolumeRight name", "vr1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "purpose",
            _J_STR,
            False,
            "Use case: 'irrigation', 'generation', 'economy', etc. "
            "Metadata only — does not affect LP.",
            None,
        ),
        (
            "reservoir",
            _J_ID,
            False,
            "Physical source reservoir uid or name. When set, the right's "
            "input flow is subtracted from the reservoir's balance.",
            None,
        ),
        (
            "right_reservoir",
            _J_ID,
            False,
            "Optional FK to another VolumeRight for hierarchical rights balance.",
            None,
        ),
        (
            "direction",
            _J_INT,
            False,
            "Direction sign on right_reservoir balance: +1 = supply, -1 = withdrawal.",
            None,
        ),
        (
            "emin",
            _J_SCHED,
            False,
            "Minimum accumulated right volume [hm³] per-(stage, block).",
            None,
        ),
        (
            "emax",
            _J_SCHED,
            False,
            "Maximum accumulated right volume [hm³] per-(stage, block).",
            None,
        ),
        (
            "ecost",
            _J_SCHED,
            False,
            "Cost of the accumulated rights volume [$/hm³] per-(stage, block); "
            "charged as set by ``ecost_mode``.",
            None,
        ),
        (
            "ecost_mode",
            _J_STR,
            False,
            "How ``ecost`` enters the objective: ``per_stage`` (default) once "
            "per stage on the stage-end volume (PLP ``FVol · EconInvernCosto``, "
            "genpdmaule.f:529); ``per_block`` (legacy) on every block's volume, "
            "N times per N-block stage.",
            "per_stage",
        ),
        (
            "eini",
            _J_NUM,
            False,
            "Initial accumulated volume at start of horizon [hm³].",
            None,
        ),
        (
            "efin",
            _J_NUM,
            False,
            "Minimum required accumulated volume at end [hm³].",
            None,
        ),
        (
            "efin_cost",
            _J_NUM,
            False,
            "Penalty cost per unit of efin shortfall [$/hm³].",
            None,
        ),
        (
            "efin_mode",
            _J_STR,
            False,
            "'hard' or 'soft' end target (#1104). Unset: soft when "
            "efin_cost > 0, else hard; a bare efin_cost 0 is an error.",
            None,
        ),
        (
            "soft_emin",
            _J_SCHED,
            False,
            "Soft minimum volume [hm³] per-(stage, block).",
            None,
        ),
        (
            "soft_emin_cost",
            _J_SCHED,
            False,
            "Penalty cost for soft_emin violation [$/hm³] per-(stage, block).",
            None,
        ),
        (
            "demand",
            _J_SCHED,
            False,
            "Required volume delivery per stage [hm³].",
            None,
        ),
        (
            "fmax",
            _J_SCHED,
            False,
            "Maximum extraction rate from the right [m³/s] per-(stage, block).",
            None,
        ),
        (
            "fail_cost",
            _J_NUM,
            False,
            "Penalty cost for unmet volume demand [$/hm³].",
            None,
        ),
        (
            "priority",
            _J_NUM,
            False,
            "Priority level for allocation ordering [dimensionless].",
            None,
        ),
        (
            "saving_rate",
            _J_SCHED,
            False,
            "Maximum saving deposit rate per block [m³/s] "
            "(only for economy VolumeRights).",
            None,
        ),
        (
            "forfeit",
            _J_BOOL,
            False,
            "Free disposal of unused rights (zero-cost ``forfeit`` column): "
            "keeps the ledger state value >= 0. Depletion ledgers only.",
            None,
        ),
        (
            "flow_conversion_rate",
            _J_NUM,
            False,
            "Converts m³/s × hours into hm³ [hm³/(m³/s·h)] (default 0.0036).",
            None,
        ),
        (
            "use_state_variable",
            _J_BOOL,
            False,
            "Propagate accumulated volume state across phases via "
            "StateVariables (SDDP coupling).",
            None,
        ),
        (
            "annual_standing_loss",
            _J_SCHED,
            False,
            "Annual fractional loss [p.u./year], stage-schedulable.",
            None,
        ),
        (
            "reset_month",
            _J_STR,
            False,
            "Calendar month at which rights are re-provisioned "
            "(e.g. 'april'). At reset, eini is set from bound_rule (or emax).",
            None,
        ),
        (
            "bound_rule",
            "JSON object",
            False,
            "Volume-dependent piecewise-linear rule for dynamic extraction "
            "adjustment and at-reset eini provisioning ('reservoirs' sums "
            "the volumes of several reservoirs).",
            None,
        ),
        (
            "reset_at_start",
            _J_BOOL,
            False,
            "Re-provision also when the horizon starts in reset_month.  Unset: "
            "false when eini is given (the case state is kept, as PLP), true "
            "without eini.",
            None,
        ),
        (
            "reset_monthly",
            _J_BOOL,
            False,
            (
                "Reset at EVERY stage that starts a new calendar month (PLP: "
                "``TipoEtaDE != INTRAETA``, genpdmaule.f:937 — the monthly electric "
                "counter IVMGEMF re-provisions each month). Requires stage months; "
                "the first stage keeps its ``eini``. May be combined with "
                "``reset_month``; do not combine with a ``bound_rule`` provision."
            ),
            None,
        ),
        (
            "reset_value",
            _J_NUM,
            False,
            "Explicit provision value at reset_month [hm³]",
            None,
        ),
        (
            "reset_debit_right",
            _J_ID,
            False,
            "Debit reference for the reset provisioning.",
            None,
        ),
        (
            "reset_debit_mode",
            _J_STR,
            False,
            (
                "How the reset_debit_right state enters the reset row: "
                "``spent`` (default; up-counter g, ``eini + g = provision``) or "
                "``remaining`` (allowance a = A − g with A the debit right's "
                "emax, ``eini − a = provision − A``). Requires reset_debit_right."
            ),
            "spent",
        ),
        (
            "reset_credit_right",
            _J_ID,
            False,
            (
                "Credit reference for the reset provisioning (PLP compensation "
                "recompute at INICIOANO, genpdmaule.f:942-957): provision = min(emax,"
                " own_incoming + credit_incoming), where credit_incoming is the "
                "referenced right's remaining volume. The referenced VolumeRight must"
                " appear EARLIER in volume_right_array."
            ),
            None,
        ),
        (
            "energy_equivalent_factor",
            _J_NUM,
            False,
            "Energy equivalent factor [MWh/hm³]: prices the SDDP state "
            "slack (demand_fail_cost × factor). Unset: downstream hydro "
            "chain of the source reservoir / flow_conversion_rate.",
            None,
        ),
        (
            "start_set_if",
            _J_STR,
            False,
            "Operation-table output: when not 0 the stage starts at start_set "
            "(the incoming balance is dropped)",
            None,
        ),
        (
            "start_set",
            _J_STR,
            False,
            "Operation-table output: stage-start balance [hm³], within 0..emax; "
            "always applied without start_set_if",
            None,
        ),
        (
            "start_add",
            _J_STR,
            False,
            "Operation-table output: volume added to the stage-start balance [hm³]",
            None,
        ),
        (
            "start_set_volume",
            _J_STR,
            False,
            "Reservoir whose stage-start volume start_set follows: gives the "
            "grant its slope in the SDDP cuts (with start_set_slope)",
            None,
        ),
        (
            "start_set_slope",
            _J_STR,
            False,
            "Operation-table output: d(start_set)/d(volume) [hm³/hm³]",
            None,
        ),
    ],
    "operation_table_array": [
        ("uid", _J_INT, True, "Unique operation-table identifier", 1),
        ("name", _J_STR, True, "Name, first part of `table.output`", "lake_rule"),
        (
            "params",
            "JSON object",
            False,
            "Constants by name",
            None,
        ),
        (
            "per_stage",
            "JSON object",
            False,
            "Values by name, one per stage of the horizon",
            None,
        ),
        (
            "inputs",
            "JSON array",
            False,
            "State and inflows read at the stage start: name plus one of volume, "
            "seepage (with segments), inflow, right_in, prev (with initial) or "
            "prev_sol (with aggregate)",
            None,
        ),
        (
            "outputs",
            "JSON array",
            True,
            "Values computed in order: name and expr",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — user constraints
    # ------------------------------------------------------------------
    "user_constraint_array": [
        ("uid", _J_INT, True, "Unique constraint identifier", 1),
        ("name", _J_STR, True, "Human-readable constraint name", "uc1"),
        ("active", _J_BOOL, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "expression",
            _J_STR,
            True,
            "Constraint expression in AMPL-inspired syntax "
            "(e.g. 'generator(\"g1\").generation <= 300')",
            'generator("g1").generation <= 300',
        ),
        (
            "description",
            _J_STR,
            False,
            "Optional free-text description of the constraint",
            None,
        ),
        (
            "constraint_type",
            _J_STR,
            False,
            "Dual scaling hint: 'power' (default), 'energy', 'raw', or 'unitless'",
            None,
        ),
        (
            "penalty",
            _J_NUM,
            False,
            "Per-unit slack cost (>= 0) of a soft constraint "
            "[$/row unit]; see penalty_mode.",
            None,
        ),
        (
            "penalty_mode",
            _J_STR,
            False,
            "'hard' or 'soft' (#1104). Unset: soft when penalty > 0, "
            "hard without penalty; a bare penalty 0 is an error "
            "(soft + penalty 0 = free slack).",
            None,
        ),
        (
            "penalty_class",
            _J_STR,
            False,
            "Penalty unit hint: 'raw' (default) or 'hydro_flow'. "
            "Controls how `penalty` is interpreted physically.",
            None,
        ),
        (
            "daily_sum",
            _J_BOOL,
            False,
            (
                "Per-day sum: emit ONE LP row per 24 h day instead of the default "
                "one-row-per-block expansion."
            ),
            None,
        ),
        (
            "rhs",
            _J_SCHED,
            False,
            "Per-(stage, block) override of the constraint's RHS [row unit].",
            None,
        ),
        ("directive", "JSON object", False, "Typed constraint-family directive.", None),
        (
            "scope",
            _J_STR,
            False,
            (
                "Time-granularity at which this constraint's LP rows are instantiated "
                '(``"block"`` default, ``"stage"``, ``"phase"``, ``"global"``).'
            ),
            None,
        ),
        (
            "slack_name",
            _J_STR,
            False,
            (
                "User-controlled name for the auto-created slack column on soft constraints "
                '(overrides the LP-internal default ``"slack"``).'
            ),
            None,
        ),
        (
            "active_stages",
            _J_SCHED,
            False,
            "Per-stage activation schedule [1, 0, ...]: 0 = no row in that stage [0/1]",
            None,
        ),
        (
            "module",
            _J_STR,
            False,
            "PAMPL module of the declaring file (`module conv_laja;`): bare "
            "param names resolve to `<module>.<name>` first.",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — user parameters (named constants for AMPL-style scripts)
    # ------------------------------------------------------------------
    "user_param_array": [
        (
            "name",
            _J_STR,
            True,
            "Parameter name (referenced in pseudo-AMPL constraint scripts).",
            "pct_elec",
        ),
        (
            "value",
            _J_NUM,
            False,
            "Scalar parameter value (mutually exclusive with `monthly`); for a "
            "stage-indexed parameter, the default for stages without an entry [user unit].",
            None,
        ),
        (
            "monthly",
            "JSON array",
            False,
            "Monthly-indexed parameter [jan=0..dec=11]. Must be a 12-element "
            "array. Resolved using the stage's calendar month.",
            None,
        ),
        (
            "stage_uids",
            "JSON array",
            False,
            "Stage-indexed parameter keys (stage uids), parallel to "
            "`stage_values` (PAMPL `param p{S} := uid value ...;`).",
            None,
        ),
        (
            "stage_values",
            "JSON array",
            False,
            "Stage-indexed parameter values, one per `stage_uids` entry.",
            None,
        ),
        (
            "module",
            _J_STR,
            False,
            "PAMPL module of the declaring file; `name` is then `<module>.<param>`.",
            None,
        ),
        (
            "option",
            _J_BOOL,
            False,
            "true: a run-time option `ampl.<module>.<param>` (PAMPL "
            "`param p default v;`).",
            None,
        ),
        ("default", _J_NUM, False, "Declared default of an option [user unit].", None),
        (
            "lower",
            _J_NUM,
            False,
            "Declared lower bound (`>= a`) of an option [user unit].",
            None,
        ),
        (
            "upper",
            _J_NUM,
            False,
            "Declared upper bound (`<= b`) of an option [user unit].",
            None,
        ),
        ("domain", _J_STR, False, "Declared `binary` | `integer` of an option.", None),
        ("doc", _J_STR, False, "Doc string of an option.", None),
        (
            "folded",
            _J_ARR,
            False,
            "Parse-time uses that folded the option into a number "
            "(a level override of it is an error).",
            None,
        ),
        (
            "source",
            _J_STR,
            False,
            "Where the value came from: default | json | cli | level:<name>.",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # System — free continuous decision variables (referenced by
    # user constraints via `decision_variable("X").value`)
    # ------------------------------------------------------------------
    "decision_variable_array": [
        ("uid", _J_INT, True, "Unique decision-variable identifier", 1),
        (
            "name",
            _J_STR,
            True,
            "DecisionVariable name (referenced in PAMPL user-constraint "
            'scripts as `decision_variable("name").value`).',
            "dv1",
        ),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "lower_bound",
            _J_NUM,
            False,
            "Lower bound on the LP column. Unset = 0 (non-negative), or free "
            "below when obj_constant is set; set a negative value or "
            "-LP_INFINITY for a free column [user unit].",
            None,
        ),
        (
            "upper_bound",
            _J_NUM,
            False,
            "Upper bound on the LP column. Unset = free above (≤ LP_INFINITY) [user unit].",
            None,
        ),
        (
            "cost",
            _J_NUM,
            False,
            "Objective coefficient per unit of the column [$/unit]; how it is "
            "weighted follows cost_type (raw = face value, the default; power "
            "= duration-weighted like Generator.gcost; energy = prob x discount).",
            None,
        ),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "cost_type",
            _J_STR,
            False,
            (
                'Cost interpretation for the objective: ``"raw"`` (default, face value, '
                'no prob/discount/duration), ``"power"`` (value is a rate, '
                'duration-weighted) or ``"energy"`` (value is a total: prob × discount, '
                "not duration-weighted)."
            ),
            None,
        ),
        (
            "scope",
            _J_STR,
            False,
            (
                "Time-granularity at which this decision variable's LP column is instantiated "
                '(``"block"`` default, ``"stage"``, ``"phase"``, ``"global"``).'
            ),
            None,
        ),
        ("block", _J_INT, False, "Optional single-block scope (block ``uid``).", None),
        ("state", _J_BOOL, False, "AMPL **state variable** flag (piece 5).", None),
        (
            "link",
            _J_BOOL,
            False,
            "Cross-phase **link** flag for a ``state`` variable (piece 5).",
            None,
        ),
        (
            "nonanticipative",
            _J_BOOL,
            False,
            (
                "**Nonanticipative** flag for a ``scope = global`` variable: ONE value "
                "across scenes (the active scenes are solved as one extensive-form LP)."
            ),
            None,
        ),
        (
            "block_state",
            _J_BOOL,
            False,
            (
                "Per-block storage-state flag — makes this `block`-scoped variable "
                "behave like a reservoir volume: a cross-phase incoming column "
                "(`value_in`) is pinned by the SDDP forward pass and the last block's"
                " column is the cross-phase state (use with `prev(...)` in a user "
                "constraint). Requires `link: true`; exclusive with `state`."
            ),
            None,
        ),
        (
            "initial_value",
            _J_NUM,
            False,
            (
                "Initial value (`eini`-equivalent) for a `block_state` variable: the incoming "
                "column on the first stage of the first phase is fixed to this [user unit]."
            ),
            None,
        ),
        (
            "obj_constant",
            _J_NUM,
            False,
            "Optional objective constant for a mean-shifted (rebased) variable [$].",
            None,
        ),
        (
            "integer",
            _J_BOOL,
            False,
            (
                "Integrality flag: the `value` columns are integer (Binary for "
                "bounds [0, 1], else Integer). Default false (continuous)."
            ),
            None,
        ),
        (
            "relax",
            _J_BOOL,
            False,
            (
                "LP-relaxation flag for an `integer` variable (like "
                "`Commitment.relax`); a continuous phase / --no-mip also relaxes it."
            ),
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # Simulation — apertures (SDDP backward-pass scenario sampling)
    # ------------------------------------------------------------------
    "future_cost_array": [
        ("uid", _J_INT, True, "Unique identifier", 1),
        ("name", _J_STR, True, "Human-readable element name", "fcf"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "cuts_file",
            _J_STR,
            False,
            (
                "Boundary-cut file that linearises the FCF: rows "
                "`iteration,scene,rhs,<state...>` with `rhs` the FCF intercept and "
                "each reservoir coefficient `-water_value` ($/CMD) on its "
                "terminal-volume state. A relative path resolves against "
                "`options.input_directory`."
            ),
            None,
        ),
        (
            "scale_alpha",
            _J_NUM,
            False,
            (
                "Numerical scale applied to the α / `varphi_s` columns (the LP conditioning factor"
                " on the cost-to-go variable) [p.u.]."
            ),
            None,
        ),
        (
            "mean_shift",
            _J_BOOL,
            False,
            (
                "Rebase the α at the reservoirs' `efin` end-of-horizon targets so α' is centred on"
                " ~0 when the targets are met (α' < 0 when more water is saved, > 0 when less)."
            ),
            None,
        ),
        (
            "single_cut_equality",
            _J_BOOL,
            False,
            (
                "When a SINGLE boundary cut is loaded for a scene, install it as the "
                "equality `α + Σ wvᵣ·efinᵣ = FCF` with α freed, so terminal storage "
                "is priced at wvᵣ on both sides (default true). `false` keeps the `≥`"
                " Benders form; with many cuts the `≥` max-envelope form is always "
                "used."
            ),
            None,
        ),
        (
            "sharing",
            _J_STR,
            False,
            (
                "Cross-scene cut sharing: `per_scene` (each scene keeps its own cut),"
                " `shared` (broadcast every cut onto every scene's terminal α), or "
                "`multicut` (N dedicated `varphi_s`, one per source scene, priced "
                "1/N). Unset: derived from `mode` (`combined` / `average` -> `shared`, else "
                "`per_scene`)."
            ),
            None,
        ),
        (
            "mode",
            _J_STR,
            False,
            (
                "Boundary-cut load mode: `noload`, `separated` (per-scene, default), "
                "`combined` (broadcast all cuts to all scenes), `phi_expectation` "
                "(PLP-literal NVarPhi plane-hydrology φ_j columns, the multicut "
                "expectation) or `average` (per source iteration, the equal-weight "
                "average of the N plane cuts — the NEWAVE/DECOMP single cut — on the "
                "single α like `combined`)."
            ),
            None,
        ),
        (
            "cut_filter",
            _J_STR,
            False,
            (
                "Reduction of the mode's cut set before install: `none` (default) or "
                "`dominated` (merge roundoff duplicates, then drop each cut that the "
                "max of the others bounds from above on the box of the terminal state "
                "columns; exact small LP per cut, within each α target group)."
            ),
            None,
        ),
        (
            "iteration_limit",
            _J_INT,
            False,
            (
                "Keep only the cuts of the last N iterations of the SOURCE run that produced "
                "`cuts_file` (distinct values of the CSV `iteration` column — PLP's `IPDNumIte`)."
            ),
            None,
        ),
        (
            "missing_cut_var_mode",
            _J_STR,
            False,
            (
                "How a cut row naming a state variable that is not in the model is "
                "handled: `skip_coeff` (default — drop that coefficient, keep the "
                "cut) or `skip_cut` (drop the whole cut when the missing coefficient "
                "is non-zero)."
            ),
            None,
        ),
        (
            "valuation",
            _J_STR,
            False,
            (
                "Valuation basis of the cut RHS / coefficients: `end_of_horizon` "
                "(default, no discounting) or `present_value` (apply the last stage's"
                " effective discount factor on load)."
            ),
            None,
        ),
        (
            "use_user_alpha",
            _J_BOOL,
            False,
            "User-overridable FCF (piece 5 step 2a).",
            None,
        ),
        (
            "user_alpha_uid",
            _J_INT,
            False,
            "UID of the user-authored α `DecisionVariable` (piece 5 step 2a).",
            None,
        ),
        (
            "cut_splice",
            _J_STR,
            False,
            "Cut splice: `auto` (default; rescale from the cut "
            "manifest: PV shift, phase, units, states) or `off`.",
            None,
        ),
        (
            "cut_scale",
            _J_NUM,
            False,
            "Manual factor on every cut rhs/coefficient (replaces the "
            "automatic PV factor) [p.u.].",
            None,
        ),
        (
            "cut_phase_map",
            _J_STR,
            False,
            "Source phase whose cuts form the boundary, e.g. `5:2`.",
            None,
        ),
        (
            "cut_state_map",
            _J_STR,
            False,
            "State renames `src:tgt,...` (src `-` drops a state).",
            None,
        ),
        (
            "cut_source_discount_rate",
            _J_NUM,
            False,
            "Annual discount rate of the source run (overrides the manifest) [p.u./year].",
            None,
        ),
        (
            "cut_pv_offset_hours",
            _J_NUM,
            False,
            "Hours from the source start to the target start [h].",
            None,
        ),
        (
            "cut_missing_state",
            _J_STR,
            False,
            "Unmatched cut state policy: `drop` (default) or `fail`.",
            None,
        ),
        (
            "cut_target_discount",
            _J_STR,
            False,
            "Target present-value factor of the splice: `stage` (default: "
            "annual factor x the stage discount_factor override) or `annual`.",
            None,
        ),
        (
            "load_feasibility_cuts",
            _J_BOOL,
            False,
            "Install the feasibility rows of cuts_file (CSV `type` = "
            "feasibility, or SDDP fcuts) as constraints on the state "
            "variables with no α term (default false: skipped).",
            None,
        ),
    ],
    "line_commitment_array": [
        ("uid", _J_INT, True, "Unique identifier", 1),
        ("name", _J_STR, True, "Human-readable element name", "elem1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        ("line", _J_ID, True, "FK to the Line being switched", None),
        (
            "initial_status",
            _J_NUM,
            False,
            "Initial closed/open state at ``t = 0`` [0/1].",
            None,
        ),
        (
            "must_run",
            _J_BOOL,
            False,
            (
                "Force the binary status to ``u_l = 1`` for every block (commitment-equivalent "
                '"must run" — line pinned closed).'
            ),
            None,
        ),
        (
            "fixed_status",
            _J_SCHED,
            False,
            (
                "Per-(stage, block) forced commitment status — pins ``u_l`` to a specific value at"
                " every (stage, block) where it is set [0/1]."
            ),
            None,
        ),
        ("relax", _J_BOOL, False, "LP-relax the binary ``u_l`` to [0, 1]", None),
        (
            "kvl_big_m",
            _J_NUM,
            False,
            "Per-line override of the KVL disjunction big-M parameter [MW].",
            None,
        ),
        (
            "startup_cost",
            _J_NUM,
            False,
            "Per-event line-CLOSING (startup) cost [$].",
            None,
        ),
        (
            "shutdown_cost",
            _J_NUM,
            False,
            "Per-event line-OPENING (shutdown) cost [$].",
            None,
        ),
        ("min_up_time", _J_NUM, False, "Minimum up time [hours]", None),
        ("min_down_time", _J_NUM, False, "Minimum down time [hours]", None),
        (
            "max_starts",
            _J_INT,
            False,
            "Upper bound on the number of CLOSE events (``v_l = 1``) over a rolling time window.",
            None,
        ),
        (
            "min_starts",
            _J_INT,
            False,
            "Lower bound on the number of CLOSE events (``v_l = 1``) over a rolling time window.",
            None,
        ),
        (
            "starts_scope",
            _J_INT_OR_STR,
            False,
            "Window-scope for ``max_starts`` / ``min_starts``.",
            None,
        ),
        (
            "hot_start_cost",
            _J_NUM,
            False,
            "Start cost when offline ≤ hot_start_time [$/start]",
            None,
        ),
        (
            "warm_start_cost",
            _J_NUM,
            False,
            "Start cost when offline in (hot, cold] [$/start]",
            None,
        ),
        (
            "cold_start_cost",
            _J_NUM,
            False,
            "Start cost when offline > cold_start_time [$/start]",
            None,
        ),
        ("hot_start_time", _J_NUM, False, "Hot/warm boundary [hours]", None),
        ("cold_start_time", _J_NUM, False, "Warm/cold boundary [hours]", None),
        (
            "initial_hours",
            _J_NUM,
            False,
            "Hours already spent in initial_status at t=0 (closed hours "
            "when 1, open hours when 0; min up / down carry-over and "
            "start tiers) [h].",
            None,
        ),
        (
            "cycle",
            _J_STR,
            False,
            '"none" (default) or "stage": the breaker state wraps around '
            "each stage (typical day / week); initial_status ignored",
            None,
        ),
        (
            "status_cost",
            _J_SCHED,
            False,
            "Energised-hour cost [$/h] per (scenario, stage, block) while the "
            "line is closed (PSPS wildfire-ignition-risk price)",
            None,
        ),
    ],
    "contingency_array": [
        ("uid", _J_INT, True, "Unique identifier", 1),
        ("name", _J_STR, True, "Human-readable element name", "elem1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("type", _J_STR, False, "Optional element type/category tag", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "lines",
            _J_ARR,
            True,
            "Branches (uid or name) that trip together: one = N-1, several = N-k",
            None,
        ),
        (
            "generators",
            _J_ARR,
            False,
            "Generators (uid or name) tripped together (report / corrective; "
            "rejected in preventive)",
            None,
        ),
        (
            "rating",
            _J_STR,
            False,
            "Post-contingency rating `normal`, `lte` or `ste` (default: model option)",
            None,
        ),
        (
            "penalty",
            _J_NUM,
            False,
            "Soft-row price [$/MWh] (default: contingency_penalty; unset = hard)",
            None,
        ),
        (
            "monitored",
            _J_ARR,
            False,
            "Lines (uid or name) this contingency monitors (default: every "
            "Line.monitored line)",
            None,
        ),
    ],
    "fuel_group_array": [
        ("uid", _J_INT, True, "Unique identifier", 1),
        ("name", _J_STR, True, "Human-readable element name", "elem1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "fuels",
            _J_ARR,
            True,
            "Fuels (uid or name) that share the cap; a fuel that nobody burns "
            "counts as 0",
            None,
        ),
        (
            "coefficients",
            _J_ARR,
            False,
            "Units of the group per unit of each fuel [<group_unit>/<fuel_unit>], "
            "in the order of `fuels`; > 0 (default: 1 each)",
            None,
        ),
        (
            "max_offtake_day",
            _J_SCHED,
            False,
            "Maximum burn of the group per day [<group_unit>/day], per (stage, "
            "block): one row per day of a chronological stage or of a typical "
            "period, the mean day on a stage of load blocks.  A day cut by the "
            "stage gets its share of hours (unset: no cap)",
            None,
        ),
        (
            "max_offtake_day_cost",
            _J_SCHED,
            False,
            "Cost of the burn above `max_offtake_day` [$/<group_unit>]; unset = hard",
            None,
        ),
        (
            "offtake_day_start_hour",
            _J_NUM,
            False,
            "Clock hour at which the day of `max_offtake_day` starts [h], in "
            "[0, 24) (default: 0)",
            None,
        ),
    ],
    "flowgate_array": [
        ("uid", _J_INT, True, "Unique identifier", 1),
        ("name", _J_STR, True, "Human-readable element name", "elem1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        ("description", _J_STR, False, "Optional free-text description", None),
        (
            "lines",
            _J_ARR,
            True,
            "Lines (uid or name) whose flows are added; a line out of service "
            "counts as 0",
            None,
        ),
        (
            "coefficients",
            _J_ARR,
            False,
            "Coefficient of each line, in the order of `lines`; -1 counts the "
            "flow from bus_b to bus_a (default: 1 each)",
            None,
        ),
        (
            "min_flow",
            _J_SCHED,
            False,
            "Lower limit [MW] of the flowgate flow; negative for a limit in the "
            "reverse direction (unset: none)",
            None,
        ),
        (
            "max_flow",
            _J_SCHED,
            False,
            "Upper limit [MW] of the flowgate flow (unset: none)",
            None,
        ),
        (
            "penalty",
            _J_NUM,
            False,
            "Cost [$/MWh] of a flow outside the limits (unset = hard limits)",
            None,
        ),
        (
            "penalty_mode",
            _J_STR,
            False,
            '"hard" or "soft" (default: soft when `penalty` > 0)',
            None,
        ),
    ],
    "plant_array": [
        ("uid", _J_INT, True, "Unique identifier", 1),
        ("name", _J_STR, True, "Human-readable element name", "elem1"),
        ("active", _J_ISCHED, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "generator_names",
            "JSON array",
            False,
            "Member generators (configuration variants of one physical plant).",
            None,
        ),
        (
            "pmax",
            _J_NUM,
            False,
            "Total dispatchable capacity envelope of the physical plant [MW].",
            None,
        ),
        (
            "n_units",
            _J_INT,
            False,
            "Number of physical units the plant can commit.",
            None,
        ),
        (
            "commit_coeffs",
            "JSON array",
            False,
            "Per-variant commitment coefficients (same length as ``generator_names``).",
            None,
        ),
        (
            "uniq_mutex",
            _J_BOOL,
            False,
            "When true, at most one configuration is committed: one "
            "``Σ status ≤ 1`` row per commitment period (default off).",
            None,
        ),
        (
            "ramp_up",
            _J_SCHED,
            False,
            "Plant ramp-up limit [MW/h] on the sum of the members' generation: "
            "Σp[b] − Σp[b−1] ≤ ramp_up·Δ_b per block (chronological stages)",
            None,
        ),
        (
            "ramp_down",
            _J_SCHED,
            False,
            "Plant ramp-down limit [MW/h]: Σp[b−1] − Σp[b] ≤ ramp_down·Δ_b "
            "per block (chronological stages)",
            None,
        ),
    ],
    "aperture_array": [
        ("uid", _J_INT, True, "Unique aperture identifier", 1),
        ("name", _J_STR, False, "Optional human-readable label", "ap1"),
        ("active", _J_INT, False, "1 = active, 0 = inactive (default: 1)", None),
        (
            "source_scenario",
            _J_INT,
            True,
            "UID of the scenario whose affluent data to use",
            1,
        ),
        (
            "probability_factor",
            _J_NUM,
            False,
            "Probability weight of this aperture [p.u.] (default: 1.0)",
            1.0,
        ),
    ],
    # ------------------------------------------------------------------
    # Simulation — iteration overrides (SDDP per-iteration control)
    # ------------------------------------------------------------------
    "iteration_array": [
        ("index", _J_INT, True, "0-based iteration index", 0),
        (
            "update_lp",
            _J_BIT,
            False,
            "Whether to dispatch update_lp for this iteration (default: true)",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # Options — variable scales
    # ------------------------------------------------------------------
    "variable_scales": [
        (
            "class_name",
            _J_STR,
            True,
            'Element class (e.g. "Bus", "Reservoir", "Battery")',
            "Reservoir",
        ),
        (
            "variable",
            _J_STR,
            True,
            'Variable name (e.g. "theta", "volume", "energy")',
            "volume",
        ),
        (
            "uid",
            _J_INT,
            False,
            "Element UID (-1 or omit = all elements of the class)",
            None,
        ),
        (
            "scale",
            _J_NUM,
            True,
            "Scale factor: physical_value = LP_value * scale (default: 1.0) [p.u.]",
            1000.0,
        ),
        (
            "name",
            _J_STR,
            False,
            "Element name (alternative to uid)",
            None,
        ),
    ],
    # ------------------------------------------------------------------
    # Options — solver options
    # ------------------------------------------------------------------
    "solver_options": [
        (
            "algorithm",
            _J_INT,
            False,
            "LP algorithm: 0=default, 1=primal, 2=dual, 3=barrier,"
            " 4=automatic (default: 3)",
            3,
        ),
        (
            "threads",
            _J_INT,
            False,
            "Number of parallel threads (0 = automatic, default: 0)",
            0,
        ),
        (
            "presolve",
            _J_BOOL,
            False,
            "Apply presolve optimizations (default: true)",
            True,
        ),
        (
            "optimal_eps",
            _J_NUM,
            False,
            "Optimality tolerance (nullopt = use solver default) [p.u.]",
            None,
        ),
        (
            "feasible_eps",
            _J_NUM,
            False,
            "Feasibility tolerance (nullopt = use solver default) [p.u.]",
            None,
        ),
        (
            "barrier_eps",
            _J_NUM,
            False,
            "Barrier convergence tolerance (nullopt = use solver default) [p.u.]",
            None,
        ),
        (
            "log_level",
            _J_INT,
            False,
            "Solver output verbosity (0 = none, default: 0)",
            0,
        ),
        (
            "time_limit",
            _J_NUM,
            False,
            "Per-solve time limit in seconds (0 = no limit); passed to the LP backend "
            "(CLP setMaximumSeconds, HiGHS time_limit) [s]",
            None,
        ),
    ],
}

# ---------------------------------------------------------------------------
# Optional geographic metadata (include/gtopt/geo_point.hpp).  WGS84
# decimal degrees (EPSG:4326); pure metadata, never read by the LP.
# ---------------------------------------------------------------------------

#: Arrays whose elements carry optional ``lat`` / ``lon`` (drawn at their
#: bus when unset).
GEO_POINT_ARRAYS: tuple[str, ...] = (
    "bus_array",
    "generator_array",
    "demand_array",
    "battery_array",
    "capacitor_array",
    "reservoir_array",
    "junction_array",
    "turbine_array",
)

#: Arrays whose elements carry optional ``waypoints`` (points and towers).
GEO_ROUTE_ARRAYS: tuple[str, ...] = ("line_array",)

_GEO_POINT_ROWS: list[tuple[str, str, bool, str, Any]] = [
    (
        "lat",
        _J_NUM,
        False,
        "Latitude [deg], WGS84 decimal degrees, -90..90 (north positive).  "
        "Map metadata only: not read by the LP; unset = placed at its "
        "connection point (bus, generator or junction).",
        None,
    ),
    (
        "lon",
        _J_NUM,
        False,
        "Longitude [deg], WGS84 decimal degrees, -180..180 (east positive).  "
        "Map metadata only: not read by the LP; unset = placed at its "
        "connection point (bus, generator or junction).",
        None,
    ),
]

for _geo_array in GEO_POINT_ARRAYS[1:]:
    FIELD_META[_geo_array].extend(_GEO_POINT_ROWS)

# A bus has no connection point to fall back to.
FIELD_META["bus_array"].extend(
    (
        name,
        kind,
        req,
        desc.split("; unset", maxsplit=1)[0] + "; unset = not on the map.",
        ex,
    )
    for name, kind, req, desc, ex in _GEO_POINT_ROWS
)

FIELD_META["line_array"].append(
    (
        "waypoints",
        _J_ARR,
        False,
        "Route (trace) of the line: JSON array of the interior vertices from "
        "bus_a to bus_b in tower sequence (the endpoints are the bus "
        "positions), each {lat, lon} [deg, WGS84 / EPSG:4326] plus optional "
        'kind ("point", the default, or "tower"), name (tower number / ref), '
        "elevation (ground, m a.s.l.), structure_type (type code, e.g. "
        '"22AD+3"), attachment (conductor attachment height above ground, '
        "m, >= 0) and structure_height (total structure height above "
        "ground, m, >= 0); unset = straight segment between the bus "
        'positions.  Example: [{"lat": -34.5, "lon": -71.0}, {"lat": -34.6, '
        '"lon": -71.1, "kind": "tower", "name": "T-12", "attachment": 21.5}].  '
        "Map metadata only: not read by the LP.",
        None,
    )
)

FIELD_META["line_array"].extend(
    [
        (
            "length",
            _J_NUM,
            False,
            "Section length [km]; multiplies failure_rate (unset = 1, "
            "failure_rate per section)",
            None,
        ),
        (
            "failure_rate",
            _J_SCHED,
            False,
            "Permanent-failure rate [1/(km*yr)] per stage, read under "
            "reliability_mode = radial_flow (unset = perfectly reliable)",
            None,
        ),
        (
            "repair_time",
            _J_SCHED,
            False,
            "Mean repair time [h] per stage (reliability_mode)",
            None,
        ),
        (
            "switching_time",
            _J_SCHED,
            False,
            "Fault isolation / switching time [h] per stage (reliability_mode)",
            None,
        ),
    ]
)

FIELD_META["demand_array"].append(
    (
        "customers",
        _J_SCHED,
        False,
        "Number of customers served per stage [count] (reliability_mode: "
        "SAIDI / SAIFI weights; unset = 0)",
        None,
    )
)

#: Pricing nodes (Pnode; ERCOT settlement point; CEN "barra de
#: transferencia"): a bus flag + operator key, and on every element with a
#: bus injection / withdrawal the Pnode whose marginal cost values its
#: energy.  Pure metadata: not read by the LP.
PRICING_NODE_ARRAYS: tuple[str, ...] = (
    "generator_array",
    "demand_array",
    "battery_array",
)

FIELD_META["bus_array"].extend(
    [
        (
            "pricing_node",
            _J_BOOL,
            False,
            "Whether this bus is a pricing node (Pnode; CEN barra de "
            "transferencia, ERCOT settlement point) where energy is priced; "
            "unset = true, only an explicit false marks a non-pricing bus.  "
            "Metadata only: not read by the LP; network reductions retain "
            "pricing nodes first.",
            None,
        ),
        (
            "pricing_node_key",
            _J_STR,
            False,
            "Operator key of the pricing node (CEN BARRA_TRANSF key, e.g. "
            "A.JAHUEL______220).  Metadata only: not read by the LP.",
            None,
        ),
    ]
)

for _pn_array in PRICING_NODE_ARRAYS:
    FIELD_META[_pn_array].append(
        (
            "pricing_node",
            _J_ID,
            False,
            "Pricing node (Pnode bus uid or name) whose marginal cost values "
            "this element's energy; unset = the connection bus.  Metadata "
            "only: not read by the LP.",
            None,
        )
    )
