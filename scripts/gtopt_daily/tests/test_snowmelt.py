# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Snowmelt (PLP FDesh) phases and aperture merging of the gtopt-daily case."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.main import main
from gtopt_daily.snowmelt import (
    describe_composition,
    flag_daily_phases,
    plan_apertures,
    stage_inflow,
)
from gtopt_daily.tests.synth import write_base

DAY = date(2026, 1, 5)
#: Base stage 3 (March) is the snowmelt stage of the aperture tests.
MARCH_FDESH = [False, False, True, False]
#: Aperture-directory inflow [m3/s] per hydrology: h4 wettest, h1 driest
#: (the forward Flow adds 20 to h1 and 40 to h2).
AP_INFLOW = {1: 5.0, 2: 10.0, 3: 30.0, 4: 100.0}
#: March (snowmelt) list: 25 copies of h1 (uid 1 + uids 11..34) and the
#: two dry extras h3, h4.
SNOW_LIST = [1, *range(11, 35), 3, 4]
#: February (no snowmelt) list with h1 twice.
FEB_LIST = [1, 11, 2]


def _plpeta(flags: list[bool]) -> str:
    rows = [
        f"  001  {m:03d}    {i + 1:03d}     {'T' if f else 'F'}      720    1.0  'b'"
        for i, (m, f) in enumerate(zip((10, 11, 12, 1), flags))
    ]
    return "# c\n# c\n" + f"   {len(flags)}   'H'\n# h\n" + "\n".join(rows) + "\n"


def _case_json(base: Path) -> Path:
    return next(p for p in base.glob("*.json") if "state" not in p.name)


def _edit(base: Path, fn: Any) -> None:
    path = _case_json(base)
    data = json.loads(path.read_text())
    fn(data)
    path.write_text(json.dumps(data))


def _base(tmp_path: Path, flags: list[bool] | None) -> Path:
    base = tmp_path / "base"
    write_base(base)
    if flags is not None:
        plp = tmp_path / "plp"
        plp.mkdir()
        (plp / "plpeta.dat").write_text(_plpeta(flags), encoding="latin-1")
        (base / "plp2gtopt_state.json").write_text(
            json.dumps({"args": {"input_dir": str(plp)}}), encoding="utf-8"
        )
    return base


def _repeated_base(tmp_path: Path) -> Path:
    """March = 25x h1 + 2 dry; February repeats h1; aperture inflows."""
    base = _base(tmp_path, MARCH_FDESH)

    def fn(data: dict[str, Any]) -> None:
        sim = data["simulation"]
        sim["aperture_array"] = [
            {"uid": h, "source_scenario": h, "probability_factor": 0.5}
            for h in (1, 2, 3, 4)
        ] + [
            {"uid": u, "source_scenario": 1, "probability_factor": 0.5}
            for u in range(11, 35)
        ]
        sim["phase_array"][1]["apertures"] = FEB_LIST
        sim["phase_array"][2]["apertures"] = SNOW_LIST
        data["options"]["sddp_options"]["aperture_directory"] = "apertures"
        blocks = [
            (int(st["uid"]), st["first_block"] + k + 1)
            for st in sim["stage_array"]
            for k in range(st["count_block"])
        ]
        rows: dict[str, list[Any]] = {"stage": [], "block": [], "uid": [], "value": []}
        for h, v in AP_INFLOW.items():
            for s, b in blocks:
                rows["stage"].append(s)
                rows["block"].append(b)
                rows["uid"].append(h)
                rows["value"].append(v)
        path = base / "apertures" / "Flow" / "inflow.parquet"
        path.parent.mkdir(parents=True)
        pq.write_table(pa.table(rows), path)

    _edit(base, fn)
    return base


def _build(
    tmp_path: Path, base: Path, mode: str = "rebuild"
) -> tuple[dict[str, Any], dict[str, Any]]:
    out = tmp_path / f"out_{mode}"
    rep = build_case(base, out, DAY, None, BuildOptions(snowmelt_apertures=mode))
    case = json.loads((out / "daily_20260105.json").read_text())
    return case, rep


def _probabilities(case: dict[str, Any], name: str) -> list[tuple[int, float]]:
    """(hydrology, normalised weight) of the phase *name*, list order.

    The weight is ``Phase.aperture_probabilities`` when written, else
    the aperture's ``probability_factor`` (gtopt's default).
    """
    sim = case["simulation"]
    by_uid = {a["uid"]: a for a in sim["aperture_array"]}
    ph = next(p for p in sim["phase_array"] if p["name"] == name)
    weights = ph.get(
        "aperture_probabilities",
        [by_uid[u]["probability_factor"] for u in ph["apertures"]],
    )
    pairs = [
        (by_uid[u]["source_scenario"], w) for u, w in zip(ph["apertures"], weights)
    ]
    total = sum(w for _, w in pairs)
    return [(h, w / total) for h, w in pairs]


def _phase(case: dict[str, Any], name: str) -> dict[str, Any]:
    return next(p for p in case["simulation"]["phase_array"] if p["name"] == name)


# --- snowmelt flag --------------------------------------------------------


def test_default_rebuild_writes_no_hydro_dependent(tmp_path: Path) -> None:
    """Default: snowmelt phases known, stagewise-independent apertures."""
    base = _base(tmp_path, [True] * 4)
    orig = json.loads(_case_json(base).read_text())["simulation"]["phase_array"]
    case, rep = _build(tmp_path, base)
    phases = case["simulation"]["phase_array"]
    assert all("hydro_dependent" not in p for p in phases)
    snow = rep["snowmelt"]
    assert snow["apertures"] == "rebuild"
    assert snow["snowmelt_phases"] == [p["uid"] for p in phases[1:]]
    assert snow["phases_hydro_dependent"] == []
    assert snow["merged_phases"] == []
    # lists without repeats are the base lists, untouched
    assert all(p["apertures"] == orig[0]["apertures"] for p in phases[1:])
    assert any("stagewise-independent" in n for n in rep["notes"])


def test_keep_flags_phase_closed_by_fdesh_stage(tmp_path: Path) -> None:
    """keep (legacy profile): only the March phase is flagged."""
    case, rep = _build(tmp_path, _base(tmp_path, MARCH_FDESH), "keep")
    phases = case["simulation"]["phase_array"]
    assert [p["name"] for p in phases if p.get("hydro_dependent")] == ["month_20260301"]
    assert rep["snowmelt"]["phases_hydro_dependent"] == [phases[-2]["uid"]]
    assert rep["snowmelt"]["source"].endswith("plpeta.dat")
    assert any("--legacy-profile" in n for n in rep["notes"])


@pytest.mark.parametrize("mode", ["rebuild", "keep"])
def test_pcp_week_fixed_in_both_modes(tmp_path: Path, mode: str) -> None:
    """Phase 0 has no apertures and is never flagged."""
    case, rep = _build(tmp_path, _repeated_base(tmp_path), mode)
    ph0 = case["simulation"]["phase_array"][0]
    assert ph0["apertures"] == []
    assert "hydro_dependent" not in ph0
    assert all(r["phase"] != ph0["uid"] for r in rep["snowmelt"]["merged_phases"])


def test_no_plp_source_warns(tmp_path: Path) -> None:
    """Without FDesh data nothing is flagged and a warning says so."""
    case, rep = _build(tmp_path, _base(tmp_path, None), "keep")
    assert all("hydro_dependent" not in p for p in case["simulation"]["phase_array"])
    assert rep["snowmelt"]["source"].startswith("none")
    assert any(n.startswith("WARNING: snowmelt") for n in rep["notes"])


def test_base_phase_field_wins(tmp_path: Path) -> None:
    """A base that carries Phase.hydro_dependent is the first source."""
    base = _base(tmp_path, [False] * 4)

    def fn(data: dict[str, Any]) -> None:
        for ph in data["simulation"]["phase_array"]:
            last = ph["first_stage"] + ph.get("count_stage", 1) - 1
            if data["simulation"]["stage_array"][last]["uid"] == 4:
                ph["hydro_dependent"] = True

    _edit(base, fn)
    case, rep = _build(tmp_path, base, "keep")
    names = [
        p["name"] for p in case["simulation"]["phase_array"] if p.get("hydro_dependent")
    ]
    assert names == ["month_20260401"]
    assert rep["snowmelt"]["source"] == "base Phase.hydro_dependent"


def test_base_stage_field_is_a_source(tmp_path: Path) -> None:
    """plp2gtopt --legacy-profile cen: Stage.dependent_hydrology."""
    base = _base(tmp_path, None)

    def fn(data: dict[str, Any]) -> None:
        data["simulation"]["stage_array"][1]["dependent_hydrology"] = True
        data["options"]["sddp_options"]["dependent_hydrology_mode"] = "off"

    _edit(base, fn)
    case, rep = _build(tmp_path, base, "keep")
    names = [
        p["name"] for p in case["simulation"]["phase_array"] if p.get("hydro_dependent")
    ]
    assert names == ["month_20260201"]
    assert rep["snowmelt"]["source"] == "base Stage.dependent_hydrology"
    # mode off in the base: gtopt would ignore the flag -> warning
    assert any("dependent_hydrology_mode = off" in n for n in rep["notes"])


def test_unknown_mode_is_an_error() -> None:
    """A typo is an error."""
    with pytest.raises(ValueError, match="snowmelt apertures"):
        flag_daily_phases([{"uid": 1}], [0], [True], "markov")
    with pytest.raises(ValueError, match="snowmelt apertures"):
        plan_apertures({"phase_array": []}, [], "markov", dict)


# --- merging / rebuilding --------------------------------------------------


def test_rebuild_25_plus_2_dry(tmp_path: Path) -> None:
    """25x h1 + 2 dry -> all hydrologies share 25/27, extras keep 1/27."""
    case, rep = _build(tmp_path, _repeated_base(tmp_path))
    probs = _probabilities(case, "month_20260301")
    share = 25 / 27 / 4  # uniform over h1..h4 (scenario_array weighs 1, 2 only)
    expected = {1: share, 2: share, 3: 1 / 27 + share, 4: 1 / 27 + share}
    assert dict(probs) == pytest.approx(expected)
    assert sum(p for _, p in probs) == pytest.approx(1.0)
    # wettest -> driest: h4 (100), h2 (10 + 40), h3 (30), h1 (5 + 20)
    assert [h for h, _ in probs] == [4, 2, 3, 1]
    row = next(r for r in rep["snowmelt"]["merged_phases"] if r["rebuilt"])
    assert row["before"] == "25x h1 + 2 distinct"
    assert row["weights"] == "uniform"
    assert row["before_probability"]["3"] == pytest.approx(1 / 27)
    assert "hydro_dependent" not in _phase(case, "month_20260301")


def test_keep_merges_without_rebuild(tmp_path: Path) -> None:
    """Legacy: 25x + 2 dry -> 3 apertures 25/27, 1/27, 1/27, flagged."""
    case, rep = _build(tmp_path, _repeated_base(tmp_path), "keep")
    probs = _probabilities(case, "month_20260301")
    assert dict(probs) == pytest.approx({1: 25 / 27, 3: 1 / 27, 4: 1 / 27})
    assert len(probs) == 3
    assert _phase(case, "month_20260301")["hydro_dependent"] is True
    assert not any(r["rebuilt"] for r in rep["snowmelt"]["merged_phases"])


@pytest.mark.parametrize("mode", ["rebuild", "keep"])
def test_non_snowmelt_duplicates_merged(tmp_path: Path, mode: str) -> None:
    """February (no FDesh) lists h1 twice: one aperture, 2/3 + 1/3."""
    case, rep = _build(tmp_path, _repeated_base(tmp_path), mode)
    probs = _probabilities(case, "month_20260201")
    assert dict(probs) == pytest.approx({1: 2 / 3, 2: 1 / 3})
    assert [h for h, _ in probs] == [2, 1]  # h2 50 > h1 25
    row = next(r for r in rep["snowmelt"]["merged_phases"] if not r["snowmelt"])
    assert row["rebuilt"] is False and row["weights"] == "merged"
    # one aperture per hydrology (its first aperture_array entry), the
    # weights in Phase.aperture_probabilities; aperture_array unchanged
    feb = _phase(case, "month_20260201")
    assert feb["apertures"] == [2, 1]
    assert feb["aperture_probabilities"] == pytest.approx([1 / 3, 2 / 3])
    uids = [a["uid"] for a in case["simulation"]["aperture_array"]]
    assert uids == [1, 2, 3, 4, *range(11, 35)]


def test_rebuild_uses_scenario_weights() -> None:
    """Weighted scenario_array -> the block mass follows its weights."""
    sim: dict[str, Any] = {
        "stage_array": [{"uid": 1}],
        "scenario_array": [
            {"uid": 1, "probability_factor": 3.0},
            {"uid": 2, "probability_factor": 1.0},
        ],
        "aperture_array": [
            {"uid": 1, "source_scenario": 1},
            {"uid": 2, "source_scenario": 2},
        ],
        "phase_array": [
            {"uid": 1, "first_stage": 0, "count_stage": 1, "apertures": [2, 2]}
        ],
    }
    rows = plan_apertures(sim, [1], "rebuild", lambda: {(1, 1): 9.0, (2, 1): 1.0})
    assert rows[0]["weights"] == "scenario_array"
    assert rows[0]["after_probability"] == pytest.approx({"1": 0.75, "2": 0.25})
    assert list(rows[0]["after_probability"]) == ["1", "2"]


def test_helpers() -> None:
    """Composition text (the merge / rebuild helpers: gtopt_shared)."""
    assert describe_composition({}) == "none"
    assert describe_composition({1: 1, 2: 1}) == "2 distinct"
    assert describe_composition({1: 3}) == "3x h1"
    assert describe_composition({1: 2, 2: 1}) == "2x h1 + 1 distinct"


# --- CLI ----------------------------------------------------------------------


def test_cli_legacy_profile_reaches_json(tmp_path: Path) -> None:
    """--legacy-profile cen -> keep; default -> rebuild."""
    base = _repeated_base(tmp_path)
    for extra, mode in (([], "rebuild"), (["--legacy-profile", "cen"], "keep")):
        out = tmp_path / f"cli_{mode}"
        argv = ["build", "--date", "2026-01-05", "--plp-case", str(base)]
        assert main([*argv, "-o", str(out), *extra]) == 0
        case = json.loads((out / "daily_20260105.json").read_text())
        rep = json.loads((out / "daily_build_report.json").read_text())
        assert rep["snowmelt"]["apertures"] == mode
        assert rep["snowmelt"]["legacy_profile"] == (extra[1] if extra else None)
        flagged = [
            p for p in case["simulation"]["phase_array"] if p.get("hydro_dependent")
        ]
        assert bool(flagged) is (mode == "keep")


def test_cli_has_no_snowmelt_model_flag(tmp_path: Path) -> None:
    """The old --snowmelt-model flag is gone (no shim)."""
    with pytest.raises(SystemExit):
        main(
            [
                "build",
                "--date",
                "2026-01-05",
                "--plp-case",
                str(tmp_path),
                "-o",
                str(tmp_path / "o"),
                "--snowmelt-model",
                "plp",
            ]
        )


def test_stage_inflow_skips_foreign_files_and_nulls(tmp_path: Path) -> None:
    """Files without stage/block/value are skipped; null values ignored."""
    (tmp_path / "Flow").mkdir()
    pq.write_table(pa.table({"uid": [1], "x": [2.0]}), tmp_path / "Flow" / "a.parquet")
    pq.write_table(
        pa.table(
            {
                "scenario": [1, 1],
                "stage": [1, 1],
                "block": [1, 1],
                "uid": [7, 8],
                "value": [2.0, None],
            }
        ),
        tmp_path / "Flow" / "b.parquet",
    )
    sim = {"block_array": [{"uid": 1, "duration": 3.0}]}
    assert stage_inflow(tmp_path, sim, "missing") == {(1, 1): 6.0}


@pytest.mark.parametrize("mode", ["rebuild", "keep"])
def test_base_aperture_probabilities_carried(tmp_path: Path, mode: str) -> None:
    """A plp2gtopt base already merged: its weights reach the daily case."""
    base = _base(tmp_path, MARCH_FDESH)

    def fn(data: dict[str, Any]) -> None:
        sim = data["simulation"]
        sim["aperture_array"] = [
            {"uid": h, "source_scenario": h, "probability_factor": 0.5} for h in (1, 2)
        ]
        for ph in sim["phase_array"]:
            ph["apertures"] = [2, 1]
            ph["aperture_probabilities"] = [0.25, 0.75]

    _edit(base, fn)
    case, rep = _build(tmp_path, base, mode)
    for ph in case["simulation"]["phase_array"][1:]:
        assert ph["apertures"] == [2, 1]
        assert ph["aperture_probabilities"] == [0.25, 0.75]
    assert "aperture_probabilities" not in case["simulation"]["phase_array"][0]
    # no repeats: nothing merged, nothing rebuilt
    assert rep["snowmelt"]["merged_phases"] == []


# --- deshielo warning -------------------------------------------------------


def _deshielo(rep: dict[str, Any], caplog: Any) -> tuple[str, list[str]]:
    """The one deshielo note and the deshielo WARNING log records."""
    notes = [n for n in rep["notes"] if "deshielo" in n]
    assert len(notes) == 1
    logged = [
        r.getMessage()
        for r in caplog.records
        if r.levelname == "WARNING" and r.getMessage().startswith("deshielo")
    ]
    return notes[0], logged


def test_rebuild_warns_corrected(tmp_path: Path, caplog: Any) -> None:
    """Default: one WARNING (log + note), what was found, CORRECTED."""
    with caplog.at_level("DEBUG", logger="gtopt_daily"):
        case, rep = _build(tmp_path, _repeated_base(tmp_path))
    note, logged = _deshielo(rep, caplog)
    march = _phase(case, "month_20260301")["uid"]
    assert logged == [rep["snowmelt"]["deshielo_warning"]]
    assert note == f"WARNING: snowmelt: {logged[0]}"
    assert logged[0].startswith(
        "deshielo (snowmelt with a repeated per-scene hydrology) detected: "
        "1 stage(s) in 1 phase(s) (stages 3); FDesh = T in 1 base stage(s) "
        "(3; from "
    )
    assert (
        "plpeta.dat); the base apertures repeat a hydrology in 1 snowmelt "
        f"phase(s) ({march}; phase {march}: 25x h1 + 2 distinct).  "
        "CORRECTED (default): the apertures of those stages were rebuilt "
        "stagewise-independent"
    ) in logged[0]
    assert "because the repeated per-scene hydrology is wrong" in logged[0]
    assert "KEPT" not in logged[0]
    debug = [
        r.getMessage()
        for r in caplog.records
        if r.levelname == "DEBUG" and r.getMessage().startswith("deshielo phase")
    ]
    assert debug == [
        f"deshielo phase {march} month_20260301: base apertures 25x h1 + 2 "
        "distinct, now 4 distinct: stagewise-independent"
    ]


def test_keep_warns_kept_incorrect(tmp_path: Path, caplog: Any) -> None:
    """--legacy-profile cen: KEPT as PLP does, INCORRECT, comparison only."""
    with caplog.at_level("DEBUG", logger="gtopt_daily"):
        _case, rep = _build(tmp_path, _repeated_base(tmp_path), "keep")
    note, logged = _deshielo(rep, caplog)
    assert len(logged) == 1
    assert note == f"WARNING: snowmelt: {logged[0]}"
    assert logged[0].endswith(
        "KEPT as PLP does (--legacy-profile cen): in those stages every "
        "scene repeats its own hydrology in all the backward apertures.  "
        "This is INCORRECT and only for comparison with PLP; the default "
        "conversion rebuilds stagewise-independent apertures."
    )
    assert "CORRECTED" not in logged[0]
    assert any(
        r.levelname == "DEBUG" and r.getMessage().endswith("kept (PLP, incorrect)")
        for r in caplog.records
    )


def test_no_fdesh_no_deshielo_warning(tmp_path: Path, caplog: Any) -> None:
    """plpeta.dat without FDesh: no deshielo warning in either place."""
    with caplog.at_level("WARNING", logger="gtopt_daily"):
        _case, rep = _build(tmp_path, _base(tmp_path, [False] * 4))
    assert not [n for n in rep["notes"] if "deshielo" in n]
    assert "deshielo_warning" not in rep["snowmelt"]
    assert not [r for r in caplog.records if "deshielo" in r.getMessage()]
