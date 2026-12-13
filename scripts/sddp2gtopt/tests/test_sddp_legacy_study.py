"""Legacy PSR SDDP block-study features (UPME Colombia ``baseUPME`` layout).

Each test copies the synthetic ``sddp_block_case`` fixture and edits the
one file that carries the feature:

* ``DURAT(%)`` block durations in the ``deme`` header (no ``duvame`` /
  ``durfix``);
* ``REPRESENTACION DE LA RED 0`` (uninodal study) → one bus, no lines,
  with ``network="on"`` keeping the former network path;
* ``CAUDALES 1`` (synthetic PAR(p) series) → historical replay of
  ``hinflw.dat`` with a cyclic record and ``-99`` months filled, with
  ``inflow_mode="psr"`` keeping the former single scenario;
* a multi-system ``sistem.dat`` never borrows another system's file
  (``cgndec.dat`` for a ``co`` study).
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import (
    _WEEKLY,
    _week_start,
    _weekly_names,
    load_sddp_block_case,
)
from sddp2gtopt.sddp_case_writer import build_sddp_planning
from sddp2gtopt.sddp_dat_parsers import (
    parse_circuit_mods,
    parse_demand_durations,
    parse_monthly_file,
    parse_sum_circuit_mods,
    parse_sum_circuits,
)

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _copy(tmp_path: Path) -> Path:
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    return dst


def _edit_sddp(case: Path, key: str, value: int) -> None:
    path = case / "sddp.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    out = []
    for ln in lines:
        if ln.startswith(key):
            ln = f"{key:<29}{value}  edited"
        out.append(ln)
    path.write_text("\n".join(out) + "\n", encoding="latin-1")


# ───────────────────────────── block durations ──────────────────────────────


def test_parse_demand_durations(tmp_path: Path) -> None:
    path = tmp_path / "deme05co.dat"
    path.write_text(
        "BLOCK        1     2     3     4     5\n"
        "DURAT(%)  2.42 29.17  37.5    25  5.91\n"
        "**** Load  :    1 COLOMBIA     Sgmnt:    1             Demanda\n",
        encoding="latin-1",
    )
    assert parse_demand_durations(path) == pytest.approx(
        [2.42, 29.17, 37.5, 25.0, 5.91]
    )
    bare = tmp_path / "deme02tt.dat"
    bare.write_text("**** Load  :  100 DEM_A\nDURAT(%) 50 50\n", encoding="latin-1")
    # A DURAT line below the first load table is not a header.
    assert not parse_demand_durations(bare)


def test_durations_from_deme_header(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    (case / "duvame02.dat").unlink()
    deme = case / "deme02tt.dat"
    text = deme.read_text(encoding="latin-1")
    deme.write_text(
        "BLOCK        1     2\nDURAT(%)   25.   75.\n" + text, encoding="latin-1"
    )
    loaded = load_sddp_block_case(case)
    # March 2030 = 744 h, April = 720 h; 25 % / 75 %.
    assert loaded.stages[0].durations == pytest.approx([186.0, 558.0])
    assert loaded.stages[1].durations == pytest.approx([180.0, 540.0])


def test_durations_uniform_without_any_source(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    (case / "duvame02.dat").unlink()
    loaded = load_sddp_block_case(case)
    assert loaded.stages[0].durations == pytest.approx([372.0, 372.0])


# ───────────────────────────── uninodal network ─────────────────────────────


def test_uninodal_study_collapses_to_one_bus(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _edit_sddp(case, "REPRESENTACION DE LA RED", 0)
    net = load_sddp_block_case(case, network="on")
    one = load_sddp_block_case(case)  # auto → follows the 0 flag
    assert len(net.buses) == 3 and net.lines
    assert list(one.buses) == [1] and not one.lines
    assert {t.bus for t in one.thermals} == {1}
    assert {h.bus for h in one.hydros if h.bus is not None} == {1}
    assert {r.bus for r in one.renewables} == {1}
    # Demand is conserved: the one bus carries the sum of the buses.
    for s in range(len(one.stages)):
        for b in range(one.num_blocks):
            tot = sum(g[s][b] for g in net.demands.values())
            assert one.demands[1][s][b] == pytest.approx(tot)
    assert any("uninodal" in note for note in one.skipped)
    planning, _ = build_sddp_planning(one, name="t")
    assert planning["options"]["model_options"]["use_single_bus"] is True
    assert len(planning["system"]["bus_array"]) == 1


def test_network_flag_on_keeps_network(tmp_path: Path) -> None:
    case = _copy(tmp_path)  # fixture has REPRESENTACION DE LA RED 1
    auto = load_sddp_block_case(case)
    off = load_sddp_block_case(case, network="off")
    assert len(auto.buses) == 3 and auto.lines
    assert list(off.buses) == [1] and not off.lines


def test_bad_option_values(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    with pytest.raises(ValueError, match="network"):
        load_sddp_block_case(case, network="maybe")
    with pytest.raises(ValueError, match="inflow_mode"):
        load_sddp_block_case(case, inflow_mode="maybe")


# ───────────────────────────── inflow scenarios ─────────────────────────────


def _synthetic_case(tmp_path: Path) -> Path:
    """Fixture with CAUDALES 1, hydro condition 1/2005, a -99 month."""
    case = _copy(tmp_path)
    _edit_sddp(case, "CAUDALES", 1)
    _edit_sddp(case, "ANO COND. INIC. HIDRO", 2005)
    path = case / "hinflw.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    # 3/2004 of station 701 missing.
    lines = [
        ln.replace(" 3/2004  19.50", " 3/2004 -99.  ")
        if ln.startswith(" 3/2004")
        else ln
        for ln in lines
    ]
    path.write_text("\n".join(lines) + "\n", encoding="latin-1")
    return case


def test_synthetic_inflows_replay_history(tmp_path: Path) -> None:
    case = _synthetic_case(tmp_path)
    loaded = load_sddp_block_case(case)  # auto → historical for CAUDALES 1
    # NUMERO DE SERIES 3, the latest 3 years before 2005: 2002-2004.
    assert loaded.scenarios == [1, 2, 3]
    assert loaded.hydro_years == [2002, 2003, 2004]
    assert loaded.inflows[701][0] == [pytest.approx(15.5), pytest.approx(16.0)]
    # 3/2004 missing → mean of March 2000-2003 (11.5, 13.5, 15.5, 17.5).
    assert loaded.inflows[701][2][0] == pytest.approx(14.5)
    assert any("CAUDALES 1" in note for note in loaded.skipped)


def test_synthetic_inflows_wrap_the_record(tmp_path: Path) -> None:
    case = _synthetic_case(tmp_path)
    loaded = load_sddp_block_case(case, hydro_first_year=2004, num_scenarios=2)
    # 2004, then past the end of the record (2000-2004) → 2000.
    assert loaded.hydro_years == [2004, 2000]
    assert loaded.inflows[701][1] == [pytest.approx(11.5), pytest.approx(12.0)]


def test_psr_inflow_mode_keeps_former_behaviour(tmp_path: Path) -> None:
    case = _synthetic_case(tmp_path)
    _edit_sddp(case, "ANO COND. INIC. HIDRO", 2004)
    loaded = load_sddp_block_case(case, inflow_mode="psr")
    assert loaded.scenarios == [1]
    assert not any("CAUDALES 1" in note for note in loaded.skipped)


def test_psr_inflow_mode_past_the_record_is_an_error(tmp_path: Path) -> None:
    # Hydro condition 2005, record 2000-2004: the psr replay has no year to
    # read (it does not wrap); formerly every inflow was silently zero.
    case = _synthetic_case(tmp_path)
    with pytest.raises(ValueError, match=r"needs year 2005 .* outside the record"):
        load_sddp_block_case(case, inflow_mode="psr")


def test_historical_mode_on_historical_case_matches_psr(tmp_path: Path) -> None:
    case = _copy(tmp_path)  # CAUDALES 2, condition 2001, full record
    psr = load_sddp_block_case(case, inflow_mode="psr")
    hist = load_sddp_block_case(case, inflow_mode="historical", hydro_first_year=2001)
    assert hist.hydro_years == psr.hydro_years
    assert hist.inflows == psr.inflows


# ─────────────────────────── multi-system suffix ────────────────────────────


def test_other_system_file_not_borrowed(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    (case / "cgndtt.dat").rename(case / "cgndxx.dat")
    loaded = load_sddp_block_case(case)
    assert not loaded.renewables


# ─────────────────────────── dated bus load factors ─────────────────────────


def _dbf_with_modification(tmp_path: Path) -> Path:
    """Fixture dbf + a 01/04/2030 record that changes bus 3 only."""
    case = _copy(tmp_path)
    path = case / "dbf002tt.dat"
    text = path.read_text(encoding="latin-1").rstrip("\n")
    text += (
        "\n    3 SUR 220       100 01/04/2030    1     16.0    0"
        "\n    3 SUR 220       100 01/04/2030    2     16.0    0\n"
    )
    path.write_text(text, encoding="latin-1")
    return case


def test_dated_bus_load_factors_are_cumulative(tmp_path: Path) -> None:
    case = _dbf_with_modification(tmp_path)
    loaded = load_sddp_block_case(case)
    # March: 6:4 as in the base records.
    assert loaded.demands[2][0][0] == pytest.approx(60.0)
    # April: bus 2 keeps 6, bus 3 becomes 16 → 6:16 split.
    tot = loaded.demands[2][1][0] + loaded.demands[3][1][0]
    assert loaded.demands[2][1][0] == pytest.approx(tot * 6.0 / 22.0)
    assert loaded.demands[3][1][0] == pytest.approx(tot * 16.0 / 22.0)


def test_dated_bus_load_factors_snapshot_keeps_former_behaviour(
    tmp_path: Path,
) -> None:
    case = _dbf_with_modification(tmp_path)
    loaded = load_sddp_block_case(case, bus_load_factors="snapshot")
    # April: only the latest block (bus 3) carries the whole demand.
    assert loaded.demands[2][1][0] == pytest.approx(0.0)
    with pytest.raises(ValueError, match="bus_load_factors"):
        load_sddp_block_case(case, bus_load_factors="maybe")


# ───────────────────────── sum-of-circuit-flow limits ───────────────────────


def _csum_row(code: int, name: str, lb: str, ub: str, *terms: tuple[str, str]) -> str:
    """One fixed-width ``csumcirc`` record (see ``parse_sum_circuits``)."""
    row = f"{code:5d} {name:<12} {lb:>10} {ub:>10}"
    for coef, cname in terms:
        row += f" {coef:>6} {cname:<12}"
    return row + "\n"


_CSUM = (
    "$version=1\n"
    "! Res (...Nome...) ........LB ........UB ..coef ............ "
    "..coef ............\n"
    + _csum_row(
        1, "Corte Norte", "-999", "120", ("1", "NOR CEN 220"), ("1", "NOR SUR 220")
    )
    + _csum_row(2, "Solo Sur", "-9999", "50", ("-1", "CEN SUR 220"), ("1", "NO EXISTE"))
)
_MSUM = (
    "$version=1\n"
    "!D/MM/YYYY  .Num ....Name.... KeyWord     Blck .....Value\n"
    "01/04/2030     2 Solo Sur     UB             *       9999\n"
)


def test_parse_sum_circuits(tmp_path: Path) -> None:
    path = tmp_path / "csumcirc.dat"
    path.write_text(_CSUM, encoding="latin-1")
    recs = parse_sum_circuits(path)
    assert [(r.code, r.name, r.lb, r.ub) for r in recs] == [
        (1, "Corte Norte", -999.0, 120.0),
        (2, "Solo Sur", -9999.0, 50.0),
    ]
    assert recs[0].terms == [(1.0, "NOR CEN 220"), (1.0, "NOR SUR 220")]
    mpath = tmp_path / "msumcirc005.dat"
    mpath.write_text(_MSUM, encoding="latin-1")
    assert parse_sum_circuit_mods(mpath) == [((2030, 4, 1), 2, "UB", 9999.0)]


def test_sum_circuits_become_user_constraints(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    (case / "csumcirc.dat").write_text(_CSUM, encoding="latin-1")
    (case / "msumcirc005.dat").write_text(_MSUM, encoding="latin-1")
    loaded = load_sddp_block_case(case)
    lims = {lim.code: lim for lim in loaded.sum_limits}
    assert lims[1].terms == [(1.0, 10), (1.0, 12)]
    assert lims[2].ub == [50.0, 9999.0]  # msumcirc lifts it in April
    assert any("NO EXISTE" in note for note in loaded.skipped)
    planning, _ = build_sddp_planning(loaded, name="t")
    exprs = [u["expression"] for u in planning["system"]["user_constraint_array"]]
    # Line 12 enters in April: two runs for cut 1; cut 2 only in March.
    assert exprs == [
        "-999 <= 1 * line('NOR_CEN_220_10').flow <= 120, for(stage in 1..1)",
        "-999 <= 1 * line('NOR_CEN_220_10').flow"
        " + 1 * line('NOR_SUR_220_12').flow <= 120, for(stage in 2..2)",
        "-1 * line('CEN_SUR_220_11').flow <= 50, for(stage in 1..1)",
    ]


def test_sum_circuits_off_and_uninodal(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    (case / "csumcirc.dat").write_text(_CSUM, encoding="latin-1")
    off = load_sddp_block_case(case, sum_circuits=False)
    assert not off.sum_limits
    assert any("not modelled" in note for note in off.skipped)
    one = load_sddp_block_case(case, network="off")
    assert not one.sum_limits


# ───────────────────────────── weekly studies ───────────────────────────────


def test_monthly_file_with_52_weekly_columns(tmp_path: Path) -> None:
    hdr = "A~no Blk" + "".join(f" {w:>7}" for w in range(1, 53))
    row = "2016   1" + "".join(f" {w * 1.5:7.2f}" for w in range(1, 53))
    path = tmp_path / "dese01tt.dat"
    path.write_text(
        f"**** Load  :  100 DEM_A        Sgmnt:    1\n{hdr}\n{row}\n",
        encoding="latin-1",
    )
    table = parse_monthly_file(path).tables[0]
    assert table.get(2016, 1, 1) == pytest.approx(1.5)
    assert table.get(2016, 52, 1) == pytest.approx(78.0)
    assert table.get(2016, 53, 1) is None
    assert table.get(2016, 0, 1) is None


def test_weekly_file_names_and_dates() -> None:
    names = ("deme05co.dat", "combmeco.dat", "duvame005.dat", "dbf005co.dat")
    assert _weekly_names(*names) == names
    token = _WEEKLY.set(True)
    try:
        assert _weekly_names("deme05co.dat")[0] == "dese05co.dat"
        assert _weekly_names("combmeco.dat")[0] == "combseco.dat"
        assert _weekly_names("duvame005.dat")[0] == "duvase005.dat"
        assert _weekly_names("vminmett.dat")[0] == "vminsett.dat"
        # Stems without a ``me`` period tag are kept as they are.
        assert _weekly_names("dbf005co.dat") == ("dbf005co.dat",)
    finally:
        _WEEKLY.reset(token)
    assert _week_start(2016, 1) == (2016, 1, 1)
    assert _week_start(2016, 22) == (2016, 5, 27)
    assert _week_start(2017, 52) == (2017, 12, 24)


def _weekly_case(tmp_path: Path) -> Path:
    """The fixture as a weekly study: weeks 51/2030 .. 2/2031."""
    case = _copy(tmp_path)
    _edit_sddp(case, "ETAPA", 1)
    _edit_sddp(case, "MES/SEMANA INICIAL", 51)
    _edit_sddp(case, "NUMERO DE ETAPAS", 4)
    _edit_sddp(case, "ANO COND. INIC. HIDRO", 2030)
    (case / "duvame02.dat").unlink()
    (case / "deme02tt.dat").unlink()
    hdr = "A~no Blk" + "".join(f" {w:>7}" for w in range(1, 53))
    rows = [
        f"{y}   {b}"
        + "".join(f" {b * (w + 100 * (y - 2030)):7.1f}" for w in range(1, 53))
        for y in (2030, 2031)
        for b in (1, 2)
    ]
    (case / "dese02tt.dat").write_text(
        "BLOCK        1     2\nDURAT(%)   25.   75.\n"
        "**** Load  :  100 DEM_A        Sgmnt:    1             Demanda\n"
        + hdr
        + "\n"
        + "\n".join(rows)
        + "\n",
        encoding="latin-1",
    )
    lines = [" 1/2030    701    702    703"]
    for y in (2030, 2031, 2032, 2033):
        for w in range(1, 53):
            v = 0.5 * w + 100 * (y - 2030)
            lines.append(f"{w:2d}/{y}{v:7.2f}{v:7.2f}{v:7.2f}")
    (case / "hinflw_w.dat").write_text("\n".join(lines) + "\n", encoding="latin-1")
    return case


def test_weekly_study_stages_demand_and_inflows(tmp_path: Path) -> None:
    case = _weekly_case(tmp_path)
    loaded = load_sddp_block_case(case, inflow_mode="psr")
    assert [(st.year, st.month) for st in loaded.stages] == [
        (2030, 51),
        (2030, 52),
        (2031, 1),
        (2031, 2),
    ]
    assert loaded.stages[0].durations == pytest.approx([42.0, 126.0])
    assert loaded.stages[2].date == (2031, 1, 1)
    assert loaded.stages[0].label == "2030-w51"
    # Weekly demand energy [GWh] of every stage: block 1 + block 2 values.
    for st, row_energy in zip(loaded.stages, (153.0, 156.0, 303.0, 306.0), strict=True):
        idx = loaded.stages.index(st)
        mwh = sum(
            loaded.demands[b][idx][k] * st.durations[k]
            for b in loaded.demands
            for k in range(2)
        )
        assert mwh / 1e3 == pytest.approx(row_energy)
    # Inflows replay hinflw_w.dat week by week (hydro year 2030 = study
    # year 2030): 0.5·week + 100·(year - 2030).
    station = next(iter(loaded.inflows))
    flows = loaded.inflows[station][0]
    assert len(flows) == 4
    assert flows == pytest.approx([25.5, 26.0, 100.5, 101.0])


# ─────────────────────── plants missing from dbus ───────────────────────────


def _drop_dbus_rows(case: Path, *names: str) -> None:
    path = case / "dbus.dat"
    keep = [
        ln
        for ln in path.read_text(encoding="latin-1").splitlines()
        if not any(n in ln for n in names)
    ]
    path.write_text("\n".join(keep) + "\n", encoding="latin-1")


def test_unbused_plants_join_the_system_bus(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _edit_sddp(case, "REPRESENTACION DE LA RED", 0)
    full = load_sddp_block_case(case)
    _drop_dbus_rows(case, "DIESEL_C", "Pasada")
    one = load_sddp_block_case(case)
    assert {t.name for t in one.thermals} == {t.name for t in full.thermals}
    assert {t.bus for t in one.thermals} == {1}
    pasada = next(h for h in one.hydros if h.name == "Pasada")
    assert pasada.bus == 1
    assert any("placed on the system bus" in n and "DIESEL_C" in n for n in one.skipped)
    planning, _ = build_sddp_planning(one, name="t")
    names = {g["name"] for g in planning["system"]["generator_array"]}
    assert {"DIESEL_C", "Pasada"} <= names
    # The demand stays on the one system bus.
    assert list(one.demands) == [1]


def test_unbused_plants_drop_keeps_former_behaviour(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _edit_sddp(case, "REPRESENTACION DE LA RED", 0)
    _drop_dbus_rows(case, "DIESEL_C")
    drop = load_sddp_block_case(case, unbused_plants="drop")
    assert "DIESEL_C" not in {t.name for t in drop.thermals}
    assert any("without a dbus bus dropped" in n for n in drop.skipped)
    with pytest.raises(ValueError, match="unbused_plants"):
        load_sddp_block_case(case, unbused_plants="maybe")


def test_network_study_drop_mode_drops_unbused_plants(tmp_path: Path) -> None:
    case = _copy(tmp_path)  # REPRESENTACION DE LA RED 1
    _drop_dbus_rows(case, "DIESEL_C")
    net = load_sddp_block_case(case, unbused_plants="drop")
    assert "DIESEL_C" not in {t.name for t in net.thermals}
    assert any("without a dbus bus dropped" in n for n in net.skipped)


def test_network_study_places_unbused_on_main_bus(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _drop_dbus_rows(case, "DIESEL_C")
    net = load_sddp_block_case(case)  # nearest, no mapping → main bus
    diesel = next(t for t in net.thermals if t.name == "DIESEL_C")
    assert diesel.bus in net.buses
    assert any("via system main bus" in n and "DIESEL_C" in n for n in net.skipped)


def test_network_study_bus_map_file_and_case(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    other = _copy(tmp_path / "other")  # keeps TERMO_A on NORTE220
    _drop_dbus_rows(case, "TERMO_A", "Pasada")
    _drop_dbus_rows(other, "Pasada")  # Pasada falls through to the file
    mapping = tmp_path / "map.csv"
    mapping.write_text("plant,bus\nPasada,SUR 220\n", encoding="utf-8")
    net = load_sddp_block_case(case, bus_map_case=other, bus_map_file=mapping)
    termo_a = next(t for t in net.thermals if t.name == "TERMO_A")
    pasada = next(h for h in net.hydros if h.name == "Pasada")
    assert net.buses[termo_a.bus].strip() == "NORTE220"
    assert pasada.bus is not None and net.buses[pasada.bus].strip() == "SUR 220"
    notes = " ".join(net.skipped)
    assert "via bus_map_case" in notes and "via bus_map_file" in notes
    # ``system`` ignores the mappings.
    sysm = load_sddp_block_case(
        case, unbused_plants="system", bus_map_case=other, bus_map_file=mapping
    )
    assert any("via system main bus" in n for n in sysm.skipped)


# ──────────────────────── mcirc open-circuit sentinel ───────────────────────


def _open_circuit_10(case: Path) -> None:
    """MOD 01/04/2030 switches circuit 10 out (``99999.99999`` R/X)."""
    path = case / "mcirc.dat"
    path.write_text(
        path.read_text(encoding="latin-1")
        + "    1       2    99999.99999. NOR CEN 220                    1.0        10 0\n",
        encoding="latin-1",
    )


def test_open_circuit_sentinel_parsed(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _open_circuit_10(case)
    mods = [c for _, c in parse_circuit_mods(case / "mcirc.dat") if c.code == 10]
    assert mods and abs(mods[0].x_pct) >= 9999.0


def test_open_circuit_is_inactive_while_open(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _open_circuit_10(case)
    loaded = load_sddp_block_case(case)
    line = next(ln for ln in loaded.lines if ln.code == 10)
    # Stage 1 = 03/2030 (closed), stage 2 = 04/2030 (opened by the MOD).
    assert line.active == [True, False]
    base = load_sddp_block_case(_copy(tmp_path / "b"))
    ref = next(ln for ln in base.lines if ln.code == 10)
    assert line.reactance == pytest.approx(ref.reactance)
    assert any("opened by mcirc" in n for n in loaded.skipped)


def test_open_circuits_off_keeps_former_behaviour(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _open_circuit_10(case)
    loaded = load_sddp_block_case(case, open_circuits=False)
    line = next(ln for ln in loaded.lines if ln.code == 10)
    assert line.active == [True, True]
    assert line.tmax[1] == pytest.approx(1.0)
    assert any("open_circuits off" in n for n in loaded.skipped)


def test_network_study_bus_map_file_area(tmp_path: Path) -> None:
    case = _copy(tmp_path)
    _drop_dbus_rows(case, "TERMO_A")
    (case / "darea.dat").write_text(
        "$version=1\n! Num ....Nome.)\n    1 NORTE     \n", encoding="latin-1"
    )
    mapping = tmp_path / "map.csv"
    mapping.write_text("plant,bus\nTERMO_A,area:NORTE\n", encoding="utf-8")
    net = load_sddp_block_case(case, bus_map_file=mapping)
    termo_a = next(t for t in net.thermals if t.name == "TERMO_A")
    assert termo_a.bus in net.buses
    assert any("via area main bus" in n for n in net.skipped)
