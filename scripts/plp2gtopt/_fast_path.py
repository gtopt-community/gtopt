# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Iterative SDDP fast-path defaults for the plp2gtopt pipeline.

Single home for the benchmarked PLP-faithful SDDP config so the two entry
points stay in lock-step:

* ``main.build_options``        — the CLI path
* ``GTOptWriter.process_options`` — the writer-direct path (a raw opts dict
  handed straight to ``convert_plp_case`` with no CLI)

The config (benchmarked to ~PLP parity on the CEN65 2-year case):

* ``model_options.lp_reduction``        — elide provably-zero LP columns (~-19% wall)
* ``sddp_options.aperture_solve_mode``  = ``warm`` (dual aperture warm-start)
* ``sddp_options.aperture_chunk_mode``  = ``per_scene`` (every aperture of a
  scene warm-chained on one LP clone — 7.7x faster backward than
  ``per_aperture`` on the CEN y24 case, identical bounds)
* no per-pass ``forward_solver_options`` / ``backward_solver_options``
  algorithm block: gtopt's pass defaults apply (see below)
* ``sddp_options.low_memory_mode`` is NOT written: gtopt's ``compress``
  default applies (5.8x less peak memory than ``off`` on the CEN 2y case at
  the same wall time).  ``--solver-invariant`` pins ``compress`` explicitly
  and swaps in the barrier/primal-crossover forward config (off == compress
  bit-for-bit).

The bundled ``cplex.prm`` is made method-neutral for these methods (no
LPMethod / Advance / Presolve pin; see
``plp2gtopt.install_solver_param_files``), so gtopt's per-pass defaults
decide the method and presolve of every SDDP solve.

``cut_sharing_mode`` is not part of this block: :func:`settle_cut_sharing`
chooses it at the end of the conversion, when the apertures are known.
"""

from __future__ import annotations

import logging
from typing import Any

from gtopt_shared.scene_exchange import ExchangeGroups

_logger = logging.getLogger(__name__)

# Planning methods that receive the iterative fast-path defaults.
# ``monolithic`` is excluded (no aperture / SDDP machinery).
FAST_PATH_METHODS: frozenset[str] = frozenset({"sddp", "cascade", "cascade-reduced"})


def apply_iterative_fast_path(
    model_opts: dict[str, Any],
    sddp_opts: dict[str, Any],
    *,
    src_model: dict[str, Any] | None = None,
    src_sddp: dict[str, Any] | None = None,
    invariant: bool = False,
) -> None:
    """Apply the iterative SDDP fast-path defaults in place.

    Every field is a *default*: an explicit value already present in the
    target dicts (or seeded from the optional ``src_*`` planning dicts on
    the writer-direct path) wins. ``src_model`` / ``src_sddp`` are the
    source planning's ``model_options`` / ``sddp_options`` (empty on the
    CLI path, where there is nothing to inherit from).

    ``invariant`` selects the forward/backward LP algorithm:

    * ``False`` (default) — **dual simplex + warm-start** (``advanced_basis``
      on the forward).  Fastest, but the optimal *basis* is non-unique under
      LP degeneracy, so ``low_memory_mode`` off vs compress can land on
      different (equal-cost) vertices → non-reproducible per-cell LPs.

    * ``True`` — **barrier + primal crossover** (``crossover="primal"``).
      Barrier converges to the analytic-center point, then primal crossover
      lands on a deterministic vertex giving stable vertex duals.  (Interior
      duals — ``crossover="none"`` — would be presentation-independent too, but
      the no-aperture Benders cut path consumes the forward duals directly and
      interior duals there make LB overshoot UB, so we cross over to a vertex.)
      ``presolve`` is left at its default (ON):
      cold barrier re-factorizes from scratch every solve, so presolve
      shrinking the LP is pure benefit (unlike the dual+warm default, where
      presolve is disabled to preserve the warm basis).  Slower per solve and
      yields a different (equally valid) solution than the simplex vertex.
      The shipped ``cplex.prm`` is the same method-neutral file in both
      modes (``install_solver_param_files(..., invariant=True)`` only
      changes its marker line).
    """
    src_model = src_model or {}
    src_sddp = src_sddp or {}

    if src_model.get("lp_reduction") is not None:
        model_opts["lp_reduction"] = src_model["lp_reduction"]
    else:
        model_opts.setdefault("lp_reduction", True)

    sddp_opts.setdefault(
        "aperture_solve_mode", src_sddp.get("aperture_solve_mode") or "warm"
    )
    # Cross-pass basis warm-start: not written by default — gtopt's own
    # default (``off``: barrier forward without crossover, barrier+crossover
    # anchor per aperture chain) applies.  Measured on CEN 2y (CPLEX, 2
    # iterations) it beats the former explicit ``full_cross`` (6:18 vs 7:17
    # wall).  A source conf value passes through.
    if src_sddp.get("basis_cross_mode"):
        sddp_opts.setdefault("basis_cross_mode", src_sddp["basis_cross_mode"])
    if (
        "aperture_chunk_mode" not in sddp_opts
        and "aperture_chunk_size" not in sddp_opts
    ):
        # per_scene: every aperture of a (scene, phase) solved in series on
        # one LP clone, warm-chained off the resident basis.  Measured on the
        # CEN y24 case (16 scenes x 16 apertures, CPLEX): 2.5 vs 19.3
        # min/iteration backward against per_aperture, same bounds/memory.
        # A source conf may pin the mode and/or K (``chunked``); a legacy
        # integer ``aperture_chunk_size`` alone is passed through untouched so
        # gtopt's back-compat mapping (with its deprecation warning) applies.
        src_mode = src_sddp.get("aperture_chunk_mode")
        src_size = src_sddp.get("aperture_chunk_size")
        if src_mode is not None:
            sddp_opts["aperture_chunk_mode"] = src_mode
        if src_size is not None:
            sddp_opts["aperture_chunk_size"] = src_size
        if src_mode is None and src_size is None:
            sddp_opts["aperture_chunk_mode"] = "per_scene"

    # Memory mode.  No default is written: gtopt's own SDDP/cascade default
    # (``compress``) applies.  Measured on the CEN 2y case (CPLEX, 3 iters):
    # compress peaks at 4.5 GiB RSS vs 26.3 GiB for ``off``, in the same wall
    # time, and the bounds match ``off`` to ~1e-5 relative (dual simplex can
    # pick a different equal-cost vertex under degeneracy, nothing more).  An
    # explicit source ``low_memory_mode`` is passed through; --solver-invariant
    # pins ``compress`` explicitly (its barrier/primal-crossover forward makes
    # off and compress reproduce each other exactly).
    if src_sddp.get("low_memory_mode"):
        sddp_opts.setdefault("low_memory_mode", src_sddp["low_memory_mode"])
    elif invariant:
        sddp_opts.setdefault("low_memory_mode", "compress")

    # Per-pass solver options.  No algorithm / crossover / presolve /
    # advanced_basis is written: gtopt's pass defaults apply (barrier per
    # pass, crossover resolved from basis_cross_mode, presolve on; the
    # aperture chain switches itself to warm dual simplex with presolve
    # off). Until the per-pass non-optional fields
    # were silently dropped by the option merge, so the
    # ``{algorithm: dual, advanced_basis: true}`` blocks written here before
    # never took effect; emitting them now would turn the forward pass and
    # every backward first aperture into cold dual simplex, measured
    # 1.6-2x slower on CEN 2y (CPLEX).  Source-conf blocks pass through.
    fwd = sddp_opts.get("forward_solver_options")
    if fwd is None:
        fwd = dict(src_sddp.get("forward_solver_options") or {})
    bwd = sddp_opts.get("backward_solver_options")
    if bwd is None:
        bwd = dict(src_sddp.get("backward_solver_options") or {})
    if invariant:
        # off==compress reproducibility: a deterministic vertex in the
        # forward pass (barrier + PRIMAL crossover; presolve stays on by
        # default).  Not ``crossover: none``: interior duals feed the
        # no-aperture Benders cut path and make LB overshoot UB.
        fwd.setdefault("crossover", "primal")
    if fwd:
        sddp_opts["forward_solver_options"] = fwd
    if bwd:
        sddp_opts["backward_solver_options"] = bwd


def settle_cut_sharing(
    planning: dict[str, Any], groups: ExchangeGroups, *, plp_legacy: bool = False
) -> None:
    """Write the default ``cut_sharing_mode``; an explicit one is kept.

    ``none``: every scene keeps its own cuts.  With backward apertures each
    cut already averages the hydrologies, so a scene does not know its own
    future and nothing has to be shared.  The comparison with PLP
    (``--legacy-profile cen``) uses ``multicut``: one future-cost variable
    per scene, priced at its probability.

    Without apertures (*groups* says so) a scene sees only its own
    hydrology: the result is then a lower bound, and a warning tells it.
    """
    sddp_opts = planning["options"].setdefault("sddp_options", {})
    if sddp_opts.get("cut_sharing_mode") is not None:
        return
    if plp_legacy:
        sddp_opts["cut_sharing_mode"] = "multicut"
        return
    sddp_opts["cut_sharing_mode"] = "none"
    blind = [r for r in groups.reasons if "no backward aperture" in r]
    if blind:
        _logger.warning(
            "cut_sharing_mode = none without backward apertures: every scene "
            "knows its own future, so the expected cost is a lower bound (%s)",
            "; ".join(blind),
        )
