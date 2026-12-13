# -*- coding: utf-8 -*-

"""Boundary-cut and variable-scale mixin for ``GTOptWriter``.

Holds:

* ``process_boundary_cuts`` (and its alias-file / stage-to-phase helpers)
* ``process_variable_scales`` (and its file-load helper)
"""

from __future__ import annotations

import json
import logging
from pathlib import Path
from typing import Any

from gtopt_shared.element_options import expand_values, on_unknown_policy
from gtopt_shared.future_cost import set_future_cost_fields
from gtopt_shared.gtopt_binary import find_gtopt_binary

from .planos_parser import PLANOS_GRAD_SCALE
from .planos_writer import write_boundary_cuts_csv

_logger = logging.getLogger(__name__)


def _efin_is_priced(reservoir: dict[str, Any]) -> bool:
    """True when *reservoir*'s ``efin`` is soft (a positive ``efin_cost``)."""
    cost = reservoir.get("efin_cost")
    return isinstance(cost, (int, float)) and cost > 0


class BoundaryMixin:
    """Boundary-cut + variable-scale processing for ``GTOptWriter``."""

    parser: Any
    planning: dict[str, Any]  # see GTOptWriter.__init__

    # Provided by the sibling ``HydroMixin`` (both mixed into
    # ``GTOptWriter``): per-reservoir cut lower-bound water values.
    _build_cut_water_values: Any

    @staticmethod
    def _load_alias_file(alias_file: Path | str | None) -> dict[str, str] | None:
        """Load a flat ``{old_name: new_name}`` alias map from JSON.

        Returns ``None`` when ``alias_file`` is ``None``.  Raises
        ``RuntimeError`` if the file is missing, unreadable, or does not
        contain a flat string→string mapping.
        """
        if alias_file is None:
            return None
        path = Path(alias_file)
        try:
            with open(path, "r", encoding="utf-8") as fh:
                data = json.load(fh)
        except (OSError, json.JSONDecodeError) as exc:
            raise RuntimeError(f"Cannot read alias file '{path}': {exc}") from exc
        if not isinstance(data, dict) or not all(
            isinstance(k, str) and isinstance(v, str) for k, v in data.items()
        ):
            raise RuntimeError(
                f"Alias file '{path}' must be a flat JSON object of "
                "{string: string} pairs."
            )
        return data

    # pylint: disable-next=too-many-arguments,too-many-positional-arguments
    def _certify_boundary_cuts(
        self,
        csv_path: Path,
        options: dict[str, Any],
        planos: Any,
        name_alias: dict[str, str] | None,
        bc_mode: str | None,
        num_scenarios: int | None,
    ) -> str:
        """Write the audit manifest (+ signature) of ``boundary_cuts.csv``.

        origin ``plp``; signed (status ``imported`` or, after
        ``--cut-validate``, ``validated``) with ``--cut-sign-key``, else
        ``uncertified`` with a warning.  ``--no-cut-manifest`` skips it.
        Returns the cut file name the FutureCost element must load
        (``boundary_cuts.parquet`` under ``--cut-format parquet``).
        """
        if not options.get("cut_manifest", True):
            return csv_path.name
        # pylint: disable-next=import-outside-toplevel
        from gtopt_cuts.plp import certify_plp_boundary_cuts, load_sign_key

        # pylint: disable-next=import-outside-toplevel
        from plp2gtopt import __version__ as plp2gtopt_version

        planning = dict(self.planning)
        planning["system"] = {
            **self.planning.get("system", {}),
            "name": options.get("name", "plp2gtopt"),
        }
        validate = None
        if options.get("cut_validate"):
            gtopt_bin = options.get("cut_validate_gtopt") or (
                find_gtopt_binary() or "gtopt"
            )
            validate = (Path(options["cut_validate"]), str(gtopt_bin))
        out = certify_plp_boundary_cuts(
            csv_path,
            planning=planning,
            input_dir=Path(options.get("input_dir", "") or "."),
            reservoir_names=list(planos.reservoir_names),
            name_alias=name_alias,
            grad_scale=PLANOS_GRAD_SCALE,
            mode=bc_mode,
            num_scenarios=num_scenarios,
            version=plp2gtopt_version,
            sign_key=load_sign_key(options.get("cut_sign_key")),
            validate=validate,
            cut_format=options.get("cut_format") or "text",
        )
        return out.name

    def process_boundary_cuts(self, options: dict[str, Any]) -> None:
        """Write boundary-cut and hot-start-cut CSVs from parsed PLP planos data.

        If the PLP input contained plpplaem/plpplem files, the parsed boundary
        cuts are written to a CSV file in the output directory and the
        FutureCost element (``system.future_cost_array[0].cuts_file``) is
        set so that gtopt loads them for EVERY method (monolithic, sddp,
        cascade).  No ``sddp_options.boundary_*`` key is written.  CLI
        options control mode, iteration filtering, and whether to export
        hot-start cuts for intermediate stages.

        CSV magnitudes are MODE-AWARE (the loader reads every mode's CSV
        verbatim, so the emission carries the normalization):

        * ``phi_expectation`` (the default — plp2gtopt's purpose is PLP
          replication): the CSV is written **RAW** (no ``1/NVarPhi``
          pre-division).  gtopt lays down NVarPhi per-plane-hydrology
          ``φ_j`` terminal columns priced ``p_s/NVarPhi`` and keys each
          cut by the CSV ``scene`` column as PLP's ``ISimul`` plane
          index, reproducing PLP's terminal FCF
          ``(1/NVarPhi)·Σ_j max_j`` exactly (``leeplaem.f`` /
          ``defprbpd.f``; ``docs/formulation/sddp-cut-validity.md`` §9).
        * ``combined`` / ``separated`` (legacy): PLP cut values are
          divided by NVarPhi so that each per-scene LP loads its OWN
          share of the expected future cost (PLP's α-column carries
          ``1/NVarPhi`` internally; gtopt's per-scene α-column carries
          ``1.0``, so the scaling must happen at export) — existing
          combined-mode cases stay numerically unchanged.  See the
          docstring of :mod:`plp2gtopt.planos_writer` for the full
          derivation.  These modes assume equal scenario probabilities
          (the default ``probability_factor = 1/NVarPhi`` that
          :meth:`process_scenarios` sets); if the caller overrides
          ``--probability-factors`` with unequal values a warning is
          logged and the export is approximate.  (``phi_expectation``
          handles unequal probabilities natively via its ``p_s/NVarPhi``
          column pricing.)
        """
        planos = self.parser.parsed_data.get("planos_parser")
        if planos is None:
            self._apply_terminal_volume_policy(
                options, cuts_loaded=False, cut_path=False
            )
            return

        # Honour --no-boundary-cuts
        if options.get("no_boundary_cuts", False):
            self._apply_terminal_volume_policy(
                options, cuts_loaded=False, cut_path=False
            )
            return

        output_dir = Path(options.get("output_dir", ""))
        fcf: dict[str, Any] = {}
        name_alias = self._load_alias_file(options.get("alias_file"))

        # Resolve the boundary-cut load mode FIRST — the CSV magnitudes
        # depend on it (mode-aware emission; the C++ loader reads the
        # file verbatim in every mode).  Default `phi_expectation`: the
        # PLP-literal terminal FCF (NVarPhi per-hydrology φ_j columns,
        # raw cuts) — the mode that reproduces PLP's measured terminal
        # value (the 2026-07 cost-gap audit: `combined` recovered only
        # 0.94e9 of PLP's 2.02e9 on the 2-year parity case).  Explicit
        # `--boundary-cuts-mode` still wins.
        bc_mode = options.get("boundary_cuts_mode")
        if bc_mode is None and planos.cuts:
            bc_mode = "phi_expectation"

        # NVarPhi divisor for the cut RHS and gradients — LEGACY
        # `combined`/`separated` modes only (`phi_expectation` emits
        # raw).
        #
        # PLP applies its α-column with objective coefficient
        # `1/NVarPhi`, where `NVarPhi` is the **original PLP hydrology
        # count** (28 on the full CEN PLP case).  gtopt's α-column under those modes
        # uses coefficient 1.0 and aggregates per-scene contributions
        # via `prob_s × α_s`.  For the gtopt expected α to match PLP,
        # the cut gradients/RHS must be pre-divided by NVarPhi, so that:
        #
        #     Σ_s prob_s × α_s        = (1/N) × N × (rhs/NVarPhi)
        #                             = rhs/NVarPhi                 ✓
        #
        # Up to 2026-05-13 this code divided by `len(scenario_array)`
        # (= the gtopt-side scene count, often a wet-subset of size 16)
        # which under-divided whenever the user filtered hydrologies
        # via `--hydrologies` — observed on the full CEN PLP case as a
        # +75 % LB overshoot vs UB (LB ≈ 4.6 G vs UB ≈ 2.9 G).
        #
        # `max(scene)` over the parsed cuts recovers PLP's NVarPhi
        # exactly (ISimul is 1-based and dense up to NVarPhi).
        scenario_array: list[dict[str, Any]] = (
            self.planning.get("simulation", {}).get("scenario_array") or []
        )
        # NVarPhi = max ISimul across the PLP cuts.  Fallback to the
        # gtopt scene count if the cut list is empty / scene field is
        # missing — preserves the pre-fix behaviour on degenerate input
        # without crashing.
        plp_nvarphi = 0
        if planos.cuts:
            plp_nvarphi = max(int(cut.get("scene", 0) or 0) for cut in planos.cuts)
        # phi_expectation: RAW emission (num_scenarios=None disables the
        # 1/NVarPhi divisor); gtopt's p_s/NVarPhi column pricing carries
        # the whole probability composition instead.
        num_scenarios: int | None
        if bc_mode == "phi_expectation":
            num_scenarios = None
        else:
            num_scenarios = plp_nvarphi if plp_nvarphi > 0 else len(scenario_array)
            self._warn_if_unequal_probabilities(scenario_array)

        # ── Boundary cuts (last stage) ─────────────────────────────────────
        if planos.cuts:
            csv_path = output_dir / "boundary_cuts.csv"
            # Uniform gradient unit conversion `$/dam³ → $/hm³` (×1000):
            # plpplem2 gradients are in PLP's native `$/(10³ m³)` for
            # EVERY reservoir — the plem1 FEscala column is an LP-
            # numerics scale that cancels in PLP's own planos round
            # trip (see the `grad_scale` docstring in planos_writer).
            # Applies in EVERY mode (it is a physical-unit fix, not a
            # probability weight).
            write_boundary_cuts_csv(
                planos.cuts,
                planos.reservoir_names,
                csv_path,
                name_alias=name_alias,
                num_scenarios=num_scenarios,
                grad_scale=PLANOS_GRAD_SCALE,
            )
            cuts_name = self._certify_boundary_cuts(
                csv_path, options, planos, name_alias, bc_mode, num_scenarios
            )
            self.planning["_boundary_cuts_count"] = len(planos.cuts)
            self.planning["_boundary_state_variables"] = len(planos.reservoir_names)
            # ALWAYS emit just the bare ``"boundary_cuts.csv"`` —
            # gtopt resolves a relative FutureCost ``cuts_file`` against
            # ``input_directory`` for every method, so emitting a
            # pre-joined path, so emitting ``"{input_directory}/boundary_cuts.csv"``
            # produced a double-prefixed path like
            # ``gtopt_iplp_plain/gtopt_iplp_plain/boundary_cuts.csv``
            # which then silently fell back to "no boundary cuts"
            # (α pinned at 0, terminal value treated as zero, UB
            # shifted down by the missing future-cost envelope).
            # (``boundary_cuts.parquet`` with ``--cut-format parquet``.)
            fcf["cuts_file"] = cuts_name

        # Wire mode and max-iterations options through to the JSON
        # (`bc_mode` was resolved above, BEFORE the CSV write, because
        # the emission magnitudes are mode-aware).
        #
        # Default `phi_expectation` (2026-07): PLP-literal.  gtopt keys
        # each cut by the CSV `scene` (= PLP `ISimul` plane hydrology),
        # lays down NVarPhi terminal `varphi_j` columns priced
        # `p_s/NVarPhi`, and carries the terminal
        # `E_j[FCF_j]`-at-realized-volumes in BOTH bounds — matching
        # PLP's stage-52 LP (`leeplaem.f`, `PlaCFFO=1/NVarPhi`) and its
        # pdlin UB (`ZSPFAdd`).  Robust to `--hydrologies` subsets: the
        # φ layout is keyed by the PLANE set, never the scene set, so no
        # cut is ever dropped.
        #
        # The legacy `combined` (broadcast onto one α per scene, cuts
        # pre-divided by NVarPhi) remains available via
        # `--boundary-cuts-mode combined` — but note its terminal α is
        # the MAX over all hydrologies' scaled supports, not the
        # per-hydrology-max expectation, which the 2026-07 cost-gap
        # audit measured at only ~64 %·(18/28-scaled) of PLP's terminal
        # value on the 2-year parity case.
        #
        # NOTE: `boundary_cut_sharing_mode=multicut` (N terminal varphi
        # columns keyed by SCENE uid) is still not emitted: it drops
        # cuts whose source scenario is outside the gtopt scene set
        # under `--hydrologies` filtering.  `phi_expectation` subsumes
        # its purpose with plane-keyed columns.
        if bc_mode is not None:
            fcf["mode"] = bc_mode

        # ``--boundary-max-iterations`` → FutureCost ``iteration_limit``
        # (keep the cuts of the last N PLP iterations, IPDNumIte).
        bc_max_iter = options.get("boundary_max_iterations")
        if bc_max_iter is not None:
            fcf["iteration_limit"] = bc_max_iter

        if fcf:
            set_future_cost_fields(self.planning, fcf)

        # CFUE terminal policy: when the boundary cuts are loaded
        # (combined / phi_expectation mode) they ALREADY price the
        # end-of-horizon volume
        # of every cut-covered reservoir — PLP's ``EmbCFUE`` (Costo
        # Futuro Uso Embalse) reservoirs are governed by the FCF cuts,
        # and ``VolFinEmb`` applies its hard ``vol_end >= EmbVFin``
        # bound ONLY to the non-CFUE ones (volfinem.f:23).  gtopt
        # instead leaves a SECOND terminal-value mechanism active on
        # the same reservoirs: the soft ``efin`` slack priced at
        # ``efin_cost``.  For a CFUE reservoir whose ``efin`` target
        # (PLP ``EmbVFin``) is unreachable within the horizon that soft
        # slack injects a large one-sided penalty that (a) double-counts
        # the terminal value the cuts already carry, (b) over-hoards the
        # reservoir toward the target, and (c) pollutes the objective by
        # ~efin_cost × (target − reachable).  ``--cuts-govern-terminal``
        # drops ``efin``/``efin_cost`` from every cut-covered reservoir
        # so the loaded cuts are the sole terminal-value mechanism —
        # matching PLP's CFUE handling.  ON by default: plp2gtopt's
        # purpose is to replicate PLP as closely as possible, and PLP
        # governs CFUE reservoirs by the FCF cuts (not a soft slack).
        # ``--no-cuts-govern-terminal`` restores the legacy behaviour.
        if options.get("cuts_govern_terminal", True) and bc_mode in (
            "combined",
            "phi_expectation",
        ):
            self._apply_cuts_govern_terminal(
                keep_soft_efin=(
                    str(options.get("rules_mode") or "hard_first") == "hard_first"
                    and str(options.get("soft_efin") or "on") == "on"
                )
            )
        self._apply_terminal_volume_policy(
            options,
            cuts_loaded=bc_mode in ("combined", "phi_expectation"),
            cut_path=True,
        )

        # ── Hot-start cuts retired (2026-05) ───────────────────────────────
        # The "hot-start planos" CSV writer was removed; those cuts are
        # gtopt's own internal cut format and travel via the typed
        # Parquet path (driven by the gtopt-side ``cuts_input_file`` /
        # ``cuts_output_file`` options).  Only the PLP-compatible
        # boundary cuts (last-phase α floor) are still exported above.

    def _apply_cuts_govern_terminal(self, *, keep_soft_efin: bool = False) -> None:
        """Strip ``efin``/``efin_cost`` from cut-covered reservoirs.

        The loaded boundary cuts (combined mode) already price the
        terminal volume of every reservoir that appears in the planos
        (PLP ``EmbCFUE`` reservoirs).  Removing the soft-``efin`` slack
        for those reservoirs leaves the cuts as the sole terminal-value
        mechanism — PLP's CFUE behaviour (volfinem.f gates its hard
        ``vol_end >= EmbVFin`` bound to the NON-CFUE reservoirs).
        Reservoirs absent from the cuts keep their ``efin`` bound.

        *keep_soft_efin* (``--soft-efin on`` under hard_first): a
        non-CFUE reservoir keeps its priced ``efin_cost`` instead of
        PLP's hard ``vol_end >= EmbVFin`` (the target is soft, not a
        rule); CFUE reservoirs are cut-governed either way.
        """
        cut_names = set(self._build_cut_water_values())
        if not cut_names:
            return
        # Per-reservoir EmbCFUE flag (default True when the central
        # parser is absent — preserves the cut-governs behaviour).
        cfue: dict[str, bool] = {}
        centrals = self.parser.parsed_data.get("central_parser")
        if centrals is not None:
            for c in getattr(centrals, "centrals", []):
                cfue[str(c.get("name", ""))] = bool(c.get("cfue", True))
        govern = pinned = kept = 0
        for r in self.planning["system"].get("reservoir_array", []):
            name = str(r.get("name", ""))
            if name not in cut_names:
                continue
            if not cfue.get(name, True) and keep_soft_efin:
                kept += int(r.get("efin_cost") is not None)
                continue
            had_cost = r.pop("efin_cost", None) is not None
            if cfue.get(name, True):
                # CFUE=T: FCF cuts are the sole terminal mechanism —
                # drop the efin target entirely (PLP: no vol_fin bound).
                r.pop("efin", None)
                govern += int(had_cost)
            else:
                # CFUE=F: PLP pins the last stage with a HARD
                # vol_end>=EmbVFin bound (volfinem.f).  Keep ``efin``
                # (gtopt uses a hard ``>=`` when ``efin_cost`` is unset)
                # and only drop the soft-slack price.
                pinned += int(had_cost)
        if govern or pinned:
            _logger.info(
                "cuts_govern_terminal: %d CFUE reservoir(s) now "
                "cut-governed (efin dropped); %d non-CFUE reservoir(s) "
                "switched to a hard vol_end>=EmbVFin bound (efin_cost "
                "dropped) — PLP VolFinEmb behaviour.",
                govern,
                pinned,
            )
        if kept:
            _logger.info(
                "cuts_govern_terminal: %d non-CFUE reservoir(s) keep a soft "
                "efin (--soft-efin on) instead of PLP's hard VolFinEmb.",
                kept,
            )

    def _apply_terminal_volume_policy(
        self, options: dict[str, Any], *, cuts_loaded: bool, cut_path: bool
    ) -> None:
        """Apply the terminal-volume policy to the per-reservoir ``efin``.

        ``--terminal-volume-policy`` selects one of:

        * ``clamp`` (default): the previous behaviour plus one data guard:
          an ``efin`` above the reservoir's last-stage upper bound is
          clamped to it, with a warning (``vol_end >= efin > emax`` is
          infeasible by construction).
          A CFUE reservoir that no loaded cut governs keeps its hard
          VolFin, and a warning points at ``plp`` (PLP itself has no such
          floor, and an unreachable VolFin makes the LP infeasible).
        * ``plp``: PLP's rules, in PLP order:

          1. PLP's ``LeeManEmb`` last-stage maintenance override, with or
             without cuts (:meth:`_drop_efin_for_last_stage_maintenance`);
          2. no ``vol_end >= EmbVFin`` bound on CFUE reservoirs that no
             loaded FCF cut governs (:meth:`_drop_efin_for_uncut_cfue`):
             PLP's ``volfinem.f`` never pins a CFUE reservoir.  Without
             cuts their end-of-horizon water then has no value in the LP;
          3. the clamp above.

          Off the boundary-cut path, steps 1-2 touch only a HARD ``efin``:
          a priced one (``--soft-storage-bounds``) cannot make the LP
          infeasible.  Steps 1-2 follow ``--cuts-govern-terminal``.
        * ``legacy``: exactly the previous behaviour (step 1 only on the
          boundary-cut path, *cut_path*; no clamp).
        """
        policy = options.get("terminal_volume_policy", "clamp")
        govern = options.get("cuts_govern_terminal", True)
        if policy in ("legacy", "clamp"):
            if cut_path and govern:
                self._drop_efin_for_last_stage_maintenance()
            if policy == "clamp":
                self._clamp_efin_to_last_stage_emax()
                if govern:
                    self._warn_uncut_cfue_efin(cuts_loaded=cuts_loaded)
            return
        if govern:
            # Off the cut path this rule is new: leave a priced (soft)
            # efin alone, as the uncut-CFUE rule does.
            self._drop_efin_for_last_stage_maintenance(hard_only=not cut_path)
            self._drop_efin_for_uncut_cfue(cuts_loaded=cuts_loaded)
        self._clamp_efin_to_last_stage_emax()

    def _uncut_cfue_hard_efin(self, *, cuts_loaded: bool) -> list[dict[str, Any]]:
        """Reservoirs with a hard ``efin`` that are CFUE and cut-less."""
        centrals = self.parser.parsed_data.get("central_parser")
        if centrals is None:
            return []
        cfue = {
            str(c.get("name", "")): bool(c.get("cfue", True))
            for c in getattr(centrals, "centrals", [])
        }
        covered = set(self._build_cut_water_values()) if cuts_loaded else set()
        return [
            r
            for r in self.planning["system"].get("reservoir_array", [])
            if "efin" in r
            and not _efin_is_priced(r)
            and str(r.get("name", "")) not in covered
            and cfue.get(str(r.get("name", "")), False)
        ]

    def _warn_uncut_cfue_efin(self, *, cuts_loaded: bool) -> int:
        """Warn about hard VolFin floors PLP would not impose (``clamp``)."""
        kept = [
            str(r.get("name", ""))
            for r in self._uncut_cfue_hard_efin(cuts_loaded=cuts_loaded)
        ]
        if kept:
            _logger.warning(
                "terminal volume: %d CFUE reservoir(s) without boundary cuts "
                "keep PLP's VolFin as a HARD end-of-horizon floor, which PLP "
                "itself does not impose (volfinem.f pins only non-CFUE "
                "reservoirs): %s.  An unreachable VolFin makes the LP "
                "infeasible; pass --terminal-volume-policy plp to drop them.",
                len(kept),
                ", ".join(kept),
            )
        return len(kept)

    def _drop_efin_for_uncut_cfue(self, *, cuts_loaded: bool) -> int:
        """Drop ``efin`` from CFUE reservoirs that no loaded cut governs.

        PLP pins ``vol_end >= EmbVFin`` only on NON-CFUE reservoirs
        (``volfinem.f``); a CFUE reservoir's terminal value comes from the
        FCF cuts alone.  Without cuts covering it, PLP has no terminal
        floor for it, and its ``EmbVFin`` is often a placeholder (equal to
        or above ``vmax``).  Warns with the list: the LP then has no
        terminal value for that water (monolithic end effect).
        """
        dropped: list[str] = []
        for r in self._uncut_cfue_hard_efin(cuts_loaded=cuts_loaded):
            r.pop("efin", None)
            r.pop("efin_cost", None)
            dropped.append(str(r.get("name", "")))
        if dropped:
            _logger.warning(
                "terminal volume: %d CFUE reservoir(s) without boundary cuts "
                "had their PLP VolFin (efin) dropped, as PLP does "
                "(volfinem.f pins only non-CFUE reservoirs): %s.  Their "
                "end-of-horizon water has no value in the LP; load the "
                "boundary cuts, or pass --terminal-volume-policy legacy to "
                "keep VolFin as a hard floor.",
                len(dropped),
                ", ".join(dropped),
            )
        return len(dropped)

    def _last_stage_emax(self, reservoir: dict[str, Any]) -> float | None:
        """Upper volume bound of *reservoir* at the last stage [hm³].

        The smaller of the static ``emax`` / ``capacity`` and the
        ``plpmanem.dat`` maintenance ``emax`` at the last stage (if listed).
        """
        bounds = [
            float(v)
            for v in (reservoir.get("emax"), reservoir.get("capacity"))
            if isinstance(v, (int, float))
        ]
        manems = self.parser.parsed_data.get("manem_parser")
        stages = self.parser.parsed_data.get("stage_parser")
        if manems is not None and stages is not None:
            last = int(getattr(stages, "num_stages", 0))
            entry = manems.get_manem_by_name(str(reservoir.get("name", "")))
            if entry is not None and last > 0:
                for stage, emax in zip(entry["stage"], entry["emax"]):
                    if int(stage) == last:
                        bounds.append(float(emax))
        return min(bounds) if bounds else None

    def _clamp_efin_to_last_stage_emax(self) -> int:
        """Clamp an ``efin`` above the last-stage ``emax``, with a warning.

        ``vol_end >= efin`` with ``efin > emax`` is infeasible by
        construction, so it is input data the LP cannot honour.
        """
        clamped = 0
        for r in self.planning["system"].get("reservoir_array", []):
            efin = r.get("efin")
            if not isinstance(efin, (int, float)) or _efin_is_priced(r):
                continue
            emax = self._last_stage_emax(r)
            if emax is None or efin <= emax:
                continue
            _logger.warning(
                "terminal volume: reservoir '%s' efin %.4f hm3 exceeds its "
                "last-stage emax %.4f hm3 (infeasible as given); clamped "
                "to emax",
                r.get("name"),
                efin,
                emax,
            )
            r["efin"] = emax
            clamped += 1
        return clamped

    def _drop_efin_for_last_stage_maintenance(self, *, hard_only: bool = False) -> int:
        """Drop ``efin`` from reservoirs whose plpmanem.dat profile covers
        the last stage — PLP's ``LeeManEmb`` overwrites the vfin bound.

        PLP fixes the terminal reservoir floor in three ordered steps
        (``plp-main.F``): ``LeeCnfCen`` sets ``EmbVMin = VolMin`` for every
        stage; ``VolFinEmb`` (``volfinem.f:23``) overwrites the LAST stage
        with ``EmbVFin`` for the non-CFUE reservoirs (the hard vfin pin);
        then ``LeeManEmb`` (``leemanem.f:152``, a plain assignment)
        overwrites ``EmbVMin`` per-stage from ``plpmanem.dat`` — INCLUDING
        the last stage — for every reservoir that carries a maintenance
        profile.  So a reservoir listed in ``plpmanem.dat`` with an entry
        at the last stage LOSES its ``vol_end >= EmbVFin`` pin; its terminal
        floor becomes the maintenance ``emin`` (already emitted per-stage
        into ``Reservoir/emin.parquet`` by :class:`ManemWriter`).  Keeping
        ``efin`` would over-constrain it.

        Empirically verified 2026-07-09 against the PLP-written last-stage
        LP (``PLP_SCALEVDI_MODE=no``): PEHUENCHE (CFUE=F, NO maintenance)
        keeps VFin (121615.93 = plpcnfce Final ×1e5); PANGUE (CFUE=F, HAS
        maintenance) reverts to the maintenance VolMin (57583.4 = plpmanem
        stage-52 VolMin ×1e5), NOT its EmbVFin (67868).

        Applies regardless of ``EmbCFUE`` (LeeManEmb runs after both
        volfinem and the cut machinery); CFUE reservoirs already had
        ``efin`` dropped by :meth:`_apply_cuts_govern_terminal`, so this is
        idempotent for them and only adds the non-CFUE + maintenance case.
        """
        manems = self.parser.parsed_data.get("manem_parser")
        stages = self.parser.parsed_data.get("stage_parser")
        if manems is None or stages is None:
            return 0
        last_stage = int(getattr(stages, "num_stages", 0))  # PLP 1-based
        if last_stage <= 0:
            return 0
        dropped = 0
        for r in self.planning["system"].get("reservoir_array", []):
            if "efin" not in r or (hard_only and _efin_is_priced(r)):
                continue
            entry = manems.get_manem_by_name(str(r.get("name", "")))
            if entry is None:
                continue
            stage_arr = entry.get("stage")
            if stage_arr is None:
                continue
            # LeeManEmb only overwrites the stages the profile lists; the
            # vfin is wiped only when the LAST stage is among them.
            if last_stage in {int(s) for s in stage_arr}:
                r.pop("efin", None)
                r.pop("efin_cost", None)
                dropped += 1
        if dropped:
            _logger.info(
                "cuts_govern_terminal: %d reservoir(s) with a last-stage "
                "plpmanem.dat maintenance override had efin dropped — PLP "
                "LeeManEmb overwrites EmbVFin at the last stage.",
                dropped,
            )
        return dropped

    @staticmethod
    def _warn_if_unequal_probabilities(scenario_array: list[dict[str, Any]]) -> None:
        """Log a warning when scenario probabilities are not equal.

        The 1/NVarPhi probability factor applied in :mod:`planos_writer`
        assumes uniform scenario probabilities (PLP's convention).  If the
        caller overrode ``--probability-factors`` with unequal values, the
        cut export is approximate — the warning flags this as a follow-up.
        """
        if not scenario_array:
            return
        probs = [s.get("probability_factor", 1.0) for s in scenario_array]
        if not probs:
            return
        ref = probs[0]
        # Allow a tiny relative tolerance for rounding noise in the JSON.
        tol = 1e-9
        if any(abs(p - ref) > tol * max(1.0, abs(ref)) for p in probs):
            _logger.warning(
                "Boundary-cut export: scenarios have non-uniform "
                "probability_factor (%s); the 1/NVarPhi cut scaling assumes "
                "equal probabilities and is approximate in this case.",
                ", ".join(f"{p:g}" for p in probs[:8])
                + ("..." if len(probs) > 8 else ""),
            )

    # ``_build_stage_to_phase_map`` was the sole helper for
    # ``write_hot_start_cuts_csv`` (retired 2026-05).  Removed alongside
    # the hot-start CSV writer.

    @staticmethod
    def _load_variable_scales_file(file_path: Path) -> list[dict[str, Any]]:
        """Load variable scales from a JSON file.

        The file must contain a JSON array of objects, each with keys:
        ``class_name``, ``variable``, ``uid``, ``scale``.

        Returns an empty list on any read/parse error (with a warning log).
        """
        logger = logging.getLogger(__name__)
        try:
            with open(file_path, encoding="utf-8") as fh:
                data = json.load(fh)
            if not isinstance(data, list):
                logger.warning(
                    "variable-scales-file %s: expected a JSON array, got %s",
                    file_path,
                    type(data).__name__,
                )
                return []
            required_keys = {"class_name", "variable", "uid", "scale"}
            result: list[dict[str, Any]] = []
            for entry in data:
                if not isinstance(entry, dict) or not required_keys <= entry.keys():
                    logger.warning(
                        "variable-scales-file %s: skipping invalid entry %r "
                        "(expected keys: %s)",
                        file_path,
                        entry,
                        ", ".join(sorted(required_keys)),
                    )
                    continue
                result.append(entry)
            return result
        except (OSError, json.JSONDecodeError) as exc:
            logger.warning(
                "variable-scales-file %s: failed to load: %s", file_path, exc
            )
            return []

    def process_variable_scales(self, options: dict[str, Any]) -> None:
        """Build ``variable_scales`` entries in the options section.

        Generates VariableScale JSON entries for reservoir energy scaling
        and battery energy scaling, using the ``variable_scales`` mechanism
        in ``PlanningOptions`` rather than per-element fields.

        Scale priority (highest to lowest):
        1. Explicit ``--reservoir-energy-scale`` / ``--battery-energy-scale``.
        2. ``--auto-reservoir-energy-scale`` / ``--auto-battery-energy-scale``.
        3. ``--variable-scales-file`` entries (lowest priority).

        OFF by default — gtopt auto-scales reservoirs and batteries from emax.
        """
        if not options:
            return

        # Auto-scale is the default since per-element energy_scale fields have
        # been removed from the C++ structs. Use variable_scales exclusively.
        has_reservoir = "reservoir_energy_scale" in options or options.get(
            "auto_reservoir_energy_scale", False
        )
        has_battery = "battery_energy_scale" in options or options.get(
            "auto_battery_energy_scale", False
        )
        has_file = "variable_scales_file" in options

        if not has_reservoir and not has_battery and not has_file:
            return

        # --- Load file-based scales first (lowest priority) ---
        file_scales: list[dict[str, Any]] = []
        if has_file:
            file_path = options["variable_scales_file"]
            file_scales = self._load_variable_scales_file(Path(file_path))

        # Build a lookup of (class_name, variable, uid) → scale from the file
        # so we can skip file entries that are overridden by auto/explicit.
        file_scale_map: dict[tuple[str, str, int], float] = {}
        for entry in file_scales:
            key = (entry["class_name"], entry["variable"], entry["uid"])
            file_scale_map[key] = entry["scale"]

        # Track which (class_name, variable, uid) are set by auto/explicit
        computed_keys: set[tuple[str, str, int]] = set()

        scales: list[dict[str, Any]] = []

        # --- Reservoir energy scales ---
        if has_reservoir:
            reservoirs = self.planning["system"].get("reservoir_array", [])
            explicit_reservoir: dict[str, Any] = expand_values(
                options.get("reservoir_energy_scale") or {},
                [r["name"] for r in reservoirs],
                option="--reservoir-energy-scale",
                kind="reservoir",
                on_unknown=on_unknown_policy(options),
            )
            auto_reservoir = options.get("auto_reservoir_energy_scale", False)

            # Collect FEscala data from planos parser (plpplem1.dat)
            planos = self.parser.parsed_data.get("planos_parser")
            fescala_map: dict[str, Any] = {}
            if planos is not None:
                fescala_map = planos.reservoir_fescala

            # Collect central_parser energy_scale as fallback for auto mode
            central_parser = self.parser.parsed_data.get("central_parser")
            central_energy_scale: dict[str, Any] = {}
            if central_parser is not None:
                for central in central_parser.centrals:
                    if central.get("type") == "embalse" and "energy_scale" in central:
                        central_energy_scale[str(central["name"])] = central[
                            "energy_scale"
                        ]

            for rsv in reservoirs:
                name = rsv["name"]
                uid = rsv["uid"]
                scale = None

                # Priority 1: explicit --reservoir-energy-scale
                if name in explicit_reservoir:
                    scale = explicit_reservoir[name]
                # Priority 2: auto-rsv-energy-scale
                elif auto_reservoir:
                    # Try FEscala from plpplem1.dat first
                    fescala = fescala_map.get(name)
                    if fescala is not None:
                        scale = 10.0 ** (fescala - 6)
                    else:
                        # Fallback: central_parser's energy_scale (Escala/1e6)
                        scale = central_energy_scale.get(name)

                if scale is not None and scale != 1.0:
                    scales.append(
                        {
                            "class_name": "Reservoir",
                            "variable": "energy",
                            "uid": uid,
                            "scale": scale,
                            "name": name,
                        }
                    )
                    computed_keys.add(("Reservoir", "energy", uid))
                    # Scale flow (extraction) variables: energy is in GWh,
                    # flow is in hm³ ≈ energy/1000, so divide by 1000.
                    scales.append(
                        {
                            "class_name": "Reservoir",
                            "variable": "flow",
                            "uid": uid,
                            "scale": scale / 1000.0,
                            "name": name,
                        }
                    )
                    computed_keys.add(("Reservoir", "flow", uid))

        # --- Battery energy scales ---
        if has_battery:
            batteries = self.planning["system"].get("battery_array", [])
            explicit_energy: dict[str, Any] = expand_values(
                options.get("battery_energy_scale") or {},
                [b["name"] for b in batteries],
                option="--battery-energy-scale",
                kind="battery",
                on_unknown=on_unknown_policy(options),
            )
            auto_energy = options.get("auto_battery_energy_scale", False)
            for bat in batteries:
                name = bat["name"]
                uid = bat["uid"]
                scale = None

                # Priority 1: explicit --energy-scale
                if name in explicit_energy:
                    scale = explicit_energy[name]
                # Priority 2: auto-energy-scale → 0.01 for all PLP batteries
                elif auto_energy:
                    scale = 0.01

                if scale is not None and scale != 1.0:
                    scales.append(
                        {
                            "class_name": "Battery",
                            "variable": "energy",
                            "uid": uid,
                            "scale": scale,
                            "name": name,
                        }
                    )
                    computed_keys.add(("Battery", "energy", uid))
                    # Scale flow (finp/fout) with the same factor so
                    # energy-balance coefficients stay O(1).
                    scales.append(
                        {
                            "class_name": "Battery",
                            "variable": "flow",
                            "uid": uid,
                            "scale": scale,
                            "name": name,
                        }
                    )
                    computed_keys.add(("Battery", "flow", uid))

        # --- Merge file-based scales (lowest priority) ---
        for entry in file_scales:
            key = (entry["class_name"], entry["variable"], entry["uid"])
            if key not in computed_keys and entry["scale"] != 1.0:
                scales.append(entry)

        if scales:
            self.planning["options"]["variable_scales"] = scales
