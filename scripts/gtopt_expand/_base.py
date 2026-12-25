# -*- coding: utf-8 -*-

"""Shared base class for the Laja and Maule agreement transforms.

Both :class:`gtopt_expand.laja_agreement.LajaAgreement` and
:class:`gtopt_expand.maule_agreement.MauleAgreement` follow the same
template-driven pipeline:

1. Ingest a canonical JSON config dict.
2. Build a template context (``_prepare_context``, subclass-specific).
3. Render a ``.tson`` template → ``flow_right_array`` /
   ``volume_right_array`` / ``user_constraint_array`` entity lists.
4. Assign unique UIDs to the rendered entities.
5. Render the companion ``.tampl`` file on demand.

Everything except ``_prepare_context`` (and the per-agreement schedule
helpers) is identical between the two classes, so it lives here.

Subclasses must set two class attributes:

* ``_ARTIFACT`` — short name used for ``<artifact>.tson`` /
  ``<artifact>.tampl`` / ``<artifact>.pampl`` lookups (e.g. ``"laja"``).
* ``_UID_START`` — starting integer for the monotonic UID counter
  (e.g. ``1000`` for Maule, ``2000`` for Laja, so the two agreements
  never collide when merged into the same system).
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import jinja2

from gtopt_expand import irrigation_model
from gtopt_expand._template_engine import (
    _TEMPLATE_DIR,
    render_tson,
)
from gtopt_expand.operation_table_lp import keep_unused_rights

# ── Hydrological-calendar utilities (shared by Laja and Maule) ──────
#
# PLP's irrigation data is keyed by HYDROLOGICAL months (1 = April ..
# 12 = March; genpdmaule.f:1860, leelajam.f), while gtopt stage months
# are calendar (1 = January .. 12 = December).

#: PLP's DINFTY rights-flow bounds (FijaMaule), as a finite cap [m3/s].
#: The flows stay capped by their physical anchor (the turbine arc).
PLP_UNBOUNDED_FLOW = 1.0e4

#: Hydro month (index 0 = hydro 1 = April) → calendar month number.
HYDRO_TO_CALENDAR = [4, 5, 6, 7, 8, 9, 10, 11, 12, 1, 2, 3]

#: Calendar month number (1..12) → gtopt MonthType JSON spelling.
MONTH_NAMES = [
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
]


def hydro_month_name(hydro_month: int) -> str:
    """Map a PLP hydrological month (1=Apr..12=Mar) to a calendar name.

    Used for VolumeRight ``reset_month`` fields (e.g. PLP's
    ``MesIniTempRiego`` = hydro 9 → ``"december"``).
    """
    calendar = HYDRO_TO_CALENDAR[(int(hydro_month) - 1) % 12]
    return MONTH_NAMES[calendar - 1]


class _RightsAgreementBase:
    """Common scaffolding for irrigation agreement → gtopt entity transforms."""

    #: short name used for ``<artifact>.tson`` / ``.tampl`` / ``.pampl`` lookups
    _ARTIFACT: str = ""
    #: starting value for the monotonic per-instance UID counter
    _UID_START: int = 0

    def __init__(
        self,
        config: dict[str, Any],
        stage_parser: Any = None,
        options: dict[str, Any] | None = None,
        water_value_resolver: Any = None,
    ):
        if not self._ARTIFACT:
            raise TypeError(f"{type(self).__name__} must set _ARTIFACT class attribute")
        self._cfg = config
        # Agreement-text vs PLP variant of every selectable mechanism
        # (``irrigation_model`` + ``irrigation_options``); exposed to the
        # .tampl renderer, which renders from the raw config.
        self._variant = irrigation_model.resolve(config)
        self._cfg["irrigation_variant"] = dict(self._variant)
        # Hard-first policy (``rules_mode``, default hard_first; legacy =
        # the earlier output).  Exposed to the .tampl renderer too.
        self._rules = irrigation_model.resolve_rules(config)
        self._cfg["rules_mode_resolved"] = self._rules.mode
        # State / objective sign form (``irrigation_sign_form``; unset:
        # balance_cost under a cascade method, else legacy).
        self._sign_form = irrigation_model.resolve_sign_form(config)
        self._cfg["irrigation_sign_form_resolved"] = self._sign_form
        #: Objective constants dropped by the balance_cost inversions
        #: (``v * D`` of a reward rewritten as a shortfall cost), one dict
        #: per term; never in the LP, written to
        #: ``<artifact>_sign_form.json``.
        self.sign_form_constants: list[dict[str, Any]] = []
        #: Decision log of the hard-first screen (one dict per rule).
        self.rules_report: list[dict[str, Any]] = []
        self._stage_parser = stage_parser
        self._options = options or {}
        # Optional :class:`plp2gtopt._water_value.WaterValueResolver`.  When
        # set and ``resolver.is_active`` is true, derived water-shortfall
        # prices replace the legacy PLP cost fields in the rendered
        # template context (``cost_irr_ns``, ``cost_elec_ns`` for Laja and
        # ``penalty_invernada`` for Maule).  ``cost_irr_uso`` /
        # ``cost_elec_uso`` / ``cost_mixed`` are *use_value* fields and are
        # never overridden — see ``laja_agreement._prepare_context``.
        self._water_value_resolver = water_value_resolver
        self._uid_counter = self._UID_START

        self.flow_rights: list[dict[str, Any]] = []
        self.volume_rights: list[dict[str, Any]] = []
        self.user_constraints: list[dict[str, Any]] = []
        self.operation_tables: list[dict[str, Any]] = []

        self._build()
        if self.balance_cost:
            self._check_balance_cost()

    @property
    def balance_cost(self) -> bool:
        """True under ``irrigation_sign_form = balance_cost``."""
        return self._sign_form == irrigation_model.BALANCE_COST

    #: VolumeRights exempt from the balance_cost up-counter check
    #: (documented known exceptions).
    _SIGN_FORM_EXEMPT: tuple[str, ...] = ()

    def _check_balance_cost(self) -> None:
        """Enforce the balance_cost invariants on the rendered entities."""
        irrigation_model.check_balance_cost_entities(
            self._ARTIFACT,
            self.flow_rights,
            self.volume_rights,
            exempt_volume_rights=self._SIGN_FORM_EXEMPT,
            keep_unused=self._variant["unused_rights"] == "keep",
        )
        for term in self.sign_form_constants:
            if float(term.get("constant_usd", 0.0)) < 0.0:
                raise ValueError(
                    f"{self._ARTIFACT}: negative objective constant {term}"
                )

    def _rights_forfeit(self) -> bool:
        """Free disposal of the depletion ledgers.

        Unconditional under balance_cost (primal-neutral, and without it
        the cap vertex gives wrong-sign state duals); otherwise the
        ``unused_rights`` item decides.
        """
        return self.balance_cost or self._variant["unused_rights"] == "forfeit"

    # -------------------------------------------------------- template naming

    def _template_name(self) -> str:
        """Return the template stem used for ``.tson`` / ``.tampl`` lookup.

        Subclasses that support multiple variants may override this to
        return a variant-specific stem (e.g. ``maule_machicura``).  The
        default is the class-level ``_ARTIFACT`` attribute.
        """
        return self._ARTIFACT

    @classmethod
    def from_json(
        cls,
        json_path: Path | str,
        stage_parser: Any = None,
        options: dict[str, Any] | None = None,
        water_value_resolver: Any = None,
        irrigation_model: str | None = None,
        irrigation_options: dict[str, str] | None = None,
        rules_mode: str | None = None,
        infeasible_rules: str | None = None,
        rule_split_cost: float | None = None,
        irrigation_sign_form: str | None = None,
        method: str | None = None,
    ) -> _RightsAgreementBase:
        """Load the canonical JSON file and construct an agreement instance.

        ``water_value_resolver`` (when supplied and ``is_active``) wires the
        auto water-fail-cost pipeline into the rendered template context —
        legacy PLP cost fields stay untouched when the resolver is ``None``
        or inactive, mirroring the constructor contract.

        ``irrigation_model`` / ``irrigation_options`` (CLI) replace the
        model and are merged over the per-item overrides of the file;
        ``rules_mode`` / ``infeasible_rules`` / ``rule_split_cost`` (CLI
        ``--rules-mode`` ...) replace the file's, and so do
        ``irrigation_sign_form`` / ``method`` (the method picks the sign
        form when none is given).
        """
        with open(json_path, "r", encoding="utf-8") as fh:
            cfg = json.load(fh)
        if irrigation_model is not None:
            cfg["irrigation_model"] = irrigation_model
        if irrigation_options:
            merged = dict(cfg.get("irrigation_options") or {})
            merged.update(irrigation_options)
            cfg["irrigation_options"] = merged
        for key, value in (
            ("rules_mode", rules_mode),
            ("infeasible_rules", infeasible_rules),
            ("rule_split_cost", rule_split_cost),
            ("irrigation_sign_form", irrigation_sign_form),
            ("method", method),
        ):
            if value is not None:
                cfg[key] = value
        return cls(
            cfg,
            stage_parser=stage_parser,
            options=options,
            water_value_resolver=water_value_resolver,
        )

    # ------------------------------------------------------------------ core

    def _next_uid(self) -> int:
        """Return a fresh monotonic UID for a rights entity."""
        uid = self._uid_counter
        self._uid_counter += 1
        return uid

    def _get_stages(self) -> list[dict[str, Any]]:
        """Return the effective list of stages, truncated to match options."""
        if self._stage_parser is None:
            return []
        stages = self._stage_parser.get_all()
        last_stage = self._options.get("last_stage", -1)
        try:
            last_stage = int(last_stage)
        except (ValueError, TypeError):
            last_stage = -1
        if last_stage > 0:
            stages = [s for s in stages if s["number"] <= last_stage]
        return stages

    def _stage_block_counts(self, nstages: int) -> list[int]:
        """Return a per-stage ``count_block`` list of length ``nstages``.

        When the stage parser carries ``count_block`` metadata (as it does
        when ``--stages`` points at a full plp2gtopt planning JSON), each
        stage's own block count is used — so the emitted schedule is
        rectangular across blocks *within* a stage and matches the LP's
        ``(stage_idx, block_idx)`` lookup layout even when different stages
        have different block counts.

        When ``count_block`` is missing, falls back to the uniform
        ``blocks_per_stage`` option (default ``1``).  Either way the
        returned list has exactly ``nstages`` entries; trailing stages
        that the stage parser does not cover reuse the last known count,
        or the option default when the parser is empty.
        """
        uniform = int(self._options.get("blocks_per_stage", 1) or 1)
        stages = self._get_stages() if self._stage_parser is not None else []
        counts: list[int] = []
        for idx in range(nstages):
            if idx < len(stages):
                raw = stages[idx].get("count_block")
                try:
                    cb = int(raw) if raw is not None else uniform
                except (TypeError, ValueError):
                    cb = uniform
                counts.append(max(cb, 1))
            else:
                counts.append(uniform)
        return counts

    def _hydro_to_stage_schedule(self, hydro_monthly: list[float]) -> list[float]:
        """Map a 12-element HYDRO-YEAR array to a per-stage schedule.

        Each stage's calendar month (from the stage parser) maps
        through ``hydro_idx = (calendar - 4) % 12``.  Without a stage
        parser the raw hydro-year array is returned (the caller must
        ensure alignment).  Shared by the Laja schedules and the Maule
        monthly arrays ("segun mes en plpeta.dat" — both hydro-keyed).
        """
        if self._stage_parser is None:
            return hydro_monthly

        schedule: list[float] = []
        for stage in self._get_stages():
            cal_month = stage.get("month", 1)  # calendar: 1=Jan..12=Dec
            hydro_idx = (cal_month - 4) % 12
            schedule.append(hydro_monthly[hydro_idx])
        return schedule

    def _to_stb_sched(
        self,
        values: list[float],
    ) -> float | list[list[list[float]]]:
        """Convert per-stage values to STBRealFieldSched (3D) or scalar.

        Returns scalar 0.0 on empty input, the single value if all stages
        match, otherwise a ``[[[v]*nblocks for v in values]]`` wrapped 3D
        list compatible with ``FieldSched<Real, vector<vector<vector<Real>>>>``.

        The inner block dimension uses each stage's own ``count_block``
        (from the stage parser) when available, so the emitted list is
        ragged-compatible with the LP's per-stage block-count layout.
        """
        if not values:
            return 0.0
        if len(set(values)) == 1:
            return values[0]
        counts = self._stage_block_counts(len(values))
        return [[[v] * nb for v, nb in zip(values, counts)]]

    def _to_t_sched(
        self,
        values: list[float],
    ) -> float | list[float]:
        """Convert per-stage values to TRealFieldSched (1D) or scalar.

        Returns scalar 0.0 on empty input, the single value if all
        stages match, otherwise a 1D ``[v1, v2, ...]`` list compatible
        with ``FieldSched<Real, vector<Real>>``.  Used by FlowRight's
        ``fcost`` and ``uvalue`` post-2026-05 — those are stage-scoped
        (the per-block block-duration weighting is applied uniformly
        at LP build via ``CostHelper::block_ecost``, so the raw
        schedule does not need a per-block dimension).
        """
        if not values:
            return 0.0
        if len(set(values)) == 1:
            return values[0]
        return list(values)

    def _to_tb_sched(
        self,
        values: list[float],
    ) -> float | list[list[float]]:
        """Convert per-stage values to TBRealFieldSched (2D) or scalar.

        Returns scalar 0.0 on empty input, the single value if all stages
        match, otherwise a ``[[v]*nblocks for v in values]`` 2D list
        compatible with ``FieldSched<Real, vector<vector<Real>>>``.

        The inner block dimension uses each stage's own ``count_block``
        (from the stage parser) when available — this ensures the LP's
        ``(stage_idx, block_idx)`` lookup never walks off the inner
        vector when the planning has multiple blocks per stage.
        """
        if not values:
            return 0.0
        if len(set(values)) == 1:
            return values[0]
        counts = self._stage_block_counts(len(values))
        return [[v] * nb for v, nb in zip(values, counts)]

    # ----------------------------------------------------- subclass contract

    def _prepare_context(self) -> dict[str, Any]:
        """Return the template-rendering context.

        Subclasses must override to pre-compute all dynamic values
        (schedules, segments, cost modulations) that the ``.tson``
        template references via ``{{ param }}`` substitution.
        """
        raise NotImplementedError

    # ---------------------------------------------------------- entity build

    def _assign_uids(self) -> None:
        """Assign unique UIDs to all entities after template rendering.

        Also writes ``reset_at_start`` on the seasonal ledgers under
        ``first_stage_reset = provision``.
        """
        if self._variant["first_stage_reset"] == "provision":
            for right in self.volume_rights:
                if right.get("reset_month") is not None:
                    right["reset_at_start"] = True
        for entity_list in (
            self.flow_rights,
            self.volume_rights,
            self.user_constraints,
            self.operation_tables,
        ):
            for entity in entity_list:
                entity["uid"] = self._next_uid()

    def _build(self) -> None:
        """Build all rights entities from the parsed configuration.

        Renders the ``<artifact>.tson`` template with the subclass-supplied
        context values and assigns unique UIDs to all rendered entities.
        """
        context = self._prepare_context()
        entities = render_tson(f"{self._template_name()}.tson", context)

        self.flow_rights = entities.get("flow_right_array", [])
        self.volume_rights = entities.get("volume_right_array", [])
        self.user_constraints = entities.get("user_constraint_array", [])

        self._apply_operation_tables()
        self._assign_uids()

    def _apply_operation_tables(self) -> None:
        """Emit the tables of the agreement, cut to the stages of the case."""
        self.operation_tables = self._operation_tables()
        if not self.operation_tables:
            return
        keep_unused_rights(
            self.volume_rights, priced=self._variant["unused_rights"] == "keep"
        )
        stages = self._options.get("case_stages")
        if stages:
            for table in self.operation_tables:
                for name, values in table.get("per_stage", {}).items():
                    table["per_stage"][name] = values[: int(stages)]

    def _operation_tables(self) -> list[dict[str, Any]]:
        """Operation tables of the agreement (``operation_tables = tables``).

        Subclasses point the rendered rights at the outputs they use.
        """
        return []

    # -------------------------------------------------------------- emission

    def generate_pampl(self, output_path: Path) -> str:
        """Render the ``<artifact>.tampl`` template and write the PAMPL file.

        Args:
            output_path: Directory where the ``.pampl`` file will be written.

        Returns:
            Filename of the generated ``.pampl`` file (relative name only).
        """
        # NOTE: do NOT reuse `create_template_env` here.  That environment
        # applies `finalize=_json_finalize`, which is correct for `.tson`
        # templates (rendered as JSON) but wrong for `.tampl` templates,
        # which expect bare AMPL identifiers.  Keep a separate env.
        # AMPL / JSON templates, not HTML: no autoescape.
        env = jinja2.Environment(  # noqa: S701
            loader=jinja2.FileSystemLoader(str(_TEMPLATE_DIR)),
            keep_trailing_newline=True,
            undefined=jinja2.StrictUndefined,
        )
        template = env.get_template(f"{self._template_name()}.tampl")

        rendered = template.render(self._cfg)

        output_path = Path(output_path)
        output_path.mkdir(parents=True, exist_ok=True)
        pampl_name = f"{self._ARTIFACT}.pampl"
        pampl_file = output_path / pampl_name
        pampl_file.write_text(rendered, encoding="utf-8")

        return pampl_name

    def write_rules_report(self, output_dir: Path) -> Path:
        """Write ``<artifact>_rules_screen.json`` (the hard-first log)."""
        output_dir = Path(output_dir)
        output_dir.mkdir(parents=True, exist_ok=True)
        path = output_dir / f"{self._ARTIFACT}_rules_screen.json"
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(
                {
                    "rules_mode": self._rules.mode,
                    "infeasible_rules": self._rules.infeasible_rules,
                    "rule_split_cost": self._rules.split_cost,
                    "rules": self.rules_report,
                },
                fh,
                indent=1,
            )
            fh.write("\n")
        return path

    def write_sign_form_report(self, output_dir: Path) -> Path:
        """Write ``<artifact>_sign_form.json`` (balance_cost metadata).

        Lists the objective constants of the rewards rewritten as
        shortfall costs.  They are NOT in the LP objective: add
        ``objective_constant_usd`` to a gtopt objective (undiscounted,
        not probability-weighted, per scenario; ``..._discounted`` with
        the stage discount factors when known) to compare it with PLP's.
        """
        output_dir = Path(output_dir)
        output_dir.mkdir(parents=True, exist_ok=True)
        path = output_dir / f"{self._ARTIFACT}_sign_form.json"
        total = sum(float(t["constant_usd"]) for t in self.sign_form_constants)
        report: dict[str, Any] = {
            "irrigation_sign_form": self._sign_form,
            "objective_constant_usd": total,
        }
        if any("constant_usd_discounted" in t for t in self.sign_form_constants):
            report["objective_constant_usd_discounted"] = sum(
                float(t.get("constant_usd_discounted", t["constant_usd"]))
                for t in self.sign_form_constants
            )
        with open(path, "w", encoding="utf-8") as fh:
            json.dump(
                {
                    **report,
                    "note": (
                        "constant of the rewards rewritten as shortfall"
                        " costs (v*q = v*D - v*(D-q)); not in the LP"
                        " objective; undiscounted, per scenario"
                    ),
                    "terms": self.sign_form_constants,
                },
                fh,
                indent=1,
            )
            fh.write("\n")
        return path

    def to_json_dict(
        self,
        output_dir: Path | None = None,
    ) -> dict[str, Any]:
        """Return all entities as a dict of arrays for system JSON.

        Args:
            output_dir: If provided, generates a .pampl file in this
                directory and sets ``user_constraint_file`` instead of
                embedding constraints in ``user_constraint_array``.  The
                hard-first decision log (``rules_report``), when not
                empty, is written there as ``<artifact>_rules_screen.json``.
        """
        if output_dir is not None and self.rules_report:
            self.write_rules_report(output_dir)
        if output_dir is not None and self.balance_cost:
            self.write_sign_form_report(output_dir)
        result: dict[str, Any] = {}
        if self.flow_rights:
            result["flow_right_array"] = self.flow_rights
        if self.volume_rights:
            result["volume_right_array"] = self.volume_rights
        if self.operation_tables:
            result["operation_table_array"] = self.operation_tables
        if self.user_constraints:
            if output_dir is not None:
                result["user_constraint_file"] = self.generate_pampl(output_dir)
            else:
                result["user_constraint_array"] = self.user_constraints
        return result
