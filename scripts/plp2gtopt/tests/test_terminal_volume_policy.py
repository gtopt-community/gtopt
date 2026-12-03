"""Tests for ``--terminal-volume-policy``.

PLP pins ``vol_end >= EmbVFin`` only on NON-CFUE reservoirs (volfinem.f);
a CFUE reservoir's terminal value comes from the FCF cuts alone.  Without
cuts covering it (``--no-boundary-cuts`` or a case without ``plpplem``) the
converter used to keep PLP's VolFin as a hard ``efin`` floor, which made the
2-year CEN monolithic LP infeasible (CIPRESES VolFin above its last-stage
emax; COLBUN / RAPEL / CANUTILLAR pinned full).
"""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Any
from unittest.mock import MagicMock

import pytest

from plp2gtopt.gtopt_writer import GTOptWriter
from plp2gtopt.main import build_options, make_parser


def _opts(tmp_path: Path, **extra: Any) -> dict[str, Any]:
    out_dir = tmp_path / "case"
    out_dir.mkdir(parents=True, exist_ok=True)
    opts: dict[str, Any] = {
        "output_dir": out_dir,
        "output_file": out_dir / "case.json",
        "hydrologies": "1",
        "discount_rate": 0.0,
        "last_stage": -1,
        "compression": "snappy",
        "terminal_volume_policy": "plp",
    }
    opts.update(extra)
    return opts


def _writer(
    reservoirs: list[dict[str, Any]],
    *,
    cfue: dict[str, bool],
    planos: bool = True,
    manem: dict[str, dict[str, list[float]]] | None = None,
    num_stages: int = 52,
    cut_names: tuple[str, ...] = (),
) -> GTOptWriter:
    central = MagicMock()
    central.centrals = [{"name": n, "cfue": v} for n, v in cfue.items()]
    parsed: dict[str, Any] = {"central_parser": central}
    if planos:
        mock_planos = MagicMock()
        mock_planos.cuts = [{"stage": 1, "rhs": 100, "scene": 1}]
        parsed["planos_parser"] = mock_planos
    if manem is not None:
        manem_parser = MagicMock()
        manem_parser.get_manem_by_name = manem.get
        stages = MagicMock()
        stages.num_stages = num_stages
        parsed["manem_parser"] = manem_parser
        parsed["stage_parser"] = stages
    parser = MagicMock()
    parser.parsed_data = parsed
    writer = GTOptWriter(parser)
    writer.planning = {
        "options": {},
        "system": {"reservoir_array": reservoirs},
        "simulation": {"scenario_array": [{"uid": 1}]},
    }
    writer._build_cut_water_values = lambda: {n: 1.0 for n in cut_names}
    return writer


def _by_name(writer: GTOptWriter) -> dict[str, dict[str, Any]]:
    return {r["name"]: r for r in writer.planning["system"]["reservoir_array"]}


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def test_cli_default_is_clamp() -> None:
    args = make_parser().parse_args(["/tmp/x"])
    assert args.terminal_volume_policy == "clamp"


@pytest.mark.parametrize("policy", ["clamp", "plp", "legacy"])
def test_cli_policy_reaches_the_options(tmp_path: Path, policy: str) -> None:
    args = make_parser().parse_args([str(tmp_path), "--terminal-volume-policy", policy])
    assert build_options(args)["terminal_volume_policy"] == policy


def test_cli_rejects_unknown_policy() -> None:
    with pytest.raises(SystemExit):
        make_parser().parse_args(["/tmp/x", "--terminal-volume-policy", "soft"])


# ---------------------------------------------------------------------------
# --no-boundary-cuts (the original configuration)
# ---------------------------------------------------------------------------


def test_no_cuts_drops_cfue_efin_and_keeps_non_cfue(tmp_path, caplog) -> None:
    """CFUE reservoirs lose the VolFin floor PLP never imposes; a non-CFUE
    reservoir keeps its hard ``vol_end >= EmbVFin``."""
    writer = _writer(
        [
            {"name": "ELTORO", "efin": 3777.43},
            {"name": "PEHUENCHE", "efin": 121.6},
        ],
        cfue={"ELTORO": True, "PEHUENCHE": False},
    )
    with caplog.at_level(logging.WARNING):
        writer.process_boundary_cuts(_opts(tmp_path, no_boundary_cuts=True))
    res = _by_name(writer)
    assert "efin" not in res["ELTORO"]
    assert res["PEHUENCHE"]["efin"] == 121.6
    assert "ELTORO" in caplog.text and "PEHUENCHE" not in caplog.text
    assert "future_cost_array" not in writer.planning["system"]


def test_no_cuts_legacy_keeps_every_efin(tmp_path) -> None:
    writer = _writer(
        [{"name": "ELTORO", "efin": 3777.43, "efin_cost": 10.0}],
        cfue={"ELTORO": True},
    )
    writer.process_boundary_cuts(
        _opts(tmp_path, no_boundary_cuts=True, terminal_volume_policy="legacy")
    )
    res = _by_name(writer)["ELTORO"]
    assert res["efin"] == 3777.43 and res["efin_cost"] == 10.0


def test_no_cuts_applies_last_stage_maintenance_override(tmp_path) -> None:
    """PLP's LeeManEmb wipes VolFin at the last stage with or without cuts;
    the legacy policy skipped it under --no-boundary-cuts."""
    reservoirs = [{"name": "PANGUE", "efin": 67.87}]
    manem = {"PANGUE": {"stage": [1, 52], "emin": [57.0, 57.0], "emax": [72, 72]}}
    plp = _writer(list(map(dict, reservoirs)), cfue={"PANGUE": False}, manem=manem)
    plp.process_boundary_cuts(_opts(tmp_path, no_boundary_cuts=True))
    assert "efin" not in _by_name(plp)["PANGUE"]

    legacy = _writer(list(map(dict, reservoirs)), cfue={"PANGUE": False}, manem=manem)
    legacy.process_boundary_cuts(
        _opts(tmp_path, no_boundary_cuts=True, terminal_volume_policy="legacy")
    )
    assert _by_name(legacy)["PANGUE"]["efin"] == 67.87


def test_no_planos_parser_applies_the_policy(tmp_path) -> None:
    """A case without plpplem data has no cuts at all: same as
    --no-boundary-cuts."""
    writer = _writer(
        [{"name": "COLBUN", "efin": 1553.2}],
        cfue={"COLBUN": True},
        planos=False,
    )
    writer.process_boundary_cuts(_opts(tmp_path))
    assert "efin" not in _by_name(writer)["COLBUN"]


def test_cuts_govern_terminal_off_keeps_cfue_efin(tmp_path) -> None:
    """--no-cuts-govern-terminal opts out of the PLP terminal rules."""
    writer = _writer(
        [{"name": "ELTORO", "efin": 3777.43}],
        cfue={"ELTORO": True},
    )
    writer.process_boundary_cuts(
        _opts(tmp_path, no_boundary_cuts=True, cuts_govern_terminal=False)
    )
    assert _by_name(writer)["ELTORO"]["efin"] == 3777.43


# ---------------------------------------------------------------------------
# With cuts loaded
# ---------------------------------------------------------------------------


def test_cuts_loaded_uncovered_cfue_dropped_only_under_plp(tmp_path) -> None:
    """A CFUE reservoir the cuts do not cover has no terminal floor in PLP;
    the legacy policy kept its VolFin."""

    def run(policy: str) -> dict[str, dict[str, Any]]:
        writer = _writer(
            [
                {"name": "ELTORO", "efin": 3777.43},
                {"name": "RAPEL", "efin": 563.2},
            ],
            cfue={"ELTORO": True, "RAPEL": True},
            cut_names=("ELTORO",),
        )
        writer.process_boundary_cuts(
            _opts(
                tmp_path,
                boundary_cuts_mode="combined",
                terminal_volume_policy=policy,
            )
        )
        return _by_name(writer)

    plp = run("plp")
    assert "efin" not in plp["ELTORO"] and "efin" not in plp["RAPEL"]
    legacy = run("legacy")
    assert "efin" not in legacy["ELTORO"]  # cut-covered: same as before
    assert legacy["RAPEL"]["efin"] == 563.2


def test_noload_mode_keeps_cfue_dropped(tmp_path) -> None:
    """``--boundary-cuts-mode noload`` loads no cuts: the CFUE VolFin is
    dropped as under --no-boundary-cuts."""
    writer = _writer(
        [{"name": "LMAULE", "efin": 1293.46}],
        cfue={"LMAULE": True},
        cut_names=("LMAULE",),
    )
    writer.process_boundary_cuts(_opts(tmp_path, boundary_cuts_mode="noload"))
    assert "efin" not in _by_name(writer)["LMAULE"]


# ---------------------------------------------------------------------------
# efin above the last-stage emax
# ---------------------------------------------------------------------------


def test_efin_above_last_stage_manem_emax_is_clamped(tmp_path, caplog) -> None:
    """``vol_end >= efin`` with efin above the last-stage emax is infeasible
    by construction: clamp it and warn (CIPRESES on a 2-year CEN base: VolFin 160.54,
    stage-52 emax 149.64).  With --cuts-govern-terminal on, the last-stage
    maintenance entry drops efin first, so turn it off to reach the clamp."""
    manem = {"CIP": {"stage": [51, 52], "emin": [4.7, 4.7], "emax": [151.8, 149.6]}}
    writer = _writer(
        [{"name": "CIP", "efin": 160.5, "emax": "emax", "capacity": 151.8}],
        cfue={"CIP": False},
        manem=manem,
        num_stages=52,
    )
    with caplog.at_level(logging.WARNING):
        writer.process_boundary_cuts(
            _opts(tmp_path, no_boundary_cuts=True, cuts_govern_terminal=False)
        )
    assert _by_name(writer)["CIP"]["efin"] == pytest.approx(149.6)
    assert "exceeds its last-stage emax" in caplog.text


def test_efin_above_static_capacity_is_clamped(tmp_path) -> None:
    writer = _writer(
        [{"name": "R", "efin": 200.0, "emax": 180.0, "capacity": 190.0}],
        cfue={"R": False},
    )
    writer.process_boundary_cuts(_opts(tmp_path, no_boundary_cuts=True))
    assert _by_name(writer)["R"]["efin"] == 180.0


def test_reachable_efin_and_unbounded_reservoir_untouched(tmp_path) -> None:
    writer = _writer(
        [
            {"name": "OK", "efin": 100.0, "emax": 180.0},
            {"name": "NOBOUND", "efin": 1.0e6},
            {"name": "SCHED", "efin": 50.0, "emax": "emax"},
        ],
        cfue={"OK": False, "NOBOUND": False, "SCHED": False},
        manem={"SCHED": {"stage": [3], "emin": [0.0], "emax": [10.0]}},
    )
    writer.process_boundary_cuts(_opts(tmp_path, no_boundary_cuts=True))
    res = _by_name(writer)
    assert res["OK"]["efin"] == 100.0
    assert res["NOBOUND"]["efin"] == 1.0e6
    # The maintenance entry does not list the last stage: no bound from it.
    assert res["SCHED"]["efin"] == 50.0


def test_legacy_does_not_clamp(tmp_path) -> None:
    writer = _writer(
        [{"name": "R", "efin": 200.0, "emax": 180.0}],
        cfue={"R": False},
    )
    writer.process_boundary_cuts(
        _opts(tmp_path, no_boundary_cuts=True, terminal_volume_policy="legacy")
    )
    assert _by_name(writer)["R"]["efin"] == 200.0


def test_no_central_parser_is_a_no_op_for_cfue(tmp_path) -> None:
    """Without CFUE flags nothing is known to be CFUE: efin stays."""
    parser = MagicMock()
    parser.parsed_data = {}
    writer = GTOptWriter(parser)
    writer.planning = {
        "options": {},
        "system": {"reservoir_array": [{"name": "R", "efin": 10.0}]},
        "simulation": {"scenario_array": [{"uid": 1}]},
    }
    writer._build_cut_water_values = dict
    writer.process_boundary_cuts(_opts(tmp_path, no_boundary_cuts=True))
    assert writer.planning["system"]["reservoir_array"][0]["efin"] == 10.0


def test_priced_efin_is_left_alone(tmp_path) -> None:
    """A soft efin (``--soft-storage-bounds``) cannot make the LP
    infeasible and is the user's chosen terminal value: not dropped, not
    clamped, not removed by the no-cut maintenance rule."""
    writer = _writer(
        [
            {"name": "CFUE", "efin": 900.0, "efin_cost": 50.0, "emax": 800.0},
            {"name": "MAN", "efin": 60.0, "efin_cost": 5.0},
        ],
        cfue={"CFUE": True, "MAN": False},
        manem={"MAN": {"stage": [52], "emin": [1.0], "emax": [70.0]}},
    )
    writer.process_boundary_cuts(_opts(tmp_path, no_boundary_cuts=True))
    res = _by_name(writer)
    assert res["CFUE"]["efin"] == 900.0 and res["CFUE"]["efin_cost"] == 50.0
    assert res["MAN"]["efin"] == 60.0


# ---------------------------------------------------------------------------
# Default ``clamp``: previous behaviour + the efin > emax guard
# ---------------------------------------------------------------------------


def _default_opts(tmp_path: Path, **extra: Any) -> dict[str, Any]:
    opts = _opts(tmp_path, **extra)
    del opts["terminal_volume_policy"]
    return opts


def test_default_keeps_cfue_efin_and_warns(tmp_path, caplog) -> None:
    """Without the option, a reachable CFUE VolFin stays a hard floor (the
    small PLP test cases rely on it) and a warning points at ``plp``."""
    writer = _writer(
        [{"name": "Reservoir1", "efin": 400.0, "emax": 1000.0}],
        cfue={"Reservoir1": True},
    )
    with caplog.at_level(logging.WARNING):
        writer.process_boundary_cuts(_default_opts(tmp_path, no_boundary_cuts=True))
    assert _by_name(writer)["Reservoir1"]["efin"] == 400.0
    assert "--terminal-volume-policy plp" in caplog.text


def test_default_clamps_efin_above_emax(tmp_path) -> None:
    writer = _writer(
        [{"name": "CIP", "efin": 160.54, "emax": 151.8}],
        cfue={"CIP": True},
    )
    writer.process_boundary_cuts(_default_opts(tmp_path, no_boundary_cuts=True))
    assert _by_name(writer)["CIP"]["efin"] == pytest.approx(151.8)


def test_default_skips_maintenance_override_without_cuts(tmp_path) -> None:
    """Like ``legacy``: the plpmanem override runs only on the cut path."""
    writer = _writer(
        [{"name": "PANGUE", "efin": 67.87}],
        cfue={"PANGUE": False},
        manem={"PANGUE": {"stage": [52], "emin": [57.0], "emax": [72.0]}},
    )
    writer.process_boundary_cuts(_default_opts(tmp_path, no_boundary_cuts=True))
    assert _by_name(writer)["PANGUE"]["efin"] == 67.87


def test_default_with_cuts_matches_legacy(tmp_path, caplog) -> None:
    """Cut-covered CFUE dropped (cuts govern), uncovered CFUE kept and
    warned, maintenance override applied on the cut path."""
    writer = _writer(
        [
            {"name": "ELTORO", "efin": 3777.43},
            {"name": "RAPEL", "efin": 563.2},
            {"name": "PANGUE", "efin": 67.87},
        ],
        cfue={"ELTORO": True, "RAPEL": True, "PANGUE": False},
        manem={"PANGUE": {"stage": [52], "emin": [57.0], "emax": [72.0]}},
        cut_names=("ELTORO",),
    )
    with caplog.at_level(logging.WARNING):
        writer.process_boundary_cuts(
            _default_opts(tmp_path, boundary_cuts_mode="combined")
        )
    res = _by_name(writer)
    assert "efin" not in res["ELTORO"]
    assert res["RAPEL"]["efin"] == 563.2
    assert "efin" not in res["PANGUE"]
    assert "RAPEL" in caplog.text


def test_default_cuts_govern_terminal_off_no_warning(tmp_path, caplog) -> None:
    writer = _writer(
        [{"name": "R", "efin": 10.0, "emax": 20.0}],
        cfue={"R": True},
    )
    with caplog.at_level(logging.WARNING):
        writer.process_boundary_cuts(
            _default_opts(tmp_path, no_boundary_cuts=True, cuts_govern_terminal=False)
        )
    assert _by_name(writer)["R"]["efin"] == 10.0
    assert "terminal volume" not in caplog.text
