# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--uc-trivial``: the minimum-technical commitment rule — integer
commitments for units with a minimum, trivial ones dropped (units declared
available), pins folded, status references replaced by availability
(:mod:`plexos2gtopt._trivial_commitments`)."""

from __future__ import annotations

import copy
import json
import logging
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import _trivial_commitments as tc
from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt.gtopt_writer import build_planning as _real_build_planning
from plexos2gtopt.main import make_parser
from plexos2gtopt.plexos_loader import DBSEN_FILENAME
from plexos2gtopt.tests.test_cov_plexos2gtopt import _TINY_XML

N = 4


def _gen(name: str, pmax: Any = 50.0, **kw: Any) -> dict[str, Any]:
    return {"uid": 1, "name": name, "bus": "b", "pmax": pmax, **kw}


def _cmt(name: str, **kw: Any) -> dict[str, Any]:
    return {
        "uid": 1,
        "name": f"uc_{name}",
        "generator": name,
        "relax": True,
        "initial_status": 0.0,
        "type": "commitment",
        **kw,
    }


def _planning(
    gens: list[dict[str, Any]],
    cmts: list[dict[str, Any]],
    ucs: list[dict[str, Any]] | None = None,
    **system: Any,
) -> dict[str, Any]:
    sys_d: dict[str, Any] = {"generator_array": gens, "commitment_array": cmts}
    if ucs is not None:
        sys_d["user_constraint_array"] = ucs
    sys_d.update(system)
    return {
        "options": {},
        "simulation": {"stage_array": [{"uid": 1, "first_block": 0, "count_block": N}]},
        "system": sys_d,
    }


def _names(planning: dict[str, Any]) -> list[str]:
    return [c["name"] for c in planning["system"]["commitment_array"]]


def _row(planning: dict[str, Any], i: int = 0) -> dict[str, Any]:
    return planning["system"]["user_constraint_array"][i]


# ---------------------------------------------------------------------------
# Decision table
# ---------------------------------------------------------------------------


def test_trivial_relaxed_solar_dropped(caplog: pytest.LogCaptureFixture) -> None:
    pl = _planning(
        [_gen("SOL", type="renewable:solar"), _gen("INT", type="renewable:solar")],
        [_cmt("SOL"), _cmt("INT")],
    )
    pl["system"]["commitment_array"][1].pop("relax")
    with caplog.at_level(logging.INFO):
        rep = tc.apply_trivial_commitment_policy(pl)
    assert not _names(pl)
    assert rep.dropped == ["uc_INT", "uc_SOL"]
    assert rep.dropped_by_type == {"renewable:solar": 2}
    assert rep.dropped_integer == ["uc_INT"]
    assert rep.dropped_by_reason() == {tc.DROP_NO_MIN: 2}
    assert "2 of 2 commitment(s) dropped" in caplog.text
    assert "INTEGER: uc_INT" in caplog.text
    assert rep.as_dict()["dropped"] == 2


def test_min_technical_made_integer(caplog: pytest.LogCaptureFixture) -> None:
    """A unit with a minimum technical gets an integer commitment, whatever
    its size (ANGOSTURA, biomass); one without stays dropped."""
    pl = _planning(
        [_gen("ANG", pmax=5.0), _gen("BIO"), _gen("SOL")],
        [_cmt("ANG", pmin=1.0), _cmt("BIO", pmin=3.0), _cmt("SOL")],
    )
    pl["system"]["commitment_array"][1].pop("relax")
    with caplog.at_level(logging.INFO):
        rep = tc.apply_trivial_commitment_policy(pl)
    cmts = {c["name"]: c for c in pl["system"]["commitment_array"]}
    assert sorted(cmts) == ["uc_ANG", "uc_BIO"]
    assert "relax" not in cmts["uc_ANG"]
    assert rep.promoted == ["uc_ANG"]
    assert rep.as_dict()["promoted"] == ["uc_ANG"]
    assert "made integer (were relax: true): uc_ANG" in caplog.text


def test_lp_relax_keeps_relaxation() -> None:
    pl = _planning([_gen("ANG")], [_cmt("ANG", pmin=1.0)])
    rep = tc.apply_trivial_commitment_policy(pl, promote_integer=False)
    assert pl["system"]["commitment_array"][0]["relax"] is True
    assert not rep.promoted


def test_promotion_logged_when_nothing_trivial(
    caplog: pytest.LogCaptureFixture,
) -> None:
    pl = _planning([_gen("T")], [_cmt("T", pmin=3.0)])
    with caplog.at_level(logging.INFO):
        rep = tc.apply_trivial_commitment_policy(pl)
    assert rep.promoted == ["uc_T"]
    assert not rep.dropped
    assert "made integer" in caplog.text


def test_small_unit_drop_reason() -> None:
    pl = _planning([_gen("SMALL"), _gen("SOL")], [_cmt("SMALL"), _cmt("SOL")])
    rep = tc.apply_trivial_commitment_policy(pl, small_units=["SMALL"])
    assert rep.dropped_by_reason() == {tc.DROP_NO_MIN: 1, tc.DROP_SMALL: 1}


@pytest.mark.parametrize(
    "extra",
    [
        {"startup_cost": 100.0},
        {"min_up_time": 2.0},
        {"must_run": True},
        {"ramp_up": 10.0},
        {"max_starts": 2, "starts_scope": "day"},
    ],
)
def test_costs_or_dynamics_kept_unchanged(extra: dict[str, Any]) -> None:
    pl = _planning(
        [_gen("T")],
        [_cmt("T", fixed_status=[[0.0, 0.0, 1.0, -1.0]], **extra)],
        [{"name": "r", "expression": 'commitment("uc_T").status + x("a").v >= 0'}],
    )
    before = copy.deepcopy(pl)
    rep = tc.apply_trivial_commitment_policy(pl)
    assert pl == before
    assert rep.trivial == 0


def test_keep_mode_is_a_no_op() -> None:
    pl = _planning(
        [_gen("S"), _gen("M")],
        [_cmt("S", fixed_status=[[0.0, 1.0, -1.0, 0.0]]), _cmt("M", pmin=2.0)],
        [{"name": "r", "expression": '1 * commitment("uc_S").status >= 0'}],
    )
    before = json.dumps(pl)
    rep = tc.apply_trivial_commitment_policy(pl, mode="keep")
    assert json.dumps(pl) == before
    assert not rep.dropped
    assert not rep.promoted


def test_unknown_mode_raises() -> None:
    with pytest.raises(ValueError, match="uc-trivial"):
        tc.apply_trivial_commitment_policy(_planning([], []), mode="nope")


def test_power_based_skips(caplog: pytest.LogCaptureFixture) -> None:
    pl = _planning([_gen("S")], [_cmt("S")])
    pl["options"] = {"model_options": {"uc_formulation": "power_based"}}
    with caplog.at_level(logging.INFO):
        tc.apply_trivial_commitment_policy(pl)
    assert _names(pl) == ["uc_S"]
    assert "power_based" in caplog.text


def test_empty_case() -> None:
    assert tc.apply_trivial_commitment_policy({"system": {}}).trivial == 0


# ---------------------------------------------------------------------------
# Pins
# ---------------------------------------------------------------------------


def test_forced_off_pin_redundant_at_night_folded_with_capacity(
    caplog: pytest.LogCaptureFixture,
) -> None:
    """Solar: an OFF pin at night (pmax 0) is discarded; an OFF pin on a
    block with capacity becomes pmax 0 there; an ON pin is discarded."""
    pl = _planning(
        [
            _gen(
                "SOL",
                pmax=[[0.0, 5.0, 8.0, 0.0]],
                type="renewable:solar",
                initial_generation=1.0,
            ),
            _gen("HYD", pmax=10.0, type="renewable:hydro", initial_generation=3.0),
        ],
        [
            _cmt("SOL", fixed_status=[[0.0, 0.0, 1.0, 0.0]]),
            _cmt("HYD", fixed_status=[[0.0, -1.0, 1.0, -1.0]]),
        ],
    )
    with caplog.at_level(logging.INFO):
        rep = tc.apply_trivial_commitment_policy(pl)
    gens = {g["name"]: g for g in pl["system"]["generator_array"]}
    assert gens["SOL"]["pmax"] == [[0.0, 0.0, 8.0, 0.0]]
    assert gens["HYD"]["pmax"] == [[0.0, 10.0, 10.0, 10.0]]
    assert not _names(pl)
    assert rep.redundant_off_blocks == {"renewable:solar": 2}
    assert rep.folded_off_blocks == {"renewable:solar": 1, "renewable:hydro": 1}
    assert rep.folded_examples["renewable:solar"] == [("SOL", [1], [5.0])]
    assert rep.dropped_on_blocks == 2
    # pmax 0 on block 1 now: the PLEXOS initial generation goes.
    assert "initial_generation" not in gens["HYD"]


def test_all_pins_redundant_leaves_pmax() -> None:
    pl = _planning(
        [_gen("SOL", pmax=[[0.0, 5.0, 8.0, 0.0]])],
        [_cmt("SOL", fixed_status=[[0.0, -1.0, -1.0, 0.0]])],
    )
    rep = tc.apply_trivial_commitment_policy(pl)
    assert pl["system"]["generator_array"][0]["pmax"] == [[0.0, 5.0, 8.0, 0.0]]
    assert rep.redundant_off_blocks == {"unknown": 2}
    assert not rep.folded_off_blocks


# ---------------------------------------------------------------------------
# Availability substitution
# ---------------------------------------------------------------------------


def test_inertia_row_gets_availability() -> None:
    """A unit with machine minimum 0 providing inertia: its commitment goes
    and the inertia row gets H x 1 on available blocks, 0 on the pmax = 0
    block (moved to the rhs schedule); its provisions stay."""
    pl = _planning(
        [
            _gen("HYD", pmax=[[30.0, 0.0, 30.0, 30.0]], type="renewable:hydro"),
            _gen("THR"),
        ],
        [_cmt("HYD"), _cmt("THR", pmin=10.0)],
        [
            {
                "uid": 1,
                "name": "Inertia_Calculation_e1",
                "expression": (
                    '-1000 * decision_variable("Inertia_SEN").value + '
                    '136.95 * commitment("uc_HYD").status + '
                    '989.23 * commitment("uc_THR").status = -854.8'
                ),
            }
        ],
        inertia_provision_array=[{"name": "iH", "generator": "HYD"}],
        reserve_provision_array=[{"name": "rH", "generator": "HYD"}],
    )
    rep = tc.apply_trivial_commitment_policy(pl)
    assert _names(pl) == ["uc_THR"]
    row = _row(pl)
    assert row["expression"] == (
        '-1000 * decision_variable("Inertia_SEN").value + '
        '989.23 * commitment("uc_THR").status = -854.8'
    )
    full = -854.8 - 136.95
    assert row["rhs"][0] == pytest.approx([full, -854.8, full, full])
    assert rep.substituted == {"Inertia_Calculation_e1": 1}
    assert pl["system"]["reserve_provision_array"] == [
        {"name": "rH", "generator": "HYD"}
    ]


def test_uniform_availability_rewrites_the_number() -> None:
    pl = _planning(
        [_gen("S")],
        [_cmt("S")],
        [
            {
                "name": "le",
                "expression": (
                    'commitment("uc_S").status - 2 * decision_variable("x").value <= 0'
                ),
            }
        ],
    )
    tc.apply_trivial_commitment_policy(pl)
    assert _row(pl)["expression"].startswith('- 2 * decision_variable("x").value <=')
    assert float(_row(pl)["expression"].rsplit("<=", 1)[1]) == -1.0
    assert "rhs" not in _row(pl)


def test_existing_rhs_schedule_and_startup_term() -> None:
    pl = _planning(
        [_gen("S", pmax=[[1.0, 1.0, 0.0, 1.0]])],
        [_cmt("S")],
        [
            {
                "name": "sched",
                "expression": (
                    'generator("G").generation + 2 * commitment("uc_S").status '
                    '- 1e-5 * commitment("uc_S").startup >= 5'
                ),
                "rhs": [[1.0, 2.0, 3.0, 4.0]],
            },
            {
                "name": "per_stage",
                "expression": 'generator("G").generation + commitment(uc_S).status >= 0',
                "rhs": [7.0],
            },
        ],
    )
    rep = tc.apply_trivial_commitment_policy(pl)
    sched, per_stage = pl["system"]["user_constraint_array"]
    assert sched["expression"].startswith('generator("G").generation >=')
    assert sched["rhs"] == [[-1.0, 0.0, 3.0, 2.0]]
    assert per_stage["rhs"] == [[6.0, 6.0, 7.0, 6.0]]
    assert rep.substituted == {"per_stage": 1, "sched": 2}


@pytest.mark.parametrize(
    ("op", "rhs", "verdict"),
    [(">=", "-1", "holds"), ("<=", "0", "violated"), ("=", "1", "holds")],
)
def test_variable_free_row_dropped_and_reported(
    op: str, rhs: str, verdict: str, caplog: pytest.LogCaptureFixture
) -> None:
    pl = _planning(
        [_gen("S")],
        [_cmt("S")],
        [{"name": "stub", "expression": f'1 * commitment("uc_S").status {op} {rhs}'}],
    )
    with caplog.at_level(logging.INFO):
        rep = tc.apply_trivial_commitment_policy(pl)
    assert not pl["system"]["user_constraint_array"]
    assert rep.dropped_rows == {"stub": verdict}
    assert "no variable left" in caplog.text


@pytest.mark.parametrize(
    "uc",
    [
        {"expression": '0 <= commitment("uc_S").status <= 1'},
        {"expression": 'commitment("uc_S").status <= 1', "daily_sum": True},
        {"expression": 'commitment("uc_S").status <= 1', "rhs": "f"},
        {"expression": 'commitment("uc_S").status <= x'},
        {"expression": '3 * commitment("uc_S").status * 2 <= 1'},
        {"expression": 'a * commitment("uc_S").status <= 1'},
        {"expression": 'commitment("uc_S").pmax <= 1'},
    ],
)
def test_rows_that_cannot_be_rewritten_keep_the_commitment(
    uc: dict[str, Any],
) -> None:
    pl = _planning([_gen("S")], [_cmt("S")], [{"name": "r", **uc}])
    rep = tc.apply_trivial_commitment_policy(pl)
    assert _names(pl) == ["uc_S"]
    assert rep.kept["uc_S"][0].startswith(tc.REASON_ROW)
    assert _row(pl)["expression"] == uc["expression"]


def test_kept_by_one_row_not_substituted_in_another() -> None:
    pl = _planning(
        [_gen("S"), _gen("T")],
        [_cmt("S"), _cmt("T")],
        [
            {"name": "bad", "expression": '0 <= commitment("uc_S").status <= 1'},
            {
                "name": "ok",
                "expression": (
                    'commitment("uc_S").status + commitment("uc_T").status'
                    ' + generator("G").generation <= 3'
                ),
            },
        ],
    )
    rep = tc.apply_trivial_commitment_policy(pl)
    assert _names(pl) == ["uc_S"]
    ok = _row(pl, 1)
    assert 'commitment("uc_S").status' in ok["expression"]
    assert "uc_T" not in ok["expression"]
    assert rep.substituted == {"ok": 1}


# ---------------------------------------------------------------------------
# Kept for other reasons
# ---------------------------------------------------------------------------


def test_reference_outside_ucs_keeps(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    (tmp_path / "x.pampl").write_text('constraint c: commitment("uc_P").status <= 1;')
    pl = _planning(
        [_gen("P"), _gen("Q"), _gen("S")],
        [_cmt("P"), _cmt("Q"), _cmt("S")],
        user_constraint_files=["x.pampl", str(tmp_path / "missing.pampl")],
        other_array=[{"expr": "commitment('uc_Q').status"}],
    )
    with caplog.at_level(logging.INFO):
        rep = tc.apply_trivial_commitment_policy(pl, output_dir=tmp_path)
    assert _names(pl) == ["uc_P", "uc_Q"]
    assert rep.kept == {"uc_P": [tc.REASON_OTHER_REF], "uc_Q": [tc.REASON_OTHER_REF]}
    assert "uc_P" in caplog.text


@pytest.mark.parametrize(
    ("gen", "pins"),
    [
        (_gen("S", pmax="pmax_file"), None),
        (_gen("S", pmax_segments=[[1.0]]), [[0.0, 1.0, 1.0, 1.0]]),
        (_gen("S", pmin=[[1.0, 0.0, 0.0, 0.0]]), [[0.0, 1.0, 1.0, 1.0]]),
        (_gen("S"), "fs_file"),
        (_gen("S", pmax=[[1.0, 2.0]]), None),
    ],
)
def test_pmax_not_per_block_keeps(gen: dict[str, Any], pins: Any) -> None:
    cmt = _cmt("S") if pins is None else _cmt("S", fixed_status=pins)
    pl = _planning([gen], [cmt])
    before = copy.deepcopy(pl)
    rep = tc.apply_trivial_commitment_policy(pl)
    assert pl == before
    assert rep.kept == {"uc_S": [tc.REASON_PMAX]}


def test_unknown_generator_keeps() -> None:
    pl = _planning([], [_cmt("GHOST")])
    rep = tc.apply_trivial_commitment_policy(pl)
    assert rep.kept == {"uc_GHOST": [tc.REASON_PMAX]}


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------


def test_fold_helper() -> None:
    g = _gen("S")
    assert tc.fold_off_pins_into_pmax(g, [False, False]) is True
    assert g["pmax"] == 50.0
    assert tc.fold_off_pins_into_pmax(g, [True, False]) is True
    assert g["pmax"] == [[0.0, 50.0]]
    assert tc.fold_off_pins_into_pmax(_gen("S", pmax="f"), [True]) is False


def test_stage_counts_and_strings() -> None:
    assert tc.stage_block_counts(
        {"simulation": {"stage_array": [{"count_block": 3}, {"count_block": 2}]}}
    ) == [3, 2]
    assert tc.referenced_commitment_names(
        ['commitment("a").status', "commitment('b').x", "simple_commitment( c )"]
    ) == {"a", "b", "c"}
    assert list(tc.strings_in({"a": ["x", {"b": "y"}, 3]})) == ["x", "y"]


def test_commitment_is_trivial_and_dynamics() -> None:
    assert tc.commitment_is_trivial(_cmt("S", fixed_status=[[0.0]]))
    assert not tc.commitment_is_trivial(_cmt("S", noload_cost=1.0))
    assert not tc.has_dynamics(_cmt("S", pmin=2.0))
    assert tc.has_dynamics(_cmt("S", ramp_down=2.0))


# ---------------------------------------------------------------------------
# CLI + façade
# ---------------------------------------------------------------------------


def test_cli_default_and_choices() -> None:
    parser = make_parser()
    args = parser.parse_args(["-i", "x"])
    assert args.uc_trivial == "drop"
    assert args.commitment_pmin_table is None
    assert args.uc_small_pmin_mw == 2.0
    assert args.commitment_pmin_technologies == "hydro,thermal"
    assert args.commitment_pmin_documented.endswith("commitment_pmin_documented.csv")
    assert parser.parse_args(["-i", "x", "--uc-trivial", "keep"]).uc_trivial == "keep"
    with pytest.raises(SystemExit):
        parser.parse_args(["-i", "x", "--uc-trivial", "bogus"])


def _convert_with_commitments(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, sub: str, **opts: Any
) -> tuple[str, dict[str, Any]]:
    monkeypatch.setattr(p2g, "PLEXOS_RUN_REGISTRY", tmp_path / sub / "runs.jsonl")

    def _build(case: Any, **kw: Any) -> dict[str, Any]:
        planning = _real_build_planning(case, **kw)
        sys_d = planning["system"]
        n = int(planning["simulation"]["stage_array"][0]["count_block"])
        sys_d["generator_array"] = [
            {"uid": 1, "name": "SOL", "bus": "bus_a", "pmax": 10.0},
            {"uid": 2, "name": "THR", "bus": "bus_a", "pmax": 10.0},
            {
                "uid": 3,
                "name": "HYD",
                "bus": "bus_a",
                "pmax": 20.0,
                "type": "renewable:hydro",
            },
            {
                "uid": 4,
                "name": "MINI",
                "bus": "bus_a",
                "pmax": 4.0,
                "type": "renewable:hydro",
            },
        ]
        sys_d["commitment_array"] = [
            {
                "uid": 1,
                "name": "uc_SOL",
                "generator": "SOL",
                "relax": True,
                "initial_status": 0.0,
                "fixed_status": [[0.0] + [-1.0] * (n - 1)],
            },
            {
                "uid": 2,
                "name": "uc_THR",
                "generator": "THR",
                "relax": True,
                "initial_status": 0.0,
                "pmin": 2.0,
            },
            {"uid": 3, "name": "uc_HYD", "generator": "HYD", "relax": True},
            {"uid": 4, "name": "uc_MINI", "generator": "MINI", "relax": True},
        ]
        sys_d["inertia_provision_array"] = [
            {"uid": 1, "name": "iHYD", "generator": "HYD"},
            {"uid": 2, "name": "iMINI", "generator": "MINI"},
        ]
        return planning

    monkeypatch.setattr(p2g, "build_planning", _build)
    bundle = tmp_path / sub / "bundle"
    bundle.mkdir(parents=True)
    (bundle / DBSEN_FILENAME).write_text(_TINY_XML)
    out = tmp_path / sub / "out"
    p2g.convert_plexos_bundle(
        {
            "input_bundle": bundle,
            "horizon_mode": "hourly",
            "horizon_days": 1,
            "output_dir": out,
            "run_check": False,
            **opts,
        }
    )
    text = (out / "bundle.json").read_text()
    return text, json.loads(text)


def test_convert_keep_is_byte_identical_to_no_policy(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    keep_text, _ = _convert_with_commitments(
        tmp_path, monkeypatch, "keep", uc_trivial="keep"
    )
    monkeypatch.setattr(p2g, "apply_trivial_commitment_policy", lambda *_a, **_k: None)
    old_text, _ = _convert_with_commitments(tmp_path, monkeypatch, "old")
    assert keep_text == old_text


def test_convert_drop_default_with_pmin_table(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    table = tmp_path / "pmin.csv"
    table.write_text(
        "generator,pmin_mw,source,note\n"
        "HYD,3.5,Infotécnica test,unit U1\n"
        "MINI,1.0,Infotécnica test,small\n",
        encoding="utf-8",
    )
    _, planning = _convert_with_commitments(
        tmp_path, monkeypatch, "drop", commitment_pmin_table=str(table)
    )
    sys_d = planning["system"]
    cmts = {c["name"]: c for c in sys_d["commitment_array"]}
    # HYD (machine min 3.5 MW >= 2) filled and integer; MINI (1 MW < 2)
    # left available with commitment minimum 0; THR (PLEXOS MSL) integer.
    assert sorted(cmts) == ["uc_HYD", "uc_THR"]
    assert cmts["uc_HYD"]["pmin"] == 3.5
    assert "relax" not in cmts["uc_HYD"]
    assert "relax" not in cmts["uc_THR"]
    sol = next(g for g in sys_d["generator_array"] if g["name"] == "SOL")
    # The forced-OFF pin on block 0 (capacity 10 MW) is real: pmax 0 there.
    assert sol["pmax"][0][0] == 0.0
    assert all(v == 10.0 for v in sol["pmax"][0][1:])


def test_convert_documented_only_and_disabled(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    doc = tmp_path / "doc.csv"
    doc.write_text("unit,pmin_mw,source,url\nHYD U1,4,MT report,https://x\n")
    _, planning = _convert_with_commitments(
        tmp_path, monkeypatch, "doc", commitment_pmin_documented=str(doc)
    )
    cmts = {c["name"]: c for c in planning["system"]["commitment_array"]}
    assert cmts["uc_HYD"]["pmin"] == 4.0
    _, planning = _convert_with_commitments(
        tmp_path, monkeypatch, "off", commitment_pmin_documented="none"
    )
    assert "uc_HYD" not in {c["name"] for c in planning["system"]["commitment_array"]}


def test_battery_commitments_dropped(caplog: pytest.LogCaptureFixture) -> None:
    pl = _planning(
        [],
        [],
        [
            {
                "name": "range",
                "expression": '0 <= commitment("uc_KEEP_gen").status <= 1',
            },
            {"name": "odd", "expression": 'commitment("uc_ODD_other").status <= 1'},
            {
                "name": "res",
                "expression": (
                    '1 * decision_variable("r").value - '
                    '1 * commitment("uc_BAT_gen").status <= 0'
                ),
            },
            {"name": "other", "expression": 'generator("G").generation <= 1'},
        ],
        battery_array=[
            {
                "name": "BAT",
                "pmin_charge": 2.5,
                "pmin_discharge": 1.94,
                "commitment": True,
                "pmax_discharge": [[100.0, 0.0, 100.0, 100.0]],
            },
            {"name": "KEEP", "pmin_discharge": 1.0, "commitment": True},
            {"name": "ODD", "commitment": True},
            {"name": "LP", "pmax_charge": 5.0},
        ],
    )
    assert not tc.drop_battery_commitments(copy.deepcopy(pl), mode="keep")
    with caplog.at_level(logging.INFO):
        out = tc.drop_battery_commitments(pl)
    bats = {b["name"]: b for b in pl["system"]["battery_array"]}
    assert out == {
        "BAT": {"commitment": True, "pmin_charge": 2.5, "pmin_discharge": 1.94}
    }
    assert "commitment" not in bats["BAT"]
    assert bats["KEEP"]["commitment"] is True
    assert bats["ODD"]["commitment"] is True
    res = next(u for u in pl["system"]["user_constraint_array"] if u["name"] == "res")
    assert res["rhs"] == [[1.0, 0.0, 1.0, 1.0]]
    assert "battery BAT commitment dropped" in caplog.text
    assert "keeps the battery commitment" in caplog.text


def test_battery_status_only_row_dropped() -> None:
    pl = _planning(
        [],
        [],
        [{"name": "s", "expression": 'commitment("uc_B_charge").status >= 0'}],
        battery_array=[{"name": "B", "commitment": True}],
    )
    assert tc.drop_battery_commitments(pl) == {"B": {"commitment": True}}
    assert not pl["system"]["user_constraint_array"]
    assert not tc.drop_battery_commitments(_planning([], []))
