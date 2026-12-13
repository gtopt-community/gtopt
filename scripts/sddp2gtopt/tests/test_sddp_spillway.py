"""Reservoir spillways ``vt_<plant>`` (``--spillway``, ``--spill-destination``).

PSR's spill ``s`` is part of the total outflow (SDDP Methodology Manual,
eq. 4.5: the min/max total outflow bounds ``u + s``), so with ``mntome`` /
``mxtome`` the converter routes it through the capped outlet.  The
spillway is a separate, uncapped overflow from the reservoir junction:
the caps then bind only the controlled release, and by default the
overflow leaves the system (``sink``) so it can never be reused
downstream.

Spilled water is free by default (``--spill-cost none``); ``psr`` prices
every spill path at the ``sddp.dat`` spill penalty.

Fixture ``sddp_block_case``: ``Embalse`` (reservoir 10-110 hm3, Qmax 50)
turbines and spills (``VAA``) into ``Pasada``.
"""

from __future__ import annotations

import csv
import json
import logging
import shutil
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from sddp2gtopt import main as main_mod
from sddp2gtopt import sddp_case_writer
from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import (
    build_sddp_planning,
    load_spillway_capacities,
    write_sddp_case,
)

CASE = Path(__file__).parent / "data" / "sddp_block_case"
_MONTHS = "".join(f" {'.' * (7 - len(str(m)))}{m}" for m in range(1, 13))
_CAP_HEAD = "**** Planta: 9101 Embalse      Penal:  {}"


def _table(head: str, value: float, year: int = 2030) -> str:
    row = f"{year}" + "".join(f"{value:8.2f}" for _ in range(12))
    return f"{head}\nA~NO{_MONTHS}\n{row}\n"


def _case(tmp_path: Path, **files: str) -> Path:
    d = tmp_path / "case"
    shutil.copytree(CASE, d)
    for stem, text in files.items():
        (d / f"{stem}tt.dat").write_text(text, encoding="latin-1")
    return d


def _capped(tmp_path: Path, cap: float = 30.0, penal: str = "100.") -> Path:
    return _case(tmp_path, mxtome=_table(_CAP_HEAD.format(penal), cap))


def _system(d: Path, **kw: object) -> dict:
    planning, _sink = build_sddp_planning(
        load_sddp_block_case(d),
        name="t",
        **kw,  # type: ignore[arg-type]
    )
    return planning["system"]


def _ww(system: dict) -> dict[str, dict]:
    return {x["name"]: x for x in system.get("waterway_array", [])}


def _junctions(system: dict) -> dict[str, dict]:
    return {x["name"]: x for x in system["junction_array"]}


def test_reservoir_spill_goes_to_the_sink(tmp_path: Path) -> None:
    """Owner rule: reservoir spill never enters the basin."""
    system = _system(_case(tmp_path))
    ww = _ww(system)
    assert "s_Embalse" not in ww  # PSR VAA (Pasada) dropped
    vt = ww["vt_Embalse"]  # the capped spillway, not a junction drain
    assert (vt["junction_a"], "junction_b" in vt) == ("j_Embalse", False)
    assert vt["fmax"] == pytest.approx(6000.0)  # no published value: default
    assert not _junctions(system)["j_Embalse"].get("drain")
    # the turbine still releases to the TAA plant
    tb = {t["name"]: t for t in system["turbine_array"]}
    assert tb["tb_Embalse"]["junction_b"] == "j_Pasada"


def test_spillway_bypasses_the_total_outflow_cap(tmp_path: Path) -> None:
    system = _system(_capped(tmp_path))
    ww = _ww(system)
    assert "s_Embalse" not in ww
    assert ww["out_Embalse"]["junction_a"] == "j_Embalse"
    assert _junctions(system)["jo_Embalse"]["drain"] is True  # behind the cap
    vt = ww["vt_Embalse"]
    assert vt["junction_a"] == "j_Embalse"  # before the outlet
    assert "junction_b" not in vt  # outflow: leaves the system


def test_pond_keeps_the_river(tmp_path: Path) -> None:
    """Below --spill-pond-below the plant is an intake: spill = the river."""
    for d in (_case(tmp_path / "a"), _capped(tmp_path / "b")):
        system = _system(d, pond_hm3=200.0)  # Embalse 10-110 hm3: a pond
        ww = _ww(system)
        assert ww["s_Embalse"]["junction_b"] == "j_Pasada"
        assert "vt_Embalse" not in ww
        assert not _junctions(system)["j_Embalse"].get("drain")
    # run-of-river plants without storage keep PSR routing too
    assert "vt_Pasada" not in _ww(_system(_case(tmp_path / "c")))


def test_spill_is_free_by_default(tmp_path: Path) -> None:
    """Owner rule: spilled water carries no price (spillway, s_, drains)."""
    case = load_sddp_block_case(_capped(tmp_path))
    assert case.control.spill_penalty > 0  # the fixture has a PSR ``vert``
    system = build_sddp_planning(case, name="t")[0]["system"]
    assert "fcost" not in _ww(system)["vt_Embalse"]
    assert not any("drain_cost" in j for j in system["junction_array"])
    pond = build_sddp_planning(case, name="t", pond_hm3=200.0)[0]["system"]
    assert "fcost" not in _ww(pond)["s_Embalse"]


def test_spill_cost_psr_prices_every_spill_path(tmp_path: Path) -> None:
    case = load_sddp_block_case(_capped(tmp_path))
    case.control.spill_penalty = 2.0  # k$/hm3 -> 7.2 $/(m3/s.h)
    system = build_sddp_planning(case, name="t", spill_cost="psr")[0]["system"]
    assert _ww(system)["vt_Embalse"]["fcost"] == pytest.approx(7.2)
    drains = [j for j in system["junction_array"] if j.get("drain")]
    assert drains and all(j["drain_cost"] == pytest.approx(7.2) for j in drains)
    pond = build_sddp_planning(case, name="t", spill_cost="psr", pond_hm3=200.0)[0][
        "system"
    ]
    assert _ww(pond)["s_Embalse"]["fcost"] == pytest.approx(7.2)
    case.control.spill_penalty = 0.0
    system = build_sddp_planning(case, name="t", spill_cost="psr")[0]["system"]
    assert "fcost" not in _ww(system)["vt_Embalse"]


def test_unknown_spill_cost_rejected(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="spill_cost"):
        _system(_case(tmp_path), spill_cost="high")


def test_downstream_destination(tmp_path: Path) -> None:
    # no outlet: PSR routing, the spill leaves the reservoir uncapped
    ww = _ww(_system(_case(tmp_path / "a"), spill_destination="downstream"))
    assert "vt_Embalse" not in ww
    assert ww["s_Embalse"]["junction_b"] == "j_Pasada"
    # with an outlet: the spillway bypasses it and reaches the VAA plant
    ww = _ww(_system(_capped(tmp_path / "b"), spill_destination="downstream"))
    assert (ww["vt_Embalse"]["junction_a"], ww["vt_Embalse"]["junction_b"]) == (
        "j_Embalse",
        "j_Pasada",
    )
    assert ww["s_Embalse"]["junction_a"] == "jo_Embalse"


def test_downstream_without_vaa_falls_back_to_sink(tmp_path: Path) -> None:
    d = _capped(tmp_path)
    chidro = (d / "chidrott.dat").read_text(encoding="latin-1").splitlines()
    chidro[1] = chidro[1].replace(" 9102 9102 ", "      9102 ")  # VAA blank
    (d / "chidrott.dat").write_text("\n".join(chidro) + "\n", encoding="latin-1")
    case = load_sddp_block_case(d)
    assert next(h for h in case.hydros if h.name == "Embalse").spill_to is None
    vt = _ww(_system(d, spill_destination="downstream"))["vt_Embalse"]
    assert "junction_b" not in vt


def test_no_spillway_restores_the_old_network(tmp_path: Path) -> None:
    for d in (_case(tmp_path / "a"), _capped(tmp_path / "b")):
        ww = _ww(_system(d, spillway=False))
        assert not any(n.startswith("vt_") for n in ww)
        assert ww["s_Embalse"]["junction_b"] == "j_Pasada"  # PSR VAA


def test_unknown_destination_rejected(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="spill_destination"):
        _system(_case(tmp_path), spill_destination="sea")


def test_write_sddp_case_passes_the_options(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case(tmp_path))
    out = write_sddp_case(
        case, tmp_path / "o", tmp_path / "o" / "o.json", name="o", spillway=False
    )
    assert "vt_Embalse" not in out.read_text(encoding="utf-8")


def test_cli_flags(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    seen: list[dict[str, object]] = []
    monkeypatch.setattr(main_mod, "convert_sddp_case", lambda o: seen.append(o) or 0)
    main_mod.main(["-i", str(tmp_path)])
    main_mod.main(
        [
            "-i",
            str(tmp_path),
            "--no-spillway",
            "--spill-destination",
            "downstream",
            "--spill-cost",
            "psr",
        ]
    )
    keys = ("spillway", "spill_destination", "spill_cost")
    assert tuple(seen[0][k] for k in keys) == (True, "sink", "none")
    assert tuple(seen[1][k] for k in keys) == (False, "downstream", "psr")


def test_convert_end_to_end_flags(tmp_path: Path) -> None:
    d = _capped(tmp_path)
    out = tmp_path / "out"
    main_mod.main([str(d), "-o", str(out), "--spill-destination", "downstream"])
    vt = _ww(json.loads((out / "out.json").read_text(encoding="utf-8"))["system"])[
        "vt_Embalse"
    ]
    assert vt["junction_b"] == "j_Pasada"
    out2 = tmp_path / "out2"
    main_mod.main([str(d), "-o", str(out2), "--no-spillway"])
    assert "vt_Embalse" not in (out2 / "out2.json").read_text(encoding="utf-8")
    out3 = tmp_path / "out3"
    main_mod.main([str(d), "-o", str(out3), "--spill-pond-below", "200"])
    ww = _ww(json.loads((out3 / "out3.json").read_text(encoding="utf-8"))["system"])
    assert ww["s_Embalse"]["junction_b"] == "j_Pasada"  # a pond keeps the river


# ── small end-to-end solve ──────────────────────────────────────────────────


def _solve(tmp_path: Path, gtopt_bin: str, *flags: str) -> dict[str, float]:
    """Embalse capped at 1 m3/s (dear penalty); flows summed over blocks."""
    d = _capped(tmp_path, cap=1.0, penal="10000.")
    out = tmp_path / "out"
    main_mod.main([str(d), "-o", str(out), "--method", "monolithic", *flags])
    res = subprocess.run(
        [gtopt_bin, "out.json", "--solver", "highs"],
        cwd=out,
        capture_output=True,
        text=True,
        timeout=300,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    sol = pd.read_csv(out / "results" / "solution.csv")
    assert (sol["status"] == 0).all()
    planning = json.loads((out / "out.json").read_text(encoding="utf-8"))
    uid = {w["name"]: w["uid"] for w in planning["system"]["waterway_array"]}
    flows = pd.read_parquet(out / "results" / "Waterway" / "flow_sol.parquet")
    return {
        name: float(flows[flows["uid"] == u]["value"].sum()) for name, u in uid.items()
    }


def test_e2e_spillway_takes_what_the_cap_cannot(tmp_path: Path, gtopt_bin: str) -> None:
    """With the spillway the dear cap is never violated; without it, it is."""
    on = _solve(tmp_path / "on", gtopt_bin)
    off = _solve(tmp_path / "off", gtopt_bin, "--no-spillway")
    assert off["xs_Embalse"] > 1.0  # every drop had to pass the cap
    assert on["xs_Embalse"] == pytest.approx(0.0, abs=1e-6)
    assert on["vt_Embalse"] > 1.0  # the overflow left through the spillway


def test_legacy_profile_coes(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    """``--legacy-profile coes``: PSR network and spill price; flags win."""
    seen: list[dict[str, object]] = []
    monkeypatch.setattr(main_mod, "convert_sddp_case", lambda o: seen.append(o) or 0)
    main_mod.main(["-i", str(tmp_path), "--legacy-profile", "coes"])
    main_mod.main(
        ["-i", str(tmp_path), "--legacy-profile", "coes", "--spill-cost", "none"]
    )
    keys = ("spillway", "spill_cost")
    assert tuple(seen[0][k] for k in keys) == (False, "psr")
    assert tuple(seen[1][k] for k in keys) == (False, "none")


def test_peru_like_spill_paths_are_free(tmp_path: Path) -> None:
    """Regression (gtopt-93): every spill path carried 0.36 $/(m3/s.h).

    A PSR ``vert`` of 0.1 k$/hm3 (COES MRFO) priced the s_ waterways and
    the drains; the clean default writes no spill price at all.
    """
    case = load_sddp_block_case(_capped(tmp_path))
    case.control.spill_penalty = 0.1
    system = build_sddp_planning(case, name="t")[0]["system"]
    assert not any(
        "fcost" in w
        for w in system["waterway_array"]
        if w["name"].startswith(("s_", "vt_"))
    )
    assert not any("drain_cost" in j for j in system["junction_array"])
    priced = build_sddp_planning(case, name="t", spill_cost="psr")[0]["system"]
    assert _ww(priced)["vt_Embalse"]["fcost"] == pytest.approx(0.36)


def test_pond_is_judged_by_usable_storage(tmp_path: Path) -> None:
    """Malpaso-like: a high VMax with VMin just below it is an intake pond."""
    case = load_sddp_block_case(_case(tmp_path))
    emb = next(h for h in case.hydros if h.name == "Embalse")
    emb.vmin = emb.vmax - 0.2  # 110 hm3 dam, 0.2 hm3 usable
    ww = _ww(build_sddp_planning(case, name="t")[0]["system"])
    assert ww["s_Embalse"]["junction_b"] == "j_Pasada"


def test_spillway_capacity_sources(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case(tmp_path))

    def vt(**kw: object) -> dict:
        return _ww(build_sddp_planning(case, name="t", **kw)[0]["system"])["vt_Embalse"]

    assert vt(spillway_capacities={"Embalse": 1630.0})["fmax"] == 1630.0
    assert vt(spillway_default=900.0)["fmax"] == 900.0
    assert (
        vt(spillway_capacity="default", spillway_capacities={"Embalse": 1.0})["fmax"]
        == 6000.0
    )
    assert "fmax" not in vt(spillway_capacity="none")
    with pytest.raises(ValueError, match="spillway_capacity"):
        vt(spillway_capacity="psr")


def test_published_capacities_are_cited() -> None:
    caps = load_spillway_capacities()
    assert caps["GCiego"] == pytest.approx(1630.0)
    assert caps["Poechos1"] + caps["Poechos2"] == pytest.approx(5500.0)
    for path in (Path(sddp_case_writer.__file__).parent / "data").glob("*.csv"):
        with path.open(encoding="utf-8", newline="") as f:
            assert all(
                r["source_url"].startswith("https://") for r in csv.DictReader(f)
            )


def test_flood_infeasibility_reported(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    case = load_sddp_block_case(_case(tmp_path))
    emb = next(h for h in case.hydros if h.name == "Embalse")
    emb.qmax = [0.001] * len(emb.qmax)  # turbine limit ~0: the spillway decides
    with caplog.at_level(logging.WARNING, logger="sddp2gtopt.sddp_case_writer"):
        build_sddp_planning(case, name="t", spillway_default=0.001)
    msgs = [r.getMessage() for r in caplog.records if "flood" in r.getMessage()]
    assert msgs and all("Embalse: hydrology" in m for m in msgs)
    caplog.clear()
    with caplog.at_level(logging.WARNING, logger="sddp2gtopt.sddp_case_writer"):
        build_sddp_planning(case, name="t")
    assert not any("flood" in r.getMessage() for r in caplog.records)


def test_cli_spillway_capacity(tmp_path: Path) -> None:
    d = _case(tmp_path)
    out = tmp_path / "out"
    main_mod.main([str(d), "-o", str(out), "--spillway-default-capacity", "750"])
    ww = _ww(json.loads((out / "out.json").read_text(encoding="utf-8"))["system"])
    assert ww["vt_Embalse"]["fmax"] == 750.0
    out2 = tmp_path / "out2"
    main_mod.main([str(d), "-o", str(out2), "--spillway-capacity", "none"])
    ww = _ww(json.loads((out2 / "out2.json").read_text(encoding="utf-8"))["system"])
    assert "fmax" not in ww["vt_Embalse"]
