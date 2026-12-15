"""PSR "automatic" penalties (``Penal: -1``) and the ``mxtome`` soft cap.

PSR SDDP prints a ``-1`` penalty as ``Automatico`` in ``sddp.out``: the
constraint stays, priced at 1.1 x deficit cost x the sum of the production
coefficients of the plant and of the plants downstream (SDDP Methodology
Manual, minimum operative storage).  ``mxtome`` is the maximum total
outflow, turbined + spilled, soft at its ``Penal`` [k$/hm3].

Fixture ``sddp_block_case``: ``Embalse`` (FPMed 1.0, reservoir 10-110 hm3)
turbines and spills into ``Pasada`` (FPMed 0.8); deficit cost 5000 $/MWh.
"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from sddp2gtopt import main as main_mod
from sddp2gtopt.sddp_case import (
    HM3_PER_M3S_H,
    SddpHydro,
    accumulated_production_factor,
    load_sddp_block_case,
)
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"
_MONTHS = "".join(f" {'.' * (7 - len(str(m)))}{m}" for m in range(1, 13))
# 1.1 x 5000 $/MWh x (1.0 + 0.8) MW/(m3/s)
_AUTO_FLOW = 1.1 * 5000.0 * 1.8  # $/(m3/s.h)


def _table(head: str, value: float, year: int = 2030) -> str:
    row = f"{year}" + "".join(f"{value:8.2f}" for _ in range(12))
    return f"{head}\nA~NO{_MONTHS}\n{row}\n"


def _case(tmp_path: Path, **files: str) -> Path:
    d = tmp_path / "case"
    shutil.copytree(CASE, d)
    for stem, text in files.items():
        (d / f"{stem}tt.dat").write_text(text, encoding="latin-1")
    return d


def _embalse(d: Path, **kw: bool | str) -> SddpHydro:
    case = load_sddp_block_case(d, **kw)
    return next(h for h in case.hydros if h.name == "Embalse")


def _system(d: Path, **kw: bool | str) -> dict:
    planning, _sink = build_sddp_planning(load_sddp_block_case(d, **kw), name="t")
    return planning["system"]


def _named(system: dict, arr: str) -> dict[str, dict]:
    return {x["name"]: x for x in system.get(arr, [])}


# ── A: vminme ────────────────────────────────────────────────────────────────


@pytest.mark.parametrize(
    "head",
    [
        "**** Planta: 9101 Embalse      Penal:          -1.",
        "**** Planta: 9101 Embalse",  # no penalty written: also automatic
    ],
)
def test_vmin_auto_penalty_is_priced(tmp_path: Path, head: str) -> None:
    d = _case(tmp_path, vminme=_table(head, 30.0))
    emb = _embalse(d)
    assert emb.soft_emin_cost == pytest.approx(_AUTO_FLOW / HM3_PER_M3S_H)
    res = _named(_system(d), "reservoir_array")["r_Embalse"]
    assert res["soft_emin"]
    assert res["soft_emin_cost"] == pytest.approx(_AUTO_FLOW / HM3_PER_M3S_H)


def test_vmin_auto_penalty_legacy_drops_row(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        vminme=_table("**** Planta: 9101 Embalse      Penal:          -1.", 30.0),
    )
    assert _embalse(d, legacy_auto_penalty=True).soft_emin_cost < 0
    res = _named(_system(d, legacy_auto_penalty=True), "reservoir_array")
    assert "soft_emin" not in res["r_Embalse"]


def test_vmin_explicit_penalty_unchanged(tmp_path: Path) -> None:
    # The fixture's own vminme: Penal 50 k$/hm3 → 50000 $/hm3, both modes.
    d = _case(tmp_path)
    assert _embalse(d).soft_emin_cost == pytest.approx(50000.0)
    assert _embalse(d, legacy_auto_penalty=True).soft_emin_cost == pytest.approx(
        50000.0
    )


def test_vmin_auto_penalty_needs_a_positive_floor(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        vminme=_table("**** Planta: 9101 Embalse      Penal:          -1.", 0.0),
    )
    assert _embalse(d).soft_emin_cost < 0  # nothing to price
    assert "soft_emin" not in _named(_system(d), "reservoir_array")["r_Embalse"]


# ── mntome with -1 ──────────────────────────────────────────────────────────


def test_min_outflow_auto_penalty(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        mntome=_table("**** Planta: 9101 Embalse      Penal:          -1.", 5.0),
    )
    # The priced row only exists with --irrigation-mode soft; the default
    # (hard) makes the minimum outflow a binding rule.
    soft = _embalse(d, irrigation_mode="soft")
    assert soft.min_outflow_cost == pytest.approx(_AUTO_FLOW)
    out = _named(_system(d, irrigation_mode="soft"), "waterway_array")["out_Embalse"]
    assert out["fmin_fcost"] == pytest.approx(_AUTO_FLOW)
    # legacy: max(-1, 0) = 0 → no fmin_fcost → hard floor
    assert _embalse(d, legacy_auto_penalty=True).min_outflow_cost == 0.0
    legacy = _named(_system(d, legacy_auto_penalty=True), "waterway_array")
    assert "fmin_fcost" not in legacy["out_Embalse"]


# ── B: mxtome ───────────────────────────────────────────────────────────────


def test_max_outflow_soft_cap(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        mxtome=_table("**** Planta: 9101 Embalse      Penal:         100.", 30.0),
    )
    emb = _embalse(d)
    assert emb.max_outflow_cost == pytest.approx(100.0 * 1000.0 * HM3_PER_M3S_H)
    system = _system(d)
    ww = _named(system, "waterway_array")
    out, xs = ww["out_Embalse"], ww["xs_Embalse"]
    assert (out["junction_a"], out["junction_b"]) == ("j_Embalse", "jo_Embalse")
    assert (xs["junction_a"], xs["junction_b"]) == ("j_Embalse", "jo_Embalse")
    assert out["fmax"] == "fmax"  # Parquet schedule with the 30 m3/s cap
    assert "fmin" not in out
    assert xs["fcost"] == pytest.approx(360.0)
    assert "fmax" not in xs
    # turbine and spill both leave from the outlet junction (total outflow);
    # the reservoir spill goes to the sink: the outlet junction drains
    assert _named(system, "turbine_array")["tb_Embalse"]["junction_a"] == "jo_Embalse"
    assert "s_Embalse" not in ww
    junctions = _named(system, "junction_array")
    assert not junctions["j_Embalse"].get("drain")
    assert junctions["jo_Embalse"]["drain"] is True
    # PSR routing: the spill leaves the outlet towards the VAA plant
    planning, _ = build_sddp_planning(
        load_sddp_block_case(d), name="t", spill_destination="downstream"
    )
    assert (
        _named(planning["system"], "waterway_array")["s_Embalse"]["junction_a"]
        == "jo_Embalse"
    )


def test_max_outflow_with_min_outflow_share_outlet(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        mxtome=_table("**** Planta: 9101 Embalse      Penal:           2.", 30.0),
        mntome=_table("**** Planta: 9101 Embalse      Penal:           5.", 4.0),
    )
    ww = _named(_system(d, irrigation_mode="soft"), "waterway_array")
    out = ww["out_Embalse"]
    assert out["fmin"] == "fmin"
    assert out["fmax"] == "fmax"
    assert out["fmin_fcost"] == pytest.approx(5.0 * 1000.0 * HM3_PER_M3S_H)
    assert ww["xs_Embalse"]["fcost"] == pytest.approx(2.0 * 1000.0 * HM3_PER_M3S_H)


def test_max_outflow_auto_and_off(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        mxtome=_table("**** Planta: 9101 Embalse      Penal:          -1.", 30.0),
    )
    assert _embalse(d).max_outflow_cost == pytest.approx(_AUTO_FLOW)
    case = load_sddp_block_case(d, max_outflow=False)
    assert all(h.max_outflow_cost == 0.0 for h in case.hydros)
    assert any("--no-max-outflow" in s for s in case.skipped)
    ww = _named(_system(d, max_outflow=False), "waterway_array")
    assert "xs_Embalse" not in ww
    assert "out_Embalse" not in ww


def test_max_outflow_zero_penalty_not_modelled(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        mxtome=_table("**** Planta: 9101 Embalse      Penal:           0.", 30.0),
    )
    case = load_sddp_block_case(d)
    assert any("mxtome" in s and "Embalse" in s for s in case.skipped)
    assert "xs_Embalse" not in _named(_system(d), "waterway_array")


# ── accumulated production factor ───────────────────────────────────────────


def _h(code: int, fp: float, down: int | None) -> SddpHydro:
    return SddpHydro(
        code=code,
        name=f"h{code}",
        station=0,
        downstream=down,
        spill_to=None,
        active=[True],
        pot=[0.0],
        pmax=[[0.0]],
        fp=[fp],
        qmax=[0.0],
    )


def test_accumulated_production_factor_paths() -> None:
    # 1 → 2 → (3 dropped, bypass to 4) → 4 ; 5 ↔ 6 cycle ; 7 empty fp list
    hydros = [
        _h(1, 0.0, 2),
        _h(2, 1.5, 3),
        _h(4, 2.0, None),
        _h(5, 1.0, 6),
        _h(6, 1.0, 5),
    ]
    empty = _h(7, 0.0, None)
    empty.fp = []
    hydros.append(empty)
    acc = accumulated_production_factor(hydros, {3: (0, 4)})
    assert acc[1] == pytest.approx(3.5)
    assert acc[2] == pytest.approx(3.5)
    assert acc[4] == pytest.approx(2.0)
    assert acc[5] == pytest.approx(2.0)  # cycle visited once
    assert acc[7] == 0.0
    assert accumulated_production_factor(hydros)[2] == pytest.approx(1.5)


def test_accumulated_production_factor_is_stagewise() -> None:
    # Max over stages of the in-service path sum, not the sum of each
    # plant's own maximum: 2 is commissioned in stage 2 only, and the FPMed
    # of 1 peaks in stage 1.
    up = _h(1, 0.0, 2)
    up.active, up.fp = [True, True], [3.0, 1.0]
    down = _h(2, 0.0, None)
    down.active, down.fp = [False, True], [2.0, 2.0]
    acc = accumulated_production_factor([up, down])
    assert acc[1] == pytest.approx(3.0)  # max(3 + 0, 1 + 2), not 3 + 2
    assert acc[2] == pytest.approx(2.0)
    # the plain bypass map is read like ``dropped``
    by = accumulated_production_factor([_h(1, 1.0, 9), _h(4, 2.0, None)], bypass={9: 4})
    assert by[1] == pytest.approx(3.0)


def test_auto_penalty_without_downstream_generation_uses_system_max(
    tmp_path: Path,
) -> None:
    # Pasada (no storage) is terminal; give Embalse FPMed 0 and send its
    # turbined water to the sea: Σ = 0 → largest Σ of the system (0.8).
    d = _case(
        tmp_path,
        mntome=_table("**** Planta: 9101 Embalse      Penal:          -1.", 5.0),
    )
    chidro = (d / "chidrott.dat").read_text(encoding="latin-1").splitlines()
    chidro[1] = (
        chidro[1]
        .replace(" 9102 9102 ", "           ")
        .replace("     1.0 ", "      0. ", 1)
    )
    (d / "chidrott.dat").write_text("\n".join(chidro) + "\n", encoding="latin-1")
    emb = _embalse(d, irrigation_mode="soft")
    assert emb.downstream is None
    assert emb.min_outflow_cost == pytest.approx(1.1 * 5000.0 * 0.8)


# ── CLI ─────────────────────────────────────────────────────────────────────


def test_cli_flags_reach_the_converter(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    seen: list[dict[str, object]] = []

    def fake_convert(options: dict[str, object]) -> int:
        seen.append(options)
        return 0

    monkeypatch.setattr(main_mod, "convert_sddp_case", fake_convert)
    for argv in (
        ["-i", str(tmp_path)],
        ["-i", str(tmp_path), "--legacy-auto-penalty", "--no-max-outflow"],
    ):
        main_mod.main(argv)
    assert seen[0]["legacy_auto_penalty"] is False
    assert seen[0]["max_outflow"] is True
    assert seen[1]["legacy_auto_penalty"] is True
    assert seen[1]["max_outflow"] is False


def test_convert_passes_options(tmp_path: Path) -> None:
    d = _case(
        tmp_path,
        mxtome=_table("**** Planta: 9101 Embalse      Penal:         100.", 30.0),
    )
    out = tmp_path / "out"
    main_mod.main([str(d), "-o", str(out), "--no-max-outflow"])
    text = (out / "out.json").read_text(encoding="utf-8")
    assert "xs_Embalse" not in text
    out2 = tmp_path / "out2"
    main_mod.main([str(d), "-o", str(out2)])
    assert "xs_Embalse" in (out2 / "out2.json").read_text(encoding="utf-8")


# ── small end-to-end solve ──────────────────────────────────────────────────


def _solve_outflows(tmp_path: Path, gtopt_bin: str, penal: str) -> pd.DataFrame:
    """Embalse capped at 15 m3/s; returns the out_/xs_ flows per block."""
    d = _case(
        tmp_path / penal,
        mxtome=_table(f"**** Planta: 9101 Embalse      Penal:  {penal}", 15.0),
    )
    out = tmp_path / penal / "out"
    main_mod.main([str(d), "-o", str(out), "--method", "monolithic"])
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
    return pd.DataFrame(
        {
            "out": flows[flows["uid"] == uid["out_Embalse"]]["value"].sum(),
            "out_max": flows[flows["uid"] == uid["out_Embalse"]]["value"].max(),
            "xs": flows[flows["uid"] == uid["xs_Embalse"]]["value"].sum(),
        },
        index=[0],
    )


def test_e2e_max_outflow_cap_is_soft(tmp_path: Path, gtopt_bin: str) -> None:
    """Cheap penalty: water above the cap goes through ``xs_``; dear: none."""
    cheap = _solve_outflows(tmp_path, gtopt_bin, "0.001")
    dear = _solve_outflows(tmp_path, gtopt_bin, "10000.")
    for r in (cheap, dear):
        assert r["out_max"][0] <= 15.0 + 1e-6
    assert cheap["xs"][0] > 1.0
    assert dear["xs"][0] == pytest.approx(0.0, abs=1e-6)
    assert dear["out"][0] > cheap["out"][0] - 1e-6
