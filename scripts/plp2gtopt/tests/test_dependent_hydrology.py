"""Tests for PLP's dependent-hydrology (snowmelt) model in plp2gtopt.

PLP splits the inflow series in two families.  ``plpcnfce.dat``
``Hid_Indep = T`` marks a rain-fed (independent) series, ``plpeta.dat``
``FDesh = T`` a snowmelt (dependent-hydrology) stage.  In such a stage
PLP's backward apertures re-draw only the independent series; the others
keep the hydrology of the simulation being solved.

There is no plain option (see :mod:`plp2gtopt.snowmelt`): the default
``snowmelt_apertures = rebuild`` writes none of the flags and gtopt
re-draws every inflow in every stage; ``--legacy-profile cen``
(``snowmelt_apertures = keep``) writes ``Stage.dependent_hydrology``,
``Flow.independent_hydrology`` and
``sddp_options.dependent_hydrology_mode = persistent``.
"""

from __future__ import annotations

import json
import re
import shutil
import sys
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt._parsers import PLP_LEGACY_PROFILES
from plp2gtopt.aperture_writer import warn_repeated_apertures
from plp2gtopt.main import build_options, make_parser
from plp2gtopt.plp2gtopt import convert_plp_case
from plp2gtopt.snowmelt import (
    SNOWMELT_APERTURE_MODES,
    describe_repeats,
    detect_deshielo,
    report_deshielo,
)
from plp2gtopt.stage_parser import StageParser
from plp2gtopt.stage_writer import StageWriter

_CASES = Path(__file__).resolve().parents[2] / "cases"
_HYDRO = _CASES / "plp_hydro_4b"
_MIN = _CASES / "plp_min_1bus"

_ETA = """# Archivo con la duracion de las etapas
# Etapas
      3   'H'
# Ano  Mes  Etapa FDesh   NHoras    FactTasa    TipoEtapa
  001  001    001     F       12    1.000000    'Stage01'
  001  002    002     T       12    1.000000    'Stage02'
  001  003    003     t       12    1.000000    'Stage03'
"""


def _parse_eta(tmp_path: Path) -> StageParser:
    path = tmp_path / "plpeta.dat"
    path.write_text(_ETA, encoding="utf-8")
    parser = StageParser(path)
    parser.parse()
    return parser


def test_stage_parser_reads_fdesh(tmp_path: Path) -> None:
    """``FDesh`` (4th column) becomes ``dependent_hydrology``; T/t = true."""
    parser = _parse_eta(tmp_path)
    assert [s["dependent_hydrology"] for s in parser.stages] == [False, True, True]


def _stage_array(tmp_path: Path, options: dict[str, Any] | None) -> list[dict]:
    parser = _parse_eta(tmp_path)
    for i, stage in enumerate(parser.stages):
        stage["first_block"] = i
        stage["count_block"] = 1
    return StageWriter(parser, options=options).to_json_array()


def test_stage_writer_default_emits_no_flag(tmp_path: Path) -> None:
    """Default (rebuild): no stage carries ``dependent_hydrology``."""
    for options in (None, {}, {"snowmelt_apertures": "rebuild"}):
        stages = _stage_array(tmp_path, options)
        assert len(stages) == 3
        assert all("dependent_hydrology" not in s for s in stages)


def test_stage_writer_flags_fdesh_stages(tmp_path: Path) -> None:
    """keep (legacy profile): only the ``FDesh = T`` stages carry it."""
    stages = _stage_array(tmp_path, {"snowmelt_apertures": "keep"})
    assert [s.get("dependent_hydrology") for s in stages] == [None, True, True]
    assert [s["uid"] for s in stages] == [1, 2, 3]


def _hydro_case(tmp_path: Path, *, indep: tuple[str, ...], fdesh: tuple[int, ...]):
    """Copy ``plp_hydro_4b`` and set Hid_Indep / FDesh on the named items."""
    src = tmp_path / "src"
    shutil.copytree(_HYDRO, src)
    cnf = src / "plpcnfce.dat"
    lines = cnf.read_text(encoding="utf-8").split("\n")
    for i, line in enumerate(lines):
        match = re.match(r"^\s+\d+\s+'([^']+)'", line)
        if match and match.group(1) in indep:
            parts = re.split(r"(\s+)", line)
            # tokens (odd indices are separators): number, name, IPot,
            # MinTec, Inter, FCAD, Cen_MTTdHrz, Hid_Indep, ...
            words = [k for k, tok in enumerate(parts) if tok.strip()]
            parts[words[7]] = "T"
            lines[i] = "".join(parts)
    cnf.write_text("\n".join(lines), encoding="utf-8")
    eta = src / "plpeta.dat"
    out = []
    for line in eta.read_text(encoding="utf-8").split("\n"):
        tok = line.split()
        if len(tok) >= 6 and tok[2].isdigit() and int(tok[2]) in fdesh:
            line = re.sub(r"^(\s*\d+\s+\d+\s+\d+\s+)F", r"\1T", line)
        out.append(line)
    eta.write_text("\n".join(out), encoding="utf-8")
    return src


def _convert(src: Path, out: Path, **extra: Any) -> dict[str, Any]:
    out.mkdir()
    opts: dict[str, Any] = {
        "input_dir": src,
        "output_dir": out,
        "output_file": out / "case.json",
        "hydrologies": "1",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
    }
    opts.update(extra)
    convert_plp_case(opts)
    return json.loads((out / "case.json").read_text(encoding="utf-8"))


@pytest.mark.parametrize("mode", ["hydro", "flow-turbine"])
def test_conversion_writes_both_flags(tmp_path: Path, mode: str) -> None:
    """Stage and Flow flags follow FDesh / Hid_Indep in both pasada modes."""
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    planning = _convert(
        src, tmp_path / "on", pasada_mode=mode, snowmelt_apertures="keep"
    )
    stages = planning["simulation"]["stage_array"]
    assert [s["uid"] for s in stages if s.get("dependent_hydrology")] == [2]
    flows = planning["system"]["flow_array"]
    assert flows, "the case has inflows"
    flagged = sorted(f["name"] for f in flows if f.get("independent_hydrology"))
    assert flagged == ["HydroRoR"]
    assert all(f.get("independent_hydrology") in (None, True) for f in flows), (
        "the flag is only ever written as true"
    )


@pytest.mark.parametrize("mode", ["hydro", "flow-turbine"])
def test_conversion_default_writes_no_flag(tmp_path: Path, mode: str) -> None:
    """Default (rebuild): identical planning without either key."""
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    off = _convert(src, tmp_path / "off", pasada_mode=mode)
    assert all("dependent_hydrology" not in s for s in off["simulation"]["stage_array"])
    assert all("independent_hydrology" not in f for f in off["system"]["flow_array"])

    on = _convert(src, tmp_path / "on", pasada_mode=mode, snowmelt_apertures="keep")
    for stage in on["simulation"]["stage_array"]:
        stage.pop("dependent_hydrology", None)
    for flow in on["system"]["flow_array"]:
        flow.pop("independent_hydrology", None)
    assert on["simulation"] == off["simulation"]
    assert on["system"] == off["system"]


def test_conversion_without_marked_items_writes_no_flag(tmp_path: Path) -> None:
    """keep, but no FDesh stage and no Hid_Indep central: no keys."""
    src = _hydro_case(tmp_path, indep=(), fdesh=())
    planning = _convert(src, tmp_path / "on", snowmelt_apertures="keep")
    assert all(
        "dependent_hydrology" not in s for s in planning["simulation"]["stage_array"]
    )
    assert all(
        "independent_hydrology" not in f for f in planning["system"]["flow_array"]
    )


def _options(argv: list[str], monkeypatch: pytest.MonkeyPatch) -> dict[str, Any]:
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    return build_options(make_parser().parse_args(argv))


def test_cli_default_is_rebuild(monkeypatch: pytest.MonkeyPatch) -> None:
    """Clean default: stagewise-independent snowmelt apertures."""
    opts = _options([str(_MIN)], monkeypatch)
    assert opts["snowmelt_apertures"] == "rebuild"
    assert not any("snowmelt" in t for t in opts["legacy_toggles"])


def test_legacy_profile_cen_keeps_plp_snowmelt(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """``--legacy-profile cen`` reproduces PLP's snowmelt apertures."""
    opts = _options([str(_MIN), "--legacy-profile", "cen"], monkeypatch)
    assert opts["snowmelt_apertures"] == "keep"
    assert "snowmelt_apertures=keep" in opts["legacy_toggles"]


def test_plp_legacy_alias_keeps_plp_snowmelt(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """``--plp-legacy`` is ``--legacy-profile cen``."""
    opts = _options([str(_MIN), "--plp-legacy"], monkeypatch)
    assert opts["snowmelt_apertures"] == "keep"


@pytest.mark.parametrize(
    "argv",
    [
        ["--dependent-hydrology", "persistent"],
        ["--dependent-hydrology", "off"],
        ["--snowmelt-model", "plp"],
        ["--snowmelt-model", "independent"],
        ["--snowmelt-apertures", "keep"],
    ],
)
def test_removed_options_are_rejected(
    argv: list[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    """No plain option selects the snowmelt model (removed, no shim)."""
    monkeypatch.setattr(sys, "argv", ["plp2gtopt"])
    with pytest.raises(SystemExit):
        make_parser().parse_args([str(_MIN), *argv])


def test_modes_table() -> None:
    """The snowmelt treatments, default first."""
    assert SNOWMELT_APERTURE_MODES == ("rebuild", "keep")


def test_conversion_keep_writes_the_sddp_mode(tmp_path: Path) -> None:
    """keep: ``sddp_options.dependent_hydrology_mode = persistent`` (PLP)."""
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    planning = _convert(src, tmp_path / "on", method="sddp", snowmelt_apertures="keep")
    sddp = planning["options"]["sddp_options"]
    assert sddp["dependent_hydrology_mode"] == "persistent"


def test_conversion_default_writes_no_sddp_mode(tmp_path: Path) -> None:
    """Default (rebuild): the SDDP option is not written either."""
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    planning = _convert(src, tmp_path / "off", method="sddp")
    sddp = planning["options"].get("sddp_options", {})
    assert "dependent_hydrology_mode" not in sddp


def test_conversion_rejects_an_unknown_mode(tmp_path: Path) -> None:
    """A writer-direct typo is an error, not a silent default."""
    src = _hydro_case(tmp_path, indep=(), fdesh=())
    with pytest.raises(RuntimeError, match="snowmelt apertures 'persistent'"):
        _convert(src, tmp_path / "bad", snowmelt_apertures="persistent")


# ---------------------------------------------------------------------------
# ``--legacy-profile cen`` implies ``--expand-water-rights``
# ---------------------------------------------------------------------------


def test_water_rights_off_by_default(monkeypatch: pytest.MonkeyPatch) -> None:
    """The clean default does not expand the irrigation agreements."""
    assert _options([str(_MIN)], monkeypatch)["expand_water_rights"] is False


def test_legacy_profile_cen_expands_water_rights(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """PLP runs the Laja / Maule agreements: the profile turns them on."""
    opts = _options([str(_MIN), "--legacy-profile", "cen"], monkeypatch)
    assert opts["expand_water_rights"] is True
    assert "expand_water_rights=True" in opts["legacy_toggles"]


def test_explicit_no_water_rights_wins_over_the_profile(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """``--no-expand-water-rights`` keeps the agreements off."""
    opts = _options(
        [str(_MIN), "--legacy-profile", "cen", "--no-expand-water-rights"],
        monkeypatch,
    )
    assert opts["expand_water_rights"] is False
    assert "expand_water_rights=True" not in opts["legacy_toggles"]


def test_profile_table_lists_water_rights() -> None:
    """The ``cen`` profile documents the toggle (shown by --help / logs)."""
    names = [t.dest for t in PLP_LEGACY_PROFILES["cen"]]
    assert "expand_water_rights" in names
    assert "snowmelt_apertures" in names
    assert "dependent_hydrology" not in names


# ---------------------------------------------------------------------------
# Repeated hydrologies in the aperture lists (a modelling problem: warn)
# ---------------------------------------------------------------------------


class _Items:  # pylint: disable=too-few-public-methods
    """Stand-in for IdApeParser / IdAp2Parser: only ``items`` is read."""

    def __init__(self, items: list[dict[str, Any]]) -> None:
        self.items = items


def _entry(stage: int, indices: list[int], simulation: int = 0) -> dict[str, Any]:
    return {"simulation": simulation, "stage": stage, "indices": indices}


def test_hand_added_repeats_in_plpidap2_are_reported_as_kept(caplog) -> None:
    """A hydrology repeated by hand in plpidap2.dat: informational, merged."""
    idap2 = _Items([_entry(1, [51, 52, 53]), _entry(2, [51, 67, 67, 67, 52])])
    with caplog.at_level("INFO"):
        messages = warn_repeated_apertures(idap2)
    assert messages == [
        "plpidap2.dat stage 2: aperture list repeats hydrology 67 3 times "
        "(weight 3/5): merged into one aperture with that probability."
    ]
    assert all(r.levelname == "INFO" for r in caplog.records)
    # A deshielo stage has its own warning: skipped here.
    assert not warn_repeated_apertures(idap2, skip_stages={2})
    assert not warn_repeated_apertures(None)


def _repeat_dry_in_idap2(src: Path) -> None:
    """Stage 2 of plpidap2.dat lists hydrology 3 twice (hand-added)."""
    path = src / "plpidap2.dat"
    lines = path.read_text(encoding="utf-8").split("\n")
    for i, line in enumerate(lines):
        if line.split()[:3] == ["002", "002", "3"]:
            lines[i] = "  002    002      4    1   2   3   3"
    path.write_text("\n".join(lines), encoding="utf-8")


def _phase_weights(planning: dict[str, Any], uid: int) -> dict[int, float]:
    """Aperture uid -> normalised weight of phase *uid* (gtopt's rule)."""
    sim = planning["simulation"]
    phase = next(p for p in sim["phase_array"] if p["uid"] == uid)
    pf = {a["uid"]: a.get("probability_factor", 1.0) for a in sim["aperture_array"]}
    uids = phase.get("apertures") or list(pf)
    weights = phase.get("aperture_probabilities") or [pf[u] for u in uids]
    total = sum(weights)
    out: dict[int, float] = {}
    for u, w in zip(uids, weights):
        out[u] = out.get(u, 0.0) + w / total
    return out


@pytest.mark.parametrize("keep", [False, True])
def test_hand_added_repeat_in_a_plain_stage_is_merged(
    tmp_path: Path, keep: bool
) -> None:
    """Both modes: a repeat outside FDesh is one aperture, weight 2/4.

    The repeat is the operator's weight for that hydrology: merged into
    one aperture with the summed probability, never dropped.
    """
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(3,))
    _repeat_dry_in_idap2(src)
    extra: dict[str, Any] = {"method": "sddp"}
    if keep:
        extra["snowmelt_apertures"] = "keep"
    planning = _convert(src, tmp_path / "out", **extra)
    phases = {p["uid"]: p for p in planning["simulation"]["phase_array"]}
    assert sorted(phases[2]["apertures"]) == [1, 2, 3]
    assert _phase_weights(planning, 2) == pytest.approx({1: 0.25, 2: 0.25, 3: 0.5})
    assert _phase_weights(planning, 1) == pytest.approx(dict.fromkeys((1, 2, 3), 1 / 3))
    assert "aperture_probabilities" not in phases[1]
    # The aperture definitions are untouched (uniform factors, no copies).
    probs = {
        a["uid"]: a.get("probability_factor", 1.0)
        for a in planning["simulation"]["aperture_array"]
    }
    assert sorted(probs) == [1, 2, 3]
    assert len(set(probs.values())) == 1


def test_default_rebuilds_the_repeated_block_of_a_snowmelt_stage(
    tmp_path: Path,
) -> None:
    """rebuild: FDesh stage 2 lists h3 twice -> its 2/4 go to all three.

    h1, h2 keep 1/4 each and get 1/6 of the block; h3 is the block's
    1/6 only (uniform: the scenario_array does not weigh h2, h3).  No
    flag is written.
    """
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    _repeat_dry_in_idap2(src)
    planning = _convert(src, tmp_path / "out", method="sddp")
    assert _phase_weights(planning, 2) == pytest.approx(
        {1: 0.25 + 1 / 6, 2: 0.25 + 1 / 6, 3: 1 / 6}
    )
    phase2 = next(p for p in planning["simulation"]["phase_array"] if p["uid"] == 2)
    assert len(phase2["apertures"]) == len(phase2["aperture_probabilities"]) == 3
    assert "hydro_dependent" not in phase2
    assert all(
        "dependent_hydrology" not in s for s in planning["simulation"]["stage_array"]
    )


def test_keep_merges_the_snowmelt_repeat_without_rebuild(tmp_path: Path) -> None:
    """keep (legacy): FDesh stage 2 merged (h3 = 2/4), flagged, not rebuilt."""
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    _repeat_dry_in_idap2(src)
    planning = _convert(src, tmp_path / "out", method="sddp", snowmelt_apertures="keep")
    assert _phase_weights(planning, 2) == pytest.approx({1: 0.25, 2: 0.25, 3: 0.5})
    stages = planning["simulation"]["stage_array"]
    assert [s["uid"] for s in stages if s.get("dependent_hydrology")] == [2]
    assert all(
        "hydro_dependent" not in p for p in planning["simulation"]["phase_array"]
    )


# ---------------------------------------------------------------------------
# Deshielo: detected, one warning per run (CORRECTED / KEPT)
# ---------------------------------------------------------------------------

_PHASES = [{"uid": st, "first_stage": st - 1, "count_stage": 1} for st in range(1, 41)]


def _desh_sources() -> tuple[list[dict[str, Any]], _Items, _Items]:
    """FDesh 20-22; plpidape own hydrology 20-22, 35; plpidap2 repeat 20."""
    stage_items = [
        {"number": st, "dependent_hydrology": st in (20, 21, 22)} for st in range(1, 41)
    ]
    idape = _Items(
        [
            _entry(st, [sim + 51] * 3, simulation=sim)
            for st in (20, 21, 22, 35)
            for sim in range(2)
        ]
        + [_entry(5, [51, 52, 53], simulation=sim) for sim in range(2)]
    )
    idap2 = _Items(
        [_entry(20, [51, 51, 51, 52, 53]), _entry(5, [51, 51, 52])]
        + [_entry(st, [51, 52, 53]) for st in (21, 22, 35)]
    )
    return stage_items, idape, idap2


def test_detect_deshielo_from_fdesh_and_plpidape() -> None:
    """FDesh stages and plpidape own-hydrology stages; plpidap2 evidence."""
    det = detect_deshielo(*_desh_sources(), _PHASES)
    assert det
    assert det.fdesh == {20, 21, 22}
    assert det.own_hydrology == {st: (2, 2, 3) for st in (20, 21, 22, 35)}
    # stage 5 repeats h51 in plpidap2 but is no deshielo stage: a weight.
    assert det.idap2_repeats == {20: "3x h51 + 2 distinct"}
    assert det.stages == [20, 21, 22, 35]
    assert det.phases() == [20, 21, 22, 35]
    assert describe_repeats([1, 2, 3]) == ""
    assert describe_repeats([4, 4]) == "2x h4"


def test_no_deshielo_is_silent(caplog) -> None:
    """Distinct lists, no FDesh: nothing detected, nothing logged."""
    idap2 = _Items([_entry(1, [51, 52, 53])])
    idape = _Items([_entry(1, [51, 52, 53])])
    det = detect_deshielo([{"number": 1}], idape, idap2, _PHASES)
    assert not det
    with caplog.at_level("DEBUG"):
        assert report_deshielo(det, "rebuild") is None
    assert not caplog.records


def test_rebuild_warning_says_corrected(caplog) -> None:
    """Default: one WARNING, what was found, CORRECTED and why."""
    det = detect_deshielo(*_desh_sources(), _PHASES)
    with caplog.at_level("DEBUG"):
        text = report_deshielo(det, "rebuild")
    warnings = [r for r in caplog.records if r.levelname == "WARNING"]
    assert len(warnings) == 1
    assert warnings[0].getMessage() == text
    assert text == (
        "deshielo (snowmelt with a repeated per-scene hydrology) detected: "
        "4 stage(s) in 4 phase(s) (stages 20-22, 35); "
        "plpeta.dat FDesh = T in 3 stage(s) (20-22); "
        "plpidape.dat: a simulation lists its own hydrology for all the "
        "apertures in 4 stage(s) (20-22, 35; stage 20: 2 of 2 simulations, "
        "3x the same hydrology); "
        "plpidap2.dat repeats a hydrology in 1 of them (20; stage 20: "
        "3x h51 + 2 distinct).  "
        "CORRECTED (default): the apertures of those stages were rebuilt "
        "stagewise-independent (every aperture re-draws every inflow from "
        "the full set of hydrologies), because the repeated per-scene "
        "hydrology is wrong.  PLP's treatment only under --legacy-profile "
        "cen, for comparison."
    )
    debug = [r.getMessage() for r in caplog.records if r.levelname == "DEBUG"]
    assert len(debug) == 4
    assert debug[0] == (
        "deshielo stage 20 (phase 20): FDesh=T, plpidape own hydrology "
        "2/2 sims x3, plpidap2 3x h51 + 2 distinct: stagewise-independent"
    )
    assert "FDesh=F" in debug[3] and "plpidap2 distinct" in debug[3]


def test_keep_warning_says_kept_and_incorrect(caplog) -> None:
    """--legacy-profile cen: KEPT as PLP does, INCORRECT, comparison only."""
    det = detect_deshielo(*_desh_sources(), _PHASES)
    with caplog.at_level("DEBUG"):
        text = report_deshielo(det, "keep", independent_flows=2) or ""
    assert [r.getMessage() for r in caplog.records if r.levelname == "WARNING"] == [
        text
    ]
    assert text.startswith("deshielo (snowmelt with a repeated per-scene hydrology)")
    assert "the backward apertures re-draw only the 2 Hid_Indep inflow(s)" in text
    assert text.endswith(
        "KEPT as PLP does (--legacy-profile cen): in those stages every scene "
        "repeats its own hydrology in all the backward apertures.  This is "
        "INCORRECT and only for comparison with PLP; the default conversion "
        "rebuilds stagewise-independent apertures."
    )
    assert "CORRECTED" not in text
    debug = [r.getMessage() for r in caplog.records if r.levelname == "DEBUG"]
    assert all(d.endswith("kept (PLP, incorrect)") for d in debug)


def _warnings(caplog) -> list[str]:
    return [
        r.getMessage()
        for r in caplog.records
        if r.levelname == "WARNING" and r.getMessage().startswith("deshielo")
    ]


@pytest.mark.parametrize("keep", [False, True])
def test_conversion_warns_once_per_run(tmp_path: Path, caplog, keep: bool) -> None:
    """plp2gtopt run with FDesh stage 2: exactly one deshielo warning."""
    src = _hydro_case(tmp_path, indep=("HydroRoR",), fdesh=(2,))
    extra: dict[str, Any] = {"method": "sddp"}
    if keep:
        extra["snowmelt_apertures"] = "keep"
    with caplog.at_level("DEBUG"):
        _convert(src, tmp_path / "out", **extra)
    warnings = _warnings(caplog)
    assert len(warnings) == 1
    text = warnings[0]
    assert "1 stage(s) in 1 phase(s) (stages 2)" in text
    assert "plpeta.dat FDesh = T in 1 stage(s) (2)" in text
    if keep:
        assert "KEPT as PLP does" in text and "INCORRECT" in text
        assert "re-draw only the 1 Hid_Indep inflow(s)" in text
    else:
        assert "CORRECTED (default)" in text
    assert any(
        r.levelname == "DEBUG" and r.getMessage().startswith("deshielo stage 2 ")
        for r in caplog.records
    )


def test_conversion_without_deshielo_does_not_warn(tmp_path: Path, caplog) -> None:
    """No FDesh, distinct plpidape lists: no deshielo warning."""
    src = _hydro_case(tmp_path, indep=(), fdesh=())
    with caplog.at_level("DEBUG"):
        _convert(src, tmp_path / "out", method="sddp")
    assert not _warnings(caplog)


def _own_hydrology_in_idape(src: Path, stage: int) -> None:
    """plpidape.dat: every simulation lists its own hydrology at *stage*."""
    path = src / "plpidape.dat"
    lines = path.read_text(encoding="utf-8").split("\n")
    sim = 0
    for i, line in enumerate(lines):
        if line.startswith("# Simulacion"):
            sim += 1
            continue
        tok = line.split()
        if len(tok) >= 3 and tok[1] == f"{stage:03d}":
            lines[i] = f"  {tok[0]}    {tok[1]}      3    {sim}   {sim}   {sim}"
    path.write_text("\n".join(lines), encoding="utf-8")


def test_plpidape_own_hydrology_without_fdesh_is_rebuilt(
    tmp_path: Path, caplog
) -> None:
    """No FDesh, but plpidape repeats each simulation's own hydrology.

    The stage is a deshielo stage: warned (CORRECTED) and its repeated
    plpidap2 block rebuilt to the full set, like an FDesh stage.
    """
    src = _hydro_case(tmp_path, indep=(), fdesh=())
    _own_hydrology_in_idape(src, 2)
    _repeat_dry_in_idap2(src)
    with caplog.at_level("WARNING"):
        planning = _convert(src, tmp_path / "out", method="sddp")
    warnings = _warnings(caplog)
    assert len(warnings) == 1
    assert "(stages 2)" in warnings[0]
    assert "FDesh" not in warnings[0]
    assert "stage 2: 3 of 3 simulations, 3x the same hydrology" in warnings[0]
    assert "plpidap2.dat repeats a hydrology in 1 of them" in warnings[0]
    assert "CORRECTED (default)" in warnings[0]
    assert _phase_weights(planning, 2) == pytest.approx(
        {1: 0.25 + 1 / 6, 2: 0.25 + 1 / 6, 3: 1 / 6}
    )
