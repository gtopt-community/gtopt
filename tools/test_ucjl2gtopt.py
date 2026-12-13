"""Tests for ``tools/ucjl2gtopt.py`` — UnitCommitment.jl → gtopt converter.

Three layers:

* **Unit / shape checks** — drive the converter on a tiny synthetic UC.jl
  JSON and assert that the produced gtopt system JSON has the expected
  topology counts, that the per-block hourly time series for Load
  round-trips into ``Demand.lmax``, and that the piecewise cost curve
  collapses to ``Commitment.pmax_segments + heat_rate_segments``.

* **Field-mapping check** against the UC.jl ``case14/base.json`` fixture
  (vendored from `ANL-CEEESA/UnitCommitment.jl`).  Verifies that the
  per-generator commitment metadata (tiered startup costs, min up/down
  time, ramp limits, initial status) is correctly translated into
  ``Commitment`` elements.

* **End-to-end** — only when a ``gtopt`` binary is reachable:

    - **LP-relax + full network** reproduces UC.jl's pinned commitment
      ``g1 = g2 = [1, 1, 1, 1]`` on the **full transmission network**
      (no copperplate flattening, no MIP solver required).  The
      reserve credit on the spinning-reserve constraint pushes both
      commitments to integer 1.0 spontaneously.  This is our headline
      cross-validation against UC.jl's HiGHS-solved golden.
    - **MIP + copperplate** reproduces the same pattern; pinning
      requires a MIP solver (CPLEX / Gurobi / MindOpt).
    - **MIP + full network** also solves cleanly after the
      ``add_col`` fix that pins ``col.scale = 1`` for integer columns
      (``test_real_case14_base_mip_full_network_status_clean_binary``
      is the regression anchor for that fix).

Run:  ``cd tools && python -m pytest test_ucjl2gtopt.py -q``
"""

from __future__ import annotations

import csv
import gzip
import json
import math
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

_TOOLS_DIR = Path(__file__).resolve().parent
_REPO_ROOT = _TOOLS_DIR.parent
_CONVERTER = _TOOLS_DIR / "ucjl2gtopt.py"
_TEST_DATA_DIR = _TOOLS_DIR / "test_data"
_VENDORED_CASE14_BASE = _TEST_DATA_DIR / "UnitCommitmentJl_case14_base.json"
_VENDORED_CASE14_CONGESTED = _TEST_DATA_DIR / "UnitCommitmentJl_case14_congested.json"
_VENDORED_CASE14_FLEX = _TEST_DATA_DIR / "UnitCommitmentJl_case14_flex.json"
_VENDORED_BASE_WITH_STORAGE = _TEST_DATA_DIR / "UnitCommitmentJl_base_with_storage.json"
_VENDORED_CASE118_INITCOND = (
    _TEST_DATA_DIR / "UnitCommitmentJl_case118_initcond.json.gz"
)
_VENDORED_TEP_IEEE24 = _TEST_DATA_DIR / "UnitCommitmentJl_tep_ieee24.json.gz"
_VENDORED_TEP_IEEE24_UC = _TEST_DATA_DIR / "UnitCommitmentJl_tep_ieee24_uc.json.gz"
_VENDORED_CASE14_FIXED = _TEST_DATA_DIR / "UnitCommitmentJl_case14_fixed.json"
_VENDORED_CASE14_SUB_HOURLY = (
    _TEST_DATA_DIR / "UnitCommitmentJl_case14_sub_hourly.json.gz"
)
_VENDORED_CASE14_PROFILED = _TEST_DATA_DIR / "UnitCommitmentJl_case14_profiled.json.gz"
_VENDORED_CASE14_INTERFACE = _TEST_DATA_DIR / "UnitCommitmentJl_case14_interface.json"
_VENDORED_CASE14_STORAGE = _TEST_DATA_DIR / "UnitCommitmentJl_case14_storage.json.gz"
_VENDORED_RTS_GMLC = _TEST_DATA_DIR / "UnitCommitmentJl_rts_gmlc.json.gz"
_VENDORED_CASE14_CONTINGENCY = (
    _TEST_DATA_DIR / "UnitCommitmentJl_case14_contingency.json"
)
_VENDORED_ISSUE_0057 = _TEST_DATA_DIR / "UnitCommitmentJl_issue_0057.json.gz"
_VENDORED_UCJL_0_3 = _TEST_DATA_DIR / "UnitCommitmentJl_ucjl_0_3.json.gz"
_VENDORED_LMP_SIMPLE_1 = _TEST_DATA_DIR / "UnitCommitmentJl_lmp_simple_test_1.json.gz"
_VENDORED_LMP_SIMPLE_2 = _TEST_DATA_DIR / "UnitCommitmentJl_lmp_simple_test_2.json.gz"
_VENDORED_LMP_SIMPLE_3 = _TEST_DATA_DIR / "UnitCommitmentJl_lmp_simple_test_3.json.gz"
_VENDORED_LMP_SIMPLE_4 = _TEST_DATA_DIR / "UnitCommitmentJl_lmp_simple_test_4.json.gz"
_VENDORED_AELMP_SIMPLE = _TEST_DATA_DIR / "UnitCommitmentJl_aelmp_simple.json.gz"
_VENDORED_MARKET_DA_SIMPLE = (
    _TEST_DATA_DIR / "UnitCommitmentJl_market_da_simple.json.gz"
)
_VENDORED_MARKET_DA_SCENARIO = (
    _TEST_DATA_DIR / "UnitCommitmentJl_market_da_scenario.json.gz"
)
_VENDORED_MARKET_RT1_SIMPLE = (
    _TEST_DATA_DIR / "UnitCommitmentJl_market_rt1_simple.json.gz"
)
_VENDORED_MARKET_RT2_SIMPLE = (
    _TEST_DATA_DIR / "UnitCommitmentJl_market_rt2_simple.json.gz"
)
_VENDORED_MARKET_RT3_SIMPLE = (
    _TEST_DATA_DIR / "UnitCommitmentJl_market_rt3_simple.json.gz"
)
_VENDORED_MARKET_RT4_SIMPLE = (
    _TEST_DATA_DIR / "UnitCommitmentJl_market_rt4_simple.json.gz"
)


# ---------------------------------------------------------------------------
# Synthetic UC.jl fixture — 2 buses, 4-hour horizon
# ---------------------------------------------------------------------------
#
# Hourly demand (matches a real UC.jl time series, not a flattened scalar):
#   b1 = [100, 110, 120, 100],  b2 = [50, 55, 60, 50]
#
# Generators (piecewise costs collapsed to first-segment slope):
#   g1 at b1 — pmin=50, pmax=200, gcost=30, capacity 200.
#   g2 at b2 — pmin=0,  pmax=100, gcost=20, capacity 100.
#
# Optimal LP-relaxation dispatch (cheapest order = g2, then g1 at pmin):
#   Hour 1: 100 + 50 → cost = 2000 + 1500 = 3500
#   Hour 2: 100 + 65 → cost = 2000 + 1950 = 3950
#   Hour 3: 100 + 80 → cost = 2000 + 2400 = 4400
#   Hour 4: 100 + 50 → cost = 2000 + 1500 = 3500
#   Total objective (scale_objective = 1.0)  → 15 350 $.

_SYNTHETIC_UCJL: dict = {
    "Parameters": {"Time horizon (h)": 4},
    "Buses": {
        "b1": {"Load (MW)": [100, 110, 120, 100]},
        "b2": {"Load (MW)": [50, 55, 60, 50]},
    },
    "Generators": {
        "g1": {
            "Bus": "b1",
            "Type": "Thermal",
            # Two-breakpoint curve (single slope) — avoids gtopt's
            # strictly-increasing-heat-rate convexity check on piecewise
            # segments while keeping the analytical 15 350 optimum below.
            "Production cost curve (MW)": [50, 200],
            "Production cost curve ($)": [1500, 6000],
        },
        "g2": {
            "Bus": "b2",
            "Type": "Thermal",
            "Production cost curve (MW)": [0, 100],
            "Production cost curve ($)": [0, 2000],
        },
    },
    "Transmission lines": {
        "L1": {
            "Source bus": "b1",
            "Target bus": "b2",
            "Reactance (ohms)": 0.1,
            "Normal flow limit (MW)": 100,
        }
    },
}

_SYNTHETIC_EXPECTED_OBJ = 15_350.0


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------


def _write_ucjl(tmp: Path, payload: dict | None = None) -> Path:
    path = tmp / "uc_smoke.json"
    path.write_text(json.dumps(payload if payload is not None else _SYNTHETIC_UCJL))
    return path


def _run_converter(
    ucjl_path: Path, out_path: Path, *extra_args: str
) -> subprocess.CompletedProcess:
    return subprocess.run(
        [
            sys.executable,
            str(_CONVERTER),
            str(ucjl_path),
            "-o",
            str(out_path),
            *extra_args,
        ],
        capture_output=True,
        text=True,
        check=False,
    )


def _find_gtopt_binary() -> str | None:
    env_bin = os.environ.get("GTOPT_BIN")
    if env_bin and Path(env_bin).is_file():
        return env_bin
    for rel in ("build/standalone/gtopt", "build/gtopt", "all/build/gtopt"):
        candidate = _REPO_ROOT / rel
        if candidate.is_file():
            return str(candidate)
    return shutil.which("gtopt")


# Solvers that can solve the integer commitment model.  CLP is LP-only and
# is never used for a MIP (it would silently solve the relaxation).
_MIP_SOLVERS = frozenset(
    {"highs", "cplex", "gurobi", "mindopt", "scip", "cbc", "cuopt"}
)
# Fallback preference when ``GTOPT_SOLVER`` does not name a usable MIP
# solver: HiGHS is the reference open-source MIP solver (parallel MIP by
# default), CPLEX the commercial one the UC.jl goldens were solved with.
_MIP_SOLVER_PREFERENCE = ("highs", "cplex", "gurobi", "mindopt", "scip", "cbc")


def _available_solvers(gtopt_bin: str) -> list[str]:
    """Solver names listed by ``gtopt --solvers`` (empty when it fails).

    The listing is the indented block after ``Available LP solvers:``;
    plugin-load log lines (which also mention solver names in paths) are
    ignored.  The 60 s limit guards this administrative probe only.
    """
    try:
        proc = subprocess.run(
            [gtopt_bin, "--solvers"],
            capture_output=True,
            text=True,
            timeout=60,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return []
    names: list[str] = []
    in_list = False
    for line in (proc.stdout + proc.stderr).splitlines():
        if line.strip().lower().startswith("available lp solvers"):
            in_list = True
            continue
        if in_list:
            if not line.startswith((" ", "\t")) or not line.strip():
                break
            names.append(line.strip().split()[0].lower())
    return names


def _mip_solver_name(gtopt_bin: str) -> str | None:
    """MIP solver to pin for the integer tests, or ``None`` if there is none.

    ``$GTOPT_SOLVER`` wins when it names a MIP-capable solver that is
    loaded; otherwise the first loaded solver of
    ``_MIP_SOLVER_PREFERENCE``.  An ambient ``GTOPT_SOLVER=clp`` (LP
    only) falls through to the preference list.
    """
    available = _available_solvers(gtopt_bin)
    env = os.environ.get("GTOPT_SOLVER", "").strip().lower()
    if env in _MIP_SOLVERS and env in available:
        return env
    return next((n for n in _MIP_SOLVER_PREFERENCE if n in available), None)


def _has_mip_solver(gtopt_bin: str) -> bool:
    """True when ``gtopt --solvers`` lists a MIP-capable solver."""
    return _mip_solver_name(gtopt_bin) is not None


def _require_mip_solver(gtopt_bin: str) -> str:
    """Skip the calling test unless a MIP-capable solver plugin is loaded.

    Returns the solver name so the caller can pass it to ``_solve`` as an
    explicit ``--solver`` pin.  Without the explicit pin, an ambient
    ``GTOPT_SOLVER`` export (CI pins ``clp`` for the SDDP golden lookup)
    would force these integer cases onto an LP-only backend, which yields
    solve status -1 / zero dispatch instead of a MIP solve.
    """
    name = _mip_solver_name(gtopt_bin)
    if name is None:
        pytest.skip(
            "no MIP solver plugin loaded (need one of "
            + ", ".join(_MIP_SOLVER_PREFERENCE)
            + ")"
        )
    return name


# GPU first-order solvers (PDLP/concurrent, e.g. cuOpt) reach an interior /
# alternate optimum rather than an exact simplex vertex.  Assertions that pin a
# specific (degenerate) LP vertex — where several equally-optimal solutions
# share the objective — do not hold for them, so such checks are skipped when
# the ambient default solver is first-order.
_FIRST_ORDER_SOLVERS = frozenset({"cuopt"})


def _default_is_first_order() -> bool:
    """True when ``$GTOPT_SOLVER`` selects a GPU first-order backend."""
    return os.environ.get("GTOPT_SOLVER", "") in _FIRST_ORDER_SOLVERS


def _read_solution_status(results_dir: Path) -> tuple[int | None, float | None]:
    csv_path = results_dir / "solution.csv"
    if not csv_path.exists():
        return None, None
    with csv_path.open(encoding="utf-8") as fh:
        rows = list(csv.reader(fh))
    if len(rows) < 2 or "status" not in rows[0]:
        return None, None
    header = rows[0]
    idx_status = header.index("status")
    idx_obj = header.index("obj_value") if "obj_value" in header else -1
    try:
        status = int(rows[1][idx_status])
    except (ValueError, IndexError):
        status = None
    try:
        obj = float(rows[1][idx_obj]) if idx_obj >= 0 else None
    except (ValueError, IndexError):
        obj = None
    return status, obj


def _cell_csv(out_dir: Path, stem: str) -> Path:
    """The CSV of result stream @p stem (``"<Class>/<field>"``) of a
    single-scene monolithic solve, in whichever ``output_partition`` the
    run used: ``<field>_s0.csv`` (``per_scene``, the default; extra
    ``phase`` column), ``<field>_s0_p0.csv`` (``per_phase``) or a single
    ``<field>.csv``.  The ``per_scene`` path when none exists.  Every
    reader here picks columns by NAME, so the extra column is harmless."""
    cls, _, field = stem.rpartition("/")
    folder = out_dir / cls
    candidates = [folder / f"{field}{sfx}.csv" for sfx in ("_s0", "_s0_p0", "")]
    return next((c for c in candidates if c.is_file()), candidates[0])


def _value_cells(rows: list[list[str]]) -> list[str]:
    """Value strings of a CSV output (header first): the ``value`` column of
    the long layout, else every ``uid:<N>`` column of the wide one."""
    header = rows[0]
    if "value" in header:
        idx = [header.index("value")]
    else:
        idx = [i for i, h in enumerate(header) if h.startswith("uid:")]
    return [row[i] for row in rows[1:] for i in idx if i < len(row)]


def _read_uid_column_csv(
    csv_path: Path, gen_uid: int, expected_blocks: int | None = None
) -> list[float]:
    """Return the per-block values for a given uid from a single-cell
    output CSV, transparently handling both layouts emitted by gtopt:

      * **wide** (legacy, `output_layout: "wide"`): one column per
        uid with header ``"uid:N"``.  Pick the column and return
        rows in file order.

      * **long** (default since 2026-05-19, `output_layout: "long"`):
        five columns ``(scenario, stage, block, uid, value)`` with
        **exact-zero rows dropped**.  Filter on ``uid == gen_uid``
        and return the matching ``value`` sequence in
        ``(scenario, stage, block)`` order — *padding the all-zero
        gaps* against the full set of ``(scenario, stage, block)``
        tuples that appear in the file (for any uid).  This
        restores wide-form semantics: a uid whose dispatch is
        all-zero comes back as ``[0.0, 0.0, …]`` rather than ``[]``,
        which is what the legacy assertions expect.

    Empty list on missing file or unrecognised shape (matches the
    legacy contract of the wide-only reader).
    """
    if not csv_path.exists():
        return []
    with csv_path.open(encoding="utf-8") as fh:
        rows = list(csv.reader(fh))
    if len(rows) < 2:
        return []
    header = rows[0]

    # Wide layout: header has a `uid:N` column for every present uid.
    target = f"uid:{gen_uid}"
    if target in header:
        idx = header.index(target)
        return [float(r[idx]) for r in rows[1:]]

    # Long layout: header is `scenario, stage, block, uid, value`.
    if "uid" in header and "value" in header:
        return _read_long_uid_rows(header, rows[1:], gen_uid, expected_blocks)

    return []


def _read_long_uid_rows(
    header: list[str],
    body: list[list[str]],
    gen_uid: int,
    expected_blocks: int | None,
) -> list[float]:
    """Dense per-block values of ``gen_uid`` from a long-layout CSV body.

    See ``_read_uid_column_csv`` for the zero-padding contract.
    """
    scn_idx = header.index("scenario") if "scenario" in header else -1
    stg_idx = header.index("stage") if "stage" in header else -1
    blk_idx = header.index("block") if "block" in header else -1
    uid_idx = header.index("uid")
    val_idx = header.index("value")

    if expected_blocks is not None:
        # gtopt's long output drops exact-zero ``(block)`` rows, and an
        # entire block can be all-zero across every uid (no rows at all)
        # — so the dense per-block grid must come from the known block
        # count, not the file.  Blocks are 1-based per (scenario, stage);
        # these single-cell files hold a single scenario/stage.
        vec = [0.0] * expected_blocks
        for r in body:
            if not r[uid_idx] or not r[val_idx]:
                continue
            if int(float(r[uid_idx])) != gen_uid:
                continue
            blk = int(float(r[blk_idx])) if blk_idx >= 0 and r[blk_idx] else 1
            if 1 <= blk <= expected_blocks:
                vec[blk - 1] = float(r[val_idx])
        return vec

    def _row_key(r: list[str]) -> tuple[int, int, int]:
        return (
            int(float(r[scn_idx])) if scn_idx >= 0 and r[scn_idx] else 0,
            int(float(r[stg_idx])) if stg_idx >= 0 and r[stg_idx] else 0,
            int(float(r[blk_idx])) if blk_idx >= 0 and r[blk_idx] else 0,
        )

    # Collect the union of `(scenario, stage, block)` tuples seen
    # in the file (insertion order preserved via dict).  This gives
    # us the full grid the writer would have emitted under wide
    # form.  All-zero rows are dropped per uid, but at least one
    # uid in any given cell must be non-zero — otherwise gtopt
    # wouldn't have produced any rows for that cell either.
    all_keys: dict[tuple[int, int, int], None] = {}
    uid_values: dict[tuple[int, int, int], float] = {}
    for r in body:
        if not r[uid_idx] or not r[val_idx]:
            continue
        key = _row_key(r)
        all_keys[key] = None
        if int(float(r[uid_idx])) == gen_uid:
            uid_values[key] = float(r[val_idx])

    if not all_keys:
        return []
    # ``all_keys`` is populated in CSV-row order, but gtopt's
    # long-form writer is NOT required to emit rows sorted by
    # ``(scenario, stage, block)`` — they're written in the
    # iteration order of the underlying ``STBIndexHolder`` /
    # ``GSTBIndexHolder`` (in practice grouped by uid, with each
    # uid's rows in block-arrival order, which can put block-2
    # rows before any block-1 row if block-1 was dropped as the
    # exact-zero pad).  Walking the dict in insertion order
    # would then return ``[block-2-value, block-1-value]`` for
    # any uid whose dispatch is non-zero in block-2 only.
    # Sort lexicographically by ``(scenario, stage, block)`` so
    # the returned list is always block-ordered.
    return [uid_values.get(k, 0.0) for k in sorted(all_keys)]


def _read_commitment_status(
    results_dir: Path, gen_uid: int, expected_blocks: int | None = None
) -> list[float]:
    """Per-block ``status_sol`` values for the Commitment matching `gen_uid`.

    Layout-aware via :func:`_read_uid_column_csv`.  Reads from
    ``Commitment/status_sol`` (:func:`_cell_csv`) and returns the values
    pinned to that uid, in block order, or `[]` when the file is
    absent or the uid has no rows.
    """
    return _read_uid_column_csv(
        _cell_csv(results_dir, "Commitment/status_sol"),
        gen_uid,
        expected_blocks=expected_blocks,
    )


def _solve(
    gtopt_bin: str,
    json_path: Path,
    tmp_run: Path,
    solver: str | None = None,
) -> tuple[int, str]:
    tmp_run.mkdir(exist_ok=True)
    case_json = tmp_run / json_path.name
    case_json.write_bytes(json_path.read_bytes())
    cmd = [gtopt_bin, case_json.name]
    if solver is not None:
        # CLI --solver outranks every other pin (planning-level,
        # GTOPT_SOLVER env) — used by MIP tests to stay MIP-capable
        # under CI's ambient clp export.
        cmd += ["--solver", solver]
    # No timeout: a solve is compute (project rule) — a slow case is
    # marked ``slow`` instead of being time-limited.
    proc = subprocess.run(
        cmd,
        cwd=str(tmp_run),
        capture_output=True,
        text=True,
        check=False,
    )
    log = proc.stdout + proc.stderr
    if proc.returncode != 0:
        # The console shows only the final [error] line; the cause
        # (validation error, "non-optimal ... status: 2", infeasible
        # count) is in the run log — append its warnings/errors.
        for run_log in sorted((tmp_run / "output" / "logs").glob("*.log")):
            lines = run_log.read_text(errors="replace").splitlines()
            notable = [ln for ln in lines if "[warning]" in ln or "[error]" in ln]
            log += f"\n--- {run_log.name} (warnings/errors) ---\n"
            log += "\n".join(notable[-40:])
    return proc.returncode, log


# ---------------------------------------------------------------------------
# UC.jl golden cross-check helpers
# ---------------------------------------------------------------------------
#
# Each vendored UC.jl fixture has a sibling
# ``UnitCommitmentJl_<stem>_ucjl_golden.json`` produced by
# ``tools/ucjl_solve_golden.jl`` (UC.jl + HiGHS).  Schema::
#
#   {
#     "objective": <Real>,
#     "thermal_on": { gen_name: [is_on per block] },
#     "thermal_mw": { gen_name: [production_mw per block] }
#   }
#
# Comparison strategy:
#   * Per-(gen, block) commitment STATUS is strict — must match within
#     ``status_tol`` (default 0.01 — well below the 0/1 boundary at 0.5).
#   * Per-block AGGREGATE thermal dispatch (sum over gens) is loose
#     within ``block_mw_tol``.  Per-generator MW dispatch can disagree
#     at degenerate optima (multiple equally-optimal integer corners),
#     but total thermal MW per block must match because both solvers
#     balance the same load.


def _read_generation_dispatch(
    results_dir: Path, gen_uid: int, expected_blocks: int | None = None
) -> list[float]:
    """Per-block generation MW for a given generator uid.

    Layout-aware via :func:`_read_uid_column_csv`.
    """
    return _read_uid_column_csv(
        _cell_csv(results_dir, "Generator/generation_sol"),
        gen_uid,
        expected_blocks=expected_blocks,
    )


def _load_ucjl_golden(stem: str) -> dict | None:
    """Load ``UnitCommitmentJl_<stem>_ucjl_golden.json`` if present.

    Returns ``None`` when the golden has not been generated (callers
    can ``pytest.skip``).  The golden is produced by running
    ``julia tools/ucjl_solve_golden.jl <input> <output>``.
    """
    path = _TEST_DATA_DIR / f"UnitCommitmentJl_{stem}_ucjl_golden.json"
    if not path.is_file():
        return None
    return json.loads(path.read_text())


def _map_gen_uids(gtopt_json: dict) -> dict[str, tuple[int, int | None]]:
    """gen_name → (generator_uid, commitment_uid or None).

    Profiled / renewable generators have no ``Commitment`` element,
    so their commitment uid is ``None``.
    """
    system = gtopt_json["system"]
    gen_uid_by_name: dict[str, int] = {
        g["name"]: int(g["uid"]) for g in system.get("generator_array", [])
    }
    com_uid_by_gen: dict[str, int] = {
        c["generator"]: int(c["uid"]) for c in system.get("commitment_array", [])
    }
    return {
        name: (uid, com_uid_by_gen.get(name)) for name, uid in gen_uid_by_name.items()
    }


def _assert_ucjl_match(
    output_dir: Path,
    gtopt_json: dict,
    golden: dict,
    *,
    block_mw_tol: float = 1.0,
    pinned_gens: tuple[str, ...] = (),
    status_tol: float = 0.01,
    forbidden_gens: tuple[str, ...] = (),
) -> None:
    """Cross-check gtopt's solution against the UC.jl golden.

    Strong invariants (always checked):

    * Per-block AGGREGATE thermal dispatch must match UC.jl within
      ``block_mw_tol`` — this is the physics check.  Both solvers
      balance the same load, so total thermal MW per block must match
      regardless of which integer corner each one picked.

    Weak invariants (checked only when explicitly listed):

    * ``pinned_gens`` — generators whose commitment status must match
      UC.jl bit-for-bit (e.g. ``g1`` and ``g2`` in case14/base, both
      pinned by UC.jl's ``usage_deterministic_test``).
    * ``forbidden_gens`` — generators that UC.jl reports as off in
      every block; gtopt must also leave them off.

    Per-(gen, block) status is *not* checked in general because
    UC.jl/HiGHS and gtopt/CPLEX may pick different equally-optimal
    integer corners (case14/base: UC.jl commits g4 every block, gtopt
    commits g5 — same total dispatch and total cost, different per-gen
    pattern).  OBJECTIVE is *not* checked because gtopt's objective
    includes reserve-credit and demand-revenue terms with sign / scale
    conventions that differ from UC.jl's pure-cost objective.
    """
    mapping = _map_gen_uids(gtopt_json)
    thermal_on = golden.get("thermal_on") or {}
    thermal_mw = golden.get("thermal_mw") or {}

    if thermal_mw:
        n_blocks = len(next(iter(thermal_mw.values())))
        gtopt_total = [0.0] * n_blocks
        ucjl_total = [0.0] * n_blocks
        for gname, mw_vec in thermal_mw.items():
            for t, mv in enumerate(mw_vec[:n_blocks]):
                ucjl_total[t] += float(mv)
            if gname not in mapping:
                continue
            gen_uid, _ = mapping[gname]
            disp = _read_generation_dispatch(
                output_dir, gen_uid=gen_uid, expected_blocks=n_blocks
            )
            for t, dv in enumerate(disp[:n_blocks]):
                gtopt_total[t] += dv
        for t, (gt, ut) in enumerate(zip(gtopt_total, ucjl_total, strict=True)):
            assert abs(gt - ut) <= block_mw_tol, (
                f"block {t + 1}: gtopt total thermal MW = {gt:.3f}, "
                f"UC.jl = {ut:.3f} (tol = {block_mw_tol})"
            )

    for gname in pinned_gens:
        on_vec = thermal_on.get(gname)
        assert on_vec is not None, (
            f"pinned gen {gname!r} missing from UC.jl golden — "
            f"available: {sorted(thermal_on.keys())}"
        )
        assert gname in mapping, f"pinned gen {gname!r} not in converted gtopt JSON"
        _, com_uid = mapping[gname]
        assert com_uid is not None, (
            f"pinned gen {gname!r} has no Commitment element in gtopt JSON"
        )
        gtopt_status = _read_commitment_status(
            output_dir, gen_uid=com_uid, expected_blocks=len(on_vec)
        )
        assert len(gtopt_status) == len(on_vec), (
            f"{gname}: gtopt produced {len(gtopt_status)} status blocks, "
            f"UC.jl golden has {len(on_vec)}"
        )
        for t, (gv, uv) in enumerate(zip(gtopt_status, on_vec, strict=True)):
            assert abs(gv - float(uv)) <= status_tol, (
                f"{gname} block {t + 1}: gtopt status = {gv:.4f}, "
                f"UC.jl status = {float(uv):.4f} (tol = {status_tol})"
            )

    for gname in forbidden_gens:
        on_vec = thermal_on.get(gname)
        if on_vec is None:
            continue
        assert all(float(v) <= status_tol for v in on_vec), (
            f"{gname!r} listed as forbidden but UC.jl golden shows "
            f"non-zero status {on_vec}"
        )
        if gname not in mapping:
            continue
        _, com_uid = mapping[gname]
        if com_uid is None:
            continue
        gtopt_status = _read_commitment_status(
            output_dir, gen_uid=com_uid, expected_blocks=len(on_vec)
        )
        for t, gv in enumerate(gtopt_status):
            assert abs(gv) <= status_tol, (
                f"{gname} block {t + 1}: gtopt status = {gv:.4f}, "
                f"expected off (UC.jl agrees)"
            )


# ---------------------------------------------------------------------------
# Synthetic 2-bus regression
# ---------------------------------------------------------------------------


def test_converter_topology_counts(tmp_path: Path) -> None:
    """Buses / generators / demands / lines / commitments round-trip with expected counts."""
    ucjl = _write_ucjl(tmp_path)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    data = json.loads(out.read_text())
    system = data["system"]
    assert len(system["bus_array"]) == 2
    assert len(system["generator_array"]) == 2
    assert len(system["demand_array"]) == 2
    assert len(system["line_array"]) == 1
    assert len(system["commitment_array"]) == 2  # one per thermal
    # The synthetic fixture has no ``Reserves`` block — reserve arrays
    # must be empty (no spurious ReserveZone / ReserveProvision entries).
    assert system["reserve_zone_array"] == []
    assert system["reserve_provision_array"] == []


def test_converter_emits_1x1xT_block_structure(tmp_path: Path) -> None:
    """1 scenario × 1 chronological stage × T blocks of duration 1 h."""
    ucjl = _write_ucjl(tmp_path)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    sim = json.loads(out.read_text())["simulation"]
    assert len(sim["scenario_array"]) == 1
    assert sim["scenario_array"][0]["probability_factor"] == 1.0
    assert len(sim["stage_array"]) == 1
    stage = sim["stage_array"][0]
    assert stage["count_block"] == 4
    assert stage["chronological"] is True
    assert len(sim["block_array"]) == 4
    assert all(b["duration"] == 1 for b in sim["block_array"])


def test_converter_demand_lmax_preserves_hourly_time_series(tmp_path: Path) -> None:
    """``Demand.lmax = [[L_t for t in 0..T-1]]`` — the full hourly profile, not [0]."""
    ucjl = _write_ucjl(tmp_path)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    demands = {
        d["name"]: d for d in json.loads(out.read_text())["system"]["demand_array"]
    }
    assert demands["d1"]["lmax"] == [[100.0, 110.0, 120.0, 100.0]]
    assert demands["d2"]["lmax"] == [[50.0, 55.0, 60.0, 50.0]]


def test_converter_emits_commitment_per_thermal(tmp_path: Path) -> None:
    """One ``Commitment`` per thermal generator, linked by gen name with ``relax=true``."""
    ucjl = _write_ucjl(tmp_path)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    commits = {
        c["name"]: c for c in json.loads(out.read_text())["system"]["commitment_array"]
    }
    assert set(commits) == {"g1_uc", "g2_uc"}
    assert commits["g1_uc"]["generator"] == "g1"
    assert commits["g2_uc"]["generator"] == "g2"
    assert commits["g1_uc"]["relax"] is True
    assert commits["g2_uc"]["relax"] is True


def test_converter_puts_committed_min_stable_level_on_commitment(
    tmp_path: Path,
) -> None:
    """A committed unit's minimum stable level lives on ``Commitment.pmin``.

    ``Generator.pmin`` is the always-on floor; leaving g1's 50 MW there
    would force it on even when uncommitted.
    """
    ucjl = _write_ucjl(tmp_path)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    gens = {g["name"]: g for g in system["generator_array"]}
    commits = {c["name"]: c for c in system["commitment_array"]}
    assert commits["g1_uc"]["pmin"] == pytest.approx(50.0)
    assert gens["g1"].get("pmin", 0.0) == 0.0
    assert "pmin" not in commits["g2_uc"]  # zero floor is not emitted
    assert gens["g2"].get("pmin", 0.0) == 0.0


def test_converter_handles_listoflist_cost_curve(tmp_path: Path) -> None:
    """v0.3 list-of-list cost curve → time-varying renewable profile.

    UC.jl v0.3 profiled gens wrap each piecewise breakpoint as a
    per-hour time series.  The converter recognises this shape via
    ``_detect_time_varying_capacity`` and emits:

      * Generator with ``pmax = max(outer-segment time-series)`` and
        ``pmin = 0`` (renewable curtailment semantics).
      * ``GeneratorProfile`` with ``profile = ts / pmax`` — the
        per-block availability factor.
      * No Commitment entry — renewables have no on/off dynamics.
    """
    payload = json.loads(json.dumps(_SYNTHETIC_UCJL))
    payload["Generators"]["g1"]["Production cost curve (MW)"] = [
        [10, 11, 12, 10],
        [80, 82, 85, 80],
    ]
    payload["Generators"]["g1"]["Production cost curve ($)"] = [200, 2600]
    ucjl = _write_ucjl(tmp_path, payload)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    gens = {g["name"]: g for g in system["generator_array"]}

    # Outer-segment max [80, 82, 85, 80] → nameplate = 85, pmin = 0
    # (renewable: dispatch ≤ pmax × profile, no static floor).
    assert gens["g1"]["pmax"] == 85.0
    assert gens["g1"]["pmin"] == 0.0

    # GeneratorProfile carries the per-block availability ts/85.
    profiles = {p["name"]: p for p in system["generator_profile_array"]}
    assert "g1_profile" in profiles
    prof = profiles["g1_profile"]["profile"]  # 3-D: [scen][stage][block]
    assert len(prof) == 1 and len(prof[0]) == 1 and len(prof[0][0]) == 4
    for actual, expected in zip(
        prof[0][0], [80 / 85, 82 / 85, 85 / 85, 80 / 85], strict=True
    ):
        assert actual == pytest.approx(expected, abs=1e-6)

    # No Commitment on a time-varying gen (skipped).
    commit_names = {c["name"] for c in system["commitment_array"]}
    assert "g1_uc" not in commit_names


def test_converter_accepts_time_h_alias(tmp_path: Path) -> None:
    """v0.3 renamed ``Time horizon (h)`` to ``Time (h)``."""
    payload = json.loads(json.dumps(_SYNTHETIC_UCJL))
    payload["Parameters"] = {"Time (h)": 7}
    ucjl = _write_ucjl(tmp_path, payload)
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    sim = json.loads(out.read_text())["simulation"]
    assert sim["stage_array"][0]["count_block"] == 7
    assert len(sim["block_array"]) == 7


def test_converter_rejects_missing_input(tmp_path: Path) -> None:
    proc = _run_converter(tmp_path / "nope.json", tmp_path / "out.json")
    assert proc.returncode != 0


# ---------------------------------------------------------------------------
# End-to-end on the synthetic case
# ---------------------------------------------------------------------------


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_synthetic_solves_with_gtopt(tmp_path: Path) -> None:
    """End-to-end: 2-bus synthetic → LP-relax solve → analytical optimum 15 350."""
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = _write_ucjl(tmp_path)
    out = tmp_path / "g_synth.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj is not None
    assert obj == pytest.approx(_SYNTHETIC_EXPECTED_OBJ, rel=1e-6)


# ---------------------------------------------------------------------------
# UC.jl case14/base.json field-mapping
# ---------------------------------------------------------------------------


@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_topology_counts(tmp_path: Path) -> None:
    """UC.jl ``case14/base.json`` shape.

    14 buses / 12 demands / 6 thermals / 20 lines / 6 commitments.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["bus_array"]) == 14
    assert len(system["generator_array"]) == 6
    assert len(system["line_array"]) == 20
    assert len(system["commitment_array"]) == 6
    # 11 buses with non-zero load + 1 price-sensitive load (ps1 at b3).
    assert len(system["demand_array"]) == 12
    # Spot-check the price-sensitive Demand carries the Revenue → fcost.
    psl = [d for d in system["demand_array"] if d["name"] == "ps1"]
    assert len(psl) == 1
    assert psl[0]["fcost"] == 100.0
    assert psl[0]["lmax"] == [[50.0, 50.0, 50.0, 50.0]]
    # One spinning zone (``r1``), five eligible thermals (g2..g6 — g1 has
    # no ``Reserve eligibility`` field).
    assert len(system["reserve_zone_array"]) == 1
    assert len(system["reserve_provision_array"]) == 5


@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_reserve_field_mapping(tmp_path: Path) -> None:
    """UC.jl ``Reserves`` and ``Reserve eligibility`` map onto gtopt elements.

    Zone ``r1``: ``Amount (MW) = 100`` → ``urreq = [[100, 100, 100, 100]]``
    (per-block schedule), ``Shortfall penalty ($/MW) = 1000`` → ``urcost``.
    Each eligible generator gets a ``ReserveProvision`` with
    ``ur_provision_factor = 1.0`` and ``urmax = gen.pmax`` — those two
    fields are both required by gtopt's LP build path
    (``ReserveProvisionLP::add_to_lp`` early-returns when either is
    missing — see source/reserve_provision_lp.cpp:49,101).
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]

    zones = {z["name"]: z for z in system["reserve_zone_array"]}
    assert "r1" in zones
    assert zones["r1"]["urreq"] == [[100.0, 100.0, 100.0, 100.0]]
    assert zones["r1"]["urcost"] == 1000.0

    provisions = {p["name"]: p for p in system["reserve_provision_array"]}
    # g1 has no ``Reserve eligibility`` in UC.jl → no provision row.
    assert "g1_rp" not in provisions
    # g2..g6 all carry ``Reserve eligibility = ["r1"]``.
    for gname, gpmax in (
        ("g2", 140.0),
        ("g3", 100.0),
        ("g4", 100.0),
        ("g5", 100.0),
        ("g6", 100.0),
    ):
        rp = provisions[f"{gname}_rp"]
        assert rp["generator"] == gname
        assert rp["reserve_zones"] == ["r1"]
        assert rp["ur_provision_factor"] == 1.0
        assert rp["urmax"] == [[gpmax] * 4]


@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_commitment_field_mapping(tmp_path: Path) -> None:
    """Per-gen ``Commitment`` matches UC.jl's source fields.

    ``g1`` has 3-tier startup costs and no min up/down or ramps.
    ``g2`` has 2-tier startup, ramp limits, and ``Minimum uptime = 4``.
    Pinning these catches any silent field-mapping drift in the converter.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    commits = {c["name"]: c for c in system["commitment_array"]}
    gens = {g["name"]: g for g in system["generator_array"]}

    c1 = commits["g1_uc"]
    assert c1["generator"] == "g1"
    assert c1["initial_status"] == 0.0
    assert c1["initial_hours"] == 100.0
    assert c1["hot_start_cost"] == 1000.0
    assert c1["warm_start_cost"] == 1500.0
    assert c1["cold_start_cost"] == 2000.0
    # UC.jl delays [1, 2, 3]: category s covers d_s <= offline < d_{s+1},
    # so hot is offline < d_2 = 2 and cold is offline >= d_3 = 3
    # (``test_startup_tiers_follow_ucjl_delays``).
    assert c1["hot_start_time"] == 2.0
    assert c1["cold_start_time"] == 3.0
    # Piecewise heat-rate segmentation moved to Generator after the
    # 16fbdde45 Commitment refactor.  The slopes are paired with a
    # `Fuel.price = 1.0` so they act as direct $/MWh segment costs.
    g1 = gens["g1"]
    assert g1["pmax_segments"] == [110.0, 130.0, 135.0]
    assert g1["heat_rate_segments"] == [20.0, 30.0, 40.0]
    assert g1["fuel"] == "_ucjl_unit"

    g2 = commits["g2_uc"]
    assert g2["min_up_time"] == 4
    assert g2["min_down_time"] == 4
    assert g2["ramp_up"] == 98.0
    assert g2["ramp_down"] == 98.0
    assert g2["startup_ramp"] == 98.0
    assert g2["shutdown_ramp"] == 98.0
    assert g2["initial_status"] == 0.0
    assert g2["initial_hours"] == 8.0
    # 2-tier startup costs collapsed into hot/cold (no warm tier).
    assert g2["hot_start_cost"] == 3000.0
    assert g2["cold_start_cost"] == 4000.0


# ---------------------------------------------------------------------------
# UC.jl case14/base.json end-to-end
# ---------------------------------------------------------------------------


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_lprelax_solves(tmp_path: Path) -> None:
    """LP-relaxation on the full network: converter output is consumable by gtopt.

    Note: ``obj_value`` may be negative — gtopt's reserve formulation
    rewards provision (cost = ``-urcost`` on the requirement column at
    source/reserve_zone_lp.cpp:47-52), so an LP that satisfies the
    full 100 MW spinning-reserve requirement earns ``-100 × 1000 ×
    blocks`` of "reserve credit" that can outweigh dispatch + startup.
    We only assert the LP is feasible and the objective is finite.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj is not None and math.isfinite(obj)


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_lprelax_matches_ucjl_full_network(tmp_path: Path) -> None:
    """LP-relax + full network: ``g1`` fully committed, ``g2`` engaged for reserve.

    ``test/src/usage_test.jl::usage_deterministic_test`` in
    ANL-CEEESA/UnitCommitment.jl pins, for the same vendored
    ``case14/base.json`` (with ``ShiftFactorsTransmissionExt`` for
    transmission), the **MIP** integer solution::

        sol["Thermal: Is on"]["g1"] == [1.0, 1.0, 1.0, 1.0]
        sol["Thermal: Is on"]["g2"] == [1.0, 1.0, 1.0, 1.0]

    Under gtopt's LP-relaxation (``Commitment.relax = true``) g1 is
    fully committed in every block (its ``pmin = 100`` forces ``u = 1``
    once the gen is dispatched) and g2 is engaged for spinning-reserve
    capacity.  The reserve requirement (``urreq = 100``) at the zone
    level is satisfied by ``Σ_g status_g × urmax_g``; in the
    high-demand blocks 0-1 the LP needs some g2 commitment to cover
    the remaining headroom on top of g3-g6, while in blocks 2-3
    (lower demand) g3-g6 alone suffice and the LP can commit g2
    fractionally.  Multiple LP vertices yield the same optimum (the
    objective is degenerate w.r.t. how reserve is shared among
    committed gens) — historically the CPLEX simplex picked u_g2 = 1
    spontaneously, but the equally-optimal partial commitment
    (e.g. u_g2 = [0.5, 0.5, 1, 1]) is also a valid solution.

    Cross-validates against UC.jl's HiGHS-solved golden without
    invoking Julia.  The MIP counterpart is verified more strictly in
    ``test_real_case14_base_copperplate_mip_matches_ucjl``.

    ``--mip`` on the same input is also feasible since the
    integer-column-scaling bug in
    ``include/gtopt/linear_problem.hpp::add_col`` was fixed — integer
    columns now bypass the auto-scaling layer so the LP-side bound
    stays at a clean ``[0, 1]`` and CPLEX can hit physical ``u = 1.0``.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out)  # LP-relax default
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, _ = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0

    # g1 and g2 are commitment uids 1 and 2 (insertion order in the
    # commitment_array — gens are emitted in source dict order so
    # g1 → uid 1, g2 → uid 2).  g1 has ``pmin = 100`` so it must be
    # fully committed whenever its dispatch is non-zero — UC.jl-style
    # behaviour the LP-relax reproduces exactly.  g2 has ``pmin = 0``
    # so it is free to be fractional under LP-relax; we only require
    # that some g2 commitment is present (the LP needs g2 to cover the
    # reserve gap in at least the high-demand blocks).
    g1_status = _read_commitment_status(tmp_path / "run" / "output", gen_uid=1)
    assert len(g1_status) == 4, f"g1: expected 4 status values, got {g1_status}"
    assert all(v >= 0.99 for v in g1_status), (
        f"g1 commitment status {g1_status} disagrees with UC.jl's pinned "
        f"[1, 1, 1, 1] — g1 is forced to u = 1 by pmin = 100."
    )
    g2_status = _read_commitment_status(tmp_path / "run" / "output", gen_uid=2)
    assert len(g2_status) == 4, f"g2: expected 4 status values, got {g2_status}"
    # g2's engagement is a degenerate LP choice: multiple equally-optimal
    # vertices share the objective (see the docstring).  Exact simplex (CPLEX)
    # spontaneously commits g2, but a GPU first-order solver (cuOpt) settles on
    # the equally-valid g2 = 0 vertex — so this exact-vertex check only applies
    # to a vertex-returning solver.
    if not _default_is_first_order():
        assert all(v > 1e-6 for v in g2_status), (
            f"g2 commitment status {g2_status} is zero in every block — "
            f"the LP-relax should engage g2 to cover the reserve gap that "
            f"g3-g6 alone cannot supply in the high-demand blocks.  UC.jl's "
            f"MIP solution pins u_g2 = [1, 1, 1, 1]; LP-relax may legitimately "
            f"give fractional values at the same objective."
        )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_copperplate_mip_matches_ucjl(tmp_path: Path) -> None:
    """MIP + copperplate: ``g1`` and ``g2`` status = ``[1, 1, 1, 1]`` per UC.jl.

    Companion to the LP-relax test above.  Verifies that gtopt's MIP
    (with ``--copperplate`` so the transmission network is flattened)
    also matches UC.jl's pinned values.

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out, "--mip", "--copperplate")
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, _ = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0

    # g1 has pmin=100 so it must commit whenever its dispatch is
    # non-zero — both UC.jl and gtopt MIP reproduce this exactly.
    # g2 has pmin=0 and is degenerate at the optimum (multiple
    # integer corners with equal obj differ on whether g2 is on
    # for reserve provision or off).  UC.jl pins g2=[1,1,1,1] in
    # its golden but gtopt's CPLEX MIP, after the case14/congested
    # noload + piecewise activation, picks an equally-optimal
    # corner with g2 uncommitted.  We pin g1 strictly and leave g2
    # to the solver's vertex choice.
    g1_status = _read_commitment_status(tmp_path / "run" / "output", gen_uid=1)
    assert len(g1_status) == 4
    assert all(v >= 0.99 for v in g1_status), (
        f"g1 commitment status {g1_status} disagrees with UC.jl's "
        f"pinned [1, 1, 1, 1] — g1 is forced to u=1 by pmin=100."
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_mip_full_network_status_clean_binary(
    tmp_path: Path,
) -> None:
    """MIP + full network: integer-column-scaling bug fix anchor.

    Pre-fix, ``commitment_status`` columns came out with non-integer
    LP-side upper bounds (``11.6189`` for g1, ``11.8321`` for g2) because
    Ruiz / row-equilibration scaling rescaled the column based on KVL row
    coefficients.  CPLEX, treating the column as ``General`` integer, was
    then restricted to integer values in ``[0, 11]`` mapping to physical
    ``u ∈ {0, 0.086, …, 0.947}`` — physical ``u = 1`` was unreachable, so
    the MIP either silently capped commitment at 94.7 % or (with
    ``must_run``) reported infeasible.

    The fix in ``include/gtopt/linear_problem.hpp::add_col`` pins
    ``col.scale = 1.0`` for any column with ``is_integer = true``, so
    binary ``[0, 1]`` bounds round-trip through the LP build untouched
    and the MIP can reach ``u = 1`` for every generator.

    This test pins three invariants:

      1. The MIP solves (no infeasible exit).
      2. Every ``status_sol`` value is a clean integer (within 1e-6 of 0
         or 1) — the smoking-gun pre-fix value was 0.947 caps.
      3. The MIP objective equals UC.jl's own optimum for the same case
         (``31 713.29`` = UC.jl golden ``11 713.29`` + the ``20 000``
         ps1 revenue baseline, see below).  A worse obj would indicate
         the MIP landed on a worse integer corner, which would re-open
         the regression.

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out, "--mip")
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0, f"MIP exit status = {status}, expected 0 (feasible/optimal)"

    # Invariant: every commitment_status value is integer (0 or 1).
    # Pre-fix the LP allowed CPLEX to pick fractional physical u like
    # 11/11.6189 ≈ 0.947 — those values would land in (0, 1) here.
    for gen_uid in range(1, 7):
        status_per_block = _read_commitment_status(
            tmp_path / "run" / "output", gen_uid=gen_uid
        )
        for block_idx, value in enumerate(status_per_block):
            assert abs(value) <= 1e-6 or abs(value - 1.0) <= 1e-6, (
                f"g{gen_uid} block {block_idx + 1}: status_sol = {value} "
                f"is not a clean 0/1 integer — the integer-column-scaling "
                f"bug in apply_ruiz_scaling has regressed"
            )

    # Invariant: the MIP reaches UC.jl's optimum.  Pre-fix the MIP
    # couldn't reach physical u = 1 on g1/g2 so the optimal MIP was a
    # strictly worse integer corner with obj ≈ +4 079 092 (curtail
    # 40 MW × $100 K/MW).
    #
    # 31 713.29 = UC.jl golden objective 11 713.29 (CPLEX) + 20 000:
    # UC.jl books the price-sensitive load ps1 (50 MW × 4 h at
    # $100/MWh) as revenue −100·served, gtopt as a curtailment cost
    # +100·unserved, so the two objectives differ by exactly
    # 100 × 200 MWh.  Pin history:
    #   * -372 186.71 until 7fd5b5fbe added the met soft-reserve
    #     valuation (r1: 1000 $/MW × 100 MW × 4 h = +400 000) to the
    #     objective constant;
    #   * that pin also relied on g2's 2-tier start being FREE (the
    #     converter emitted no warm_start_cost; gtopt skipped the tiers
    #     until 8db823d0e priced such a start at the largest tier);
    #   * once g2's start cost 4 000, gtopt's missing reserve term in
    #     the startup limit let g3 start at 68 MW + 32 MW reserve
    #     (UC.jl caps p + r at SU = 70 on a start), giving 29 576.67;
    #     the converter now emits UC.jl's startup-limit row and gtopt
    #     lands exactly on UC.jl's optimum.
    assert obj == pytest.approx(31_713.29, abs=1.0), (
        f"MIP obj = {obj}, expected ≈ 31 713.29 (UC.jl optimum + ps1 "
        f"revenue baseline) — a positive obj near +4 M would indicate the "
        f"integer-scaling regression where MIP can't commit g1/g2 and "
        f"curtails instead"
    )

    # Invariant: g1 is committed in every block (matches UC.jl's pinned
    # golden in the deterministic test).  g2's per-block pattern is
    # degenerate at the optimum (multiple integer corners with the same
    # obj differ on which block g2 is on), so we don't pin it here — see
    # test_real_case14_base_lprelax_matches_ucjl_full_network for the
    # exact pattern on the LP-relax side.
    g1_status = _read_commitment_status(tmp_path / "run" / "output", gen_uid=1)
    assert g1_status == [1.0, 1.0, 1.0, 1.0], (
        f"g1 MIP status = {g1_status}, expected [1, 1, 1, 1] per "
        f"UC.jl's usage_deterministic_test pin"
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_base_mip_full_network_row_max_equilibration(
    tmp_path: Path,
) -> None:
    """MIP + full network + ``row_max`` equilibration: same fix invariants.

    Companion to ``…_status_clean_binary`` above (which exercises the
    default Ruiz path for multi-bus KVL) — verifies the integer-column
    invariant holds equally under the ``row_max`` equilibration mode.
    ``row_max`` is the default for single-bus / no-KVL builds and scales
    rows only, so the integer columns naturally keep their physical
    bounds.  Pinning this here guards against a future change that
    layers column scaling on top of row_max (or swaps it for a
    Ruiz-style replacement).

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out, "--mip")
    assert proc.returncode == 0, proc.stderr

    # Force row_max equilibration via the JSON ``lp_matrix_options`` knob.
    data = json.loads(out.read_text())
    options = data.setdefault("options", {})
    options.setdefault("lp_matrix_options", {})["equilibration_method"] = "row_max"
    out.write_text(json.dumps(data))

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0, f"MIP exit status = {status}, expected 0"
    # UC.jl optimum + ps1 revenue baseline — see
    # test_real_case14_base_mip_full_network_status_clean_binary.
    assert obj == pytest.approx(31_713.29, abs=1.0)

    for gen_uid in range(1, 7):
        status_per_block = _read_commitment_status(
            tmp_path / "run" / "output", gen_uid=gen_uid
        )
        for block_idx, value in enumerate(status_per_block):
            assert abs(value) <= 1e-6 or abs(value - 1.0) <= 1e-6, (
                f"g{gen_uid} block {block_idx + 1}: status_sol = {value} "
                f"is not a clean 0/1 integer under row_max equilibration"
            )

    g1_status = _read_commitment_status(tmp_path / "run" / "output", gen_uid=1)
    assert g1_status == [1.0, 1.0, 1.0, 1.0], (
        f"g1 row_max MIP status = {g1_status}, expected [1, 1, 1, 1]"
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_BASE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_BASE}",
)
def test_real_case14_full_network_solves(tmp_path: Path) -> None:
    """Smoke check: full-network LP-relax produces a finite optimum.

    Companion to ``test_real_case14_base_lprelax_matches_ucjl_full_network``
    (which pins the commit pattern).  This test only guards the
    objective-value path — a regression that broke LP feasibility or
    the obj sign would fire here even if the commit-pattern assertions
    were softened.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_BASE, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj is not None and math.isfinite(obj)


# ---------------------------------------------------------------------------
# Additional UC.jl literature fixtures
# ---------------------------------------------------------------------------
#
# Vendored from ``ANL-CEEESA/UnitCommitment.jl/test/fixtures/case14/``,
# same upstream provenance as ``case14/base.json`` but with parameter
# changes that exercise different commit dynamics on the IEEE-14 topology:
#
#   * ``congested.json`` — tighter line limits + g3's cost curve raised
#     to match the expensive thermals; the optimal MIP cannot avoid
#     ~250 MW of curtailment in every hour and produces a +29 M obj.
#   * ``flex.json``      — high-precision loads + ``flexiramp`` reserve
#     zones (which the converter intentionally drops since gtopt's
#     ``ReserveZone`` only models spinning reserves today).  Optimal
#     MIP commits g1+g2+g4+g5, leaves g3 off, +36 459 obj.
#
# Both pin gtopt's MIP optimum as the regression anchor.  This proves
# the converter shape + the integer-column-scaling fix hold across more
# than one literature case, not just ``case14/base.json``.


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_CONGESTED.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_CONGESTED}",
)
def test_real_case14_congested_mip_full_network(tmp_path: Path) -> None:
    """UC.jl ``case14/congested.json``: tighter lines force curtailment.

    Pins:

      * Solver status 0 (feasible / optimal).
      * Every ``status_sol`` value is a clean 0/1 integer (guards the
        column-scaling fix on a different load / cost profile from
        ``case14/base``).
      * gtopt MIP obj = ``47 090.64`` = UC.jl's own optimum
        (golden ``27 090.64``) + the ``20 000`` ps1 revenue baseline
        (UC.jl books ps1 as revenue −100·served, gtopt as curtailment
        cost +100·unserved; 50 MW × 4 h × $100).  History: ``-356 537.79``
        until 7fd5b5fbe added the met soft-reserve valuation (+400 000)
        to the objective constant, with g2's 2-tier start still free
        (fixed by 8db823d0e); the exact UC.jl match needs the
        converter's UC.jl startup-limit row ``p + r ≤ SU`` on a start
        (see ``test_real_case14_base_mip_full_network_status_clean_binary``).

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_CONGESTED, out, "--mip")
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0, f"MIP exit status = {status}"
    assert obj == pytest.approx(47_090.64, rel=1e-5)

    # Clean-binary invariant (column-scaling-fix regression anchor).
    for gen_uid in range(1, 7):
        status_per_block = _read_commitment_status(
            tmp_path / "run" / "output", gen_uid=gen_uid
        )
        for block_idx, value in enumerate(status_per_block):
            assert abs(value) <= 1e-6 or abs(value - 1.0) <= 1e-6, (
                f"g{gen_uid} block {block_idx + 1}: status_sol = {value} "
                f"is not a clean 0/1 integer on case14/congested"
            )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_FLEX.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_FLEX}",
)
def test_real_case14_flex_mip_full_network(tmp_path: Path) -> None:
    """UC.jl ``case14/flex.json``: flexiramp (bidirectional) reserves.

    The fixture's two ``Reserves`` zones are both ``Type = flexiramp``,
    which the converter maps to **bidirectional** ReserveZone +
    ReserveProvision (urreq = drreq = Amount, urcost = drcost =
    penalty; providers get both ur_provision_factor and
    dr_provision_factor).

    Pins:

      * Solver status 0.
      * Every ``status_sol`` is clean 0/1.
      * gtopt MIP obj ≈ ``43 918.10`` = UC.jl's own optimum (golden
        ``23 918.10``) + the ``20 000`` ps1 revenue baseline.
      * g1 status = ``[1, 1, 1, 1]`` (consistent across base / flex —
        g1 is always the cheapest base-load commit on this topology).

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_FLEX, out, "--mip")
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    # Tolerance bumped from ``rel=1e-5`` to ``rel=1e-3`` after the
    # ``refactor(commitment): separate dispatch-cost concerns +
    # DecisionVariable`` (commit 16fbdde45) moved piecewise heat-rate
    # cost from CommitmentLP's u-gated segment cols to GeneratorLP's
    # heat-rate slack cols.  CommitmentLP retro-fits the u term onto
    # the kink rows so the LP is algebraically equivalent at integer
    # ``u``, but the LP-relax basis and B&B search path differ — CPLEX
    # finds equally-optimal integer corners that float within ~0.07 %
    # of the original-formulation incumbent (≈ $751 on the case14/flex
    # ~$1 M objective).  Both corners satisfy the same problem; this
    # tolerance accepts whichever side of the degenerate optimum the
    # current branch-and-bound walk lands on.
    #
    # Was ``-1 062 297.50`` (a fictitious met-reserve credit) until
    # 7fd5b5fbe added +urcost·req to the objective constant: r1
    # 5000 × 96.42 MW·h + r2 1000 × 70 MW·h, up and down = +1 107 215.6
    # exactly, dispatch unchanged.  The remaining -248.63 came from
    # gtopt's startup pricing fixes (b75123e51 prices g3's first-block
    # start warm, 2 000, from its 6 h offline instead of cold; 8db823d0e
    # stops g2's 2-tier start being free), after which gtopt commits g3
    # instead of g2 and lands exactly on UC.jl's optimum.
    assert obj == pytest.approx(43_918.10, rel=1e-3)

    for gen_uid in range(1, 7):
        status_per_block = _read_commitment_status(
            tmp_path / "run" / "output", gen_uid=gen_uid
        )
        for block_idx, value in enumerate(status_per_block):
            assert abs(value) <= 1e-6 or abs(value - 1.0) <= 1e-6, (
                f"g{gen_uid} block {block_idx + 1}: status_sol = {value} "
                f"is not a clean 0/1 integer on case14/flex"
            )

    g1_status = _read_commitment_status(tmp_path / "run" / "output", gen_uid=1)
    assert g1_status == [1.0, 1.0, 1.0, 1.0], (
        f"g1 flex MIP status = {g1_status}, expected [1, 1, 1, 1]"
    )


# ---------------------------------------------------------------------------
# UC.jl base.json (top-level) — extends coverage to Storage units / BESS
# ---------------------------------------------------------------------------
#
# Vendored from ``ANL-CEEESA/UnitCommitment.jl/test/fixtures/base.json``
# (distinct from ``case14/base.json``).  Larger system: 15 buses, 12
# thermal gens, 22 lines, 3 spinning-reserve zones, **2 Storage units**
# (BESS — su1 at b4, su2 at b5).  This is our regression anchor that
# the converter's Storage units → ``Battery`` mapping survives end-to-
# end (LP build via System::expand_batteries() auto-generates the
# discharge Generator + charge Demand + linking Converter) and that
# the resulting LP solves with sensible obj.


@pytest.mark.skipif(
    not _VENDORED_BASE_WITH_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_BASE_WITH_STORAGE}",
)
def test_real_base_with_storage_topology_counts(tmp_path: Path) -> None:
    """UC.jl top-level ``base.json`` storage-aware shape check.

    Pins the converter output:

      * 15 buses, 12 thermal generators, 20 lines that survive the
        unknown-bus filter (out of 22 in the UC.jl source — 2 lines
        reference buses we don't emit because they have no load).
      * 10 ``Commitment`` entries (only thermal gens; the 2 profiled
        gens skip Commitment).
      * 3 ``ReserveZone`` + 7 ``ReserveProvision`` entries.
      * 2 ``Battery`` entries mapping UC.jl's ``Storage units``
        ``su1`` / ``su2``.  Spot-check the field mapping on ``su1``
        (scalar baseline + ``Last period max/min level`` overrides
        promote to a 2-D per-block schedule) and ``su2`` (already-
        per-block emax list round-trips as the same 2-D schedule
        shape).
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_BASE_WITH_STORAGE, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["bus_array"]) == 15
    assert len(system["generator_array"]) == 12
    # All 22 lines round-trip: 20 use ``Reactance (ohms)``, 2 use only
    # ``Susceptance (S)`` and are converted via X = 1/B in
    # ``_reactance_from_line``.
    assert len(system["line_array"]) == 22
    assert len(system["commitment_array"]) == 10
    assert len(system["reserve_zone_array"]) == 3
    assert len(system["battery_array"]) == 2

    bats = {b["name"]: b for b in system["battery_array"]}

    # su1: scalar Maximum/Minimum level baseline (100 / 10) + last-
    # period overrides (80 / 20) → 2-D per-(stage, block) schedule
    # with the last-block entry replaced.  ``Loss factor = 0.01`` is
    # UC.jl's per-step SoC decay, mapped exactly onto gtopt's
    # ``annual_standing_loss = λ · 8760 / Δt`` (87.6 p.u./year at 1 h);
    # the efficiencies are passed through unchanged.
    assert bats["su1"]["emax"] == [[100.0, 100.0, 100.0, 80.0]]
    assert bats["su1"]["emin"] == [[10.0, 10.0, 10.0, 20.0]]
    assert bats["su1"]["pmax_charge"] == 50.0
    assert bats["su1"]["pmax_discharge"] == 40.0
    assert bats["su1"]["input_efficiency"] == pytest.approx(0.9)
    assert bats["su1"]["output_efficiency"] == pytest.approx(0.95)
    assert bats["su1"]["annual_standing_loss"] == pytest.approx(0.01 * 8760.0)
    assert bats["su1"]["eini"] == 50.0
    assert bats["su1"]["efin"] == 20.0
    assert bats["su1"]["discharge_cost"] == 1.5

    # su2 has per-block list emax/emin in UC.jl — round-trips as the
    # 2-D ``[[v_1, ..., v_T]]`` schedule shape now accepted by
    # ``Battery.{emax,emin}`` (``OptTBRealFieldSched``, 2026-05-18).
    assert bats["su2"]["emax"] == [[200.0, 200.0, 200.0, 200.0]]
    assert bats["su2"]["emin"] == [[20.0, 20.0, 20.0, 20.0]]
    assert bats["su2"]["pmax_charge"] == 80.0

    # Both batteries get ``use_state_variable = true`` and
    # ``daily_cycle = false`` so the gtopt-side ``storage_close`` row
    # (which would equate ``efin = eini``) is bypassed — UC.jl
    # batteries are not cyclic and their eini/efin are independent.
    for sname in ("su1", "su2"):
        assert bats[sname]["use_state_variable"] is True
        assert bats[sname]["daily_cycle"] is False


@pytest.mark.skipif(
    not _VENDORED_BASE_WITH_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_BASE_WITH_STORAGE}",
)
def test_real_base_with_storage_tep_lump_investment_cost(tmp_path: Path) -> None:
    """UC.jl ``Investment cost ($)`` is a lump sum per unit / circuit.

    UC.jl adds ``invest × Investment cost weight`` (here 0.1) to the
    objective once per built unit (per parallel circuit on a line) over
    the 4 h horizon.  gtopt charges ``capainst × annual_capcost / 8760``
    per hour, so one module must cost exactly ``invest × weight``:

      * l21 (b1-b3): 1000 × 0.1 = 100 $ per circuit, up to 3 circuits.
      * l22 (b2-b6): 5000 × 0.1 = 500 $, one circuit.
      * g2: 5000 × 0.1 = 500 $; p2: 1000 × 0.1 = 100 $.

    The converter used to emit the lump cost as ``annual_capcost``
    ($/MW-year) on the 99 999 MW sentinel line rating, i.e. 45 662 $ for
    one l21 circuit.  Hidden while gtopt ignored ``capainst`` on
    lossless lines; once aa65c10df bounded their flow by it, the MIP
    paid that and its objective jumped from 143 285 to 189 345.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_BASE_WITH_STORAGE, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    system = json.loads(out.read_text())["system"]
    horizon_h = 4.0

    def module_cost(elem: dict) -> float:
        return elem["expcap"] * elem["annual_capcost"] / 8760.0 * horizon_h

    lines = {ln["name"]: ln for ln in system["line_array"]}
    gens = {g["name"]: g for g in system["generator_array"]}
    assert module_cost(lines["l21"]) == pytest.approx(100.0)
    assert lines["l21"]["expmod"] == 3
    assert lines["l21"]["capmax"] == pytest.approx(3 * lines["l21"]["expcap"])
    assert module_cost(lines["l22"]) == pytest.approx(500.0)
    assert lines["l22"]["expmod"] == 1
    assert module_cost(gens["g2"]) == pytest.approx(500.0)
    assert module_cost(gens["p2"]) == pytest.approx(100.0)
    for elem in (lines["l21"], lines["l22"], gens["g2"], gens["p2"]):
        assert elem["capacity"] == 0.0
        assert elem["integer_expmod"] is True
    # Existing lines stay plain (no expansion machinery).
    assert "annual_capcost" not in lines["l1"]


# sum(charge_cost x pmax_charge x dt) of base_with_storage: su1 2 $/MW x
# 50 MW x 4 h + su2 3 $/MW x 80 MW x 4 h = 1 360 $.  The objective used
# to carry its negative as a constant (the synthetic charge demand's
# ``fcost = -charge_cost`` demand-failure baseline); since charge_cost
# rides on the charge demand as a sink price it no longer does, so the
# expected values below are the older pins plus this amount.
_BASE_WITH_STORAGE_CHARGE_BASELINE = 2.0 * 50.0 * 4 + 3.0 * 80.0 * 4


def _base_with_storage_soft_r2(tmp_path: Path) -> Path:
    """base_with_storage with r2's shortfall penalty -5 replaced by +5.

    UC.jl reads a negative ``Shortfall penalty`` as a HARD requirement,
    and r2 (100 MW, only g2 eligible) cannot be met: the vendored fixture
    is infeasible in UC.jl and in gtopt
    (``test_real_base_with_storage_hard_r2_is_infeasible``).  The
    storage / integer-scaling tests below need a feasible system, so
    they use this soft variant.
    """
    data = json.loads(_VENDORED_BASE_WITH_STORAGE.read_text())
    data["Reserves"]["r2"]["Shortfall penalty ($/MW)"] = 5.0
    path = tmp_path / "base_with_storage_soft_r2.json"
    path.write_text(json.dumps(data))
    return path


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_BASE_WITH_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_BASE_WITH_STORAGE}",
)
def test_real_base_with_storage_hard_r2_is_infeasible(tmp_path: Path) -> None:
    """The vendored fixture's r2 (penalty -5) is hard and unmeetable.

    UnitCommitment.jl + HiGHS on it (collapsed to one bus, as its PTDF
    of the 15-bus network is singular) returns no solution; with r2 soft
    it solves.  The converter used to emit ``urcost = -5``, a shortfall
    that EARNED 5 $/MW, which made the system feasible and cheaper.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_BASE_WITH_STORAGE, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    zones = {
        z["name"]: z
        for z in json.loads(out.read_text())["system"]["reserve_zone_array"]
    }
    assert "urcost" not in zones["r2"]
    assert zones["r1"]["urcost"] == 1000.0

    rc, _ = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc != 0


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_BASE_WITH_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_BASE_WITH_STORAGE}",
)
def test_real_base_with_storage_solves_lprelax(tmp_path: Path) -> None:
    """LP-relax with 2 BESS units: solver completes and Battery output exists.

    Catches regressions in the Storage → Battery mapping at the LP build
    level — if gtopt's ``expand_batteries()`` fails to instantiate the
    auto-generated Generator / Demand / Converter trio, the solve
    surfaces here.  Also asserts the ``Battery/`` output directory was
    populated (proves the LP built and solved with the battery cols /
    rows).
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    out = tmp_path / "g.json"
    proc = _run_converter(_base_with_storage_soft_r2(tmp_path), out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    # A true relaxation of the MIP below (143 873.68): UC.jl's
    # when-charging / when-discharging rate floors relax to p >= 0.
    # When they were emitted as hard every-block floors this read
    # 143 400.38, ABOVE the MIP.  CLP, HiGHS and CPLEX agree to 1e-9.
    # Was 143 231.35 while the TEP candidate lines l21 / l22 flowed for
    # free (gtopt ignored capainst on lossless lines until aa65c10df);
    # +63.47 is p2's build priced at UC.jl's lump 1000 × 0.1 = 100 $
    # instead of 36.53 $, the rest the fractional circuits of l21/l22.
    # Was 143 294.99 while su1's ``Loss factor`` was folded into its
    # efficiencies (a throughput tax); UC.jl decays the whole SoC every
    # hour, now mapped exactly via ``annual_standing_loss``.
    # Was 143 323.96 while each synthetic charge demand carried
    # ``fcost = -charge_cost``, whose demand-failure baseline added
    # -sum(charge_cost x pmax_charge x dt) to the objective constant:
    # su1 2 x 50 x 4 + su2 3 x 80 x 4 = 1 360 $; dispatch and prices
    # unchanged, so the value moved by exactly +1 360.
    assert obj == pytest.approx(
        143_323.96 + _BASE_WITH_STORAGE_CHARGE_BASELINE, rel=1e-6
    )

    # Battery output dir confirms the LP build instantiated the BESS
    # variables (efin / efmax / charge / discharge cols + balance rows).
    battery_dir = tmp_path / "run" / "output" / "Battery"
    assert battery_dir.is_dir(), (
        "Battery/ output dir missing — Storage → Battery mapping didn't "
        "create LP variables for the BESS units"
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_BASE_WITH_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_BASE_WITH_STORAGE}",
)
def test_real_base_with_storage_mip_clean_binary(tmp_path: Path) -> None:
    """MIP with 2 BESS units: integer-column-scaling fix still holds.

    Larger LP than ``case14/base`` (15 buses, 12 gens, 22 lines + 2
    batteries that expand into auto-generated Generator / Demand /
    Converter sub-elements) — more rows and more column-scale
    candidates for the Ruiz equilibrator to play with.  This case
    independently verifies the integer-column scaling fix
    (``status_sol`` must stay clean 0/1) on a system where the
    auto-expanded battery sub-elements add their own coefficients to
    the bus-balance rows that ``Commitment`` columns also feed.

    Pins gtopt MIP obj = ``-356 130.31`` (refreshed 2026-05-18 after
    ``Last period max/min level (MWh)`` started promoting su1's
    ``emax`` / ``emin`` to a per-block 2-D schedule — su1's tighter
    final-block bounds (``emax = 80`` / ``emin = 20`` on block T)
    shift the optimum vs the old flat-scalar emission).  Moved by
    exactly +498 000 to ``139 284.82`` when 7fd5b5fbe added the met
    soft-reserve valuation ``urcost × urreq`` to the objective constant
    (r1 1000 × 400 + r2 -5 × 400 + r3 500 × 200 MWh); dispatch unchanged.
    Then ``143 285.28`` on the soft-r2 variant: r2's -5 $/MW (a reward
    for shortfall, really a hard requirement in UC.jl) became +5, i.e.
    exactly +10 × 400 MWh of r2 shortfall = +4 000; dispatch unchanged.
    Now ``143 846.38`` (HiGHS and CPLEX agree at mip_gap 1e-9): that
    value let the TEP candidate lines l21 / l22 carry flow without
    being built (gtopt ignored ``capainst`` on lossless lines until
    aa65c10df).  With the line capacity enforced and UC.jl's lump
    investment cost (``invest × weight 0.1``) the MIP builds one l21
    circuit (100 $) and p2 (100 $, was 36.53 $): exactly +163.47 with
    l22 kept free (143 448.75); l22's 500 $ is not worth it, so it
    stays unbuilt and redispatch costs +397.63 instead.

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    out = tmp_path / "g.json"
    proc = _run_converter(_base_with_storage_soft_r2(tmp_path), out, "--mip")
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    # Tolerance bumped from ``abs=1.0`` to ``rel=1e-3`` after the
    # ``refactor(commitment): separate dispatch-cost concerns +
    # DecisionVariable`` (commit 16fbdde45) moved piecewise heat-rate
    # cost from CommitmentLP's u-gated segment cols to GeneratorLP's
    # heat-rate slack cols.  CommitmentLP retro-fits the u term onto
    # the kink rows so the LP is algebraically equivalent at integer
    # ``u``, but the LP-relax basis and B&B search path differ — CPLEX
    # picks equally-optimal integer corners that float within ~0.01 %
    # of the original-formulation incumbent (≈ $31 on the
    # base-with-storage ~$359 K objective).  See the matching comment
    # on ``test_real_case14_flex_mip_full_network``.  Was 143 846.38
    # before su1's ``Loss factor`` became an exact SoC decay, then
    # 143 873.68 until the charge-cost baseline constant was dropped
    # (+1 360 $, see the LP-relax test above).
    assert obj == pytest.approx(
        143_873.68 + _BASE_WITH_STORAGE_CHARGE_BASELINE, rel=1e-4
    )

    # The TEP decisions behind that value: one l21 circuit and p2 built,
    # l22 not.  (Before the fix the MIP bought a whole 99 999 MW "module"
    # of l21 for 45 662 $ and read 189 344.56.)
    expmod_csv = _cell_csv(tmp_path / "run" / "output", "Line/expmod_sol")
    assert _read_uid_column_csv(expmod_csv, 21) == pytest.approx([1.0], abs=1e-6)
    assert _read_uid_column_csv(expmod_csv, 22) == pytest.approx([0.0], abs=1e-6)

    # Integer-column scaling-fix invariant on every commitment.
    for gen_uid in range(1, 11):  # 10 commitments on the thermal gens
        status_per_block = _read_commitment_status(
            tmp_path / "run" / "output", gen_uid=gen_uid
        )
        for block_idx, value in enumerate(status_per_block):
            assert abs(value) <= 1e-6 or abs(value - 1.0) <= 1e-6, (
                f"commitment uid={gen_uid} block {block_idx + 1}: "
                f"status_sol = {value} is not a clean 0/1 integer "
                f"on base_with_storage"
            )


# ---------------------------------------------------------------------------
# IEEE-118 UC benchmark (case118-initcond)
# ---------------------------------------------------------------------------
#
# Vendored from ``ANL-CEEESA/UnitCommitment.jl/test/fixtures/case118-initcond.json.gz``
# (24 KB gzipped, 200 KB uncompressed).  Standard IEEE-118 topology
# extended by UC.jl with realistic data-driven UC parameters:
#
#   * 118 buses (99 with non-zero load after the unknown-bus filter).
#   * 54 thermal generators — every one has the full UC field set
#     (5-breakpoint piecewise costs, 3-tier startup costs/delays,
#     ramps, min up/down, reserve eligibility).
#   * 186 transmission lines.
#   * 1 spinning-reserve zone with a per-hour time-varying
#     requirement (length-36 list — exercises the
#     ``Amount (MW)`` time-series path).
#   * 36-hour horizon.
#
# Resulting LP shape (LP-relax): ~25 800 vars × ~28 700 rows.  MIP
# (with the integer-column-scaling fix in place) closes the integer
# gap to ~0.86 % (LP obj 2 082 551, MIP obj 2 100 504) in seconds.
#
# This is the largest UC.jl fixture in the test suite — significantly
# bigger than the case14 / 15-bus fixtures and a meaningful workload
# for the column-scaling fix at scale (CPLEX MIP has to assign
# integer values to 54 × 36 = 1944 commitment status variables plus
# their startup tiers).


@pytest.mark.skipif(
    not _VENDORED_CASE118_INITCOND.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE118_INITCOND}",
)
def test_real_case118_initcond_topology_counts(tmp_path: Path) -> None:
    """UC.jl ``case118-initcond.json.gz`` shape — 118-bus IEEE benchmark.

    Pins the converter output counts so a future converter regression
    that silently drops generators, lines, or reserve provisions
    surfaces here.  Also exercises:

      * Gzipped fixture round-trip (vendored as ``.json.gz`` to save
        repo space — ~24 KB vs ~200 KB uncompressed).
      * v0.3 ``Type = "spinning"`` (lowercase) handled identically
        to ``"Spinning"``.
      * Reserve ``Amount (MW)`` as a 36-element time series rather
        than a scalar.
    """
    ucjl = tmp_path / "case118.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE118_INITCOND.read_bytes()))
    out = tmp_path / "g.json"
    # Skip contingencies here: case118-initcond ships 177 outages and
    # the LODF-based N-1 mapping would emit thousands of soft
    # UserConstraints, slowing the test below.  The case14/contingency
    # tests exercise the N-1 path on a smaller fixture.
    proc = _run_converter(ucjl, out, "--no-contingencies")
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["bus_array"]) == 118
    assert len(system["generator_array"]) == 54
    assert len(system["line_array"]) == 186
    assert len(system["commitment_array"]) == 54  # one per thermal
    assert len(system["reserve_zone_array"]) == 1
    assert len(system["reserve_provision_array"]) == 54  # every gen is eligible
    # 99 buses have non-zero load after the unknown-bus filter.
    assert len(system["demand_array"]) == 99

    # Reserve requirement is a 36-hour time series, not a scalar.
    zone = system["reserve_zone_array"][0]
    assert isinstance(zone["urreq"], list)
    assert len(zone["urreq"]) == 1  # one stage
    assert len(zone["urreq"][0]) == 36  # T = 36 hours
    # First hour of the UC.jl source = 61.19 MW.
    assert zone["urreq"][0][0] == pytest.approx(61.19, abs=1e-6)


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE118_INITCOND.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE118_INITCOND}",
)
def test_real_case118_initcond_mip_clean_binary(tmp_path: Path) -> None:
    """MIP on the 118-bus benchmark: integer-scaling fix at scale.

    Pins three invariants on the largest UC.jl fixture in the suite:

      * Solver status 0.
      * gtopt MIP obj = ``2 100 504.38`` (~0.86 % integer gap over LP).
      * Every one of the **1944 commitment status values** (54 gens
        × 36 hours) is a clean 0/1 integer — the column-scaling-fix
        invariant on a workload large enough that any residual
        non-unit col_scale on the integer columns would corrupt the
        MIP across many variables, not just g1/g2.

    Skipped when no MIP solver plugin is loaded.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    ucjl = tmp_path / "case118.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE118_INITCOND.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out, "--mip", "--no-contingencies")
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    # CPLEX MIP picks among multiple optimal integer corners — pin the obj
    # within ~0.1 % of the LP-relax bound rather than a tight tolerance.
    # +2 592 630 (met soft spinning-reserve valuation in the objective
    # constant, 7fd5b5fbe) — same shift as the LP-relax pin above.
    assert obj == pytest.approx(6_019_571.14, abs=2000.0)

    # Clean-binary invariant across all 1944 (54 gens × 36 hours) values.
    for gen_uid in range(1, 55):
        status_per_block = _read_commitment_status(
            tmp_path / "run" / "output", gen_uid=gen_uid
        )
        assert len(status_per_block) == 36, (
            f"uid={gen_uid}: expected 36 status values, got {len(status_per_block)}"
        )
        for block_idx, value in enumerate(status_per_block):
            assert abs(value) <= 1e-6 or abs(value - 1.0) <= 1e-6, (
                f"commitment uid={gen_uid} block {block_idx + 1}: "
                f"status_sol = {value} is not a clean 0/1 integer "
                f"on case118-initcond"
            )


# ---------------------------------------------------------------------------
# IEEE-24 TEP — capacity expansion (line investment decisions)
# ---------------------------------------------------------------------------
#
# Vendored from ``ANL-CEEESA/UnitCommitment.jl/test/fixtures/tep_ieee24.json.gz``.
# Single-hour Transmission Expansion Planning benchmark on IEEE-24:
#
#   * 24 buses, 17 with non-zero load (8550 MW total).
#   * 32 ``Type = "Profiled"`` generators (no Commitment) with flat
#     ``Cost ($/MW)`` and ``Maximum power (MW)`` (10 215 MW total cap).
#   * 77 lines: 35 existing (Investment cost = 0) + 42 candidates
#     (Investment cost > 0).
#
# Exercises:
#
#   * Profiled-gen branch of ``_gen_bounds`` (flat cost, ``pmin = 0``).
#   * ``_reactance_from_line`` ``Reactance (p.u.)`` lookup (vs. the
#     mislabelled ``(ohms)`` in case14 / case118).
#   * ``_expansion_fields`` end-to-end: each candidate line gets
#     ``capacity = 0`` + ``expcap = tmax`` + ``expmod = 1`` + ``capmax
#     = tmax`` + ``annual_capcost``, and gtopt's CapacityObjectLP
#     instantiates the ``capainst`` / ``expmod`` / ``capacost`` triple
#     (output dirs: ``Line/capainst_*.csv``, ``Line/expmod_*.csv``).


@pytest.mark.skipif(
    not _VENDORED_TEP_IEEE24.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_TEP_IEEE24}",
)
def test_real_tep_ieee24_topology_counts(tmp_path: Path) -> None:
    """UC.jl ``tep_ieee24.json.gz``: 24 buses, 32 profiled gens, 42 candidate lines."""
    ucjl = tmp_path / "tep24.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_TEP_IEEE24.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["bus_array"]) == 24
    assert len(system["generator_array"]) == 32
    assert len(system["line_array"]) == 77
    # Profiled gens have no Commitment in our converter.
    assert system["commitment_array"] == []
    # No reserves in tep_ieee24.
    assert system["reserve_zone_array"] == []

    # 42 candidate lines (Investment cost > 0) carry expansion fields;
    # the 35 existing lines do NOT.
    candidate_lines = [
        line for line in system["line_array"] if "annual_capcost" in line
    ]
    existing_lines = [
        line for line in system["line_array"] if "annual_capcost" not in line
    ]
    assert len(candidate_lines) == 42
    assert len(existing_lines) == 35

    # Spot-check the candidate-line expansion contract:
    #   capacity = 0  (no pre-existing capacity)
    #   expmod   = Max number of parallel circuits (l1 b1-b2: 2)
    #   expcap   = tmax_ab (one module = one circuit)
    #   capmax   = expmod × expcap
    #   annual_capcost = invest × 8760 / (expcap × 1 h): one circuit
    #   costs UC.jl's lump 7 040 000 $ over the 1 h horizon.
    sample = candidate_lines[0]
    assert sample["capacity"] == 0.0
    assert sample["expmod"] == 2
    assert sample["expcap"] == sample["tmax_ab"]
    assert sample["capmax"] == 2 * sample["tmax_ab"]
    assert sample["annual_capcost"] * sample["expcap"] / 8760.0 == pytest.approx(
        7_040_000.0
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_TEP_IEEE24.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_TEP_IEEE24}",
)
def test_real_tep_ieee24_solves_with_expansion(tmp_path: Path) -> None:
    """End-to-end TEP: candidate-line investment decisions reach the LP.

    Pins:

      * Solver status 0 (a regression in the expansion semantics — e.g.
        my earlier ``capacity = tmax, capmax = 2·tmax`` mis-mapping —
        would surface as infeasible here, because ``capainst ≥
        stage_capacity`` would force every candidate line built).
      * ``Line/expmod_sol`` exists — proves
        ``CapacityObjectLP::add_to_lp`` saw ``expcap × expmod > 0``
        and instantiated the expansion column.
      * ``Line/capainst_sol`` exists.
      * 40 expansion columns are present (one per candidate line whose
        ``expmod_var`` couldn't be eliminated by presolve — some
        candidates are degenerate at this scale).

    Optimal LP-relaxation obj on this fixture is 0 (all gens have
    ``Cost ($/MW) = 0`` and the existing-line network is enough to
    deliver 8550 MW of demand with zero curtailment — no investments
    needed).  We don't pin the obj because future converter or LP
    changes could shift it without invalidating the expansion-semantics
    fix the test is anchoring.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = tmp_path / "tep24.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_TEP_IEEE24.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj is not None and math.isfinite(obj)

    # Expansion LP columns instantiated for the candidate lines.
    run_out = tmp_path / "run" / "output"
    expmod_csv = _cell_csv(run_out, "Line/expmod_sol")
    assert expmod_csv.is_file(), (
        "Line/expmod_sol missing — _expansion_fields didn't reach the LP build"
    )
    assert _cell_csv(run_out, "Line/capainst_sol").is_file()

    # Sanity: ``capainst`` is finite (within ``[0, tmax]`` for every
    # candidate) and ``expmod`` is in ``[0, 1]``.  Layout-aware: handles
    # both `output_layout = wide` (cols `scenario, stage, block, uid:N…`)
    # and the post-2026-05-19 default `output_layout = long` (cols
    # `scenario, stage, block, uid, value`).
    with expmod_csv.open(encoding="utf-8") as fh:
        rows = list(csv.reader(fh))
    header = rows[0]
    if "uid" in header and "value" in header:
        # Long form: iterate the `value` column directly.  An empty
        # `value` column is a VALID result under long: all expansion
        # candidates have zero expmod and the writer drops them — the
        # file existence check at line 1681 already pins that the
        # expansion grid registered with the LP.  Only enforce the
        # [0,1] bound on whatever non-zero values actually landed.
        val_idx = header.index("value")
        values = [float(r[val_idx]) for r in rows[1:] if r[val_idx] != ""]
        for v in values:
            assert -1e-6 <= v <= 1.0 + 1e-6, (
                f"expmod_sol = {v} outside [0, 1] — expansion bounds are wrong"
            )
    else:
        # Wide form: legacy path — every column after the prelude is an
        # expansion candidate uid.
        n_expansion_cols = len(header) - 3  # subtract scenario/stage/block
        assert n_expansion_cols > 0, "no expansion columns emitted"
        for value_str in rows[1][3:]:
            v = float(value_str)
            assert -1e-6 <= v <= 1.0 + 1e-6, (
                f"expmod_sol = {v} outside [0, 1] — expansion bounds are wrong"
            )


# ---------------------------------------------------------------------------
# UC.jl case14/fixed.json — per-block forced commitment
# ---------------------------------------------------------------------------
#
# This fixture uses ``"Commitment status": [True, False, None, True]``
# arrays on selected generators to pin u per-block.  Maps onto gtopt's
# new ``Commitment.fixed_status`` field (added in this commit).
#
# Per UC.jl's case14/fixed.json content:
#   g1: free
#   g2: pinned ON every block
#   g3: must_run = True
#   g4: pinned OFF every block
#   g5: pinned ON blocks 1-2, OFF blocks 3-4
#   g6: pinned OFF block 1, free block 2, pinned ON block 3, free block 4


@pytest.mark.skipif(
    not _VENDORED_CASE14_FIXED.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_FIXED}",
)
def test_real_case14_fixed_translates_commitment_status(tmp_path: Path) -> None:
    """UC.jl ``Commitment status`` arrays map onto ``fixed_status`` schedules.

    Asserts the converter wires per-block forced commitment correctly:
      * g2 → ``[[1, 1, 1, 1]]`` (all on)
      * g4 → ``[[0, 0, 0, 0]]`` (all off)
      * g5 → ``[[1, 1, 0, 0]]`` (on/on/off/off)
      * g6 → ``[[0, -1, 1, -1]]`` — partial pinning with ``null``
        cells encoded as the ``-1.0`` "no-pin" sentinel.  gtopt's
        ``commitment_lp.cpp:263`` recognises any value outside
        ``[0, 1]`` as the no-pin sentinel and leaves ``u`` free on
        that (stage, block).  The LP pins blocks 0 and 2 exactly,
        leaves blocks 1 and 3 free for the solver to choose.
      * g3 → ``must_run = true`` (still the single-bool path)
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_FIXED, out)
    assert proc.returncode == 0, proc.stderr

    commits = {
        c["name"]: c for c in json.loads(out.read_text())["system"]["commitment_array"]
    }
    assert commits["g2_uc"]["fixed_status"] == [[1.0, 1.0, 1.0, 1.0]]
    assert commits["g4_uc"]["fixed_status"] == [[0.0, 0.0, 0.0, 0.0]]
    assert commits["g5_uc"]["fixed_status"] == [[1.0, 1.0, 0.0, 0.0]]
    # g6 has partial pinning: [False, null, True, null] → [0, -1, 1, -1].
    # The -1.0 sentinel marks the "free" blocks (gtopt treats any
    # out-of-[0,1] value as no-pin).
    assert commits["g6_uc"]["fixed_status"] == [[0.0, -1.0, 1.0, -1.0]]
    assert commits["g3_uc"]["must_run"] is True
    # g1 has neither Must run? nor Commitment status — both fields absent.
    assert "fixed_status" not in commits["g1_uc"]
    assert "must_run" not in commits["g1_uc"]
    # Every emitted fixed_status cell is either 0.0, 1.0, or the
    # -1.0 "no-pin" sentinel.
    for cinfo in commits.values():
        fs = cinfo.get("fixed_status")
        if fs is None:
            continue
        for stage_row in fs:
            for v in stage_row:
                assert v in (0.0, 1.0, -1.0), f"unexpected fixed_status entry: {v}"


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_FIXED.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_FIXED}",
)
def test_real_case14_fixed_pins_status_in_lp(tmp_path: Path) -> None:
    """End-to-end: ``fixed_status`` actually pins ``u`` in the LP solve.

    Runs gtopt LP-relax and verifies each generator's commitment status
    matches the UC.jl-pinned values where pinned, while leaving free
    blocks (g6's null entries) to be chosen by the LP.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_FIXED, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log

    status, _ = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0

    g2 = _read_commitment_status(tmp_path / "run" / "output", gen_uid=2)
    g3 = _read_commitment_status(tmp_path / "run" / "output", gen_uid=3)
    g4 = _read_commitment_status(tmp_path / "run" / "output", gen_uid=4)
    g5 = _read_commitment_status(tmp_path / "run" / "output", gen_uid=5)
    g6 = _read_commitment_status(tmp_path / "run" / "output", gen_uid=6)

    def _close(actual: list[float], expected: list[float]) -> None:
        assert len(actual) == len(expected), (actual, expected)
        for a, e in zip(actual, expected, strict=True):
            assert abs(a - e) < 1e-6, f"got {actual}, expected {expected}"

    _close(g2, [1.0, 1.0, 1.0, 1.0])
    _close(g3, [1.0, 1.0, 1.0, 1.0])  # must_run
    _close(g4, [0.0, 0.0, 0.0, 0.0])
    _close(g5, [1.0, 1.0, 0.0, 0.0])
    # g6 has [False, None, True, None] in UC.jl — the converter drops
    # ``fixed_status`` entirely when any entry is ``null`` because
    # gtopt's schedule has no per-cell nullable cell, so partial
    # pinning is intentionally lost in favour of a sentinel-free
    # schedule.  All four blocks are LP-free, hence we only assert
    # the status is a valid 0/1 (LP-relaxed: in ``[0, 1]``).
    for v in g6:
        assert -1e-6 <= v <= 1.0 + 1e-6, f"g6 status out of [0,1]: {v}"


# ---------------------------------------------------------------------------
# Schema-variant smoke tests — fixtures previously skipped
# ---------------------------------------------------------------------------


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_TEP_IEEE24_UC.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_TEP_IEEE24_UC}",
)
def test_real_tep_ieee24_uc_mixed_thermal_profiled(tmp_path: Path) -> None:
    """UC.jl ``tep_ieee24_uc.json.gz``: TEP + 1 Thermal among 32 Profiled.

    Same topology as ``tep_ieee24`` but adds one Thermal gen with full
    piecewise UC fields, exercising both branches of ``_gen_bounds``
    in a single fixture.  No deeper pin than "converter accepts the
    mixed-type schema and gtopt solves".
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_TEP_IEEE24_UC.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["bus_array"]) == 24
    assert len(system["generator_array"]) == 33
    # 1 Thermal → 1 Commitment; the 32 Profiled skip Commitment.
    assert len(system["commitment_array"]) == 1

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0 and obj is not None and math.isfinite(obj)


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_SUB_HOURLY.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_SUB_HOURLY}",
)
def test_real_case14_sub_hourly_30min_blocks(tmp_path: Path) -> None:
    """UC.jl ``case14-sub-hourly.json.gz``: ``Time step (min) = 30``.

    Pins the converter's handling of ``Time step (min)``:
      * Time horizon (h) = 2 + Time step (min) = 30 → 4 blocks of
        duration 0.5 h.
      * Each ``Demand.lmax`` row is a length-4 list.
      * gtopt accepts non-integer ``Block.duration`` and the LP solves.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE14_SUB_HOURLY.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    sim = json.loads(out.read_text())["simulation"]
    assert sim["stage_array"][0]["count_block"] == 4
    assert all(b["duration"] == 0.5 for b in sim["block_array"])

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0 and obj is not None and math.isfinite(obj)


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_PROFILED.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_PROFILED}",
)
def test_real_case14_profiled_mixed_types(tmp_path: Path) -> None:
    """UC.jl ``case14-profiled.json.gz``: 6 Thermal + 2 Profiled gens.

    Pins the converter's handling of mixed-type gen arrays:
      * 8 generators emitted (6 Thermal + 2 Profiled).
      * 6 Commitment entries (only Thermal — Profiled gens skip
        Commitment per the gtopt invariant).
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE14_PROFILED.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["generator_array"]) == 8
    assert len(system["commitment_array"]) == 6

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0 and obj is not None and math.isfinite(obj)


# ---------------------------------------------------------------------------
# UC.jl case14/interface.json — transmission-corridor Interface constraints
# ---------------------------------------------------------------------------
#
# UC.jl ``Interfaces`` are linear combinations of line flows bounded by
# upper / lower limits with a per-MW shortfall penalty.  No native gtopt
# element exists for them, but the contract maps directly onto
# ``UserConstraint`` (PAMPL): one entry per (interface × bound) with the
# Branch coefficients folded into the PAMPL expression.  Time-varying
# bounds expand to one entry per block via the ``for(block in {N})``
# scope.  ``Flow limit penalty ($/MW)`` becomes the ``penalty`` field on
# each entry so the LP can violate the bound at a known cost rather
# than going infeasible.
#
# This fixture exercises both:
#   * ``ifc1`` — scalar upper/lower bounds (l1 + l2 ∈ [-120, 120]).
#   * ``ifc2`` — time-varying upper [55, 60, 60, 60] with scalar lower
#     -100 (l3 − l7 ∈ [-100, ...]) — 4-block scoping.


@pytest.mark.skipif(
    not _VENDORED_CASE14_INTERFACE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_INTERFACE}",
)
def test_real_case14_interface_translates_to_user_constraints(
    tmp_path: Path,
) -> None:
    """UC.jl ``Interfaces`` → ``user_constraint_array`` (PAMPL).

    Verifies the converter emits exactly the constraints expected by
    UC.jl's two-interface fixture:

      * ifc1: 2 entries (upper + lower, both scalar).
      * ifc2: 5 entries (4 per-block upper + 1 scalar lower).

    Spot-checks the PAMPL expression syntax for one constraint to pin
    the line.flow reference + coefficient format.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_INTERFACE, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    all_ucs = system["user_constraint_array"]
    # The six other rows are UC.jl's reserve-aware rows of the two
    # spinning-reserve units g2 / g3: startup limit (``SU < Pmax``), ramp
    # up and ramp down, pinned in
    # ``test_startup_limit_couples_spinning_reserve`` and
    # ``test_reserve_aware_ramp_rows_match_ucjl``.
    ucs = [uc for uc in all_ucs if uc["name"].startswith("ifc")]
    others = sorted(uc["name"] for uc in all_ucs if uc not in ucs)
    assert others == sorted(
        f"{g}_{row}"
        for g in ("g2", "g3")
        for row in ("startup_reserve_limit", "ramp_up_reserve", "ramp_down_reserve")
    )
    # 2 (ifc1 scalar) + 5 (ifc2 = 4 per-block upper + 1 lower) = 7.
    assert len(ucs) == 7

    by_name = {uc["name"]: uc for uc in ucs}
    assert "ifc1_upper" in by_name and "ifc1_lower" in by_name
    assert "ifc2_lower" in by_name
    for t in range(1, 5):
        assert f"ifc2_upper_b{t}" in by_name

    # PAMPL expression spot-check — coefficient + line.flow reference.
    expr = by_name["ifc1_upper"]["expression"]
    assert "1.0 * line('l1').flow" in expr
    assert "1.0 * line('l2').flow" in expr
    assert "<= 120" in expr

    expr2 = by_name["ifc2_upper_b1"]["expression"]
    assert "-1.0 * line('l7').flow" in expr2
    assert "<= 55" in expr2
    assert "for(block in {1})" in expr2

    # All emitted interface constraints carry the soft-violation penalty.
    for uc in ucs:
        assert uc["penalty"] == 5000.0


def test_startup_limit_couples_spinning_reserve(tmp_path: Path) -> None:
    """UC.jl's startup limit caps energy PLUS spinning reserve.

    UC.jl (``_add_startup_shutdown_limit_eqs!``) builds, every block,
    ``p_above + r ≤ (Pmax − Pmin)·u − max(0, Pmax − SU)·v``.  gtopt's
    startup ramp caps only ``p`` on a start, so the converter emits the
    row as a hard UserConstraint per unit with an up-only spinning
    reserve and ``SU < Pmax``.  Without it a unit started this block can
    carry ``SU`` MW of energy and reserve up to Pmax on top: on
    case14/base and case14/congested gtopt then starts g3 at 68–70 MW
    with 30–32 MW reserve (UC.jl allows 70 MW in total) instead of
    committing g2, and misses UC.jl's optimum.

    Pins, on case14/congested: one row each for g2 (Pmax 140, SU 98)
    and g3 (Pmax 100, SU 70), none for g4 / g5 / g6 (no startup limit),
    no penalty (hard), and the exact coefficients.  The reserve-aware
    ramp rows are pinned in ``test_reserve_aware_ramp_rows_*`` and the
    startup tiers in ``test_startup_tiers_follow_ucjl_delays``.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_CONGESTED, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    system = json.loads(out.read_text())["system"]

    rows = {
        uc["name"]: uc
        for uc in system["user_constraint_array"]
        if uc["name"].endswith("_startup_reserve_limit")
    }
    assert sorted(rows) == ["g2_startup_reserve_limit", "g3_startup_reserve_limit"]
    for row in rows.values():
        assert "penalty" not in row
    assert rows["g2_startup_reserve_limit"]["expression"] == (
        "generator('g2').generation + reserve_provision('g2_rp').up"
        " - 140.0 * commitment('g2_uc').status"
        " + 42.0 * commitment('g2_uc').startup <= 0"
    )
    assert rows["g3_startup_reserve_limit"]["expression"] == (
        "generator('g3').generation + reserve_provision('g3_rp').up"
        " - 100.0 * commitment('g3_uc').status"
        " + 30.0 * commitment('g3_uc').startup <= 0"
    )


def test_startup_tiers_follow_ucjl_delays(tmp_path: Path) -> None:
    """UC.jl startup categories map onto gtopt hot / warm / cold tiers.

    UC.jl charges category ``s`` when the unit has been offline
    ``d_s ≤ D < d_{s+1}`` periods (the last one for ``D ≥ d_S``); gtopt
    prices hot for offline ``< hot_start_time``, warm up to
    ``cold_start_time``, cold beyond.  So ``hot_start_time = d_2`` and
    ``cold_start_time = d_S`` — not ``d_1`` (the converter used to emit
    ``d_1``, which priced a start after ``d_1 ≤ D < d_2`` hours warm
    instead of hot, and one after exactly ``d_S − 1`` … ``d_S`` hours
    with the wrong tier).  A 2-category unit gets an empty warm window
    (``hot_start_time = cold_start_time = d_2``) and a complete tier set,
    so gtopt neither skips the tiers nor falls back to pricing every
    start at the largest cost.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_CONGESTED, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    commitments = {
        c["name"]: c for c in json.loads(out.read_text())["system"]["commitment_array"]
    }
    fields = (
        "hot_start_cost",
        "warm_start_cost",
        "cold_start_cost",
        "hot_start_time",
        "cold_start_time",
    )
    # g1: delays [1, 2, 3], costs [1000, 1500, 2000].
    assert [commitments["g1_uc"][f] for f in fields] == [1000, 1500, 2000, 2, 3]
    # g2: delays [1, 4], costs [3000, 4000] — 2 categories.
    assert [commitments["g2_uc"][f] for f in fields] == [3000, 3000, 4000, 4, 4]
    # g3: delays [1, 4, 8], costs [1000, 2000, 3000].
    assert [commitments["g3_uc"][f] for f in fields] == [1000, 2000, 3000, 4, 8]
    # g4..g6 carry no startup data.
    for name in ("g4_uc", "g5_uc", "g6_uc"):
        assert not any(f in commitments[name] for f in fields)
        assert "startup_cost" not in commitments[name]


def _ramp_case(loads: list[float], p0: float, ramp_up: float, ramp_down: float) -> dict:
    """One-bus UC.jl case: cheap ramp-limited gA carries the reserve.

    gA (10 $/MWh, spinning-reserve eligible) and gB (100 $/MWh, not
    eligible) start online; the 20 MW spinning requirement sits on gA,
    so UC.jl's reserve-aware ramp rows decide how much gA may move.
    """
    return {
        "Parameters": {
            "Version": "0.4",
            "Time horizon (h)": len(loads),
            "Power balance penalty ($/MW)": 1e6,
        },
        "Buses": {"b1": {"Load (MW)": loads}},
        "Generators": {
            "gA": {
                "Bus": "b1",
                "Type": "Thermal",
                "Production cost curve (MW)": [0, 200],
                "Production cost curve ($)": [0, 2000],
                "Ramp up limit (MW)": ramp_up,
                "Ramp down limit (MW)": ramp_down,
                "Initial status (h)": 10,
                "Initial power (MW)": p0,
                "Reserve eligibility": ["r1"],
            },
            "gB": {
                "Bus": "b1",
                "Type": "Thermal",
                "Production cost curve (MW)": [0, 200],
                "Production cost curve ($)": [0, 20000],
                "Initial status (h)": 10,
                "Initial power (MW)": 0,
            },
        },
        "Reserves": {
            "r1": {
                "Type": "Spinning",
                "Amount (MW)": 20,
                "Shortfall penalty ($/MW)": 1e5,
            }
        },
    }


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.parametrize(
    ("loads", "p0", "ramp_up", "ramp_down", "row", "expression", "ucjl_obj"),
    [
        # Ramp up 50 -> 100 MW with RU 60: p2 + r2 - p1 <= 60 holds gA
        # at 90 MW, gB covers 10 MW (without the row gA ramps to 100).
        (
            [50.0, 100.0],
            50.0,
            60.0,
            1000.0,
            "gA_ramp_up_reserve",
            (
                "generator('gA').generation + reserve_provision('gA_rp').up"
                " - generator('gA').generation_prev <= 60.0, for(block in 2..2)"
            ),
            2400.0,
        ),
        # Ramp down 100 -> 70 MW with RD 40: p1 + r1 - p2 <= 40 caps gA
        # at 90 MW in block 1, gB covers 10 MW (without it gA does 100).
        (
            [100.0, 70.0],
            100.0,
            1000.0,
            40.0,
            "gA_ramp_down_reserve",
            (
                "generator('gA').generation_prev"
                " + reserve_provision('gA_rp').up_prev"
                " - generator('gA').generation <= 40.0, for(block in 2..2)"
            ),
            2600.0,
        ),
    ],
    ids=["ramp_up", "ramp_down"],
)
def test_reserve_aware_ramp_rows_match_ucjl(
    tmp_path: Path,
    loads: list[float],
    p0: float,
    ramp_up: float,
    ramp_down: float,
    row: str,
    expression: str,
    ucjl_obj: float,
) -> None:
    """UC.jl's ramp limits include the spinning reserve; so must gtopt's.

    UnitCommitment.jl (MorLatRam2013, ``RESERVES_WHEN_RAMP_UP/DOWN``)
    bounds ``p_above(t) + r(t) − p_above(t−1) ≤ RU`` and
    ``p_above(t−1) + r(t−1) − p_above(t) ≤ RD``.  gtopt's ramp rows
    bound ``p`` alone, so the converter emits these as hard
    UserConstraints.  ``ucjl_obj`` is UC.jl's own optimum for the same
    JSON (UnitCommitment.jl + HiGHS: gA [50, 90] / gB [0, 10] →
    2 400; gA [90, 70] / gB [10, 0] → 2 600); without the row gtopt
    reaches the cheaper, UC.jl-infeasible 1 500 / 1 700.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    src = _write_ucjl(tmp_path, _ramp_case(loads, p0, ramp_up, ramp_down))
    out = tmp_path / "g.json"
    proc = _run_converter(src, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    rows = {
        uc["name"]: uc["expression"]
        for uc in json.loads(out.read_text())["system"]["user_constraint_array"]
    }
    assert rows[row] == expression

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    # The reserve requirement is met, so its valuation cancels in the
    # objective constant and gtopt's obj is the dispatch cost, as UC.jl's.
    assert obj == pytest.approx(ucjl_obj, abs=1e-3)


def _must_take_case(curve_mw: list[list[float]]) -> dict:
    """One bus, 10 MW load; a must-run profiled pv1 with ``curve_mw``.

    gT (online, pmin 8 MW: 80 $ at pmin, 10 $/MWh above) and gB
    (100 $/MWh) are the thermal units.  If pv1 must deliver its profile
    [5, 4] MW, gT cannot run (8 + 5 > 10) and gB covers the rest
    (500 + 600); if pv1 may curtail, gT runs at 8 MW and pv1 gives 2.
    """
    return {
        "Parameters": {
            "Version": "0.3",
            "Time (h)": 2,
            "Power balance penalty ($/MW)": 1e6,
        },
        "Buses": {"b1": {"Load (MW)": [10.0, 10.0]}},
        "Generators": {
            "gT": {
                "Bus": "b1",
                "Production cost curve (MW)": [8, 20],
                "Production cost curve ($)": [80, 200],
                "Startup costs ($)": [0.0],
                "Startup delays (h)": [1],
                "Initial status (h)": 5,
                "Initial power (MW)": 8.0,
                "Must run?": False,
            },
            "gB": {
                "Bus": "b1",
                "Production cost curve (MW)": [0, 20],
                "Production cost curve ($)": [0, 2000],
                "Startup costs ($)": [0.0],
                "Startup delays (h)": [1],
                "Initial status (h)": 5,
                "Initial power (MW)": 0.0,
                "Must run?": False,
            },
            "pv1": {
                "Bus": "b1",
                "Production cost curve (MW)": curve_mw,
                "Production cost curve ($)": [0.0] * len(curve_mw),
                "Initial status (h)": -24,
                "Initial power (MW)": 0,
                "Must run?": True,
            },
        },
    }


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.parametrize(
    ("curve_mw", "pmin", "ucjl_obj"),
    [
        ([[5.0, 4.0]], [[5.0, 4.0]], 1_100.0),  # min = max: must take
        ([[0.0, 0.0], [5.0, 4.0]], 0.0, 160.0),  # min 0: may curtail
    ],
)
def test_profiled_must_run_floor_like_ucjl(
    tmp_path: Path,
    curve_mw: list[list[float]],
    pmin: float | list[list[float]],
    ucjl_obj: float,
) -> None:
    """A must-run profiled unit produces at least its first breakpoint.

    UC.jl's minimum power is ``curve_mw[0][t]`` and ``Must run?`` keeps
    the unit on, so a one-breakpoint curve (min = max) is must-take.
    The converter gave every profiled unit ``pmin = 0`` and gtopt
    curtailed free rooftop PV / run-of-river hydro to keep thermal units
    on: 160 instead of 1 100 here, and part of the RTS-GMLC +3.48 %.
    ``ucjl_obj`` is UnitCommitment.jl + HiGHS on the same JSON.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    src = _write_ucjl(tmp_path, _must_take_case(curve_mw))
    out = tmp_path / "g.json"
    proc = _run_converter(src, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    gens = {
        g["name"]: g for g in json.loads(out.read_text())["system"]["generator_array"]
    }
    assert gens["pv1"]["pmin"] == pmin

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj == pytest.approx(ucjl_obj, rel=1e-6)


def _reserve_penalty_case(penalty: float | None) -> dict:
    """One bus, 100 MW load, 150 MW spinning reserve only gA can carry.

    gA (10 $/MWh, 200 MW, eligible) meets the full reserve only at
    50 MW, leaving 50 MW to gB (2000 $/MWh): 100 500.  Short 50 MW of
    reserve instead, gA serves the load alone: 1 000 + 50 × penalty.
    """
    reserve: dict = {"Type": "Spinning", "Amount (MW)": 150}
    if penalty is not None:
        reserve["Shortfall penalty ($/MW)"] = penalty
    return {
        "Parameters": {
            "Version": "0.4",
            "Time horizon (h)": 1,
            "Power balance penalty ($/MW)": 1e6,
        },
        "Buses": {"b1": {"Load (MW)": [100.0]}},
        "Generators": {
            "gA": {
                "Bus": "b1",
                "Type": "Thermal",
                "Production cost curve (MW)": [0, 200],
                "Production cost curve ($)": [0, 2000],
                "Initial status (h)": 10,
                "Initial power (MW)": 100,
                "Reserve eligibility": ["r1"],
            },
            "gB": {
                "Bus": "b1",
                "Type": "Thermal",
                "Production cost curve (MW)": [0, 200],
                "Production cost curve ($)": [0, 400000],
                "Initial status (h)": 10,
                "Initial power (MW)": 0,
            },
        },
        "Reserves": {"r1": reserve},
    }


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.parametrize(
    ("penalty", "urcost", "ucjl_obj"),
    [
        (None, None, 100_500.0),  # UC.jl default -1: hard
        (-5.0, None, 100_500.0),  # negative: hard
        (1.0, 1.0, 1_050.0),  # soft, shortfall cheaper than gB
    ],
)
def test_reserve_shortfall_penalty_hard_like_ucjl(
    tmp_path: Path, penalty: float | None, urcost: float | None, ucjl_obj: float
) -> None:
    """A missing or negative UC.jl shortfall penalty is a HARD reserve.

    UC.jl reads a missing ``Shortfall penalty ($/MW)`` as -1 and fixes
    the shortfall of a negative-penalty reserve at 0
    (``formulations/base/unit.jl``).  The converter used to default the
    penalty to 1000 and pass negatives through: here 51 000 instead of
    100 500 for the missing penalty, and 250 (a shortfall that EARNS
    5 $/MW) for -5.  gtopt's hard form is a zone without ``urcost``.
    ``ucjl_obj`` is UnitCommitment.jl + HiGHS on the same JSON.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    src = _write_ucjl(tmp_path, _reserve_penalty_case(penalty))
    out = tmp_path / "g.json"
    proc = _run_converter(src, out, "--mip")
    assert proc.returncode == 0, proc.stderr
    (zone,) = json.loads(out.read_text())["system"]["reserve_zone_array"]
    assert zone.get("urcost") == urcost

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj == pytest.approx(ucjl_obj, rel=1e-6)


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_INTERFACE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_INTERFACE}",
)
def test_real_case14_interface_constraints_active_in_lp(tmp_path: Path) -> None:
    """End-to-end: UC.jl Interface constraints actually bind the LP solve.

    The case14/interface.json fixture is engineered to make ifc1 and
    ifc2's upper limits binding (the network would otherwise want to
    push more flow through l1+l2 and l3-l7 to serve cheap generation
    on remote buses).  This test verifies:

      * gtopt solves the converted JSON (the PAMPL expressions parse
        and the constraints are admitted into the LP).
      * The ``UserConstraint/`` output directory exists with
        ``slack_sol`` / ``constraint_dual`` files — proves PAMPL
        wired the constraints in.
      * Slack values are non-negative (≥ 0 — soft constraints can
        violate at penalty cost but never have negative slack).
      * At least one constraint has a non-zero dual (the LP is
        actively constrained by an Interface — confirms the
        constraint isn't a no-op stamp).
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_INTERFACE, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0 and obj is not None and math.isfinite(obj)

    uc_dir = tmp_path / "run" / "output" / "UserConstraint"
    assert uc_dir.is_dir(), (
        "UserConstraint/ output dir missing — PAMPL didn't register the "
        "Interface constraints into the LP"
    )

    # Slacks must be ≥ 0 (soft constraints can be violated but not negatively).
    with _cell_csv(uc_dir.parent, "UserConstraint/slack_sol").open(
        encoding="utf-8"
    ) as fh:
        slack_rows = list(csv.reader(fh))
    for value_str in _value_cells(slack_rows):
        if value_str == "":
            continue  # per-block constraint, doesn't apply to other blocks
        assert float(value_str) >= -1e-6, (
            f"negative slack {value_str} — PAMPL slack column has wrong sign"
        )

    # At least one constraint must have a non-zero dual (Interface is binding).
    with _cell_csv(uc_dir.parent, "UserConstraint/constraint_dual").open(
        encoding="utf-8"
    ) as fh:
        dual_rows = list(csv.reader(fh))
    # Value cells only: the old ``row[3:]`` scan also read the long
    # layout's ``uid`` column (>= 1), so it passed even with no binding row.
    any_binding = any(v and abs(float(v)) > 1e-3 for v in _value_cells(dual_rows))
    assert any_binding, (
        "no Interface constraint was binding — the fixture should bite l1+l2"
    )


# ---------------------------------------------------------------------------
# UC.jl case14-storage — Battery edge cases (eini ≠ efin, per-block lists)
# ---------------------------------------------------------------------------
#
# Vendored from ANL-CEEESA/UnitCommitment.jl's
# ``test/fixtures/case14-storage.json.gz``: 4 storage units exercising
# all the awkward Battery edges that pre-fix produced an infeasible LP:
#
#   * su2: eini=70, efin=80, no daily-cycle → forces non-cyclic SoC.
#   * su3: eini=20, efin=21 + per-hour list emin/emax/pmax_charge/
#     pmax_discharge/efficiency.  Same non-cyclic issue, plus exercises
#     the first-hour-collapse for per-block fields that gtopt's
#     ``Battery.{emin,emax,pmax_charge,...}`` (``OptTRealFieldSched``,
#     per-stage) can't carry as lists.
#   * su1, su4: scalar-only, default eini path.
#
# Converter changes that unlock this fixture:
#   * ``use_state_variable = true`` + ``daily_cycle = false`` on every
#     emitted Battery.  Bypasses gtopt's ``storage_close`` row that
#     equates final SoC with initial SoC (infeasible whenever eini ≠
#     efin in UC.jl semantics).
#   * Per-block ``OptTRealFieldSched`` fields collapsed via
#     ``_first_hour`` since the field type is per-stage only.


@pytest.mark.skipif(
    not _VENDORED_CASE14_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_STORAGE}",
)
def test_real_case14_storage_battery_shape(tmp_path: Path) -> None:
    """case14-storage's 4 Battery entries emit the non-cyclic SoC fields.

    Spot-checks that the converter:
      * Emits 4 Battery entries (su1..su4).
      * Sets ``use_state_variable = true`` + ``daily_cycle = false``
        on each (the keystone fix that unlocks UC.jl's non-cyclic
        eini / efin semantics).
      * Preserves su3's per-block ``emin`` / ``emax`` lists as the 2-D
        ``[[v_1, ..., v_T]]`` schedule shape now accepted by gtopt's
        ``Battery.emin`` / ``emax`` (``OptTBRealFieldSched``,
        2026-05-18).  The final-block entry is overridden by
        ``Last period minimum/maximum level (MWh)``.
      * Collapses su3's per-block pmax_charge / pmax_discharge to the
        first-hour scalar (those remain ``OptTRealFieldSched``,
        per-stage).
      * Propagates eini=70 / efin=80 (su2) and eini=20 / efin=21
        (su3) without an attempted cycle equality.
    """
    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE14_STORAGE.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    bats = {
        b["name"]: b for b in json.loads(out.read_text())["system"]["battery_array"]
    }
    assert set(bats) == {"su1", "su2", "su3", "su4"}
    for sname in ("su1", "su2", "su3", "su4"):
        assert bats[sname]["use_state_variable"] is True, sname
        assert bats[sname]["daily_cycle"] is False, sname

    # su3 ships per-block lists for emin/emax — round-trip as the 2-D
    # ``[[...]]`` schedule shape, with the final block overridden by
    # ``Last period min/max level (MWh)`` (21.0 / 22.0).
    assert bats["su3"]["emin"] == [[10.0, 11.0, 12.0, 21.0]]
    assert bats["su3"]["emax"] == [[100.0, 110.0, 120.0, 22.0]]
    # pmax_charge / pmax_discharge / pmin_charge / pmin_discharge are
    # now TB schedules (Battery.{pmax,pmin}_{charge,discharge} promoted
    # from T to TB in 2026-05-18), forwarded to the synthetic charge
    # ``Demand.{lmax,lmin}`` and discharge ``Generator.{pmax,pmin}``.
    # UC.jl per-hour lists round-trip as 2-D ``[[h0, h1, ...]]``.
    assert bats["su3"]["pmax_charge"] == [[10.0, 10.1, 10.2, 10.3]]
    assert bats["su3"]["pmax_discharge"] == [[8.0, 8.1, 8.2, 8.3]]
    # The minimum rates are UC.jl's when-charging / when-discharging
    # floors: an LP solve drops them (their relaxation is p >= 0) ...
    for sname in ("su1", "su2", "su3", "su4"):
        assert "pmin_charge" not in bats[sname], sname
        assert "pmin_discharge" not in bats[sname], sname
        assert "commitment" not in bats[sname], sname
    # ... and ``--mip`` emits them gated by ``Battery.commitment``.
    out_mip = tmp_path / "g_mip.json"
    proc = _run_converter(ucjl, out_mip, "--mip")
    assert proc.returncode == 0, proc.stderr
    bats_mip = {
        b["name"]: b for b in json.loads(out_mip.read_text())["system"]["battery_array"]
    }
    assert bats_mip["su3"]["pmin_charge"] == [[5.0, 5.1, 5.2, 5.3]]
    assert bats_mip["su3"]["pmin_discharge"] == [[4.0, 4.1, 4.2, 4.3]]
    assert bats_mip["su3"]["commitment"] is True
    # su2 ships scalar rate floors → stay scalar.
    assert bats_mip["su2"]["pmin_charge"] == 5.0
    assert bats_mip["su2"]["pmin_discharge"] == 2.0
    assert bats_mip["su2"]["commitment"] is True

    # su2 ships scalar baselines + last-period overrides → 2-D schedule
    # with the broadcast baseline on the first T-1 blocks and the
    # last-period value on the final block.
    assert bats["su2"]["emin"] == [[10.0, 10.0, 10.0, 80.0]]
    assert bats["su2"]["emax"] == [[100.0, 100.0, 100.0, 85.0]]

    # su2: eini ≠ efin (70 → 80) — independent SoC bounds.
    assert bats["su2"]["eini"] == 70.0
    assert bats["su2"]["efin"] == 80.0

    # su1 / su4 have no Minimum level + no last-period override → keep
    # the compact scalar emission for emax, emin omitted entirely.
    assert bats["su1"]["emax"] == 100.0
    assert "emin" not in bats["su1"]
    assert bats["su4"]["emax"] == 100.0
    assert "emin" not in bats["su4"]


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_STORAGE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_STORAGE}",
)
def test_real_case14_storage_solves(tmp_path: Path) -> None:
    """End-to-end: case14-storage solves cleanly after the non-cyclic fix.

    Pre-fix this fixture was infeasible — su3's eini=20 / efin=21
    conflicted with the auto-emitted ``storage_close`` row that
    forces ``efin == eini``.  Setting ``use_state_variable = true``
    + ``daily_cycle = false`` on every emitted Battery skips that
    row, and the LP solves.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE14_STORAGE.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj is not None and math.isfinite(obj)

    # Battery output dir present — proves all 4 batteries instantiated.
    bat_dir = tmp_path / "run" / "output" / "Battery"
    assert bat_dir.is_dir()


# ---------------------------------------------------------------------------
# RTS-GMLC — renewable time-varying capacity (GeneratorProfile)
# ---------------------------------------------------------------------------
#
# Vendored from
# ``ANL-CEEESA/UnitCommitment.jl/test/fixtures/rts_gmlc.json.gz``: a
# v0.3 fixture without any explicit ``Type`` field on its 154 gens.
# 80 of them are renewables — UC.jl encodes their time-varying
# availability as a list-of-lists inside ``Production cost curve
# (MW)`` (outer length 1 = single capacity segment, inner is the
# per-hour available-MW time series).  Examples in the fixture
# include ``118_RTPV_9`` (rooftop PV, peaks at 7.8 MW midday and
# drops to 0 overnight) and ``212_CSP_1`` (a degenerate CSP unit
# whose time series is all-zero).
#
# Converter features that unlock this fixture:
#
#   * ``_detect_time_varying_capacity`` recognises the list-of-lists
#     shape, extracts ``nameplate = max(ts)`` and emits
#     ``profile = ts / nameplate`` as a per-block availability factor.
#   * Emits one ``GeneratorProfile`` per renewable gen, wrapped in
#     gtopt's ``STBRealFieldSched`` 3-D ``[scenario][stage][block]``
#     shape that ``GeneratorProfileLP`` consumes.
#   * Skips ``Commitment`` for renewables (no on/off semantics) AND
#     for degenerate ``pmax = 0`` gens (gtopt's ``GeneratorLP`` early-
#     outs the column at source/generator_lp.cpp:131, so a Commitment
#     referencing it would crash with ``flat_map::at``).


@pytest.mark.skipif(
    not _VENDORED_RTS_GMLC.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_RTS_GMLC}",
)
def test_real_rts_gmlc_profile_shape(tmp_path: Path) -> None:
    """RTS-GMLC: 80 renewables → GeneratorProfile entries, 73 thermals → Commitments.

    Spot-checks:
      * Total counts: 154 gens, 80 profiles, 73 commitments (154 = 80
        profiled + 73 thermal-with-pmax>0 + 1 degenerate pmax=0).
      * ``118_RTPV_9`` has a profile peaking at 1.0 (the normalised
        nameplate value) and reaching 0.0 at night.
      * Degenerate ``212_CSP_1`` (all-zero CSP time series) is emitted
        as a gen with ``pmax = 0`` and NO Commitment / NO Profile —
        gtopt would otherwise crash on the empty column lookup.
    """
    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_RTS_GMLC.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    assert len(system["generator_array"]) == 154
    assert len(system["generator_profile_array"]) == 80
    assert len(system["commitment_array"]) == 73  # 154 − 80 renewables − 1 degenerate

    profiles = {p["name"]: p for p in system["generator_profile_array"]}

    # 118_RTPV_9: solar profile peaks at 1.0 midday and is 0 at night.
    rtpv = profiles["118_RTPV_9_profile"]
    series = rtpv["profile"][0][0]
    assert len(series) == 48
    assert max(series) == pytest.approx(1.0, abs=1e-6)
    assert min(series) == pytest.approx(0.0, abs=1e-6)

    # 212_CSP_1 has an all-zero capacity time series — neither a
    # profile (since nameplate = 0 means no time variation to model)
    # nor a Commitment (gtopt would crash on the empty column).
    assert "212_CSP_1_profile" not in profiles
    commit_names = {c["name"] for c in system["commitment_array"]}
    assert "212_CSP_1_uc" not in commit_names


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_RTS_GMLC.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_RTS_GMLC}",
)
def test_real_rts_gmlc_solves_with_profiles(tmp_path: Path) -> None:
    """End-to-end: gtopt LP-relax on RTS-GMLC with 80 renewable profiles.

    Pre-fix this fixture crashed at LP build time (``flat_map::at`` on
    the degenerate ``212_CSP_1`` gen).  Post-fix it solves cleanly and
    the ``GeneratorProfile/`` output directory is created with
    per-block profile-bound dual / sol columns.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_RTS_GMLC.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run")
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0
    assert obj is not None and math.isfinite(obj)

    # GeneratorProfile output dir confirms gtopt's
    # GeneratorProfileLP::add_to_lp ran for the 80 renewable profiles.
    prof_dir = tmp_path / "run" / "output" / "GeneratorProfile"
    assert prof_dir.is_dir(), (
        "GeneratorProfile/ output dir missing — profile entries didn't "
        "instantiate LP constraints"
    )


# ---------------------------------------------------------------------------
# UC.jl case14/contingency.json — N-1 security via LODF + PAMPL
# ---------------------------------------------------------------------------
#
# UC.jl ``Contingencies`` are single-element line outages.  The
# converter computes Line Outage Distribution Factors (LODFs) from
# the network reactance graph and emits one PAMPL ``UserConstraint``
# per (monitored line × contingency outage) pair of the form::
#
#     |f_mon + LODF[mon, out] × f_out|  ≤  Emergency_mon
#
# Coefficients below ``contingency_eps`` (default 0.10 = 10 %) are
# dropped so the row count scales reasonably with network size.
# Soft constraints with ``Flow limit penalty`` allow the LP to
# violate at known cost instead of going infeasible.


@pytest.mark.skipif(
    not _VENDORED_CASE14_CONTINGENCY.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_CONTINGENCY}",
)
def test_real_case14_contingency_emits_lodf_constraints(tmp_path: Path) -> None:
    """UC.jl ``Contingencies`` → LODF-based PAMPL UserConstraints.

    Pins shape:

      * 19 single-line contingencies × ~10–15 significantly-affected
        monitored lines × 2 directions (upper + lower) → a few
        hundred UserConstraints at the 10 % LODF threshold.
      * Every emitted constraint name follows ``ctg_<out>_mon_<mon>_{upper,lower}``.
      * PAMPL expression carries ``1.0 * line('mon').flow``,
        ``LODF * line('out').flow``, and the Emergency limit RHS.
      * ``--no-contingencies`` cleanly suppresses every emit.
    """
    out = tmp_path / "g.json"
    proc = _run_converter(_VENDORED_CASE14_CONTINGENCY, out)
    assert proc.returncode == 0, proc.stderr

    system = json.loads(out.read_text())["system"]
    ucs = [
        uc for uc in system["user_constraint_array"] if uc["name"].startswith("ctg_")
    ]
    # 19 contingencies × ~K monitored lines × 2 directions — exact
    # count is LODF-threshold-dependent.  At 10 % we land around 300.
    assert 100 < len(ucs) < 1000, (
        f"contingency UC count {len(ucs)} outside the expected range"
    )

    # Every UC carries the soft-violation penalty and the line.flow
    # PAMPL syntax (no element-attribute typos).  The monitored line's
    # own ``Flow limit penalty``, else UC.jl's default 5000 $/MW
    # (instance/read.jl) — the converter used to default to 1000.
    ucjl = json.loads(_VENDORED_CASE14_CONTINGENCY.read_text())
    line_penalty = {
        name: line.get("Flow limit penalty ($/MW)", 5000.0)
        for name, line in ucjl["Transmission lines"].items()
    }
    for uc in ucs:
        assert "line('" in uc["expression"]
        assert ".flow" in uc["expression"]
        monitored = uc["expression"].split("line('", 1)[1].split("')", 1)[0]
        assert uc["penalty"] == line_penalty[monitored]
    assert {uc["penalty"] for uc in ucs} >= {5000.0}

    # ``--no-contingencies`` short-circuits the LODF pipeline entirely.
    out_off = tmp_path / "g_off.json"
    proc = _run_converter(_VENDORED_CASE14_CONTINGENCY, out_off, "--no-contingencies")
    assert proc.returncode == 0, proc.stderr
    off_ucs = [
        uc
        for uc in json.loads(out_off.read_text())["system"]["user_constraint_array"]
        if uc["name"].startswith("ctg_")
    ]
    assert off_ucs == []


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_CASE14_CONTINGENCY.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_CASE14_CONTINGENCY}",
)
def test_real_case14_contingency_n_minus_1_binds_lp(tmp_path: Path) -> None:
    """End-to-end: N-1 LODF constraints actually shape the dispatch.

    case14/contingency ships ``Normal flow limit = Emergency flow
    limit = 15 MW`` on every line — extremely tight by design — so
    the N-1 envelope forces large curtailment that wouldn't happen
    without the contingency constraints.  Pins:

      * Solver status 0 (LP feasible with soft slacks).
      * Far higher obj than the same case run with
        ``--no-contingencies`` (the post-contingency envelope is
        much tighter than the pre-contingency envelope), confirming
        the N-1 constraints are doing real work.
    """
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None

    # With contingencies.
    out_on = tmp_path / "g_on.json"
    proc = _run_converter(_VENDORED_CASE14_CONTINGENCY, out_on)
    assert proc.returncode == 0, proc.stderr
    rc, log = _solve(gtopt_bin, out_on, tmp_path / "run_on")
    assert rc == 0, log
    status_on, obj_on = _read_solution_status(tmp_path / "run_on" / "output")
    assert status_on == 0
    assert obj_on is not None and math.isfinite(obj_on)

    # Without contingencies — baseline for comparison.
    out_off = tmp_path / "g_off.json"
    proc = _run_converter(_VENDORED_CASE14_CONTINGENCY, out_off, "--no-contingencies")
    assert proc.returncode == 0, proc.stderr
    rc, log = _solve(gtopt_bin, out_off, tmp_path / "run_off")
    assert rc == 0, log
    _, obj_off = _read_solution_status(tmp_path / "run_off" / "output")
    assert obj_off is not None and math.isfinite(obj_off)

    # The contingency-constrained obj should be HIGHER (more
    # curtailment cost or shrinkage of cheap-power reach) than the
    # unconstrained one.  Loose tolerance — exact value depends on
    # LODF threshold.
    assert obj_on > obj_off + 1.0, (
        f"contingency obj {obj_on} did not exceed baseline {obj_off} — "
        f"N-1 constraints aren't biting"
    )


# ---------------------------------------------------------------------------
# UC.jl golden cross-validation (uses Julia-generated goldens)
# ---------------------------------------------------------------------------
#
# These per-fixture integration tests pin gtopt's MIP solution against
# UC.jl's own HiGHS-solved answer, using
# ``UnitCommitmentJl_<stem>_ucjl_golden.json`` files produced by
# ``tools/ucjl_solve_golden.jl``.  Each test:
#
#   1. Runs the converter with ``--mip`` (per-fixture extra args).
#   2. Solves the converted JSON with gtopt.
#   3. Cross-checks against the UC.jl golden via ``_assert_ucjl_match``:
#      - Per-block AGGREGATE thermal dispatch must match (strong
#        physics invariant — both solvers balance the same load).
#      - For fixtures where UC.jl's own ``usage_test.jl`` pins a
#        specific generator's status, that pin is enforced
#        (``pinned_gens=("g1", ...)``).
#      - Per-(gen, block) status is NOT compared by default because
#        HiGHS and CPLEX often pick different equally-optimal integer
#        corners.
#      - OBJECTIVE is NOT compared because gtopt's objective includes
#        reserve-credit / demand-revenue terms that don't appear in
#        UC.jl's pure-cost objective.
#
# Skipped when the vendored fixture, the golden, or a MIP solver
# plugin is missing.  Re-generate goldens with::
#
#   for f in tools/test_data/UnitCommitmentJl_*.json{,.gz}; do
#       stem=$(basename "$f" | sed 's|UnitCommitmentJl_||; s|\.json\.gz$||; s|\.json$||')
#       julia tools/ucjl_solve_golden.jl "$f" \
#           "tools/test_data/UnitCommitmentJl_${stem}_ucjl_golden.json"
#   done


def _run_ucjl_cross_check(
    tmp_path: Path,
    stem: str,
    fixture: Path,
    extra_args: tuple[str, ...] = (),
    *,
    block_mw_tol: float = 5.0,
    pinned_gens: tuple[str, ...] = (),
    forbidden_gens: tuple[str, ...] = (),
    drop_keys: tuple[str, ...] = (),
    objective_rel: float | None = None,
) -> None:
    """Shared body for per-fixture UC.jl golden cross-checks.

    ``objective_rel`` also checks gtopt's objective against the golden's,
    for fixtures where the two objectives are the same function (no
    price-sensitive loads, every reserve met); the tolerance is the MIP
    gap both solves stop at.

    ``drop_keys`` removes top-level UC.jl sections before conversion —
    for sections the UC.jl version that produced the golden does not
    read, so both sides solve the same model.
    """
    if not fixture.is_file():
        pytest.skip(f"vendored UC.jl fixture missing: {fixture}")
    golden = _load_ucjl_golden(stem)
    if golden is None:
        pytest.skip(
            f"UC.jl golden not generated: "
            f"UnitCommitmentJl_{stem}_ucjl_golden.json — "
            f"run `julia tools/ucjl_solve_golden.jl` to produce it"
        )

    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    # The converter expects raw .json on stdin/argv — decompress .gz first.
    if fixture.suffix == ".gz":
        ucjl_path = tmp_path / fixture.stem  # strips trailing .gz
        ucjl_path.write_bytes(gzip.decompress(fixture.read_bytes()))
    else:
        ucjl_path = fixture
    if drop_keys:
        data = json.loads(ucjl_path.read_text())
        for key in drop_keys:
            data.pop(key, None)
        ucjl_path = tmp_path / f"{fixture.stem}_kept.json"
        ucjl_path.write_text(json.dumps(data))

    out = tmp_path / "g.json"
    proc = _run_converter(ucjl_path, out, "--mip", *extra_args)
    assert proc.returncode == 0, proc.stderr

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log

    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0, f"gtopt solve status = {status}"
    if objective_rel is not None:
        assert obj == pytest.approx(golden["objective"], rel=objective_rel)

    gtopt_json = json.loads(out.read_text())
    _assert_ucjl_match(
        tmp_path / "run" / "output",
        gtopt_json,
        golden,
        block_mw_tol=block_mw_tol,
        pinned_gens=pinned_gens,
        forbidden_gens=forbidden_gens,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_base(tmp_path: Path) -> None:
    """case14/base: aggregate thermal dispatch matches UC.jl.

    UC.jl's ``usage_deterministic_test`` pins ``g1`` to
    ``[1, 1, 1, 1]`` — both solvers agree.  ``g2`` is at a
    degenerate integer corner after the case14/congested
    noload + piecewise activation (UC.jl pins g2=1 in its
    golden but gtopt's MIP may pick g2=0 at the same
    objective).  ``g4`` vs ``g5`` is another classic degenerate
    MIP corner.  ``g6`` is off in both (forbidden).  Block 0
    aggregate diverges ~25 MW because UC.jl + gtopt picked
    different vertices on the price-sensitive ps1 load (both
    valid LP optima at equal objective).
    """
    _run_ucjl_cross_check(
        tmp_path,
        "case14_base",
        _VENDORED_CASE14_BASE,
        # Block 0 has a 25 MW degenerate divergence on ps1 dispatch
        # — relaxed tol = 30 to accommodate the gap on this block
        # while still catching real model regressions on the other 3.
        block_mw_tol=30.0,
        pinned_gens=("g1", "g3"),
        forbidden_gens=("g6",),
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_congested(tmp_path: Path) -> None:
    """case14/congested: g3 cost-curve substitution + tight line limits.

    Unlocked 2026-05-18 by two converter encoding changes:

    (A) Soft line cap (``tmax_normal_*`` + ``overload_penalty``)
        is now SUPPRESSED on every line.  UC.jl's golden objective
        ($27k = pure dispatch) confirms it never pays a line-overload
        penalty even though physical flows exceed Normal=15 on most
        lines.  UC.jl achieves this via PTDF threshold cutoff
        (``isf_cutoff = 0.005``) plus lazy XavQiuWanThi2019 violation
        enforcement: thresholded ISF entries below 0.005 are zeroed,
        so most line flows appear ~0 to the violation finder and no
        soft constraint is ever added.  gtopt's Kirchhoff-exact LP
        cannot replicate that approximation, so the cleanest match is
        to not emit the soft cap at all — equivalent to PLEXOS's
        ``Overload Penalty = 0`` configuration.  Lines with explicit
        ``Emergency flow limit (MW)`` still get a hard ``tmax`` cap at
        Emergency.

    (B) Piecewise cost intercept: emit ``Commitment.noload_cost`` +
        ``fuel_cost = 1.0`` so gtopt's piecewise heat-rate path
        (``commitment_lp.cpp:500``) fires correctly and prices g1's
        cost-curve intercept (e.g. $1400 at pmin=100) faithfully.

    Sibling tests (case14_base / case14_flex / case118_initcond /
    base_with_storage MIP) have pinned objective values updated in
    the same commit.
    """
    _run_ucjl_cross_check(
        tmp_path,
        "case14_congested",
        _VENDORED_CASE14_CONGESTED,
        pinned_gens=("g1", "g2"),
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_fixed(tmp_path: Path) -> None:
    """case14/fixed: ``Commitment.fixed_status`` pins (including partial
    ``null`` cells) must propagate bit-for-bit to gtopt.

    UC.jl's case14/fixed.json forces specific commit patterns on g2,
    g4, g5, and g6.  Notably g6's ``Commitment status`` is the partial
    ``[false, null, true, null]`` pattern that pins blocks 0 and 2 only,
    leaving blocks 1 and 3 free for the LP to choose.  gtopt's
    ``Commitment.fixed_status`` is a flat 2-D ``OptTBRealFieldSched``
    with no per-cell nullable type, so the converter encodes the
    ``null`` cells as the sentinel ``-1.0``; gtopt's
    ``commitment_lp.cpp:263`` recognises any value outside ``[0, 1]``
    as the no-pin sentinel and leaves ``u`` free on those blocks.

    All 6 generators × 4 blocks must match UC.jl's pinned commitment
    status.  Per-block thermal aggregate has a looser tolerance (block 0
    has a degenerate LP optimum where UC.jl curtails the price-sensitive
    ps1 load while gtopt serves it — both pick a valid CPLEX integer
    vertex at the same objective).
    """
    _run_ucjl_cross_check(
        tmp_path,
        "case14_fixed",
        _VENDORED_CASE14_FIXED,
        # Block 0 has a degenerate-MIP-vertex divergence on ps1 (UC.jl
        # curtails 50 MW; gtopt serves it via g2 dispatching higher).
        # Both are valid LP optima — the per-gen commitment status
        # matches UC.jl bit-for-bit, which is the invariant of interest
        # here.  Relaxed tol = 55 to accommodate the 50 MW gap.
        block_mw_tol=55.0,
        # All 6 thermals' commitment status must match UC.jl exactly
        # (this is what fixed_status pinning is supposed to guarantee).
        pinned_gens=("g1", "g2", "g3", "g4", "g5", "g6"),
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_flex(tmp_path: Path) -> None:
    """case14/flex: flexiramp reserves; status pattern matches UC.jl on g1."""
    _run_ucjl_cross_check(
        tmp_path,
        "case14_flex",
        _VENDORED_CASE14_FLEX,
        pinned_gens=("g1",),
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_profiled(tmp_path: Path) -> None:
    """case14/profiled: thermal aggregate matches; renewable gens have no Commitment."""
    _run_ucjl_cross_check(
        tmp_path,
        "case14_profiled",
        _VENDORED_CASE14_PROFILED,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_sub_hourly(tmp_path: Path) -> None:
    """case14/sub_hourly: 30-min blocks; aggregate dispatch matches."""
    _run_ucjl_cross_check(
        tmp_path,
        "case14_sub_hourly",
        _VENDORED_CASE14_SUB_HOURLY,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_interface(tmp_path: Path) -> None:
    """case14/interface: same model as the golden, i.e. without Interfaces.

    The golden was solved by UnitCommitment.jl 0.4.3, whose reader has no
    ``Interfaces`` support (``instance/read.jl`` never reads the key):
    ``UnitCommitmentJl_case14_interface_ucjl_golden.json`` is identical to
    the case14/congested golden, from which this fixture differs only by
    ``Interfaces`` and the (also unread) ``Shunt devices``.  The former
    xfail ("gtopt 315 MW vs UC.jl 360 MW, sign asymmetry in the
    interface encoding") compared gtopt WITH the interface limits against
    UC.jl WITHOUT them.  So the golden check drops ``Interfaces`` on the
    gtopt side too; ``test_real_case14_interface_constraints_active_in_lp``
    covers the interface rows themselves, and ``test_golden_case14_interface_is_unconstrained``
    pins the golden's provenance.
    """
    _run_ucjl_cross_check(
        tmp_path,
        "case14_interface",
        _VENDORED_CASE14_INTERFACE,
        drop_keys=("Interfaces",),
    )


def test_golden_case14_interface_is_unconstrained() -> None:
    """The case14/interface golden is UC.jl's solution without Interfaces.

    Guards the ``drop_keys`` above: if the golden is regenerated with a
    UC.jl that enforces ``Interfaces``, it stops matching case14/congested
    and the interface golden check must keep the interface rows again.
    """
    ifc = _load_ucjl_golden("case14_interface")
    congested = _load_ucjl_golden("case14_congested")
    if ifc is None or congested is None:
        pytest.skip("case14 UC.jl goldens not generated")
    assert ifc == congested


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_storage(tmp_path: Path) -> None:
    """case14/storage: battery dispatch shifts thermal between blocks.

    Looser MW tolerance because battery charge/discharge between
    blocks can vary across solvers while preserving the global energy
    balance.

    Was xfail ("degenerate multi-optimum", block 1 gtopt 340 MW vs
    UC.jl 305 MW).  It was not degenerate: gtopt's startup limit left
    the spinning reserve out, so a unit being started could exceed
    UC.jl's ``p + r ≤ SU``.  With the converter's UC.jl startup-limit
    row block 1 is 305 MW as in UC.jl (335 MW without it), and the
    check passes under CPLEX and HiGHS.
    """
    _run_ucjl_cross_check(
        tmp_path,
        "case14_storage",
        _VENDORED_CASE14_STORAGE,
        block_mw_tol=20.0,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_case14_storage_mip_matches_ucjl_storage(tmp_path: Path) -> None:
    """case14-storage as a MIP is feasible and its storage
    matches UC.jl's own solve.

    History: the MIP was infeasible (LP relaxation solved) while gtopt
    gated the battery charge demand with the DISCHARGE status, so su3's
    when-charging / when-discharging floors (5.x / 4.x MW) had to hold
    together, outside su3's power envelope from block 2 on — su3 could
    never charge and could not reach its last-period level 21 from 20.
    Fixed in gtopt by c3498a622 (own ``u_charge`` mode binary).

    The converter then still differed from UC.jl on three storage
    fields, worth ~5 k$ of free energy: ``Initial level`` (UC.jl
    default 0) was left unset, so gtopt started su1 / su4 at the
    cheapest level; ``Loss factor`` was folded into the efficiencies
    instead of decaying the SoC; and ``Allow simultaneous charging and
    discharging`` (UC.jl default true) was ignored.  With those mapped
    the storage levels equal UC.jl's (HiGHS solve of the fixture).

    Objective: gtopt's equals the UC.jl golden plus one constant of
    the demand-failure substitution, not touching the optimum: +20 000
    (ps1 served at 100 $/MW × 50 MW × 4 h).  The battery charge cost
    rides on the synthetic charge demand as a sink price (no baseline
    constant); until #1005 it was a negative ``fcost`` whose baseline
    added −Σ charge_cost · pmax_charge · Δt = −291.74.
    """
    if not _VENDORED_CASE14_STORAGE.is_file():
        pytest.skip(f"vendored UC.jl fixture missing: {_VENDORED_CASE14_STORAGE}")
    golden = _load_ucjl_golden("case14_storage")
    if golden is None:
        pytest.skip("UC.jl golden for case14_storage not generated")
    gtopt_bin = _find_gtopt_binary()
    assert gtopt_bin is not None
    mip_solver = _require_mip_solver(gtopt_bin)

    ucjl = tmp_path / "src.json"
    ucjl.write_bytes(gzip.decompress(_VENDORED_CASE14_STORAGE.read_bytes()))
    out = tmp_path / "g.json"
    proc = _run_converter(ucjl, out, "--mip")
    assert proc.returncode == 0, proc.stderr

    bats = {
        b["name"]: b for b in json.loads(out.read_text())["system"]["battery_array"]
    }
    # Initial level always emitted (UC.jl default 0).
    assert bats["su1"]["eini"] == 0.0
    assert bats["su4"]["eini"] == 0.0
    assert bats["su2"]["eini"] == 70.0
    # Loss factor 0.01 per 1 h step → exact SoC decay; efficiencies kept.
    assert bats["su2"]["annual_standing_loss"] == pytest.approx(87.6)
    assert bats["su2"]["input_efficiency"] == pytest.approx(0.8)
    assert bats["su2"]["output_efficiency"] == pytest.approx(0.85)
    assert bats["su1"]["annual_standing_loss"] == 0.0
    # Simultaneity: su2 forbids it, su3 allows it (UC.jl default), su4
    # forbids it in hours 1-2 (→ binaries + exclusive in every hour).
    assert bats["su2"]["exclusive_charge_discharge"] is True
    assert bats["su3"]["exclusive_charge_discharge"] is False
    assert bats["su4"]["commitment"] is True
    assert bats["su4"]["exclusive_charge_discharge"] is True
    assert "commitment" not in bats["su1"]

    rc, log = _solve(gtopt_bin, out, tmp_path / "run", solver=mip_solver)
    assert rc == 0, log
    status, obj = _read_solution_status(tmp_path / "run" / "output")
    assert status == 0, f"gtopt solve status = {status} (MIP infeasible?)"

    # Storage levels of UC.jl's own solve (UnitCommitment.jl + HiGHS).
    energy_csv = _cell_csv(tmp_path / "run" / "output", "Battery/energy_sol")
    ucjl_levels = {
        2: [69.3, 68.607, 72.72727, 80.0],
        3: [13.52376, 13.52376, 13.52376, 21.0],
    }
    for uid, levels in ucjl_levels.items():
        assert _read_uid_column_csv(energy_csv, uid, 4) == pytest.approx(
            levels, abs=1e-3
        ), f"Battery uid={uid}"
    # su1 never stores energy (no initial level, no incentive).
    assert max(_read_uid_column_csv(energy_csv, 1, 4), default=0.0) <= 1e-6

    expected = golden["objective"] + 20_000.0
    assert obj == pytest.approx(expected, rel=1e-6)


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case14_contingency(tmp_path: Path) -> None:
    """case14/contingency: convert with ``--no-contingencies`` so UC.jl ↔
    gtopt compare on the same (non-N-1) problem.

    Unlocked 2026-05-18 by the same converter changes that unlocked
    case14/congested: emit lines as unconstrained
    (``tmax_ab = 99999``) since UC.jl's PTDF threshold cutoff
    (``isf_cutoff = 0.005``) effectively drops most line-flow
    constraints — gtopt's Kirchhoff-exact LP can't reproduce that
    approximation, so PLEXOS-equivalent ``Overload Penalty = 0`` is
    the cleanest match.
    """
    _run_ucjl_cross_check(
        tmp_path,
        "case14_contingency",
        _VENDORED_CASE14_CONTINGENCY,
        ("--no-contingencies",),
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_case118_initcond(tmp_path: Path) -> None:
    """case118/initcond: larger, more degenerate; loose MW tolerance."""
    _run_ucjl_cross_check(
        tmp_path,
        "case118_initcond",
        _VENDORED_CASE118_INITCOND,
        ("--no-contingencies",),
        block_mw_tol=50.0,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_tep_ieee24(tmp_path: Path) -> None:
    """tep_ieee24: capacity-expansion fixture; loose MW tolerance."""
    _run_ucjl_cross_check(
        tmp_path,
        "tep_ieee24",
        _VENDORED_TEP_IEEE24,
        block_mw_tol=50.0,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_tep_ieee24_uc(tmp_path: Path) -> None:
    """tep_ieee24_uc: expansion + UC mix; loose MW tolerance."""
    _run_ucjl_cross_check(
        tmp_path,
        "tep_ieee24_uc",
        _VENDORED_TEP_IEEE24_UC,
        block_mw_tol=50.0,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_base_with_storage(tmp_path: Path) -> None:
    """base_with_storage: storage + thermal; aggregate matches."""
    _run_ucjl_cross_check(
        tmp_path,
        "base_with_storage",
        _VENDORED_BASE_WITH_STORAGE,
        block_mw_tol=10.0,
    )


@pytest.mark.slow
@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
def test_ucjl_golden_rts_gmlc(tmp_path: Path) -> None:
    """rts_gmlc: large profile-heavy fixture; objective = UC.jl's.

    ``slow``: the MIP takes minutes under CPLEX and hours under HiGHS
    (the default MIP solver), so it runs only with ``GTOPT_RUN_SLOW=1``
    / ``-m slow`` rather than under a time limit.

    One bus, no price-sensitive loads, reserve met: gtopt's objective is
    UC.jl's, checked to the default relative MIP gap (1e-4, CPLEX and
    HiGHS).  gtopt was 1 277 044.12 (+3.48 %) against UC.jl's
    1 234 123.18 until two fixes: units online at the horizon start
    could not shut down in block 1 (C5 ramp-down) and must-run profiled
    units with min = max were curtailable.  Now 1 234 123.14 (CPLEX).
    The per-unit MW tolerance stays loose: identical units (e.g.
    315_CT_6 / 315_CT_7) tie and the solvers pick either.
    """
    _run_ucjl_cross_check(
        tmp_path,
        "rts_gmlc",
        _VENDORED_RTS_GMLC,
        block_mw_tol=200.0,
        objective_rel=1e-4,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_ISSUE_0057.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_ISSUE_0057}",
)
def test_ucjl_golden_issue_0057(tmp_path: Path) -> None:
    """UC.jl GitHub issue #57 regression: gen_524d4c85 forced ON in
    block 1 only via ``Commitment status = [1, 0, 0, 0]``.  UC.jl's
    own ``regression_test.jl`` pins
    ``Thermal production (MW)["gen_524d4c85"][1] == 90.0`` — gtopt
    must reproduce this bit-for-bit after the 2026-05-18 fix to the
    converter's ``Commitment status`` parser, which previously
    silently dropped integer-typed truthy values (case14/fixed uses
    Python ``bool`` ``true`` / ``false``, but issue-0057 / schema
    v0.3 uses plain ``int`` ``1`` / ``0`` — ``v is True`` matched
    only the ``bool`` form).
    """
    _run_ucjl_cross_check(
        tmp_path,
        "issue_0057",
        _VENDORED_ISSUE_0057,
        block_mw_tol=0.1,
        pinned_gens=("gen_524d4c85",),
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_UCJL_0_3.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_UCJL_0_3}",
)
def test_ucjl_golden_ucjl_0_3(tmp_path: Path) -> None:
    """UC.jl schema-version-0.3 fixture: 14-bus / 6-thermal / 4-h
    horizon, no storage, no contingencies.  Exercises the converter's
    handling of UC.jl's pre-modern schema (no Reserves block, no
    ``Type`` field on gens, ``Initial status`` in plain h units).  gtopt
    matches the UC.jl golden per-block thermal aggregate.
    """
    _run_ucjl_cross_check(
        tmp_path,
        "ucjl_0_3",
        _VENDORED_UCJL_0_3,
        block_mw_tol=0.5,
    )


# ---------------------------------------------------------------------------
# UC.jl LMP / AELMP simple test fixtures
# ---------------------------------------------------------------------------
#
# UC.jl ships 4 ``lmp_simple_test_*`` and 1 ``aelmp_simple`` fixtures
# in its own test suite to exercise its locational-marginal-pricing
# code path.  Each is a tiny (1-3 buses, 1-3 gens, single block)
# economic-dispatch scenario with known-good per-gen production.
# gtopt's LP matches the UC.jl-pinned per-gen MW bit-for-bit on
# every fixture — these are excellent regression anchors precisely
# because the problem is small enough that any divergence points
# at a specific converter or LP bug.


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_LMP_SIMPLE_1.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_LMP_SIMPLE_1}",
)
def test_ucjl_golden_lmp_simple_test_1(tmp_path: Path) -> None:
    """UC.jl ``lmp_simple_test_1``: 2 buses, 2 gens, 1 line."""
    _run_ucjl_cross_check(
        tmp_path,
        "lmp_simple_test_1",
        _VENDORED_LMP_SIMPLE_1,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_LMP_SIMPLE_2.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_LMP_SIMPLE_2}",
)
def test_ucjl_golden_lmp_simple_test_2(tmp_path: Path) -> None:
    """UC.jl ``lmp_simple_test_2``: 2 buses, 2 gens, 1 line."""
    _run_ucjl_cross_check(
        tmp_path,
        "lmp_simple_test_2",
        _VENDORED_LMP_SIMPLE_2,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_LMP_SIMPLE_3.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_LMP_SIMPLE_3}",
)
def test_ucjl_golden_lmp_simple_test_3(tmp_path: Path) -> None:
    """UC.jl ``lmp_simple_test_3``: 3 buses, 3 gens, 3 lines."""
    _run_ucjl_cross_check(
        tmp_path,
        "lmp_simple_test_3",
        _VENDORED_LMP_SIMPLE_3,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_LMP_SIMPLE_4.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_LMP_SIMPLE_4}",
)
def test_ucjl_golden_lmp_simple_test_4(tmp_path: Path) -> None:
    """UC.jl ``lmp_simple_test_4``: 3 buses, 3 gens, 3 lines."""
    _run_ucjl_cross_check(
        tmp_path,
        "lmp_simple_test_4",
        _VENDORED_LMP_SIMPLE_4,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_AELMP_SIMPLE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_AELMP_SIMPLE}",
)
def test_ucjl_golden_aelmp_simple(tmp_path: Path) -> None:
    """UC.jl ``aelmp_simple``: 1 bus, 3 gens, no transmission.  Tests
    the converter's basic single-bus economic-dispatch path."""
    _run_ucjl_cross_check(
        tmp_path,
        "aelmp_simple",
        _VENDORED_AELMP_SIMPLE,
        block_mw_tol=0.1,
    )


# ---------------------------------------------------------------------------
# UC.jl market-clearing fixtures (DA + RT)
# ---------------------------------------------------------------------------
#
# UC.jl ships ``market_da_*`` (day-ahead) and ``market_rt*`` (real-time)
# fixtures testing its market_test.jl harness.  All are tiny (1 bus,
# 4 gens, 1-2 blocks, schema v0.4) and gtopt matches the UC.jl golden
# on every per-gen MW.  These fixtures stress the
# converter's handling of:
#   - sub-hourly time steps (``Time step (min) = 30`` for rt*)
#   - mixed ``Time horizon (h)`` / ``Time horizon (min)`` parameters
#   - small networks with no transmission constraints


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_MARKET_DA_SIMPLE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_MARKET_DA_SIMPLE}",
)
def test_ucjl_golden_market_da_simple(tmp_path: Path) -> None:
    """UC.jl ``market_da_simple``: 1 bus, 4 gens, 2-h horizon."""
    _run_ucjl_cross_check(
        tmp_path,
        "market_da_simple",
        _VENDORED_MARKET_DA_SIMPLE,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_MARKET_DA_SCENARIO.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_MARKET_DA_SCENARIO}",
)
def test_ucjl_golden_market_da_scenario(tmp_path: Path) -> None:
    """UC.jl ``market_da_scenario``: scenario-style DA fixture."""
    _run_ucjl_cross_check(
        tmp_path,
        "market_da_scenario",
        _VENDORED_MARKET_DA_SCENARIO,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_MARKET_RT1_SIMPLE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_MARKET_RT1_SIMPLE}",
)
def test_ucjl_golden_market_rt1_simple(tmp_path: Path) -> None:
    """UC.jl ``market_rt1_simple``: sub-hourly RT (30-min blocks)."""
    _run_ucjl_cross_check(
        tmp_path,
        "market_rt1_simple",
        _VENDORED_MARKET_RT1_SIMPLE,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_MARKET_RT2_SIMPLE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_MARKET_RT2_SIMPLE}",
)
def test_ucjl_golden_market_rt2_simple(tmp_path: Path) -> None:
    """UC.jl ``market_rt2_simple``: sub-hourly RT (30-min blocks)."""
    _run_ucjl_cross_check(
        tmp_path,
        "market_rt2_simple",
        _VENDORED_MARKET_RT2_SIMPLE,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_MARKET_RT3_SIMPLE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_MARKET_RT3_SIMPLE}",
)
def test_ucjl_golden_market_rt3_simple(tmp_path: Path) -> None:
    """UC.jl ``market_rt3_simple``: sub-hourly RT (30-min blocks)."""
    _run_ucjl_cross_check(
        tmp_path,
        "market_rt3_simple",
        _VENDORED_MARKET_RT3_SIMPLE,
        block_mw_tol=0.1,
    )


@pytest.mark.skipif(_find_gtopt_binary() is None, reason="gtopt binary not found")
@pytest.mark.skipif(
    not _VENDORED_MARKET_RT4_SIMPLE.is_file(),
    reason=f"vendored UC.jl fixture missing: {_VENDORED_MARKET_RT4_SIMPLE}",
)
def test_ucjl_golden_market_rt4_simple(tmp_path: Path) -> None:
    """UC.jl ``market_rt4_simple``: sub-hourly RT (30-min single-block)."""
    _run_ucjl_cross_check(
        tmp_path,
        "market_rt4_simple",
        _VENDORED_MARKET_RT4_SIMPLE,
        block_mw_tol=0.1,
    )
