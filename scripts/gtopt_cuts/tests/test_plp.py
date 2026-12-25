# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt writes certified boundary cuts directly."""

from __future__ import annotations

import json
import logging
import shutil
from pathlib import Path

import pytest

from gtopt_cuts.canonical import CutRow, CutTable, read_cut_csv
from gtopt_cuts.converter import planning_discount_rate, planning_phases
from gtopt_cuts.manifest import load_manifest, sha256_file, signature_path_for
from gtopt_cuts.plp import CutValidationError, certify_plp_boundary_cuts
from gtopt_cuts.splice import (
    SpliceOverrides,
    SpliceTarget,
    discount_factor_at,
    is_identity,
    plan_splice,
    target_from_planning,
)
from gtopt_cuts.signing import generate_keypair, load_trusted_keys, write_keypair
from gtopt_cuts.verify import verify_cut_file
from plp2gtopt.main import main as plp2gtopt_main

CASE = Path(__file__).resolve().parents[2] / "cases" / "plp_hydro_4b"
GRADS = "-0.10, -0.20, 0.0, -0.05, -0.01, -0.02, -0.03, -0.04, -0.05, -0.06"


@pytest.fixture(name="plp_case")
def plp_case_dir(tmp_path: Path) -> Path:
    """plp_hydro_4b with two synthetic boundary planes (stage 3)."""
    case = tmp_path / "case"
    shutil.copytree(CASE, case)
    (case / "plpplem2.dat").write_text(
        "#IPDNumIte, IEtapa, ISimul, LDPhiPrv, GradX...\n"
        f"  1,  3,  1,  1000.5, {GRADS}\n"
        f"  2,  3,  1,  1500.0, {GRADS}\n",
        encoding="ascii",
    )
    return case


@pytest.fixture(name="keypair")
def key_pair(tmp_path: Path) -> tuple[Path, Path]:
    """A throwaway key pair; the public key alone in a trust dir."""
    key = generate_keypair()
    trust = tmp_path / "trust"
    trust.mkdir()
    write_keypair(key, tmp_path / "k.key", trust / "k.pub")
    return tmp_path / "k.key", trust


def _convert(case: Path, out: Path, *extra: str) -> Path:
    try:
        plp2gtopt_main(["-i", str(case), "-o", str(out), *extra])
    except SystemExit as exc:
        assert exc.code in (0, None)
    return out / "boundary_cuts.csv"


def test_signed_import_verifies(plp_case: Path, keypair, tmp_path: Path) -> None:
    key, trust = keypair
    csv = _convert(plp_case, tmp_path / "out", "--cut-sign-key", str(key))
    r = verify_cut_file(csv, load_trusted_keys(trust))
    assert r.payload_ok and r.trusted, r.problems
    loaded = load_manifest(csv)
    assert loaded is not None
    m, _ = loaded
    assert m["origin"] == "plp"
    assert m["status"] == "imported"
    assert m["certification"]["level"] == "imported"
    assert m["discount"]["probability_folded"] is False
    # source hashes are the hashes of the PLP inputs
    files = {f["name"]: f["sha256"] for f in m["source"]["files"]}
    assert files["plpplem2.dat"] == sha256_file(plp_case / "plpplem2.dat")
    assert files["plpplem1.dat"] == sha256_file(plp_case / "plpplem1.dat")
    # horizon / phases from the generated planning
    planning = json.loads((tmp_path / "out" / "out.json").read_text(encoding="utf-8"))
    sim = planning["simulation"]
    assert m["horizon"]["num_stages"] == len(sim["stage_array"])
    hours = sum(float(b["duration"]) for b in sim["block_array"])
    assert m["horizon"]["hours"] == pytest.approx(hours)
    assert m["representative"]["hours"] == pytest.approx(hours)
    # per-coefficient identity: one state per PLP embalse, physical units
    assert [s["name"] for s in m["states"]][:2] == ["LMAULE", "CIPRESES"]
    assert m["states"][0]["coefficient"]["unit"] == "USD/hm3"
    assert "$/dam3" in m["states"][0]["source_variable"]
    # the converter's CSV is kept byte for byte and hashed as written
    assert m["payload"]["file_sha256"] == sha256_file(csv)
    assert m["payload"]["num_cuts"] == 2


def test_unsigned_import_warns(
    plp_case: Path, tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.WARNING):
        csv = _convert(plp_case, tmp_path / "out")
    assert "UNSIGNED" in caplog.text
    loaded = load_manifest(csv)
    assert loaded is not None and loaded[0]["status"] == "uncertified"
    assert not signature_path_for(csv).exists()
    assert verify_cut_file(csv, []).payload_ok


def test_no_cut_manifest(plp_case: Path, tmp_path: Path) -> None:
    csv = _convert(plp_case, tmp_path / "out", "--no-cut-manifest")
    assert csv.is_file()
    assert load_manifest(csv) is None


def test_validate_failure_raises(
    plp_case: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    csv = _convert(plp_case, tmp_path / "out", "--no-cut-manifest")

    class _Res:
        ok = False
        violations = ["cut #0 exceeds the cost-to-go"]

    monkeypatch.setattr("gtopt_cuts.converter.validate_cuts", lambda *a, **k: _Res())
    planning = json.loads((tmp_path / "out" / "out.json").read_text(encoding="utf-8"))
    with pytest.raises(CutValidationError, match="invalid cut"):
        certify_plp_boundary_cuts(
            csv,
            planning=planning,
            input_dir=plp_case,
            reservoir_names=read_cut_csv(csv).states,
            name_alias=None,
            grad_scale=1000.0,
            mode=None,
            validate=(tmp_path / "tail.json", "gtopt"),
        )


def test_validate_success_is_validated(
    plp_case: Path, keypair, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    key, _ = keypair
    csv = _convert(plp_case, tmp_path / "out", "--no-cut-manifest")

    class _Res:
        ok = True
        violations: list[str] = []

    monkeypatch.setattr("gtopt_cuts.converter.validate_cuts", lambda *a, **k: _Res())
    from gtopt_cuts.plp import load_sign_key  # noqa: PLC0415

    planning = json.loads((tmp_path / "out" / "out.json").read_text(encoding="utf-8"))
    certify_plp_boundary_cuts(
        csv,
        planning=planning,
        input_dir=plp_case,
        reservoir_names=read_cut_csv(csv).states,
        name_alias={"LMAULE": "MAULE"},
        grad_scale=1000.0,
        mode="combined",
        sign_key=load_sign_key(key),
        validate=(tmp_path / "tail.json", "gtopt"),
    )
    loaded = load_manifest(csv)
    assert loaded is not None
    m = loaded[0]
    assert m["status"] == "validated"
    assert m["states"][0]["name"] == "MAULE"
    # unit probability: no NVarPhi divisor is recorded (2026-12-19)
    assert "NVarPhi" not in m["states"][0]["source_variable"]
    assert "x1000" in m["states"][0]["source_variable"]


def test_plp_cut_format_parquet(plp_case: Path, keypair, tmp_path: Path) -> None:
    """``--cut-format parquet``: certified Parquet, same hash and signature."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.parquet_io import detect_format, load_cut_file

    key, trust = keypair
    out = tmp_path / "out"
    csv = _convert(plp_case, out, "--cut-sign-key", str(key), "--cut-format", "parquet")
    pqf = out / "boundary_cuts.parquet"
    assert detect_format(pqf) == "parquet"
    keys = load_trusted_keys(trust)
    r_pq = verify_cut_file(pqf, keys)
    assert r_pq.trusted, r_pq.problems
    assert r_pq.payload_sha256 == verify_cut_file(csv, keys).payload_sha256
    assert load_cut_file(pqf).manifest_embedded
    planning = json.loads((out / "out.json").read_text(encoding="utf-8"))
    (fc,) = planning["system"]["future_cost_array"]
    assert fc["cuts_file"] == "boundary_cuts.parquet"


def test_bad_cut_format_rejected(tmp_path: Path) -> None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.converter import certify_converted_cuts

    with pytest.raises(ValueError, match="unknown cut format"):
        certify_converted_cuts(
            tmp_path / "x.csv",
            origin="plp",
            tool="t",
            version="",
            planning={},
            states=[],
            source={},
            layout="",
            cut_format="xml",
        )


def test_manifest_carries_discount_and_phases(plp_case: Path, tmp_path: Path) -> None:
    """The PV-offset splice needs the source rate, the phase times and the
    factor the cuts carry; plp2gtopt keeps PLP's discount in the stage
    ``discount_factor`` (1/FactTasa), so the phase table records it."""
    out = tmp_path / "out"
    csv = _convert(plp_case, out, "--discount-rate", "0.07")
    loaded = load_manifest(csv)
    assert loaded is not None
    m, _ = loaded
    planning = json.loads((out / "out.json").read_text(encoding="utf-8"))
    sim = planning["simulation"]
    assert m["discount"]["annual_discount_rate"] == pytest.approx(0.07)
    assert m["source"]["discount_rate_from"] == "simulation.annual_discount_rate"
    phases = m["horizon"]["phases"]
    assert phases, "the phase table must be present"
    assert phases[-1]["end_hours"] == pytest.approx(m["horizon"]["hours"])
    assert sum(p["num_stages"] for p in phases) == len(sim["stage_array"])
    last_df = float(sim["stage_array"][-1].get("discount_factor", 1.0))
    end = phases[-1]["end_hours"]
    assert phases[-1]["discount_factor_end"] == pytest.approx(
        discount_factor_at(0.07, end) * last_df
    )
    assert m["discount"]["stage_discount_overrides"] is (
        any(float(s.get("discount_factor", 1.0)) != 1.0 for s in sim["stage_array"])
    )


def test_planning_discount_rate_precedence() -> None:
    assert planning_discount_rate(
        {
            "simulation": {"annual_discount_rate": 0.1},
            "options": {"annual_discount_rate": 0.2},
        }
    ) == (0.1, "simulation.annual_discount_rate")
    assert planning_discount_rate({"options": {"annual_discount_rate": 0.2}}) == (
        0.2,
        "options.annual_discount_rate",
    )
    rate, origin = planning_discount_rate({})
    assert rate == 0.0 and origin.startswith("default")


def _two_phase_planning(overrides: list[float | None]) -> dict:
    stages = []
    for i, df in enumerate(overrides):
        st: dict = {"uid": i + 1, "first_block": i, "count_block": 1}
        if df is not None:
            st["discount_factor"] = df
        stages.append(st)
    return {
        "simulation": {
            "annual_discount_rate": 0.05,
            "block_array": [
                {"uid": i + 1, "duration": 8760.0} for i in range(len(stages))
            ],
            "stage_array": stages,
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 2},
                {"uid": 2, "first_stage": 2, "count_stage": len(stages) - 2},
            ],
        }
    }


def test_planning_phases_factors() -> None:
    # no overrides: the annual factor at each phase end (gtopt's rule)
    phases, ov = planning_phases(_two_phase_planning([None, None, None]), 0.05)
    assert not ov
    assert [p["uid"] for p in phases] == [1, 2]
    assert [p["end_hours"] for p in phases] == [17520.0, 26280.0]
    assert phases[0]["discount_factor_end"] == pytest.approx(
        discount_factor_at(0.05, 17520.0)
    )
    # overrides: the first stage after the phase, the last stage at the end
    phases, ov = planning_phases(_two_phase_planning([1.0, 0.9, 0.8]), 0.05)
    assert ov
    assert phases[0]["discount_factor_end"] == pytest.approx(
        discount_factor_at(0.05, 17520.0) * 0.8
    )
    assert phases[1]["discount_factor_end"] == pytest.approx(
        discount_factor_at(0.05, 26280.0) * 0.8
    )
    # default phase (uid 0) and inactive phases / empty phases skipped
    plan = _two_phase_planning([None, None, None])
    del plan["simulation"]["phase_array"]
    phases, _ = planning_phases(plan, 0.0)
    assert [(p["uid"], p["num_stages"]) for p in phases] == [(0, 3)]
    plan = _two_phase_planning([None, None, None])
    plan["simulation"]["phase_array"].append({"uid": 3, "first_stage": 3})
    plan["simulation"]["phase_array"][0]["active"] = 0
    phases, _ = planning_phases(plan, 0.0)
    assert [p["uid"] for p in phases] == [2]


def test_pv_offset_splice_uses_recorded_factor() -> None:
    """A boundary splice of a source that overrides stage discounts takes
    the factor the cuts carry from the manifest, not from the rate."""
    table = CutTable(states=[], rows=[CutRow(rhs=1.0, coeffs=[])])
    manifest = {
        "horizon": {
            "hours": 26280.0,
            "phases": [
                {"uid": 2, "end_hours": 26280.0, "discount_factor_end": 0.6},
            ],
        },
        "representative": {"hours": 26280.0},
        "discount": {"annual_discount_rate": 0.0, "stage_discount_overrides": True},
        "units": {"currency": "USD"},
        "states": [],
    }
    tgt = SpliceTarget(horizon_hours=8760.0, annual_discount_rate=0.05)
    plan = plan_splice(table, manifest, tgt, SpliceOverrides(pv_offset_hours=17520.0))
    assert plan.time_factor == pytest.approx(discount_factor_at(0.05, 8760.0) / 0.6)
    assert any("manifest phase table" in line for line in plan.log)
    # without the recorded factor: the annual rate (0) with a warning
    manifest["horizon"]["phases"] = []
    plan = plan_splice(table, manifest, tgt, SpliceOverrides(pv_offset_hours=17520.0))
    assert plan.time_factor == pytest.approx(discount_factor_at(0.05, 8760.0))
    assert any("overrides stage discount" in w for w in plan.warnings)


#: stage 52 of CEN plp_2y: 1 / FactTasa of plpeta.dat
_PLP2Y_LAST_DF = 0.7633447936831691


def _plp_like_case(tmp_path: Path) -> tuple[dict, Path]:
    """3 one-year stages in 2 phases, rate 0, PLP stage overrides."""
    planning = _two_phase_planning([1.0, 0.9, _PLP2Y_LAST_DF])
    planning["simulation"]["annual_discount_rate"] = 0.0
    path = tmp_path / "plp_like.json"
    path.write_text(json.dumps(planning), encoding="utf-8")
    return planning, path


def _plp_manifest(planning: dict) -> dict:
    phases, ov = planning_phases(planning, 0.0)
    return {
        "horizon": {"hours": 26280.0, "phases": phases},
        "representative": {"hours": 26280.0},
        "discount": {"annual_discount_rate": 0.0, "stage_discount_overrides": ov},
        "units": {"currency": "USD"},
        "states": [],
    }


def test_target_phases_record_stage_overrides(tmp_path: Path) -> None:
    """: the target carries its stage overrides (same rule as
    the manifest phase table)."""
    _, path = _plp_like_case(tmp_path)
    tgt = target_from_planning(path)
    assert tgt.stage_discount_overrides
    assert tgt.boundary_discount_override == pytest.approx(_PLP2Y_LAST_DF)
    # after phase 1: the first stage of phase 2; after phase 2: its last stage
    assert [p.discount_override_end for p in tgt.phases] == pytest.approx(
        [_PLP2Y_LAST_DF, _PLP2Y_LAST_DF]
    )
    planning = _two_phase_planning([1.0, 0.9, 0.8, 0.7])
    path2 = tmp_path / "four.json"
    path2.write_text(json.dumps(planning), encoding="utf-8")
    t2 = target_from_planning(path2)
    assert [p.discount_override_end for p in t2.phases] == pytest.approx([0.8, 0.7])
    assert t2.boundary_discount_override == pytest.approx(0.7)


def test_same_case_boundary_splice_is_identity(tmp_path: Path) -> None:
    """plp_2y regression: source df 0.763 (manifest) -> target df 0.763, not 1."""
    planning, path = _plp_like_case(tmp_path)
    table = CutTable(states=[], rows=[CutRow(rhs=1.0, coeffs=[])])
    manifest = _plp_manifest(planning)
    tgt = target_from_planning(path)
    plan = plan_splice(table, manifest, tgt, SpliceOverrides())
    assert plan.time_factor == 1.0
    assert is_identity(plan)
    # cut_target_discount = annual: the old x 1/0.7633 shift
    old = plan_splice(
        table, manifest, tgt, SpliceOverrides(target_stage_discount=False)
    )
    assert old.time_factor == pytest.approx(1.0 / _PLP2Y_LAST_DF)
    assert not is_identity(old)


def test_same_case_hot_start_splice_is_identity(tmp_path: Path) -> None:
    planning, path = _plp_like_case(tmp_path)
    manifest = _plp_manifest(planning)
    table = CutTable(
        states=[],
        rows=[CutRow(rhs=1.0, coeffs=[], phase=p) for p in (1, 2)],
        has_phase=True,
    )
    tgt = target_from_planning(path)
    plan = plan_splice(table, manifest, tgt, SpliceOverrides(), role="hot_start")
    assert plan.phase_time_factor == {1: 1.0, 2: 1.0}
    old = plan_splice(
        table,
        manifest,
        tgt,
        SpliceOverrides(target_stage_discount=False),
        role="hot_start",
    )
    assert old.phase_time_factor[1] == pytest.approx(1.0 / _PLP2Y_LAST_DF)


def test_target_override_with_foreign_rate() -> None:
    """A foreign source at 10 %, a target at 5 % with a 0.8 stage override."""
    table = CutTable(states=[], rows=[CutRow(rhs=1.0, coeffs=[])])
    manifest = {
        "horizon": {"hours": 17520.0, "phases": []},
        "representative": {"hours": 17520.0},
        "discount": {"annual_discount_rate": 0.10},
        "units": {"currency": "USD"},
        "states": [],
    }
    tgt = SpliceTarget(
        horizon_hours=17520.0,
        annual_discount_rate=0.05,
        boundary_discount_override=0.8,
        stage_discount_overrides=True,
    )
    base = discount_factor_at(0.05, 17520.0) / discount_factor_at(0.10, 17520.0)
    plan = plan_splice(table, manifest, tgt, SpliceOverrides())
    assert plan.time_factor == pytest.approx(0.8 * base)
    assert any("stage discount_factor override" in line for line in plan.log)
    old = plan_splice(
        table, manifest, tgt, SpliceOverrides(target_stage_discount=False)
    )
    assert old.time_factor == pytest.approx(base)


def _audit_planning(num_stages: int) -> dict:
    """The discount audit case: one-year stages, rate 10 %, phases [s1],
    [s2, s3], overrides s2 = 0.8, s3 = 0.7; ``num_stages = 1`` is the case
    truncated at the end of s1 (one phase, no override)."""
    overrides = [None, 0.8, 0.7][:num_stages]
    stages = []
    for i, df in enumerate(overrides):
        st: dict = {"uid": i + 1, "first_block": i, "count_block": 1}
        if df is not None:
            st["discount_factor"] = df
        stages.append(st)
    phase_array = [{"uid": 1, "first_stage": 0, "count_stage": 1}]
    if num_stages > 1:
        phase_array.append({"uid": 2, "first_stage": 1, "count_stage": 2})
    return {
        "simulation": {
            "annual_discount_rate": 0.10,
            "block_array": [
                {"uid": i + 1, "duration": 8760.0} for i in range(num_stages)
            ],
            "stage_array": stages,
            "phase_array": phase_array,
        }
    }


def _audit_manifest(drop_last: bool = False) -> dict:
    phases, ov = planning_phases(_audit_planning(3), 0.10)
    if drop_last:  # a manifest written before 1.4.0
        for p in phases:
            del p["discount_factor_last"]
    return {
        "horizon": {"hours": 26280.0, "phases": phases},
        "representative": {"hours": 26280.0},
        "discount": {"annual_discount_rate": 0.10, "stage_discount_overrides": ov},
        "units": {"currency": "USD"},
        "states": [],
    }


def _audit_target(tmp_path: Path, num_stages: int) -> SpliceTarget:
    path = tmp_path / f"audit_{num_stages}.json"
    path.write_text(json.dumps(_audit_planning(num_stages)), encoding="utf-8")
    return target_from_planning(path)


def test_planning_phases_discount_factor_last() -> None:
    """Both factors: next-stage rule (``end``) and own-last-stage rule."""
    phases, ov = planning_phases(_audit_planning(3), 0.10)
    assert ov
    df1 = discount_factor_at(0.10, 8760.0)
    df3 = discount_factor_at(0.10, 26280.0)
    assert phases[0]["discount_factor_end"] == pytest.approx(df1 * 0.8)
    assert phases[0]["discount_factor_last"] == pytest.approx(df1)
    assert phases[1]["discount_factor_end"] == pytest.approx(df3 * 0.7)
    assert phases[1]["discount_factor_last"] == pytest.approx(df3 * 0.7)


def test_truncated_boundary_splice_is_identity(tmp_path: Path) -> None:
    """Truncating at the end of phase 1 and loading its own phase-1 cuts:
    x1 (it was x1.25 = 0.8 / 1 with the next-stage factor)."""
    table = CutTable(
        states=[], rows=[CutRow(rhs=11438677.69, coeffs=[], phase=1)], has_phase=True
    )
    tgt = _audit_target(tmp_path, 1)
    plan = plan_splice(table, _audit_manifest(), tgt, SpliceOverrides())
    assert plan.select_phase == 1
    assert plan.time_factor == pytest.approx(1.0)
    assert any("discount_factor_last" in line for line in plan.log)
    assert not any("discount_factor_last" in w for w in plan.warnings)
    # a manifest without the field: the next-stage factor, with a warning
    old = plan_splice(table, _audit_manifest(drop_last=True), tgt, SpliceOverrides())
    assert old.time_factor == pytest.approx(1.25)
    assert any("no discount_factor_last for source phase 1" in w for w in old.warnings)
    # ... but the source's last phase is exact without it
    table2 = CutTable(
        states=[], rows=[CutRow(rhs=1.0, coeffs=[], phase=2)], has_phase=True
    )
    full = _audit_target(tmp_path, 3)
    last = plan_splice(table2, _audit_manifest(drop_last=True), full, SpliceOverrides())
    assert last.time_factor == pytest.approx(1.0)
    assert not any("discount_factor_last" in w for w in last.warnings)


def test_hot_start_discount_rules(tmp_path: Path) -> None:
    """Same case: identity per phase (next-stage rule unchanged); a target
    truncated at the end of phase 1: its last phase uses the own-last rule."""
    table = CutTable(
        states=[],
        rows=[CutRow(rhs=1.0, coeffs=[], phase=p) for p in (1, 2)],
        has_phase=True,
    )
    manifest = _audit_manifest()
    same = plan_splice(
        table, manifest, _audit_target(tmp_path, 3), SpliceOverrides(), role="hot_start"
    )
    assert same.phase_time_factor == pytest.approx({1: 1.0, 2: 1.0})
    trunc = plan_splice(
        table, manifest, _audit_target(tmp_path, 1), SpliceOverrides(), role="hot_start"
    )
    assert trunc.phase_time_factor[1] == pytest.approx(1.0)


def test_foreign_target_keeps_next_stage_factor(tmp_path: Path) -> None:
    """Not a truncation (the target rate differs): the source factor is
    the next-stage one, the factor the source applied after the phase."""
    table = CutTable(
        states=[], rows=[CutRow(rhs=1.0, coeffs=[], phase=1)], has_phase=True
    )
    planning = _audit_planning(1)
    planning["simulation"]["annual_discount_rate"] = 0.05
    path = tmp_path / "foreign.json"
    path.write_text(json.dumps(planning), encoding="utf-8")
    plan = plan_splice(
        table, _audit_manifest(), target_from_planning(path), SpliceOverrides()
    )
    assert plan.time_factor == pytest.approx(
        discount_factor_at(0.05, 8760.0) / (discount_factor_at(0.10, 8760.0) * 0.8)
    )
    assert not any("truncated" in line for line in plan.log)
