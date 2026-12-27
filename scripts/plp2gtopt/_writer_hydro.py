# -*- coding: utf-8 -*-

"""Hydro domain mixin for :class:`plp2gtopt.gtopt_writer.GTOptWriter`.

Holds RoR / afluent / junction / water-rights / LNG / pumped-storage /
flow-turbine / pmin-flowright handling, plus the helper methods used
to merge ``gtopt_expand`` entity arrays back into ``planning["system"]``.
"""

from __future__ import annotations

import csv
import json
import logging
from pathlib import Path
from typing import Any, Dict, List, Mapping, Optional

import numpy as np
import pandas as pd

from gtopt_expand.operation_table import HM3_PER_M3S_H, seepage_value
from gtopt_shared.cyclic_reservoirs import (
    daily_cycle_names,
    plain_block_stages,
    reservoir_key,
    state_reservoirs_warning,
)
from gtopt_shared.json_utils import sanitize_inf
from gtopt_shared.resources import package_data_path
from gtopt_shared.water_values import (
    WaterValueResolver,
    default_water_fail_value,
)

from .aflce_writer import AflceWriter
from .cenpmax_check import binding_messages, summarize_binding
from .junction_writer import DEFAULT_CENPMAX_MODE, JunctionWriter
from .snowmelt import keeps_plp_snowmelt

#: Built-in 2025-2035 Maule savings agreement data (A25), used when
#: maule_savings = model and no --maule-agreements file is given.
DEFAULT_MAULE_AGREEMENTS_FILE: Path = package_data_path(
    "gtopt_expand", "templates", "maule_agreements_2025.json"
)

#: ``model_options.storage_cap_margin`` [hm3] of a case with an irrigation
#: agreement, unless ``--storage-cap-margin`` is given.
IRRIGATION_STORAGE_CAP_MARGIN = 0.01

#: ``sddp_options.fcut_inward_margin`` of a case with an irrigation agreement,
#: in solver feasibility tolerances (10 x 1e-6 hm3).
IRRIGATION_FCUT_INWARD_MARGIN = 10.0

_logger = logging.getLogger(__name__)


class HydroMixin:
    """Hydro / water-rights / LNG / pumped-storage processing."""

    parser: Any
    options: Optional[Dict[str, Any]]
    planning: Dict[str, Any]  # see GTOptWriter.__init__

    def _build_cut_water_values(self) -> Dict[str, float]:
        """Return the per-reservoir boundary-cut water-value dict.

        Derived from PLP's boundary cuts (plpplem2.dat) as the cut
        **lower-bound** water value across all parsed cuts (see
        :meth:`planos_parser.PlanosParser.lower_bound_water_value_by_reservoir`
        and :func:`gtopt_shared.water_values.cut_lower_bound`).  Returns
        an empty dict when no boundary cuts are available, in which case
        the resolver keeps its auto ``ANCHOR × lost_pf`` estimate for
        every reservoir.

        The value lives in raw ``$/hm³`` (after the uniform
        ``PLANOS_GRAD_SCALE`` ``$/dam³ → $/hm³`` conversion — the SAME
        scaling the emitted ``boundary_cuts.csv`` gradients carry).  It is
        the per-reservoir **OVERWRITE** for ``Reservoir.efin_cost`` (the
        2026-06-16 decision replaced the legacy ``min(auto, cap)`` cap
        with a direct overwrite — see
        :meth:`WaterValueResolver.efin_cost_for`).

        Present-value adjustment
        ------------------------
        PLP's boundary cuts encode ``GradX_i = ∂E[Z*]/∂v_i`` where
        ``E[Z*]`` is the **discounted** future cost (PLP's LP objective
        applies the per-stage ``discount_factor = 1/FactTasa`` directly
        to every coefficient before the dual is taken).  The auto
        lost-production-factor surface is in **un-discounted** $/hm³ (its
        ``gcost`` inputs are stage-invariant marginal $/MWh, with no
        boundary-stage discount baked in).  To keep the overwrite in the
        same accounting frame as reservoirs that fall back to the auto
        estimate, un-discount the cuts back to the "boundary face-value"
        frame by **dividing** every per-reservoir value by the last
        stage's ``discount_factor``.  Since ``discount_factor < 1`` at
        the boundary on multi-year horizons, this raises the value —
        which is the correct direction: the LP's stored cut coefficients
        are smaller than their boundary face value because PLP already
        multiplied them by the discount on disk.
        """
        planos = self.parser.parsed_data.get("planos_parser")
        if planos is None:
            return {}
        # Per-reservoir cut lower-bound water value, in raw `$/hm³`
        # (the uniform `$/dam³ → $/hm³` grad_scale is applied inside
        # `lower_bound_water_value_by_reservoir`, matching the CSV
        # writer).  We DO NOT divide by N here because
        # `efin_cost` is the per-hm³ marginal cost added to the LP
        # objective for the END-of-horizon volume — it represents the
        # *aggregate* marginal water value, not the per-scene share.
        try:
            raw: Dict[str, float] = planos.lower_bound_water_value_by_reservoir(
                num_scenarios=None
            )
        except (AttributeError, TypeError):
            # Defensive — older parser fixtures may not implement the
            # helper.  Treat as "no cuts available" instead of crashing
            # mid-build.
            return {}
        # Un-discount the cut-derived caps to the auto's face-value
        # frame using the LAST stage's `discount_factor` from the
        # emitted simulation — this is the discount factor the LP
        # actually applies at solve time.  Previously we read from
        # `stage_parser.stages[-1]` (the full PLP view); that diverged
        # from the simulation's view whenever the writer truncated
        # tail stages (e.g. `-t 1y` on a 2y PLP), leaving the caps
        # off by exactly the missing-tail cumulative discount.  Read
        # the planning JSON's stage_array — which IS what gtopt will
        # see — so writer and LP agree.  Fall back to the parser when
        # no simulation has been built yet (legacy / unit-test paths).
        stages = (
            self.planning.get("simulation", {}).get("stage_array", [])
            if hasattr(self, "planning")
            else []
        )
        if not stages:
            stage_parser = self.parser.parsed_data.get("stage_parser")
            if stage_parser is None:
                return raw
            stages = getattr(stage_parser, "stages", None) or []
        if not stages:
            return raw
        try:
            last_df = float(stages[-1].get("discount_factor", 1.0))
        except (TypeError, ValueError):
            return raw
        if last_df <= 0.0 or last_df == 1.0:
            return raw
        return {name: value / last_df for name, value in raw.items()}

    def apply_default_water_fail(self) -> None:
        """Stamp a default water-fail value on un-priced reservoirs.

        Computes the global default water-fail value as the **maximum**
        of every per-reservoir ``efin_cost`` already assigned (see
        :func:`gtopt_shared.water_values.default_water_fail_value`), then
        applies it as a fallback to reservoirs that carry a non-trivial
        terminal volume (``efin``) but were left **without** an
        ``efin_cost`` — so no reservoir's terminal volume slack is ever
        priced at zero (free fictitious water).

        Placement rationale: ``efin_cost`` is in ``$/hm³``, but no
        ``model_options`` field carries a global hydro water-fail default
        in that unit — ``hydro_spill_cost`` is ``$/m³`` (1e6× off).
        Rather than mis-unit a model option, the default is pushed onto
        the un-priced reservoirs directly, where the unit matches exactly.
        A no-op when no reservoir carries a positive ``efin_cost``.
        """
        reservoirs = self.planning.get("system", {}).get("reservoir_array", [])
        if not reservoirs:
            return

        assigned = [
            float(r["efin_cost"])
            for r in reservoirs
            if isinstance(r.get("efin_cost"), (int, float)) and r["efin_cost"] > 0
        ]
        if not assigned:
            return

        default_wf = default_water_fail_value(assigned)
        if default_wf <= 0.0:
            return

        # Fallback only: reservoirs with a real terminal volume but no
        # explicit per-reservoir price inherit the global default so the
        # ``vol_end + slack >= efin`` row is never free.
        patched = 0
        for r in reservoirs:
            efin = r.get("efin")
            has_cost = (
                isinstance(r.get("efin_cost"), (int, float)) and r["efin_cost"] > 0
            )
            if isinstance(efin, (int, float)) and efin > 0 and not has_cost:
                r["efin_cost"] = default_wf
                patched += 1

        if patched:
            _logger.info(
                "water-value: default water-fail %.2f $/hm³ applied to %d "
                "un-priced reservoir(s)",
                default_wf,
                patched,
            )

    def process_ror_spec(self, options: Dict[str, Any]) -> None:
        """Resolve ``--ror-as-reservoirs`` once so downstream writers share it.

        Runs before ``process_afluents`` and ``process_junctions`` so that
        the discharge parquet can un-scale promoted pasada inflows and the
        junction writer can re-use the same resolved spec without re-parsing
        the CSV.  Stores two keys on ``options``:

        * ``_ror_spec_resolved``: ``{name: RorSpec}`` from the resolver.
        * ``_pasada_unscale_map``: ``{name: 1.0/production_factor}`` for
          every promoted **pasada** central (serie centrals keep their
          physical flow and are not included).
        """
        from .ror_equivalence_parser import (  # noqa: PLC0415
            pasada_unscale_map,
            resolve_ror_reservoir_spec,
        )

        centrals = self.parser.parsed_data.get("central_parser", None)
        if not centrals:
            return

        cot = getattr(centrals, "centrals_of_type", None)
        if not cot:
            return

        # Match JunctionWriter's item filter: eligible centrals are
        # pasada+serie with bus>0 (and pasada must also be routed to the
        # hydro path — not profile/solar).
        pasada_hydro_names = options.get("_pasada_hydro_names", set())
        items: list[dict[str, Any]] = []
        for c in cot.get("serie", []):
            if c.get("bus", 0) > 0:
                items.append(c)
        for c in cot.get("pasada", []):
            if c.get("bus", 0) > 0 and c["name"] in pasada_hydro_names:
                items.append(c)
        for c in cot.get("embalse", []):
            items.append(c)

        resolved = resolve_ror_reservoir_spec(
            options,
            items,
            all_centrals=list(getattr(centrals, "centrals", None) or items),
        )
        options["_ror_spec_resolved"] = resolved
        options["_pasada_unscale_map"] = pasada_unscale_map(resolved, items)

        if resolved and options.get("expand_ror", True):
            self._dump_ror_promoted(resolved, options)

    @staticmethod
    def _dump_ror_promoted(
        resolved: Dict[str, Any],
        options: Mapping[str, Any],
    ) -> None:
        """Emit ``ror_promoted.json`` — the ``gtopt_expand ror`` audit artifact.

        Mirrors the schema produced by ``gtopt_expand.ror_expand.
        expand_ror_from_file``: ``{"promoted": [{name, vmax_hm3,
        production_factor, pmax_mw?}, ...]}``.  Skipped when
        ``--no-expand-ror`` is set or no output directory is configured.
        """
        output_dir = options.get("output_dir")
        if not output_dir:
            return

        promoted: list[dict[str, Any]] = []
        for name in sorted(resolved):
            spec = resolved[name]
            entry: dict[str, Any] = {
                "name": name,
                "vmax_hm3": spec.vmax_hm3,
                "production_factor": spec.production_factor,
            }
            if getattr(spec, "pmax_mw", None) is not None:
                entry["pmax_mw"] = spec.pmax_mw
            promoted.append(entry)

        target = Path(output_dir) / "ror_promoted.json"
        target.parent.mkdir(parents=True, exist_ok=True)
        with open(target, "w", encoding="utf-8") as fh:
            json.dump({"promoted": promoted}, fh, indent=2, sort_keys=False)
            fh.write("\n")
        _logger.info(
            "ror: audit artifact → %s (%d promoted central(s))",
            target.name,
            len(promoted),
        )

    def process_afluents(self, options: Dict[str, Any]) -> None:
        """Write affluent/discharge Parquet files for Flow elements.

        Excludes:
        - Pasada centrals with bus<=0 (isolated, no turbine).
        - Pasada centrals routed to profile mode (solar/wind) — their
          data is written to GeneratorProfile/ by the profile writer.
        """
        centrals = self.parser.parsed_data.get("central_parser", [])
        blocks = self.parser.parsed_data.get("block_parser", None)
        aflces = self.parser.parsed_data.get("aflce_parser", [])
        scenarios = self.planning["simulation"]["scenario_array"]

        # Build set of names to exclude from Flow parquet
        excluded: set[str] = set()
        cot = getattr(centrals, "centrals_of_type", None) if centrals else None
        if cot:
            for c in cot.get("pasada", []):
                if c.get("bus", 0) <= 0:
                    excluded.add(c["name"])
        # Also exclude profile-mode centrals (their data goes to GeneratorProfile/)
        profile_names = options.get("_pasada_profile_names", set())
        excluded.update(profile_names)

        if excluded and aflces:
            aflces_items = [f for f in aflces.flows if f.get("name") not in excluded]
        else:
            aflces_items = None  # use default (all)

        output_dir = Path(options["output_dir"]) if options else Path("results")
        output_dir = output_dir / "Flow"
        output_dir.mkdir(parents=True, exist_ok=True)

        aflce_writer = AflceWriter(
            aflces,
            centrals,
            blocks,
            scenarios,
            options,
            pasada_unscale_map=options.get("_pasada_unscale_map") or None,
        )

        cols = aflce_writer.to_parquet(output_dir, items=aflces_items)
        # AflceWriter applies a sparsity filter that drops central columns
        # whose flow is constant-equal-to-afluent across all active
        # scenarios.  ``process_junctions`` needs to know which uids
        # actually survived that filter — otherwise it would emit
        # ``Flow.discharge = "discharge"`` (parquet reference) for
        # filtered-out centrals and gtopt would abort with
        # ``Can't find element 'NAME:<uid>' in table 'discharge'``.
        emitted: set[int] = set()
        for c in (cols or {}).get("discharge", []):
            if isinstance(c, str) and c.startswith("uid:"):
                try:
                    emitted.add(int(c.split(":", 1)[1]))
                except ValueError:
                    pass
        # Store on the options dict so ``process_junctions`` (next stage
        # in the orchestration) can consult it from ``_get_central_flow``.
        if options is not None:
            options["_aflce_emitted_uids"] = emitted

    def process_junctions(self, options: Dict[str, Any]) -> None:
        """Build and merge the hydro junction / waterway / reservoir topology."""
        centrals = self.parser.parsed_data.get("central_parser", None)
        stages = self.parser.parsed_data.get("stage_parser", None)
        aflces = self.parser.parsed_data.get("aflce_parser", None)
        extracs = self.parser.parsed_data.get("extrac_parser", None)
        manems = self.parser.parsed_data.get("manem_parser", None)
        cenre = self.parser.parsed_data.get("cenre_parser", None)
        cenfi = self.parser.parsed_data.get("cenfi_parser", None)
        filemb = self.parser.parsed_data.get("filemb_parser", None)
        ralco = self.parser.parsed_data.get("ralco_parser", None)
        minembh = self.parser.parsed_data.get("minembh_parser", None)
        vrebemb = self.parser.parsed_data.get("vrebemb_parser", None)
        plpmat = self.parser.parsed_data.get("plpmat_parser", None)
        cenpmax = self.parser.parsed_data.get("cenpmax_parser", None)
        mance = self.parser.parsed_data.get("mance_parser", None)
        block = self.parser.parsed_data.get("block_parser", None)
        # Build the water-shortfall pricing resolver once and share it
        # with downstream writers (JunctionWriter, PminFlowRightWriter).
        # Construction is cheap (just builds lookup tables); whether it
        # actually drives prices depends on ``resolver.is_active``.
        #
        # ``cut_water_values`` carries the per-reservoir SDDP-revealed
        # marginal water value (cut LOWER BOUND from the boundary cuts).
        # When a reservoir is present there, the resolver OVERWRITES its
        # auto ``ANCHOR × lost_pf`` estimate with that value so the LP
        # uses the cut-revealed water value directly.
        water_value_resolver = WaterValueResolver(
            central_parser=centrals,
            cenre_parser=cenre,
            options=options,
            cut_water_values=self._build_cut_water_values(),
        )
        # Stash on self so other hydro phases (pmin_as_flowright) can
        # pick up the same instance instead of rebuilding.
        self._water_value_resolver = water_value_resolver
        jw = JunctionWriter(
            central_parser=centrals,
            stage_parser=stages,
            aflce_parser=aflces,
            extrac_parser=extracs,
            manem_parser=manems,
            cenre_parser=cenre,
            cenfi_parser=cenfi,
            filemb_parser=filemb,
            ralco_parser=ralco,
            minembh_parser=minembh,
            vrebemb_parser=vrebemb,
            plpmat_parser=plpmat,
            cenpmax_parser=cenpmax,
            mance_parser=mance,
            block_parser=block,
            options=self._cyclic_reservoir_options(options, centrals),
            water_value_resolver=water_value_resolver,
        )
        json_junctions = jw.to_json_array()
        # Pasadas that receive water got a junction + turbine here;
        # ``process_flow_turbines`` must not emit them again.
        options["_pasada_junction_names"] = set(jw.pasada_junction_names)
        self._record_cenpmax_check(jw.cenpmax_check_rows, options)
        # Store names of isolated centrals that were skipped (for reporting)
        skipped = getattr(jw, "_skipped_isolated", [])
        if skipped:
            self.planning["_skipped_isolated"] = skipped

        if not json_junctions:
            return

        for j in json_junctions:
            for key, val in j.items():
                # EXTEND ``flow_right_array`` so the irrigation-diversion
                # FlowRights from JunctionWriter coexist with those appended
                # by later steps (``process_pmin_flowright`` /
                # ``process_water_rights``).  Every other entity array is
                # produced solely by JunctionWriter, so a plain assignment is
                # correct there and preserves the existing behavior.
                if key == "flow_right_array" and isinstance(val, list):
                    self.planning["system"].setdefault(key, []).extend(val)
                else:
                    self.planning["system"][key] = val

    def _record_cenpmax_check(
        self, rows: List[Dict[str, Any]], options: Dict[str, Any]
    ) -> None:
        """Keep the plpcenpmax three-way check for the end of conversion.

        Writes every row to ``<output_dir>/cenpmax_check.csv`` and stores
        the binding (central, stage) summary on the planning
        (``_cenpmax_binding``), which ``plp2gtopt`` counts in the
        statistics and reports as warnings at the end.
        """
        if not rows:
            return
        summary = summarize_binding(rows)
        mode = str(options.get("cenpmax_mode") or DEFAULT_CENPMAX_MODE)
        self.planning["_cenpmax_binding"] = {
            "mode": mode,
            "pairs": len(summary),
            "messages": binding_messages(summary, mode),
        }
        out_dir = options.get("output_dir")
        if out_dir is None:
            return
        path = Path(out_dir) / "cenpmax_check.csv"
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("w", newline="", encoding="utf-8") as fh:
            writer = csv.DictWriter(fh, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)

    def _cyclic_reservoir_options(
        self, options: Dict[str, Any], centrals: Any
    ) -> Dict[str, Any]:
        """*options*, without ``--daily-cycle-reservoirs`` on plain blocks.

        A daily cycle needs stages whose blocks follow a day (see
        :func:`plain_block_stages`); else the listed reservoirs stay as in
        PLP, with a volume state, and one large warning says why.
        """
        wanted = daily_cycle_names(options.get("daily_cycle_reservoirs"))
        names = [
            str(c["name"])
            for c in (getattr(centrals, "centrals_of_type", None) or {}).get(
                "embalse", []
            )
            if reservoir_key(str(c["name"])) in wanted
        ]
        simulation = self.planning["simulation"]
        if not names or not simulation.get("stage_array"):
            return options
        stages = plain_block_stages(simulation)
        if not stages:
            return options
        _logger.warning(
            "%s",
            state_reservoirs_warning(
                names,
                stages,
                "For the daily cycle: --typical-day-volume auto (the stages "
                "need more than one block).",
            ),
        )
        return {**options, "daily_cycle_reservoirs": "none"}

    def process_water_rights(self, options: Dict[str, Any]) -> None:
        """Emit Laja / Maule Stage-2 artifacts.

        Controls Laja/Maule irrigation-agreement expansion only.  LNG
        is fully independent and handled by ``process_lng``; RoR
        promotion is orthogonal (see ``process_ror_spec``) but
        complementary — when ``--ror-as-reservoirs`` promotes
        MACHICURA, the Maule agreement gains its ``embalse`` template
        variant (see auto-detection note below).

        Gated by ``expand_water_rights`` (opt-in, default False).  When
        set, dispatches ``gtopt_expand laja|maule`` in-process against
        the already-parsed config (no ``*_dat.json`` intermediate is
        written to disk — those parser dumps would never be shipped
        anyway).  The Stage-2 entities are merged into
        ``planning["system"]``, companion ``laja.pampl`` /
        ``maule.pampl`` files are written, and per-agreement system
        fragments ``laja_water_rights.json`` / ``maule_water_rights.json``
        are emitted (these DO go into the manifest so gtopt can merge
        them alongside the main planning JSON).

        Machicura auto-detection consults both
        ``planning["system"]["reservoir_array"]`` (populated by
        ``process_junctions`` and any ``--ror-as-reservoirs`` promotion)
        AND, as a belt-and-suspenders check, the ``ror_promoted.json``
        audit file written by ``process_ror_spec``.  When ``MACHICURA``
        appears in either set, ``MauleAgreement`` picks the ``embalse``
        template variant; otherwise the ``pasada`` default.  Hand-
        authored fixtures can still pin the variant by setting
        ``cfg["machicura_model"]`` explicitly.
        """
        if not options.get("expand_water_rights", False):
            return

        output_dir = Path(options["output_dir"]) if options.get("output_dir") else None
        if output_dir is None:
            return

        # Stash for the expansion helpers (feature switches).
        self._water_rights_options = dict(options)

        stage_parser = self.parser.parsed_data.get("stage_parser")

        # When ``process_junctions`` was skipped (e.g. no hydro topology
        # but Laja/Maule agreements still requested) the
        # ``_water_value_resolver`` attribute is unset.  Build a fresh
        # one here so the auto-water-fail-cost path still works.  Same
        # pattern as ``process_pmin_flowright``.
        if getattr(self, "_water_value_resolver", None) is None:
            self._water_value_resolver = WaterValueResolver(
                central_parser=self.parser.parsed_data.get("central_parser"),
                cenre_parser=self.parser.parsed_data.get("cenre_parser"),
                options=options,
                cut_water_values=self._build_cut_water_values(),
            )

        laja_parser = self.parser.parsed_data.get("laja_parser")
        if laja_parser is not None:
            self._expand_laja(laja_parser.config, stage_parser, output_dir)

        maule_parser = self.parser.parsed_data.get("maule_parser")
        if maule_parser is not None:
            cfg = dict(maule_parser.config)
            extrac_parser = self.parser.parsed_data.get("extrac_parser")
            if extrac_parser is not None:
                cfg["extrac_entries"] = list(extrac_parser.get_all())
            self._expand_maule(cfg, stage_parser, output_dir)

    def process_lng(self, options: Dict[str, Any]) -> None:
        """Emit LNG Stage-2 expansion.

        Fully independent of ``process_water_rights``.  When
        ``expand_lng`` is True (the default), dispatches
        ``gtopt_expand lng`` against the already-parsed
        ``plpcnfgnl.dat`` config and merges the resulting
        ``lng_terminal_array`` into ``planning["system"]``.  A no-op
        when the PLP case has no ``plpcnfgnl.dat`` (no ``gnl_parser``).
        No intermediate ``lng_dat.json`` is written — parser dumps are
        never shipped.
        """
        if not options.get("expand_lng", True):
            return

        gnl_parser = self.parser.parsed_data.get("gnl_parser")
        if gnl_parser is None:
            return

        # PLP vents at CVer; gtopt never vents LNG unless the PLP legacy
        # profile (``--legacy-profile cen``) asks for PLP parity.
        self._expand_lng(
            gnl_parser.config,
            allow_venting=bool(options.get("plp_legacy", False)),
        )

    def process_pumped_storage(self, options: Dict[str, Any]) -> None:
        """Emit pumped-storage expansions from ``--pumped-storage FILE[s]``.

        For each config file in ``options["pumped_storage_files"]``,
        runs the ``gtopt_expand.pumped_storage_expand`` transform and
        merges the resulting entities into the planning JSON.  The
        per-unit artifact ``{name}.json`` is written to ``output_dir``
        wrapped as ``{"system": {...}}``.  The ``name`` comes from the
        file's ``"name"`` field (or the filename stem as fallback) and
        drives all emitted element names
        (``hydro_{name}``, ``tur_{name}``, …).

        ``vmin`` / ``vmax`` at ``0`` (or absent) fall back to the upper
        reservoir's ``emin`` / ``emax`` in plpcnfce.dat.  Requires each
        unit's ``lower_reservoir`` to be a reservoir — real embalse or
        RoR-promoted via --ror-as-reservoirs.  Raises on missing
        prerequisites.
        """
        ps_files = options.get("pumped_storage_files") or []
        if not ps_files:
            return

        output_dir = Path(options["output_dir"]) if options.get("output_dir") else None
        if output_dir is None:
            return

        from gtopt_expand.pumped_storage_expand import (  # noqa: PLC0415
            expand_pumped_storage,
        )

        central_parser = self.parser.parsed_data.get("central_parser")
        embalses = (
            central_parser.centrals_of_type.get("embalse", [])
            if central_parser is not None
            else []
        )

        def _plpcnfce_vmin_vmax(
            upper_name: str,
        ) -> tuple[float | None, float | None]:
            for c in embalses:
                if c.get("name") == upper_name:
                    vmin = float(c["emin"]) if "emin" in c else None
                    vmax = float(c["emax"]) if "emax" in c else None
                    return vmin, vmax
            return None, None

        reservoir_names = self._reservoir_names(output_dir)
        reservoirs = self.planning["system"].get("reservoir_array", [])
        reservoirs_list = list(reservoirs) if isinstance(reservoirs, list) else []

        def _resolve(
            c: Dict[str, Any], key: str, fallback: float | None
        ) -> float | None:
            val = c.get(key)
            if val is None or float(val) == 0.0:
                return fallback
            return float(val)

        for idx, params_path in enumerate(ps_files):
            path = Path(params_path)
            with open(path, "r", encoding="utf-8") as fh:
                loaded = json.load(fh)
            if not isinstance(loaded, dict):
                raise ValueError(
                    f"--pumped-storage {path}: expected a JSON object, "
                    f"got {type(loaded).__name__}"
                )
            cfg: Dict[str, Any] = dict(loaded)

            # Unit name: config wins, then filename stem.
            unit_name = str(cfg.get("name") or path.stem).strip()
            if not unit_name:
                raise ValueError(
                    f"--pumped-storage {path}: unit 'name' cannot be empty"
                )
            cfg["name"] = unit_name

            # Backfill vmin/vmax from plpcnfce.dat when the user left
            # them at 0 (or absent).  The upper reservoir drives the
            # PF curve; default to COLBUN for backwards compatibility
            # with the HB Maule workflow.
            upper_name = str(cfg.get("upper_reservoir") or "COLBUN")
            plp_vmin, plp_vmax = _plpcnfce_vmin_vmax(upper_name)

            resolved_vmin = _resolve(cfg, "vmin", plp_vmin)
            resolved_vmax = _resolve(cfg, "vmax", plp_vmax)
            if resolved_vmin is None or resolved_vmax is None:
                raise ValueError(
                    f"pumped-storage '{unit_name}' needs upper reservoir "
                    f"'{upper_name}' vmin/vmax: not provided in "
                    f"{path} and no '{upper_name}' embalse found in "
                    f"plpcnfce.dat"
                )
            cfg["vmin"] = resolved_vmin
            cfg["vmax"] = resolved_vmax

            entities = expand_pumped_storage(
                config=cfg,
                name=unit_name,
                reservoirs=reservoirs_list,
                reservoir_names=reservoir_names,
                uid_start=900_000 + idx * 16,
            )

            target = output_dir / f"{unit_name}.json"
            with open(target, "w", encoding="utf-8") as fh:
                json.dump({"system": entities}, fh, indent=2, sort_keys=False)
                fh.write("\n")

            self._merge_entities(entities)
            _logger.info(
                "pumped_storage: emitted '%s' + %s.json "
                "(2 waterways, 1 turbine, 1 pump, 1 RPF)",
                unit_name,
                unit_name,
            )

    def _merge_entities(self, entities: Mapping[str, Any]) -> None:
        """Merge gtopt_expand entity arrays into ``planning["system"]``.

        ``*_array`` keys are appended (so Laja and Maule can contribute
        to the same ``flow_right_array`` / ``volume_right_array`` /
        ``user_constraint_array``).  Singular ``user_constraint_file``
        strings are aggregated into the plural ``user_constraint_files``
        list because each agreement emits its own ``.pampl`` and gtopt
        accepts multiple files via that plural field.
        """
        system = self.planning["system"]
        for key, val in entities.items():
            if key == "user_constraint_file":
                system.setdefault("user_constraint_files", []).append(val)
            elif isinstance(val, list) and key.endswith("_array"):
                system.setdefault(key, []).extend(val)
            else:
                system[key] = val

    def _reservoir_names(self, output_dir: Path | None = None) -> set[str]:
        """Return reservoir names currently known to the writer.

        Includes:

        * Names in ``planning["system"]["reservoir_array"]`` (populated
          by ``process_junctions`` and any ``--ror-as-reservoirs``
          promotion).
        * When ``output_dir`` is given and ``ror_promoted.json`` exists
          in it, the promoted names from that audit file.  This covers
          Stage-2-only runs where ``process_junctions`` has not yet
          mutated ``planning["system"]``.
        """
        names = {
            r.get("name", "")
            for r in self.planning["system"].get("reservoir_array", [])
            if r.get("name")
        }
        if output_dir is not None:
            audit = Path(output_dir) / "ror_promoted.json"
            if audit.exists():
                try:
                    data = json.loads(audit.read_text(encoding="utf-8"))
                except (OSError, json.JSONDecodeError):
                    data = {}
                for entry in data.get("promoted", []):
                    name = entry.get("name") if isinstance(entry, dict) else None
                    if name:
                        names.add(name)
        return names

    @staticmethod
    def _dump_water_rights_fragment(
        tag: str, entities: Mapping[str, Any], output_dir: Path
    ) -> Path | None:
        """Write a per-agreement ``<tag>_water_rights.json`` system fragment.

        The fragment mirrors the manifest-mergeable structure
        ``{"system": {...entity arrays..., "user_constraint_files": [...]}}``
        so gtopt can load it directly via the planning-file merge path.
        Returns the path written, or None if ``entities`` is empty.
        """
        if not entities:
            return None
        system: Dict[str, Any] = {}
        for key, val in entities.items():
            if key == "user_constraint_file":
                system.setdefault("user_constraint_files", []).append(val)
            elif isinstance(val, list) and key.endswith("_array"):
                system.setdefault(key, []).extend(val)
            else:
                system[key] = val
        target = output_dir / f"{tag}_water_rights.json"
        with open(target, "w", encoding="utf-8") as fh:
            json.dump({"system": sanitize_inf(system)}, fh, indent=2, sort_keys=False)
            fh.write("\n")
        return target

    def _register_agreement(self, tag: str, entities: Mapping[str, Any]) -> None:
        """Remember the entities of agreement *tag* for its file pair.

        The entities stay merged into ``planning["system"]`` for the rest
        of the conversion (later steps read and adjust them); ``write()``
        moves them into ``<tag>_water_rights.json`` at the very end
        (:meth:`split_agreement_fragments`).
        """
        frags = getattr(self, "_agreement_fragments", None)
        if frags is None:
            frags = {}
            self._agreement_fragments = frags
        frags[tag] = dict(entities)

    def agreement_case_files(self) -> List[str]:
        """Basenames of the agreement file pairs the case emits, in order.

        ``<tag>_water_rights.json`` then its ``<tag>.pampl`` (when the
        agreement has rules) for every expanded agreement; empty when no
        agreement was expanded.
        """
        out: List[str] = []
        for tag, entities in (
            getattr(self, "_agreement_fragments", None) or {}
        ).items():
            out.append(f"{tag}_water_rights.json")
            pampl = entities.get("user_constraint_file")
            if pampl:
                out.append(Path(str(pampl)).name)
        return out

    def split_agreement_fragments(
        self,
        planning: Mapping[str, Any],
        main_dir: Path,
        output_dir: Path,
    ) -> Dict[str, Any]:
        """Encapsulate every expanded agreement in its own file pair.

        Moves the agreement's elements (its ``flow_right_array`` /
        ``volume_right_array`` entries and its ``.pampl`` entry of
        ``user_constraint_files``) out of the main system into
        ``<output_dir>/<tag>_water_rights.json`` (written here), and lists
        those fragments in the main system's ``system_files`` (relative to
        *main_dir*, the directory of the main JSON; absolute when the
        fragments live elsewhere).  Returns the main document — a copy:
        *planning* (the full in-memory case, still read by the
        post-conversion checks) is not modified.  References go from the
        agreement files to the main system only, so dropping a pair (a
        cascade level's ``exclude_files``) leaves a complete case.
        """
        frags = getattr(self, "_agreement_fragments", None) or {}
        if not frags:
            return dict(planning)
        system = dict(planning.get("system", {}))
        system_files = list(system.get("system_files") or [])
        for tag, entities in frags.items():
            fragment = take_agreement_entities(system, entities)
            target = self._dump_water_rights_fragment(tag, fragment, output_dir)
            if target is None:
                continue
            same_dir = Path(target).parent.resolve() == Path(main_dir).resolve()
            system_files.append(target.name if same_dir else str(target.resolve()))
        if system_files:
            system["system_files"] = system_files
        main = dict(planning)
        main["system"] = system
        return main

    def _require_irrigation_refs(
        self,
        cfg: Dict[str, Any],
        agreement: str,
        anchors: Dict[str, str],
    ) -> None:
        """Fail LOUDLY when a coupling reference could not be resolved.

        A silent fallback here would leave the irrigation agreement
        quietly un-anchored — floating rights, fictional deliveries —
        which is far worse than aborting the conversion.  Raises
        ``ValueError`` naming the missing element, what was searched,
        and the two escape hatches (fix the topology, or disable the
        coupling explicitly).
        """
        remedy = (
            "  Fix the topology (rename the central/waterway/junction), "
            "or disable explicitly with --no-irrigation-couplings / "
            "`enable_physical_anchoring: false` in the canonical JSON."
        )
        for key, central in anchors.items():
            if key not in cfg:
                raise ValueError(
                    f"{agreement}: no generation flow found for central "
                    f"{central!r} — searched a turbine named {central!r} "
                    f"(flow-mode or via its waterway) and waterways "
                    f"'{central}_gen[_*]'.  The {key} anchor cannot be "
                    f"emitted and the rights partition would silently "
                    f"float free of the dispatch." + remedy
                )
        for district in cfg.get("districts", []):
            name = str(district.get("name", ""))
            if "anchor_flow_right" in district or "anchor_junction" in district:
                continue
            raise ValueError(
                f"{agreement}: district {name!r} has no physical "
                f"offtake in the topology — searched a "
                f"'{name}_irrigation_right' diversion FlowRight and a "
                f"junction named {name!r}.  Its deliveries would be "
                f"fictional (soft sink)." + remedy
            )

    def _inject_irrigation_model(self, cfg: Dict[str, Any]) -> None:
        """Stamp ``--irrigation-model`` / ``--irrigation-option`` on *cfg*.

        Values already in the canonical config (hand-authored) win over
        the command line only when the command line leaves them unset.
        """
        opts = self._wr_options()
        model = opts.get("irrigation_model")
        if model is not None:
            cfg["irrigation_model"] = model
        overrides = opts.get("irrigation_options") or {}
        if overrides:
            merged = dict(cfg.get("irrigation_options") or {})
            merged.update(overrides)
            cfg["irrigation_options"] = merged
        # --irrigation-sign-form (explicit) or the --method that picks it.
        if opts.get("irrigation_sign_form") is not None:
            cfg["irrigation_sign_form"] = opts["irrigation_sign_form"]
        if opts.get("method") is not None:
            cfg.setdefault("method", opts["method"])
        self._forbid_hydro_use_value(cfg)

    def _default_storage_cap_margin(self) -> None:
        """Default ``model_options.storage_cap_margin`` of an agreement case.

        A full lake or right would leave its water value undetermined in the
        SDDP cuts.  ``--storage-cap-margin`` (0 = exact caps) wins; cases
        without a Laja / Maule agreement keep the gtopt default (0).
        """
        options = self.planning.setdefault("options", {})
        options.setdefault("model_options", {}).setdefault(
            "storage_cap_margin", IRRIGATION_STORAGE_CAP_MARGIN
        )

    def _default_fcut_inward_margin(self) -> None:
        """Default ``sddp_options.fcut_inward_margin`` of an agreement case.

        The agreements chain feasibility cuts over many stages.  A cut on
        the exact edge leaves the next trial state a solver tolerance short,
        each backtrack gains less than the one before, and the SDDP drops
        the scene for an excess of 1e-7.  A monolithic case has no SDDP
        block and stays as it is.
        """
        options = self.planning.setdefault("options", {})
        for block in (options, options.get("cascade_options") or {}):
            sddp = block.get("sddp_options")
            if sddp is not None:
                sddp.setdefault("fcut_inward_margin", IRRIGATION_FCUT_INWARD_MARGIN)

    def _stage_discount_factors(self) -> list[float] | None:
        """Discount factor of every planning stage (None before stages)."""
        stages = (self.planning.get("simulation") or {}).get("stage_array")
        if not stages:
            return None
        return [float(st.get("discount_factor", 1.0) or 1.0) for st in stages]

    def _forbid_hydro_use_value(self, cfg: Dict[str, Any]) -> None:
        """Refuse a global ``hydro_use_value`` under balance_cost.

        gtopt applies ``model_options.hydro_use_value`` as a REWARD on
        every FlowRight with a ``junction_a`` (district retiros, savings
        returns): a reward on agreement rights breaks the balance_cost
        guarantee that every objective term is a cost.
        """
        from gtopt_expand import irrigation_model  # noqa: PLC0415

        if irrigation_model.resolve_sign_form(cfg) != irrigation_model.BALANCE_COST:
            return
        sources = (
            (self._wr_options().get("model_options") or {}),
            ((self.planning.get("options") or {}).get("model_options") or {}),
        )
        for model_opts in sources:
            value = model_opts.get("hydro_use_value")
            if value not in (None, 0, 0.0):
                raise ValueError(
                    "irrigation_sign_form = balance_cost forbids a global"
                    f" model_options.hydro_use_value ({value!r}): it rewards"
                    " the agreement rights; unset it or use"
                    " --irrigation-sign-form legacy"
                )

    def _irrigation_couplings_enabled(self, cfg: Dict[str, Any]) -> bool:
        """Master switch for the physical-coupling features.

        ``--no-irrigation-couplings`` (or ``irrigation_couplings:
        false`` in the options) reverts the agreements to the legacy
        uncoupled shape: no partition/district anchors, no ledger
        linkage, no attribution cap, no netted targets.  The granular
        per-feature keys (``enable_physical_anchoring``,
        ``enable_ledger_linkage``, ``enable_attribution_cap``,
        ``enable_netted_targets``) can also be set individually in the
        canonical laja/maule JSON.
        """
        enabled = bool(self._wr_options().get("irrigation_couplings", True))
        if not enabled:
            for key in (
                "enable_physical_anchoring",
                "enable_ledger_linkage",
                "enable_attribution_cap",
                "enable_netted_targets",
            ):
                cfg[key] = False
        return enabled

    def _wr_options(self) -> Dict[str, Any]:
        """Options dict used by process_water_rights (may be absent in
        unit-test paths)."""
        return getattr(self, "_water_rights_options", {}) or {}

    def _anchor_flow_ref(self, central: str) -> str | None:
        """Resolve the PAMPL reference for *central*'s turbined flow.

        PLP anchors the rights partitions to the central's physical
        generation column (``-qg37 + l_qdr + l_qde + l_qdm + l_qga = 0``,
        genpdlajam.f:70-76; genpdmaule.f:75-103).  The converted gtopt
        topology represents that flow either as

        * a **flow-mode turbine** named after the central (ELTORO,
          CIPRESES: ``junction_a``/``junction_b`` set, no ``waterway``),
          referenced as ``turbine('<central>').flow``, or
        * a **generation waterway** ``{central}_gen_{src}_{dst}``
          (LMAULE), referenced as ``waterway('<name>').flow``.

        Spill (``_ver``) arcs are DELIBERATELY never resolved: charging
        spilled water to a rights category would let the LP monetise
        spills through the rights costs/rewards, contrary to the
        agreements' intent.

        Returns the reference fragment, or ``None`` when the central has
        no recognizable generation flow in the merged system.
        """
        system = self.planning["system"]
        central_l = central.lower()

        # 1. Turbine named after the central: flow-mode turbines carry
        #    their own flow column; waterway-connected turbines route
        #    through their waterway's flow.
        for turbine in system.get("turbine_array", []):
            tname = str(turbine.get("name", ""))
            if tname.lower() != central_l:
                continue
            waterway = turbine.get("waterway")
            if not waterway:
                return f"turbine('{tname}').flow"
            for ww in system.get("waterway_array", []):
                if (
                    str(ww.get("name", "")) == str(waterway)
                    or ww.get("uid") == waterway
                ):
                    wname = str(ww.get("name", ""))
                    return f"waterway('{wname}').flow"
        # 2. Generation waterway: `{central}_gen_{src}_{dst}` or the
        #    plain `{central}_gen` spelling (case-insensitive).
        for ww in system.get("waterway_array", []):
            name = str(ww.get("name", ""))
            name_l = name.lower()
            if name_l == f"{central_l}_gen" or name_l.startswith(f"{central_l}_gen_"):
                return f"waterway('{name}').flow"
        return None

    def _spill_flow_ref(self, central: str) -> str | None:
        """PAMPL reference of *central*'s spill arc, or ``None``.

        The ``{central}_ver_{src}_{dst}`` waterway (PLP vertimiento).
        Used only by the ``anchor_spill = generation_spill`` irrigation
        variant (PLP charges ``qg + qv`` to the Maule partitions,
        genpdmaule.f:75-103); the agreement form never resolves it.
        """
        central_l = central.lower()
        for ww in self.planning["system"].get("waterway_array", []):
            name = str(ww.get("name", ""))
            name_l = name.lower()
            if name_l == f"{central_l}_ver" or name_l.startswith(f"{central_l}_ver_"):
                return f"waterway('{name}').flow"
        return None

    def _outlet_flow_ref(self, central: str) -> str | None:
        """``waterway('<central>_outlet').flow`` when the bottom outlet of
        ``--cipreses-outlet river|capped`` exists, else ``None``."""
        name = f"{central}_outlet"
        for ww in self.planning["system"].get("waterway_array", []):
            if str(ww.get("name", "")) == name:
                return f"waterway('{name}').flow"
        return None

    def _outlet_capacity(self, central: str) -> float | None:
        """``fmax`` [m3/s] of ``<central>_outlet`` (the tunnel capacity
        the turbine and the drain valve share), else ``None``."""
        name = f"{central}_outlet"
        for ww in self.planning["system"].get("waterway_array", []):
            if str(ww.get("name", "")) == name:
                fmax = ww.get("fmax")
                return float(fmax) if isinstance(fmax, (int, float)) else None
        return None

    def _reservoir_drain_ref(self, central: str) -> str | None:
        """``reservoir('<central>').drain`` when that reservoir has a
        spill column (``spill_junction``, or a ``spillway_cost`` without
        a non-positive ``spillway_capacity``), else ``None``."""
        for rsv in self.planning["system"].get("reservoir_array", []):
            if str(rsv.get("name", "")) != central:
                continue
            cap = rsv.get("spillway_capacity")
            has_spill = bool(rsv.get("spill_junction")) or (
                rsv.get("spillway_cost") is not None
                and not (isinstance(cap, (int, float)) and cap <= 0)
            )
            return f"reservoir('{central}').drain" if has_spill else None
        return None

    def _inject_spill_refs(self, cfg: Dict[str, Any], anchors: Dict[str, str]) -> None:
        """Add the spill references of the PLP ``generation_spill`` anchor."""
        for key, central in anchors.items():
            ref = self._spill_flow_ref(central)
            if ref is not None:
                cfg[key] = ref

    def _anchor_waterway_fmax(self, ref: str) -> float | None:
        """Scalar ``fmax`` of the waterway named in an anchor reference.

        ``ref`` is a fragment produced by :meth:`_anchor_flow_ref`
        (``waterway('<name>').flow``).  Returns ``None`` for turbine
        references, unknown waterways or non-scalar (parquet-scheduled)
        bounds.
        """
        prefix = "waterway('"
        if not ref.startswith(prefix):
            return None
        name = ref[len(prefix) :].split("'", 1)[0]
        for ww in self.planning["system"].get("waterway_array", []):
            if str(ww.get("name", "")) != name:
                continue
            fmax = ww.get("fmax")
            if isinstance(fmax, (int, float)) and not isinstance(fmax, bool):
                return float(fmax)
            return None
        return None

    def _inject_anchor_refs(self, cfg: Dict[str, Any], anchors: Dict[str, str]) -> None:
        """Add resolved anchor flow references to the agreement config.

        ``anchors`` maps config keys to central names; each resolved
        PAMPL fragment is stored under its key so the ``.tampl``
        templates emit the anchoring constraints only when the physical
        flow exists (hand-authored standalone configs simply omit the
        keys).
        """
        for key, central in anchors.items():
            ref = self._anchor_flow_ref(central)
            if ref is not None:
                cfg[key] = ref
            else:
                _logger.info(
                    "irrigation anchor: no generation flow found for"
                    " central %r — the %s anchor constraint will not be"
                    " emitted",
                    central,
                    key,
                )

    def _hoya_inter_stage_means(
        self, names: List[str], *, every_hydrology: bool = False
    ) -> List[float] | Dict[str, Any] | None:
        """Duration-weighted stage means of the hoya-intermedia inflows.

        Mirrors PLP's ``QAfluEtaM``/``GetQsLajaM`` (genpdlajam.f:370-446):
        for each stage, the block-duration-weighted mean of the summed
        natural inflows of the intermediate-basin centrals (ABANICO,
        ANTUCO, CANECOL, TUCAPEL), in the hydrology of each forward
        scenario.

        Returns a per-stage list (stage 1 first), a dict with
        ``by_scenario`` when there are several, or ``None`` when the
        aflce/block data is unavailable (the agreement then falls back
        to the gross district cap).  ``every_hydrology``: ``by_scenario``
        has one list per column of plpaflce.dat, simulated or not.
        """
        aflce = self.parser.parsed_data.get("aflce_parser")
        blocks = self.parser.parsed_data.get("block_parser")
        if aflce is None or blocks is None or not names:
            return None
        per_stage: Dict[int, List[tuple[int, float]]] = {}
        for blk in blocks.blocks:
            per_stage.setdefault(int(blk["stage"]), []).append(
                (int(blk["number"]), float(blk["duration"]))
            )
        if not per_stage:
            return None
        # Per-central per-block flows for EVERY hydrology column —
        # scenario-dimensioned qdefm uses one series per forward
        # scenario (each references a PLP hydrology).
        flows_by_name: Dict[str, Dict[int, List[float]]] = {}
        num_h = 1
        for name in names:
            entry = aflce.get_flow_by_name(str(name))
            if entry is not None:
                num_h = max(num_h, int(entry.get("num_hydrologies", 1)))
                flows_by_name[str(name)] = {
                    int(b): [float(x) for x in f]
                    for b, f in zip(entry["block"], entry["flow"])
                }
        if not flows_by_name:
            return None

        def stage_means(h_idx: int, by_stage: Mapping[int, int]) -> List[float]:
            means: List[float] = []
            for stage_num in sorted(per_stage):
                total_dur = 0.0
                acc = 0.0
                column = by_stage.get(stage_num, h_idx)
                for blk_num, dur in per_stage[stage_num]:
                    q = 0.0
                    for fb in flows_by_name.values():
                        row = fb.get(blk_num)
                        if row is not None:
                            q += row[min(column, len(row) - 1)]
                    acc += dur * q
                    total_dur += dur
                means.append(acc / total_dur if total_dur > 0 else 0.0)
            return means

        if every_hydrology:
            return {
                "first": stage_means(0, {}),
                "by_scenario": [stage_means(h, {}) for h in range(num_h)],
            }

        # Map the emitted forward scenarios to hydrology columns, as
        # AflceWriter does: the scenario carries the 0-based column of its
        # first stage, plpidsim.dat advances it every January.
        stage_maps = (self.options or {}).get("_hydrology_stage_maps") or {}
        scenarios = self._forward_scenarios()
        by_scenario: List[List[float]] = []
        for sc in scenarios:
            h = sc.get("hydrology")
            h_idx = int(h) if isinstance(h, (int, float)) and int(h) >= 0 else 0
            by_scenario.append(
                stage_means(min(h_idx, num_h - 1), stage_maps.get(sc.get("uid")) or {})
            )
        if not by_scenario:
            by_scenario = [stage_means(0, {})]
        if len(by_scenario) > 1:
            return {"first": by_scenario[0], "by_scenario": by_scenario}
        return by_scenario[0]

    def _inject_seepage_ref(self, cfg: Dict[str, Any], central: str) -> None:
        """Reference the central's ReservoirSeepage element for the cap.

        The seepage elements are PHYSICAL, agreement-independent parts
        of the base topology (one per relevant reservoir, from
        plpfilemb.dat); the agreements only READ them, referenced
        directly as gtopt elements (`seepage('<name>').flow` in
        PAMPL).  Injects:

        * ``seepage_ref`` — the element name, and
        * ``seepage_flow_ub`` — its piecewise evaluated at the
          reservoir's ``emax`` (the maximum possible seepage flow,
          used to keep the seepage-aware cap row feasible out of
          season), and
        * ``filtration_segments`` — the piecewise curve itself, which
          the Laja qdefm netting evaluates at the stage-initial lake
          volume (``laja_qfilt`` carrier bound_rule).

        Skipped (static-filtration fallback) when the central has no
        seepage element in the merged system.
        """
        system = self.planning["system"]
        seepages = {
            str(e.get("reservoir", "")): e
            for e in system.get("reservoir_seepage_array", [])
        }
        entity = seepages.get(central)
        if entity is None:
            _logger.warning(
                "irrigation: no ReservoirSeepage element for central %r — "
                "the attribution cap falls back to the STATIC filtration "
                "approximation (QFiltLaja = QFiltHist).  This is a "
                "documented modeling fallback, not a dangling reference.",
                central,
            )
            return
        emax = 0.0
        for rsv in system.get("reservoir_array", []):
            if str(rsv.get("name", "")) == central:
                raw = rsv.get("emax", 0.0)
                emax = float(raw) if isinstance(raw, (int, float)) else 0.0
                break
        segments = entity.get("segments") or [
            {
                "volume": 0.0,
                "slope": float(entity.get("slope", 0.0)),
                "constant": float(entity.get("constant", 0.0)),
            }
        ]
        active = segments[0]
        for seg in segments:
            if float(seg.get("volume", 0.0)) <= emax:
                active = seg
        qf_ub = (
            float(active.get("constant", 0.0)) + float(active.get("slope", 0.0)) * emax
        )
        cfg["seepage_ref"] = str(entity.get("name", ""))
        cfg["seepage_flow_ub"] = max(qf_ub, 0.0)
        # The seepage curve itself: the Laja qdefm netting evaluates it
        # NUMERICALLY at the stage-initial lake volume (PLP FiltVals)
        # through the laja_qfilt carrier's bound_rule.  The agreement
        # reads PLP's own plpfilemb.dat curve, never the physical
        # element's segments: --seepage-fix adjust / --seepage-anchor
        # may move those breakpoints for the LP, and the agreement's
        # filtration must not inherit another structure's breakpoints.
        raw = self._raw_seepage_segments(central)
        cfg["filtration_segments"] = [
            {
                "volume": float(seg.get("volume", 0.0)),
                "slope": float(seg.get("slope", 0.0)),
                "constant": float(seg.get("constant", 0.0)),
            }
            for seg in (raw or segments)
        ]

    def _inject_lake_floor(
        self, cfg: Dict[str, Any], lake: str, output_dir: Path
    ) -> None:
        """Volume *lake* must hold at the end of each stage [hm³].

        ``laja_floor_stages``: the least volume from which the hard minimum
        volumes (``plpmanem.dat``) of the later stages are met with no
        release, in every hydrology of the case followed on its own.
        Irrigation takes water above it only, so a required delivery never
        makes a later stage infeasible.
        """
        system = self.planning["system"]
        reservoir = next(
            (r for r in system.get("reservoir_array", []) if r.get("name") == lake),
            None,
        )
        if reservoir is None:
            return
        flow = next(
            (f for f in system.get("flow_array", []) if f.get("junction") == lake),
            None,
        )
        if flow is not None:
            cfg["inflow_ref_laja"] = str(flow["name"])
        sim = self.planning.get("simulation", {})
        blocks = sim.get("block_array", [])
        emin: Any = reservoir.get("emin", 0.0)
        by_block: Dict[int, float] = {}
        if isinstance(emin, str):
            table = pd.read_parquet(output_dir / "Reservoir" / f"{emin}.parquet")
            table = table[table["uid"] == reservoir["uid"]]
            by_block = dict(zip(table["block"].astype(int), table["value"]))
            emin = 0.0
        elif not isinstance(emin, (int, float)):
            return
        aflce = self.parser.parsed_data.get("aflce_parser", None)
        series = aflce.get_flow_by_name(lake) if aflce else None
        rows = (
            {int(b): row for b, row in zip(series["block"], series["flow"])}
            if series
            else {}
        )
        segments = cfg.get("filtration_segments") or []
        floors: list[float] = []
        # At the end of the stage, one value per hydrology, back in time.
        need = np.zeros(1)
        for stage in reversed(sim.get("stage_array", [])):
            first = int(stage.get("first_block", 0))
            count = int(stage.get("count_block", -1))
            mine = blocks[first:] if count < 0 else blocks[first : first + count]
            uids = [int(b["uid"]) for b in mine]
            hours = [float(b["duration"]) for b in mine]
            lows = [by_block.get(u, float(emin)) for u in uids]
            need = np.maximum(need, lows[-1])
            floors.append(float(need.max()))
            inflow = np.zeros(1)
            if all(u in rows for u in uids):
                inflow = np.asarray(
                    sum(rows[u] * h for u, h in zip(uids, hours)) / sum(hours),
                    dtype=float,
                )
            leak = np.array(
                [seepage_value(segments, v) if segments else 0.0 for v in need]
            )
            net = (inflow - leak) * HM3_PER_M3S_H * sum(hours)
            need = np.maximum(need - net, max(lows))
        cfg["laja_floor_stages"] = floors[::-1]

    def _raw_seepage_segments(self, embalse: str) -> list[Dict[str, Any]] | None:
        """plpfilemb.dat segments of @p embalse as read (no converter
        fix), or ``None`` when the file has no entry for it."""
        filemb = self.parser.parsed_data.get("filemb_parser", None)
        if filemb is None or not embalse:
            return None
        entry = filemb.get_seepage_by_embalse(embalse)
        segs = (entry or {}).get("segments")
        return list(segs) if segs else None

    def _inject_district_anchors(self, cfg: Dict[str, Any]) -> None:
        """Anchor agreement districts to their physical diversion offtakes.

        JunctionWriter synthesizes a consumptive
        ``{central}_irrigation_right`` FlowRight at each irrigation
        diversion central (serie transit, ``ser_ver > 0``) — the gtopt
        image of PLP's per-retiro node term ``+l_qriK``
        (genpdlajam.f:101-115, CEN informe p.24).  For each agreement
        district whose diversion exists:

        * ``anchor_flow_right`` is stamped on the district dict — the
          agreement then emits ``dist_anclaje_*`` constraints equating
          the physical offtake to the sum of the district's category
          FlowRights (and drops the categories' own junction refs);
        * when the district has an ``injection`` central (PLP
          ``ICenInyRiego``, ``-1`` in its node balance), the diversion
          is switched to CARRY mode (``junction_b`` + ``consumptive:
          false``): the withdrawal returns to the river at the
          injection node (RieSaltos -> LAJA_I) instead of vanishing.
        """
        system = self.planning["system"]
        frs = {str(fr.get("name", "")): fr for fr in system.get("flow_right_array", [])}
        junctions = {str(j.get("name", "")) for j in system.get("junction_array", [])}
        cfg["districts"] = [dict(d) for d in cfg.get("districts", [])]
        for district in cfg["districts"]:
            name = str(district.get("name", ""))
            anchor = f"{name}_irrigation_right"
            entity = frs.get(anchor)
            if entity is not None:
                district["anchor_flow_right"] = anchor
                if isinstance(entity.get("fmax"), (int, float)):
                    district["anchor_capacity"] = float(entity["fmax"])
                if self._offtakes_available(cfg):
                    # fmin 0 and no target: the cost never applied.
                    entity.pop("fcost", None)
                injection = district.get("injection")
                if injection:
                    entity["junction_b"] = injection
                    entity["consumptive"] = False
            elif name in junctions:
                # Pure irrigation withdrawal — no central involved
                # (e.g. RieTucapel): the district's category FlowRights
                # withdraw consumptively at the district's own junction.
                district["anchor_junction"] = name

    @staticmethod
    def _offtakes_available(cfg: Mapping[str, Any]) -> bool:
        """``offtake_requirement = available`` (gtopt_expand.irrigation_model)."""
        from gtopt_expand import irrigation_model  # noqa: PLC0415

        return (
            irrigation_model.resolve(cfg)["offtake_requirement"] == "available"
            and irrigation_model.resolve_sign_form(cfg) == irrigation_model.BALANCE_COST
        )

    def _central_out_stages(self, name: str) -> list[int]:
        """Stages (1-based) with a block where *name* has Pmax 0 (plpmance)."""
        parsed = getattr(getattr(self, "parser", None), "parsed_data", None) or {}
        mance_parser = parsed.get("mance_parser")
        mance = mance_parser.get_mance_by_name(name) if mance_parser else None
        if not mance:
            return []
        out = {
            int(b)
            for b, v in zip(mance.get("block", []), mance.get("pmax", []))
            if float(v) <= 0.0
        }
        sim = self.planning.get("simulation", {})
        blocks = [int(b["uid"]) for b in sim.get("block_array", [])]
        stages = []
        for number, stage in enumerate(sim.get("stage_array", []), start=1):
            first = int(stage.get("first_block", 0))
            count = int(stage.get("count_block", -1))
            last = len(blocks) if count < 0 else first + count
            if out.intersection(blocks[first:last]):
                stages.append(number)
        return stages

    def _central_flow_caps(self, name: str) -> list[float]:
        """Smallest turbine flow capacity of *name* in each stage [m³/s].

        ``Pmax / Rendi``, with the ``plpmance.dat`` maintenance; empty when
        the turbine or its generator is not in the case.
        """
        system = self.planning["system"]
        turbine = next(
            (t for t in system.get("turbine_array", []) if t.get("name") == name), None
        )
        parsed = getattr(getattr(self, "parser", None), "parsed_data", None) or {}
        central_parser = parsed.get("central_parser")
        central = central_parser.get_central_by_name(name) if central_parser else None
        rate = (turbine or {}).get("production_factor")
        if not central or not isinstance(rate, (int, float)) or rate <= 0.0:
            return []
        base = float(central.get("pmax", 0.0) or 0.0)
        mance_parser = parsed.get("mance_parser")
        mance = mance_parser.get_mance_by_name(name) if mance_parser else None
        by_block = (
            {
                int(b): float(v)
                for b, v in zip(mance.get("block", []), mance.get("pmax", []))
            }
            if mance
            else {}
        )
        sim = self.planning.get("simulation", {})
        blocks = [int(b["uid"]) for b in sim.get("block_array", [])]
        caps = []
        for stage in sim.get("stage_array", []):
            first = int(stage.get("first_block", 0))
            count = int(stage.get("count_block", -1))
            last = len(blocks) if count < 0 else first + count
            pmax = min(
                (by_block.get(b, base) for b in blocks[first:last]), default=base
            )
            caps.append(pmax / float(rate))
        return caps

    def _inject_district_sources(self, cfg: Dict[str, Any], plant: str = "") -> None:
        """Natural inflows above every offtake, and whether *plant* feeds it.

        Walks up the waterways, turbines and carried offtakes from the
        offtake junction.  ``upstream_flow_refs``: the Flow elements above
        it, lakes left out (their water is stored).  ``fed_by_colbun``: every
        way down from an inflow or a lake goes through the turbine *plant*.
        """
        system = self.planning["system"]
        incoming: Dict[str, list[Dict[str, Any]]] = {}
        for key in ("waterway_array", "turbine_array"):
            for arc in system.get(key, []):
                if arc.get("junction_a") and arc.get("junction_b"):
                    incoming.setdefault(str(arc["junction_b"]), []).append(
                        {**arc, "_turbine": key == "turbine_array"}
                    )
        inflows: Dict[str, list[str]] = {}
        for flow in system.get("flow_array", []):
            inflows.setdefault(str(flow.get("junction", "")), []).append(
                str(flow["name"])
            )
        lakes = {str(r.get("junction", "")) for r in system.get("reservoir_array", [])}

        def above(node: str, closed: str) -> tuple[list[str], bool]:
            """``(inflows, a lake or an inflow is reached)``."""
            found: list[str] = []
            reached = False
            seen: set[str] = set()
            todo = [node]
            while todo:
                here = todo.pop()
                if here in seen:
                    continue
                seen.add(here)
                if here in lakes:
                    reached = True
                    continue
                found += inflows.get(here, [])
                for arc in incoming.get(here, []):
                    if arc["_turbine"] and closed and arc.get("name") == closed:
                        continue
                    todo.append(str(arc["junction_a"]))
            return found, reached or bool(found)

        for district in cfg.get("districts", []):
            node = str(district.get("anchor_junction") or district.get("name", ""))
            flows, reached = above(node, "")
            if flows:
                district["upstream_flow_refs"] = flows
            if plant and reached and not above(node, plant)[1]:
                district["fed_by_colbun"] = True

    def _inject_district_rivers(self, cfg: Dict[str, Any]) -> None:
        """River and canal of the offtakes fed only by their own river.

        Walks up from the offtake junction while each junction has one
        incoming waterway, to the first one with a natural inflow.  Sets
        ``river_flow_refs`` (its Flow elements) and ``canal_fmax`` (the
        smallest capacity on the way, m³/s).  Nothing is set when the way
        reaches a reservoir, forks, or has a capacity that is not a number.
        """
        system = self.planning["system"]
        arcs = [
            *system.get("waterway_array", []),
            *system.get("turbine_array", []),
        ]
        incoming: Dict[str, list[Dict[str, Any]]] = {}
        for arc in arcs:
            if arc.get("junction_b") is not None:
                incoming.setdefault(str(arc["junction_b"]), []).append(arc)
        inflows: Dict[str, list[str]] = {}
        for flow in system.get("flow_array", []):
            inflows.setdefault(str(flow.get("junction", "")), []).append(
                str(flow["name"])
            )
        lakes = {str(r.get("junction", "")) for r in system.get("reservoir_array", [])}
        for district in cfg.get("districts", []):
            node = str(district.get("anchor_junction") or "")
            seen: set[str] = set()
            caps: list[float] = []
            while node and node not in seen and node not in lakes:
                seen.add(node)
                if node in inflows:
                    if caps:
                        district["river_flow_refs"] = inflows[node]
                        district["canal_fmax"] = min(caps)
                    break
                feeders = incoming.get(node, [])
                cap = feeders[0].get("fmax") if len(feeders) == 1 else None
                if isinstance(cap, bool) or not isinstance(cap, (int, float)):
                    break
                caps.append(float(cap))
                node = str(feeders[0].get("junction_a") or "")

    def _expand_laja(
        self,
        cfg: Mapping[str, Any],
        stage_parser: Any,
        output_dir: Path,
    ) -> Dict[str, Any]:
        """Run the Stage-2 Laja transform, merge entities, return them."""
        from gtopt_expand.laja_agreement import LajaAgreement  # noqa: PLC0415

        cfg = dict(cfg)
        cfg.setdefault(
            "pin_plp_costs", bool(self._wr_options().get("pin_agreement_costs", True))
        )
        self._inject_irrigation_model(cfg)
        # Hard-first policy of the agreement rules (plp2gtopt
        # --rules-mode / --infeasible-rules / --rule-split-cost /
        # --invernada-embalsar).
        for key in (
            "rules_mode",
            "infeasible_rules",
            "rule_split_cost",
            "invernada_embalsar",
        ):
            if self._wr_options().get(key) is not None:
                cfg.setdefault(key, self._wr_options()[key])
        couplings = self._irrigation_couplings_enabled(cfg)
        # PLP anchors the Laja partition to El Toro's generation flow
        # only (no vertimiento term — genpdlajam.f:70-76).
        if couplings:
            self._inject_anchor_refs(
                cfg, {"anchor_turbinado_ref": str(cfg.get("central_laja", ""))}
            )
        # Hoya-intermedia inflow means for the qdefm netting
        # (GetQsLajaM): lets the attribution cap subtract what the
        # tributaries already deliver.
        if couplings:
            q_hoya = self._hoya_inter_stage_means(
                list(cfg.get("intermediate_basins", []))
            )
            if isinstance(q_hoya, dict):
                cfg["q_hoya_inter"] = q_hoya["first"]
                cfg["q_hoya_inter_by_scenario"] = q_hoya["by_scenario"]
            elif q_hoya is not None:
                cfg["q_hoya_inter"] = q_hoya
            cfg["hoya_flow_refs"] = self._hoya_flow_refs(
                [str(n) for n in cfg.get("intermediate_basins", [])],
                "laja",
                "the per-hydrology net lake requirement (qdefm)",
            )
            self._inject_district_anchors(cfg)
            self._inject_district_sources(cfg)
            outlet_stages = self._central_flow_caps(str(cfg.get("central_laja", "")))
            if outlet_stages:
                cfg["laja_outlet_stages"] = outlet_stages
            self._inject_seepage_ref(cfg, str(cfg.get("central_laja", "")))
            self._inject_lake_floor(cfg, str(cfg.get("central_laja", "")), output_dir)
            self._require_irrigation_refs(
                cfg,
                "laja",
                {"anchor_turbinado_ref": str(cfg.get("central_laja", ""))},
            )
        agreement = LajaAgreement(
            dict(cfg),
            stage_parser=stage_parser,
            options={"case_stages": len(self._stage_discount_factors() or ())},
            water_value_resolver=getattr(self, "_water_value_resolver", None),
        )
        entities = agreement.to_json_dict(output_dir=output_dir)
        self._merge_entities(entities)
        # Written by ``write()`` (split_agreement_fragments) once every
        # later step has adjusted the merged entities.
        self._register_agreement("laja", entities)
        self._default_storage_cap_margin()
        self._default_fcut_inward_margin()
        _logger.info(
            "laja: expanded to %d flow_right(s), %d volume_right(s)%s"
            " + laja_water_rights.json",
            len(entities.get("flow_right_array", [])),
            len(entities.get("volume_right_array", [])),
            " + laja.pampl" if "user_constraint_file" in entities else "",
        )
        return entities

    def _expand_maule(
        self,
        cfg: Mapping[str, Any],
        stage_parser: Any,
        output_dir: Path,
    ) -> Dict[str, Any]:
        """Run the Stage-2 Maule transform, merge entities, return them."""
        from gtopt_expand.maule_agreement import MauleAgreement  # noqa: PLC0415

        cfg = dict(cfg)
        self._inject_irrigation_model(cfg)
        # Hard-first policy of the agreement rules (plp2gtopt
        # --rules-mode / --infeasible-rules / --rule-split-cost).
        for key in ("rules_mode", "infeasible_rules", "rule_split_cost"):
            if self._wr_options().get(key) is not None:
                cfg.setdefault(key, self._wr_options()[key])
        # PLP anchors the Maule partition to Laguna del Maule's
        # generation (+ vertimiento) flow and the Invernada pair to
        # Laguna Invernada's (genpdmaule.f:75-103).  gtopt anchors to
        # the GENERATION flow only — spills are never charged to the
        # rights accounting (see _anchor_flow_ref).
        if self._irrigation_couplings_enabled(cfg):
            self._inject_anchor_refs(
                cfg,
                {
                    "anchor_gen_ref_maule": str(cfg.get("central_maule", "")),
                    "anchor_gen_ref_invernada": str(cfg.get("central_invernada", "")),
                },
            )
            if cfg.get("bocatoma_canelon"):
                self._inject_anchor_refs(
                    cfg,
                    {"anchor_gen_ref_canelon": str(cfg["bocatoma_canelon"])},
                )
                # PLP prices the Canelon generation column with no
                # upper bound other than the central's max flow
                # (genpdmaule.f:186-202): carry that arc fmax as the
                # priced FlowRight's cap.
                qmax = self._anchor_waterway_fmax(
                    str(cfg.get("anchor_gen_ref_canelon", ""))
                )
                if qmax is not None:
                    cfg["canelon_qmax"] = qmax
            # Spill arcs: referenced only by the PLP anchor variant
            # (irrigation option anchor_spill = generation_spill).
            self._inject_spill_refs(
                cfg,
                {
                    "anchor_spill_ref_maule": str(cfg.get("central_maule", "")),
                    "anchor_spill_ref_invernada": str(cfg.get("central_invernada", "")),
                },
            )
            # invernada_relaxation = elastic: La Invernada's spill counts
            # as release in invernada_nivel -- the spill waterway, else
            # the reservoir's own drain column.
            inv_spill = self._spill_flow_ref(
                str(cfg.get("central_invernada", ""))
            ) or self._reservoir_drain_ref(str(cfg.get("central_invernada", "")))
            if inv_spill is not None:
                cfg["invernada_spill_ref"] = inv_spill
            # Spill that leaves through the reservoir's own drain (no spill
            # waterway): debited from the compensation as in PLP, and in the
            # agreement rows only with ampl.conv_maule.cuenta_vertimiento = 1.
            for key, central in (
                ("drain_ref_maule", "central_maule"),
                ("drain_ref_invernada", "central_invernada"),
            ):
                drain = self._reservoir_drain_ref(str(cfg.get(central, "")))
                if drain is not None:
                    cfg[key] = drain
            # --cipreses-outlet river|capped: La Invernada's bottom outlet
            # to the river is a controlled release, like the turbine: it
            # serves the Invernada rights and reaches the Maule downstream
            # (the drain is then only the overflow spillway).
            inv_outlet = self._outlet_flow_ref(str(cfg.get("central_invernada", "")))
            if inv_outlet is not None:
                cfg["outlet_ref_invernada"] = inv_outlet
                cap = self._outlet_capacity(str(cfg.get("central_invernada", "")))
                if cap is not None:
                    cfg["invernada_tunnel_cap"] = cap
            self._inject_district_anchors(cfg)
            self._inject_district_rivers(cfg)
            self._inject_district_sources(cfg, str(cfg.get("central_colbun", "")))
            outlet = self._anchor_waterway_fmax(
                str(cfg.get("anchor_gen_ref_maule", ""))
            )
            if outlet is not None:
                cfg["maule_outlet_cap"] = outlet
            out = self._central_out_stages(str(cfg.get("central_colbun", "")))
            if out:
                cfg["colbun_out_stages"] = out
            self._inject_maule_flow_refs(cfg)
            self._require_irrigation_refs(
                cfg,
                "maule",
                {
                    "anchor_gen_ref_maule": str(cfg.get("central_maule", "")),
                    "anchor_gen_ref_invernada": str(cfg.get("central_invernada", "")),
                },
            )
        self._inject_maule_agreements_2025(cfg)
        agreement = MauleAgreement(
            dict(cfg),
            stage_parser=stage_parser,
            options={
                "reservoir_names": self._reservoir_names(output_dir),
                # balance_cost constants: the case's stages (the stage
                # parser may list more) and their discount factors.
                "stage_discount_factors": self._stage_discount_factors(),
                "case_stages": len(self._stage_discount_factors() or ()),
            },
            water_value_resolver=getattr(self, "_water_value_resolver", None),
        )
        entities = agreement.to_json_dict(output_dir=output_dir)
        self._merge_entities(entities)
        # Written by ``write()`` (split_agreement_fragments) once every
        # later step has adjusted the merged entities.
        self._register_agreement("maule", entities)
        self._default_storage_cap_margin()
        self._default_fcut_inward_margin()
        _logger.info(
            "maule: expanded to %d flow_right(s), %d volume_right(s)%s"
            " + maule_water_rights.json",
            len(entities.get("flow_right_array", [])),
            len(entities.get("volume_right_array", [])),
            " + maule.pampl" if "user_constraint_file" in entities else "",
        )
        return entities

    def _inject_maule_agreements_2025(self, cfg: Dict[str, Any]) -> None:
        """Load ``--maule-agreements`` and the Colbun data it needs.

        Off (nothing injected) unless the option names a file.  Adds the
        agreements block plus the Colbun ``emax`` (room guarantee), the
        existence and capacity of its spill column (spill deduction) and
        the Laguna del Maule natural inflow means (deficit stages).
        """
        path = self._wr_options().get("maule_agreements")
        if not path:
            from gtopt_expand import irrigation_model  # noqa: PLC0415

            if irrigation_model.resolve(cfg)["maule_savings"] != "model":
                return
            # maule_savings = model (agreement default, or
            # --maule-savings-agreement a2025) without a file: the
            # built-in A25 data (every season of 2025-2035 by default).
            path = DEFAULT_MAULE_AGREEMENTS_FILE
            _logger.info(
                "maule: 2025 savings agreement from the built-in data %s",
                path.name,
            )
        cfg["agreements"] = json.loads(Path(path).read_text(encoding="utf-8"))
        self._plp_savings_defaults(cfg)
        colbun = str(cfg.get("central_colbun", ""))
        for rsv in self.planning["system"].get("reservoir_array", []):
            if str(rsv.get("name", "")) != colbun:
                continue
            if rsv.get("junction") is not None:
                # the physical savings release leaves this junction
                cfg.setdefault("colbun_junction", str(rsv["junction"]))
            # emax may be a Parquet column name; capacity is the scalar.
            for key in ("emax", "capacity"):
                if isinstance(rsv.get(key), (int, float)):
                    cfg.setdefault("colbun_vmax", float(rsv[key]))
                    break
            # gtopt emits the drain (spill) column when spillway_cost is
            # set and spillway_capacity is not <= 0; with a spill_junction
            # it feeds that junction, otherwise it leaves the system
            # (PLP SerVer = 0).  Either way it is Colbún's spill.
            spill_cap = rsv.get("spillway_capacity")
            cfg["colbun_has_spill"] = bool(rsv.get("spill_junction")) or (
                rsv.get("spillway_cost") is not None
                and not (isinstance(spill_cap, (int, float)) and spill_cap <= 0)
            )
            for key in ("spillway_capacity", "fmax"):
                if isinstance(rsv.get(key), (int, float)):
                    cfg.setdefault("colbun_spill_fmax", abs(float(rsv[key])))
                    break
            # savings_seepage: proportional — the stage-start volume of
            # Colbún is the reference of the savings' seepage share.
            if isinstance(rsv.get("eini"), (int, float)):
                cfg.setdefault("colbun_eini", float(rsv["eini"]))
            break
        for entity in self.planning["system"].get("reservoir_seepage_array", []):
            if str(entity.get("reservoir", "")) == colbun:
                # Colbún's ReservoirSeepage (plpfilemb.dat): the LP's
                # seepage flow the savings may bear a share of.
                cfg.setdefault("colbun_seepage_ref", str(entity.get("name", "")))
                segments = entity.get("segments") or [
                    {
                        "slope": entity.get("slope", 0.0),
                        "constant": entity.get("constant", 0.0),
                    }
                ]
                cfg.setdefault(
                    "colbun_seepage_segments",
                    [
                        {
                            "volume": float(seg.get("volume", 0.0)),
                            "slope": float(seg.get("slope", 0.0)),
                            "constant": float(seg.get("constant", 0.0)),
                        }
                        for seg in segments
                    ],
                )
                break
        q_maule = self._scenario_mean_series(
            self._hoya_inter_stage_means([str(cfg.get("central_maule", ""))])
        )
        if q_maule is not None:
            cfg["q_afl_maule"] = q_maule
        self._inject_colbun_reach(cfg)

    def _inject_colbun_reach(self, cfg: Dict[str, Any]) -> None:
        """Hydrology data of the Colbún 422.3 m reachability bound.

        A25 §6 (``maule_ahorro_cota_colbun_1oct``) is hard under
        ``hard_first``; gtopt_expand relaxes it to the hydrological upper
        bound only where no decision can reach V(422.3 m)
        (:mod:`gtopt_expand.colbun_reach`).  Injects ``colbun_reach``:

        * ``scenarios`` / ``hydrologies``: the forward scenario uids and
          their PLP hydrology (1-based);
        * ``inflow``: per scenario, the stage-mean natural inflow
          [m³/s] of the basin reaching Colbún (``colbun_level.
          basin_inflows``, default :data:`DEFAULT_BASIN_INFLOWS`);
        * ``emax``: Colbún's per-stage maximum volume (``plpmanem.dat``
          over the reservoir's scalar ``emax``) [hm³];
        * ``upstream_capacity`` / ``upstream_initial``: usable storage
          (room above ``emin`` / water above ``emin`` at the start) of
          the upstream reservoirs (Laguna del Maule, La Invernada,
          Melado by default) [hm³] — the water they can pass to Colbún.

        Nothing is injected (the row stays hard in every scenario) when
        the savings block, the level or ``reachability`` is off, or when
        a basin inflow or an upstream reservoir's volumes are unknown:
        missing data must never relax the rule.
        """
        from gtopt_expand.colbun_reach import (  # noqa: PLC0415
            DEFAULT_BASIN_INFLOWS,
        )

        sav = (cfg.get("agreements") or {}).get("savings_2025")
        if not isinstance(sav, dict) or not sav.get("enabled"):
            return
        lcfg = sav.get("colbun_level")
        if not isinstance(lcfg, dict) or not lcfg.get("enabled", True):
            return
        if str(lcfg.get("reachability", "relax")) == "off":
            return
        names = [str(n) for n in lcfg.get("basin_inflows", DEFAULT_BASIN_INFLOWS)]
        aflce = self.parser.parsed_data.get("aflce_parser")
        missing = [
            n for n in names if aflce is None or aflce.get_flow_by_name(n) is None
        ]
        if missing:
            _logger.warning(
                "maule savings: basin inflow(s) %s not in plpaflce.dat — the"
                " Colbún 422.3 m reachability bound is not computed (the row"
                " stays hard in every scenario).",
                missing,
            )
            return
        means = self._hoya_inter_stage_means(names)
        if means is None:
            return
        by_scenario: List[List[float]] = (
            list(means.get("by_scenario") or [])
            if isinstance(means, dict)
            else [list(means)]
        )
        scenarios = self._forward_scenarios() or [{"uid": 1, "hydrology": 0}]
        upstream = self._colbun_upstream_storage(cfg, lcfg)
        if upstream is None:
            return
        cfg["colbun_reach"] = {
            "basin_inflows": names,
            "scenarios": [int(sc.get("uid", k + 1)) for k, sc in enumerate(scenarios)],
            "hydrologies": [sc.get("hydrology") for sc in scenarios],
            "inflow": by_scenario,
            "emax": self._colbun_emax_stages(cfg, len(by_scenario[0])),
            **upstream,
        }

    def _forward_scenarios(self) -> List[Dict[str, Any]]:
        """Emitted forward scenarios (``_hoya_inter_stage_means`` order)."""
        return [
            sc
            for sc in self.planning.get("simulation", {}).get("scenario_array", [])
            if "input_directory" not in sc
        ]

    def _colbun_emax_stages(self, cfg: Dict[str, Any], num: int) -> List[float]:
        """Colbún's maximum volume per PLP stage [hm³] (``None`` = unknown).

        ``plpmanem.dat`` maintenance entries override the reservoir's
        scalar ``emax`` (``colbun_vmax``).
        """
        vmax = cfg.get("colbun_vmax")
        out: List[Any] = [float(vmax) if vmax is not None else None] * num
        manem = self.parser.parsed_data.get("manem_parser")
        entry = (
            manem.get_manem_by_name(str(cfg.get("central_colbun", "")))
            if manem is not None
            else None
        )
        if entry is not None:
            for stage, emax in zip(entry["stage"], entry["emax"]):
                if 1 <= int(stage) <= num:
                    out[int(stage) - 1] = float(emax)
        return out

    def _colbun_upstream_storage(
        self, cfg: Dict[str, Any], lcfg: Dict[str, Any]
    ) -> Dict[str, Any] | None:
        """Usable storage of the reservoirs upstream of Colbún [hm³].

        Default: Laguna del Maule, La Invernada and Melado
        (``central_maule`` / ``central_invernada`` / ``central_melado``),
        overridable with ``colbun_level.upstream_reservoirs``.  A name
        that is not a reservoir of the case stores nothing.  ``None``
        when a reservoir's volumes are not scalars (unknown room: the
        bound would not be one).
        """
        default = [
            str(cfg[k])
            for k in ("central_maule", "central_invernada", "central_melado")
            if cfg.get(k)
        ]
        names = [str(n) for n in lcfg.get("upstream_reservoirs", default)]
        by_name = {
            str(r.get("name", "")): r
            for r in self.planning["system"].get("reservoir_array", [])
        }
        capacity = initial = 0.0
        found: List[str] = []
        for name in names:
            rsv = by_name.get(name)
            if rsv is None:
                continue
            emax = next(
                (
                    rsv[k]
                    for k in ("emax", "capacity")
                    if isinstance(rsv.get(k), (int, float))
                ),
                None,
            )
            # a non-scalar emin counts as 0: more room, a looser bound
            emin = rsv.get("emin", 0.0)
            emin = float(emin) if isinstance(emin, (int, float)) else 0.0
            eini = rsv.get("eini")
            if not isinstance(emax, (int, float)) or not isinstance(eini, (int, float)):
                _logger.warning(
                    "maule savings: upstream reservoir %r has no scalar"
                    " emax/eini — the Colbún 422.3 m reachability bound"
                    " is not computed (the row stays hard in every scenario).",
                    name,
                )
                return None
            capacity += max(float(emax) - emin, 0.0)
            initial += max(float(eini) - emin, 0.0)
            found.append(name)
        return {
            "upstream_reservoirs": found,
            "upstream_capacity": capacity,
            "upstream_initial": initial,
        }

    # PLP hydrological month order of the 12-value plpmaulen.dat blocks.
    _PLP_MONTHS = (
        "apr", "may", "jun", "jul", "aug", "sep",
        "oct", "nov", "dec", "jan", "feb", "mar",
    )  # fmt: skip

    @classmethod
    def _plp_savings_defaults(cls, cfg: Dict[str, Any]) -> None:
        """Fill savings defaults from the CEN 2026-10 plpmaulen.dat blocks.

        Only where the PLP field means what the agreement says, and never
        over a value given in the agreements file (the text is the
        source of truth):

        * ``v_ahorro_colbun_ini`` -> ``initial_balance`` at stage 1, with
          ``initial_balance_source`` recording it as the CEN's reported
          state (the actual-state input of a rolling monthly run);
        * ``v_umbral_septiembre`` -> ``deficit_caps.trigger_volume``;
        * months with ``mod_devolucion_ahorro`` > 0 -> the default
          season's ``return_months``.

        ``factor_devolucion_max`` (> 1) and ``pct_riego_bajo_umbral``
        contradict A25 (total delivery <= the Res. 105 curve; absolute
        deficit caps) and are only reported.
        """
        sav = (cfg.get("agreements") or {}).get("savings_2025")
        if not isinstance(sav, dict) or not sav.get("enabled"):
            return
        if cfg.get("v_ahorro_colbun_ini") is not None and "initial_balance" not in sav:
            # The actual state of the account as the CEN reports it in its
            # monthly PLP base (a reported value, not an agreement term);
            # it is the balance at the start of the run (stage 1).
            sav["initial_balance"] = float(cfg["v_ahorro_colbun_ini"])
            sav.setdefault(
                "initial_balance_source",
                "CEN plpmaulen.dat v_ahorro_colbun_ini (reported, stage 1)",
            )
            _logger.info(
                "maule savings: initial balance %.4g hm3 from the CEN base"
                " (plpmaulen.dat v_ahorro_colbun_ini, reported)",
                sav["initial_balance"],
            )
        dcfg = sav.get("deficit_caps")
        if cfg.get("v_umbral_septiembre") is not None and (
            dcfg is None or isinstance(dcfg, dict)
        ):
            dcfg = sav.setdefault("deficit_caps", {}) if dcfg is None else dcfg
            dcfg.setdefault("trigger_volume", float(cfg["v_umbral_septiembre"]))
        mod = cfg.get("mod_devolucion_ahorro")
        if isinstance(mod, list) and len(mod) == len(cls._PLP_MONTHS):
            months = [m for m, v in zip(cls._PLP_MONTHS, mod) if float(v) > 0.0]
            seasons = sav.setdefault("seasons", {})
            default = seasons.setdefault("default", {})
            if months and "apr" not in months and "return_months" not in default:
                # A25: the savings are usable up to 30 April; PLP's
                # mod_devolucion_ahorro stops in March.  The window
                # (and the default level rate) runs to the text's end.
                months.append("apr")
                _logger.info(
                    "maule savings: return window from plpmaulen.dat"
                    " mod_devolucion_ahorro (%s) extended to 30 Apr (A25)",
                    ", ".join(months[:-1]),
                )
            if months:
                default.setdefault("return_months", months)
        factor = cfg.get("factor_devolucion_max")
        if factor is not None and float(factor) > 1.0:
            _logger.warning(
                "maule savings: plpmaulen.dat factor_devolucion_max=%s is not"
                " applied — A25 caps the total delivery at the Res. 105"
                " curve (return <= return_pct x curve).",
                factor,
            )
        if cfg.get("pct_riego_bajo_umbral") is not None:
            _logger.warning(
                "maule savings: plpmaulen.dat pct_riego_bajo_umbral is not"
                " applied — the deficit caps are the A25 absolute values"
                " (deficit_caps.caps)."
            )

    def _flow_element_name(self, name: str) -> str | None:
        """Return the gtopt Flow element named *name* (case-insensitive)."""
        name_l = str(name).lower()
        for flow in self.planning["system"].get("flow_array", []):
            fname = str(flow.get("name", ""))
            if fname.lower() == name_l:
                return fname
        return None

    @staticmethod
    def _scenario_mean_series(series: Any) -> list[float] | None:
        """Reduce a `_hoya_inter_stage_means` result to one per-stage list.

        Multi-scenario results are averaged per stage (the agreement
        FlowRight bounds and UC domains carry no scenario axis — the
        same approximation the Laja qdefm carrier documents).
        """
        if series is None:
            return None
        if isinstance(series, dict):
            by_sc = series.get("by_scenario") or []
            if not by_sc:
                return list(series.get("first") or [])
            n = min(len(s) for s in by_sc)
            return [sum(s[i] for s in by_sc) / len(by_sc) for i in range(n)]
        return list(series)

    def _hoya_flow_refs(self, basins: list[str], label: str, use: str) -> list[str]:
        """Flow elements of the hoya-intermedia inflows (PLP ``QHoyaInter``).

        A basin with no Flow element is left out with a warning naming
        ``use`` (the rows that lose it).
        """
        resolved = {n: self._flow_element_name(n) for n in basins}
        missing = [n for n, r in resolved.items() if r is None]
        if missing:
            _logger.warning(
                "%s: hoya-intermedia inflow(s) %s have no Flow element —"
                " they are left out of %s.",
                label,
                missing,
                use,
            )
        return [r for r in resolved.values() if r is not None]

    def _inject_maule_flow_refs(self, cfg: Dict[str, Any]) -> None:
        """Resolve the Maule references to natural inflows and seepage.

        * ``inflow_ref_invernada`` — the Flow element carrying La
          Invernada's natural inflow (PLP ``QAflInvern``, the inflow of
          the Invernada central); ``seepage_ref_invernada`` — its
          ReservoirSeepage element (PLP filtration ``FiltVarInd``).
        * ``hoya_flow_refs`` — the Flow elements of the hoya-intermedia
          inflows (PLP ``QHoyaInter``), used by the Armerillo/Res 105
          rows.
        * ``q_hoya_inter_maule`` / ``q_afl_invernada`` — per-stage
          scenario means used to classify the Invernada deficit stages.
        * ``q_hoya_by_hydrology`` / ``q_invernada_by_hydrology`` /
          ``q_maule_by_hydrology`` and ``v_min_invernada`` /
          ``v_max_invernada`` — data of the irrigation reserve
          (``maule_undelivered = reserve``).
        """
        central_inv = str(cfg.get("central_invernada", ""))
        inflow = self._flow_element_name(central_inv)
        if inflow is not None:
            cfg["inflow_ref_invernada"] = inflow
        # Laguna del Maule natural inflow (PLP QAflMaule — the accrual
        # of the ordinary-reserve rights) and its initial volume (the
        # FijaMaule regime/provisioning test at the horizon start).
        central_maule = str(cfg.get("central_maule", ""))
        inflow_maule = self._flow_element_name(central_maule)
        if inflow_maule is not None:
            cfg["inflow_ref_maule"] = inflow_maule
        for rsv in self.planning["system"].get("reservoir_array", []):
            if str(rsv.get("name", "")) == central_maule:
                eini = rsv.get("eini")
                if isinstance(eini, (int, float)):
                    cfg["v_ini_maule"] = float(eini)
                break
        for entity in self.planning["system"].get("reservoir_seepage_array", []):
            if str(entity.get("reservoir", "")) == central_inv:
                cfg["seepage_ref_invernada"] = str(entity.get("name", ""))
                break
        # PLP's own curve (plpfilemb.dat) for the operation tables, never
        # the segments of the physical element (see _inject_seepage_ref).
        raw = self._raw_seepage_segments(central_inv)
        if raw:
            cfg["filtration_segments_invernada"] = [
                {
                    "volume": float(seg.get("volume", 0.0)),
                    "slope": float(seg.get("slope", 0.0)),
                    "constant": float(seg.get("constant", 0.0)),
                }
                for seg in raw
            ]
        # Cota 425: the IExtr425-th COLBUN extraction waterway
        # (``{COLBUN}_extrac_{IExtr425-1}_*``, plpextrac order).
        idx_425 = int(cfg.get("idx_extrac_colbun_425", 0) or 0)
        if idx_425 > 0:
            prefix = f"{cfg.get('central_colbun', '')}_extrac_{idx_425 - 1}_"
            for ww in self.planning["system"].get("waterway_array", []):
                if str(ww.get("name", "")).startswith(prefix):
                    cfg["extraction_ref_425"] = str(ww["name"])
                    fmax = ww.get("fmax")
                    if isinstance(fmax, (int, float)):
                        cfg["qmax_425"] = float(fmax)
                    break
        basins = [str(n) for n in cfg.get("intermediate_basins", [])]
        cfg["hoya_flow_refs"] = self._hoya_flow_refs(
            basins, "maule", "the Armerillo balance"
        )
        q_hoya = self._scenario_mean_series(self._hoya_inter_stage_means(basins))
        if q_hoya is not None:
            cfg["q_hoya_inter_maule"] = q_hoya
        q_afl = self._scenario_mean_series(self._hoya_inter_stage_means([central_inv]))
        if q_afl is not None:
            cfg["q_afl_invernada"] = q_afl
        for key, names in (
            ("q_hoya", basins),
            ("q_invernada", [central_inv]),
            ("q_maule", [central_maule]),
        ):
            means = self._hoya_inter_stage_means(names, every_hydrology=True)
            if means is not None:
                cfg[f"{key}_by_hydrology"] = (
                    means["by_scenario"] if isinstance(means, dict) else [means]
                )
        for rsv in self.planning["system"].get("reservoir_array", []):
            if str(rsv.get("name", "")) == central_inv:
                for key, field in (("v_min", "emin"), ("v_max", "emax")):
                    if isinstance(rsv.get(field), (int, float)):
                        cfg[f"{key}_invernada"] = float(rsv[field])
                break

    def _stage_block_durations(self) -> list[list[float]]:
        """Block durations [h] of each emitted stage, in stage order.

        Read from the planning ``simulation`` (``stage_array[].first_block``
        / ``count_block`` index ``block_array``), i.e. the stages gtopt
        will see.  Empty when the simulation has not been built.
        """
        sim = self.planning.get("simulation", {})
        blocks = sim.get("block_array", [])
        out: list[list[float]] = []
        for stage in sim.get("stage_array", []):
            first = int(stage.get("first_block", 0))
            count = int(stage.get("count_block", -1))
            if count < 0:
                count = len(blocks) - first
            out.append(
                [float(b.get("duration", 0.0)) for b in blocks[first : first + count]]
            )
        return out

    def _expand_lng(self, cfg: Mapping[str, Any], allow_venting: bool = False) -> None:
        """Run the Stage-2 LNG transform and merge ``lng_terminal_array``."""
        from gtopt_expand.lng_expand import (  # noqa: PLC0415
            expand_lng,
            linked_generator_gcost,
        )

        num_stages = len(self.planning["simulation"].get("stage_array", []))
        entities = expand_lng(
            dict(cfg),
            num_stages=num_stages,
            stage_block_durations=self._stage_block_durations(),
            allow_venting=allow_venting,
        )
        self._merge_entities(entities)
        _logger.info(
            "lng: expanded to %d terminal(s)",
            len(entities.get("lng_terminal_array", [])),
        )
        self._apply_lng_generator_gcost(linked_generator_gcost(dict(cfg)))

    def _apply_lng_generator_gcost(self, gcost_by_name: Mapping[str, float]) -> None:
        """Set PLP's ``CReg / Rendim`` [$/MWh] on the LNG-linked generators.

        Replaces the ``plpcosce.dat`` cost (scalar or file-backed) of each
        linked generator, as PLP does (``genpdgnl.f:363``): the plant pays
        regasification only, the tank gas is valued by the tank dual.
        """
        if not gcost_by_name:
            return
        generators = self.planning["system"].get("generator_array", [])
        by_name = {str(g.get("name")): g for g in generators}
        for name, gcost in gcost_by_name.items():
            gen = by_name.get(name)
            if gen is None:
                _logger.warning(
                    "lng: linked generator %s not in generator_array;"
                    " its CReg cost is not applied",
                    name,
                )
                continue
            _logger.info(
                "lng: %s gcost %s -> %g $/MWh (PLP CReg/Rendim)",
                name,
                gen.get("gcost"),
                gcost,
            )
            gen["gcost"] = gcost

    def process_pmin_flowright(self, options: Dict[str, Any]) -> None:
        """Convert whitelisted generators' ``pmin`` into FlowRight obligations.

        Companion to :mod:`gtopt_expand.pmin_flowright_expand`.  Runs
        only when ``options["pmin_as_flowright"]`` is set (string;
        empty string means "use bundled default CSV").  For each
        whitelisted central:

        * Looks up the gen waterway and its ``junction_b`` in
          ``planning["system"]``.
        * Computes ``flow_min[block] = pmin[block] / Rendi`` from
          ``mance_parser`` (per-stage-per-block pmin) — falls back to
          the central's static ``pmin`` when there is no mance entry.
        * Writes ``FlowRight/<central>_pmin_as_flow_right.parquet``
          (one column per FlowRight, schema mirrors
          ``Generator/pmin.parquet``).
        * Appends a FlowRight JSON entry to
          ``planning["system"]["flow_right_array"]`` with
          ``discharge = "<central>_pmin_as_flow_right"`` (which the
          gtopt JSON binding aliases to ``target``), ``junction =
          junction_b`` and a ``fcost`` in $/(m³/s·h) from plpmat CCauFal
          (× 3.6), plpvrebemb (2× max rebalse_cost, × 1) or plpmat
          CVert (2× CVert × 3.6) — fallback $10 000/m³/s·h when none
          is set (see ``resolve_flow_right_fail_cost``).
        * Zeros the matching generator's ``pmin`` so the LP no longer
          enforces the must-run obligation directly.
        """
        # Default ON when the key is absent — matches the CLI default
        # (see ``--pmin-as-flowright`` / ``--no-pmin-as-flowright`` in
        # ``_parsers.py``).  Programmatic callers
        # (``convert_plp_case``) opt out by setting
        # ``pmin_as_flowright=False`` or ``None``.
        spec = options.get("pmin_as_flowright", "")
        # ``False`` / ``None`` → opt out (no transform).
        # ``True`` / empty string → use the bundled default whitelist.
        # Otherwise: pass through to ``resolve_whitelist`` (path or names).
        if spec is None or spec is False:
            return
        if spec is True:
            spec = ""

        from ._parsers import DEFAULT_PMIN_FLOWRIGHT_FILE  # noqa: PLC0415
        from .pmin_flowright_writer import (  # noqa: PLC0415
            PminFlowRightWriter,
            resolve_whitelist,
        )

        try:
            whitelist = resolve_whitelist(
                str(spec), default_csv=DEFAULT_PMIN_FLOWRIGHT_FILE
            )
        except (FileNotFoundError, ValueError) as exc:
            _logger.warning("pmin_as_flowright: %s; skipping conversion.", exc)
            return
        if not whitelist:
            return

        # Reuse the water-shortfall resolver constructed during junction
        # processing when available; otherwise build a fresh one (e.g.
        # when ``process_junctions`` was skipped because the case has no
        # hydro topology but pmin_as_flowright is still requested).
        wvr = getattr(self, "_water_value_resolver", None)
        if wvr is None:
            wvr = WaterValueResolver(
                central_parser=self.parser.parsed_data.get("central_parser"),
                cenre_parser=self.parser.parsed_data.get("cenre_parser"),
                options=options,
                cut_water_values=self._build_cut_water_values(),
            )
        writer = PminFlowRightWriter(
            whitelist=whitelist,
            central_parser=self.parser.parsed_data.get("central_parser"),
            mance_parser=self.parser.parsed_data.get("mance_parser"),
            block_parser=self.parser.parsed_data.get("block_parser"),
            stage_parser=self.parser.parsed_data.get("stage_parser"),
            vrebemb_parser=self.parser.parsed_data.get("vrebemb_parser"),
            plpmat_parser=self.parser.parsed_data.get("plpmat_parser"),
            cenre_parser=self.parser.parsed_data.get("cenre_parser"),
            options=options,
            water_value_resolver=wvr,
        )
        writer.process(self.planning["system"])

        # Wire each soft FlowRight to an inline bypass column via
        # ``FlowRight.bypass_junction``.  Replaces the legacy synthetic
        # parallel ``_spill`` waterway with the inline mechanism added
        # to the LP in 35d3bdb8a — see
        # ``gtopt_expand.pmin_flowright_expand.ensure_bypass_for_flowrights``.
        from gtopt_expand.pmin_flowright_expand import (  # noqa: PLC0415
            ensure_bypass_for_flowrights,
        )

        ensure_bypass_for_flowrights(self.planning["system"])

    def process_flow_turbines(self, options: Dict[str, Any]) -> None:
        """Create Flow + Turbine(flow=ref) for hydro pasada centrals.

        Only pasada centrals classified as hydro (in
        ``_pasada_hydro_names``) get flow+turbine elements.  Solar/wind
        pasada centrals are handled by ``process_generator_profiles``.
        """
        hydro_names = options.get("_pasada_hydro_names", set())
        if not hydro_names:
            return
        # ``--pasada-mode hydro``: the JunctionWriter already emits the full
        # junction/waterway/flow/turbine topology for these pasadas; adding
        # the flow+turbine pair here duplicates their Flow/Turbine uids.
        if options.get("pasada_mode") == "hydro":
            return

        central_parser = self.parser.parsed_data.get("central_parser")
        if not central_parser:
            return

        centrals_of_type = getattr(central_parser, "centrals_of_type", None)
        if not centrals_of_type:
            return
        pasada_centrals = centrals_of_type.get("pasada", [])
        if not pasada_centrals:
            return

        flows = self.planning["system"].setdefault("flow_array", [])
        turbines = self.planning["system"].setdefault("turbine_array", [])

        aflce_parser = self.parser.parsed_data.get("aflce_parser")
        block_parser = self.parser.parsed_data.get("block_parser")

        # Pasadas fed by filtration / upstream water already have a
        # junction + turbine from the JunctionWriter.
        with_junction = options.get("_pasada_junction_names") or set()

        for central in pasada_centrals:
            central_name = central["name"]
            if central_name not in hydro_names or central_name in with_junction:
                continue

            central_id = central["number"]

            # Determine discharge: parquet reference if aflce data exists AND
            # the column survived AflceWriter's sparsity filter; else fall
            # back to the scalar ``afluent`` (which is the same constant the
            # filter detected, so the LP sees an identical value).  Skipping
            # this check produced the
            #   ``Can't find element 'NAME:<uid>' in table 'discharge'``
            # crash for centrals like FLORIDA_1 whose flow is constant
            # across the active hydrologies.
            afluent: float | str = central.get("afluent", 0.0)
            if aflce_parser and aflce_parser.get_item_by_name(central_name):
                emitted = options.get("_aflce_emitted_uids")
                if emitted is None or int(central_id) in emitted:
                    afluent = "discharge"

            if isinstance(afluent, (int, float)) and afluent == 0.0:
                continue

            # Create Flow element
            flow_entry: Dict[str, Any] = {
                "uid": central_id,
                "name": central_name,
                "discharge": afluent,
            }
            # --inflow-model ar1: attach the estimated AR(1) model when
            # the central has a hydrology ensemble (see inflow_model.py).
            if options.get("inflow_model") == "ar1" and aflce_parser:
                item = aflce_parser.get_item_by_name(central_name)
                if item is not None:
                    from .inflow_model import (  # noqa: PLC0415
                        estimate_ar1_from_aflce,
                    )

                    model = estimate_ar1_from_aflce(item, block_parser)
                    if model is not None:
                        flow_entry["inflow_model"] = model
            # ``--legacy-profile cen`` (snowmelt_apertures = keep): PLP
            # Hid_Indep = T (see JunctionWriter and plp2gtopt.snowmelt).
            if keeps_plp_snowmelt(options) and central.get("hid_indep"):
                flow_entry["independent_hydrology"] = True
            flows.append(flow_entry)

            spec = (options.get("_ror_spec_resolved") or {}).get(central_name)
            if spec is not None:
                # --ror-as-reservoirs promoted this pasada: the discharge
                # parquet is already un-scaled to physical m³/s
                # (``_pasada_unscale_map``), so give it a junction, a
                # daily-cycle pond and a turbine with the real factor.
                self._promote_flow_turbine_pasada(
                    central, spec, flow_entry, turbines, options
                )
                continue

            # Create Turbine with flow reference (not waterway)
            turbines.append(
                {
                    "uid": central_id,
                    "name": central_name,
                    "flow": central_name,
                    "generator": central_name,
                    "production_factor": central.get("efficiency", 1.0),
                }
            )

    def _promote_flow_turbine_pasada(
        self,
        central: Dict[str, Any],
        spec: Any,
        flow_entry: Dict[str, Any],
        turbines: List[Dict[str, Any]],
        options: Dict[str, Any],
    ) -> None:
        """Emit a ``--ror-as-reservoirs`` pasada as junction + pond + turbine.

        The flow-turbine pasada has no junction; the promotion needs one to
        hold the daily-cycle Reservoir.  Junction ``<name>`` (drain: the
        spill leaves the system, as the pasada's unused water does in PLP)
        receives the Flow, the Reservoir sits on it, and the Turbine draws
        from it with the real production factor of the whitelist.  A
        scalar ``afluent`` is un-scaled here (the parquet column already is,
        in ``AflceWriter``).
        """
        system = self.planning["system"]
        name = central["name"]
        uid = central["number"]
        unscale = (options.get("_pasada_unscale_map") or {}).get(name)
        if isinstance(flow_entry.get("discharge"), (int, float)) and unscale:
            flow_entry["discharge"] = float(flow_entry["discharge"]) * unscale
        flow_entry["junction"] = name
        system.setdefault("junction_array", []).append(
            {"uid": uid, "name": name, "drain": True}
        )
        # As the junction_writer promotion: no state (daily-cyclic pond),
        # signed extraction bounded by +/- Qmax = PLP pmax / real pf.
        pond: Dict[str, Any] = {
            "uid": uid,
            "name": name,
            "junction": name,
            "emin": spec.vmin_hm3,
            "emax": spec.vmax_hm3,
            "capacity": spec.vmax_hm3,
            "daily_cycle": True,
            "use_state_variable": False,
        }
        pmax = float(central.get("pmax", 0.0) or 0.0)
        if pmax > 0.0 and spec.production_factor > 0.0:
            qmax = pmax / spec.production_factor
            pond["fmin"] = -qmax
            pond["fmax"] = qmax
        else:
            _logger.warning(
                "ror: pasada '%s' has no pmax / production factor; its pond "
                "extraction stays unbounded",
                name,
            )
        system.setdefault("reservoir_array", []).append(pond)
        turbines.append(
            {
                "uid": uid,
                "name": name,
                "generator": name,
                "junction_a": name,
                "production_factor": spec.production_factor,
            }
        )
        _logger.info(
            "ror: pasada '%s' promoted to a daily-cycle pond "
            "(vmax=%g hm3, vmin=%g hm3, pf=%g MW/(m3/s))",
            name,
            spec.vmax_hm3,
            spec.vmin_hm3,
            spec.production_factor,
        )


def take_agreement_entities(
    system: Dict[str, Any], entities: Mapping[str, Any]
) -> Dict[str, Any]:
    """Move an agreement's *entities* out of *system* (a shallow copy).

    Each ``*_array`` element of *entities* is found in ``system[key]`` by
    identity (the merged dicts, with every later adjustment) or, failing
    that, by name; the found elements are removed from *system* and
    returned.  The agreement's ``user_constraint_file`` entry is removed
    from ``system["user_constraint_files"]``.  The result has the
    ``to_json_dict`` shape (``user_constraint_file`` singular), ready for
    ``_dump_water_rights_fragment``.
    """
    fragment: Dict[str, Any] = {}
    for key, val in entities.items():
        if key == "user_constraint_file":
            files = [f for f in system.get("user_constraint_files") or [] if f != val]
            if files:
                system["user_constraint_files"] = files
            else:
                system.pop("user_constraint_files", None)
            fragment[key] = val
        elif isinstance(val, list) and key.endswith("_array"):
            ids = {id(e) for e in val}
            names = {
                e.get("name") for e in val if isinstance(e, dict) and e.get("name")
            }
            kept: List[Any] = []
            moved: List[Any] = []
            for e in system.get(key) or []:
                own = id(e) in ids or (isinstance(e, dict) and e.get("name") in names)
                (moved if own else kept).append(e)
            system[key] = kept
            fragment[key] = moved
        else:
            fragment[key] = val
    return fragment
