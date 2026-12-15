"""Unit tests for BatteryWriter class."""

import math

import pytest
import pandas as pd

from ..battery_parser import BatteryParser
from ..ess_parser import EssParser
from ..central_parser import CentralParser
from ..manbat_parser import ManbatParser
from ..maness_parser import ManessParser
from ..battery_writer import BatteryWriter, mloss_to_annual_standing_loss


def _make_battery_parser(tmp_path, content: str) -> BatteryParser:
    f = tmp_path / "plpcenbat.dat"
    f.write_text(content)
    p = BatteryParser(f)
    p.parse()
    return p


def _make_ess_parser(tmp_path, content: str) -> EssParser:
    f = tmp_path / "plpess.dat"
    f.write_text(content)
    p = EssParser(f)
    p.parse()
    return p


def _make_central_parser(tmp_path, content: str) -> CentralParser:
    f = tmp_path / "plpcnfce.dat"
    f.write_text(content)
    p = CentralParser(f)
    p.parse()
    return p


def _make_manbat_parser(tmp_path, content: str) -> ManbatParser:
    f = tmp_path / "plpmanbat.dat"
    f.write_text(content)
    p = ManbatParser(f)
    p.parse()
    return p


def _make_maness_parser(tmp_path, content: str) -> ManessParser:
    f = tmp_path / "plpmaness.dat"
    f.write_text(content)
    p = ManessParser(f)
    p.parse()
    return p


# ---------------------------------------------------------------------------
# battery_array from plpcenbat.dat
# ---------------------------------------------------------------------------


def test_battery_array_from_cenbat(tmp_path):
    """BatteryWriter produces correct battery_array from a plpcenbat.dat entry."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BESS1\n"
        " 1\n"
        " BESS1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b["uid"] == 1  # BatInd (no central_parser to override)
    assert b["name"] == "BESS1"
    assert b["input_efficiency"] == pytest.approx(0.95)  # FPC from injection
    assert b["output_efficiency"] == pytest.approx(0.95)  # FPD
    assert b["emin"] == pytest.approx(0.0)  # absolute emin value
    assert b["emax"] == pytest.approx(200.0)  # absolute emax value
    assert "eini" not in b  # eini not read from PLP files
    assert b["capacity"] == pytest.approx(200.0)  # emax directly
    # Unified fields (no maintenance → bus/pmax present)
    assert b["bus"] == 1
    # No central_parser → central pmax 0; expansion-battery fallback uses emax
    # as the structural pmax so LP-reduction does not elide the battery.
    assert b["pmax_discharge"] == pytest.approx(200.0)  # emax fallback
    assert b["pmax_charge"] == pytest.approx(200.0)
    assert b["discharge_cost"] == pytest.approx(0.0)


def test_battery_array_emin_from_emin_emax(tmp_path):
    """emin is the absolute value from plpcenbat.dat."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n 1     BAT1\n 1\n BAT1_C     0.90\n 5     0.90     50.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b["emin"] == pytest.approx(50.0)  # absolute emin value


# ---------------------------------------------------------------------------
# generator_array (discharge path)
# ---------------------------------------------------------------------------


# ---------------------------------------------------------------------------
# demand_array (charge path)
# ---------------------------------------------------------------------------


# ---------------------------------------------------------------------------
# converter_array
# ---------------------------------------------------------------------------


# ---------------------------------------------------------------------------
# process() - combined result
# ---------------------------------------------------------------------------


def test_process_no_battery(tmp_path):
    """process() with no battery/BAT centrals returns unchanged arrays."""
    writer = BatteryWriter()
    existing_gen = [{"uid": 1, "name": "Gen1"}]
    existing_dem = [{"uid": 1, "name": "Dem1"}]
    result = writer.process(existing_gen, existing_dem, tmp_path)
    assert not result["battery_array"]
    assert "converter_array" not in result
    assert result["generator_array"] == existing_gen
    assert result["demand_array"] == existing_dem


def test_process_with_battery(tmp_path):
    """process() with one battery uses unified definition (no separate gen/dem/conv)."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BESS1\n"
        " 1\n"
        " BESS1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp, options={"output_dir": tmp_path})
    result = writer.process(
        [{"uid": 1, "name": "Thermal1"}],
        [{"uid": 1, "name": "DemBus1"}],
        tmp_path,
    )

    assert len(result["battery_array"]) == 1
    bat = result["battery_array"][0]
    # Unified fields present
    assert "bus" in bat
    assert "pmax_discharge" in bat
    assert "pmax_charge" in bat
    assert "discharge_cost" in bat
    # No separate converter/generator/demand for battery
    assert "converter_array" not in result
    assert len(result["generator_array"]) == 1  # only thermal
    assert len(result["demand_array"]) == 1  # only demand


# ---------------------------------------------------------------------------
# ESS path – plpess.dat format: Nombre nd nc mloss emax dcmax [dcmod] [cenpc]
# ---------------------------------------------------------------------------


def test_battery_array_from_ess(tmp_path):
    """BatteryWriter produces correct battery_array from ESS entry."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  100.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b["name"] == "ESS1"
    assert b["input_efficiency"] == pytest.approx(0.90)  # nc
    assert b["output_efficiency"] == pytest.approx(0.90)  # nd
    assert b["capacity"] == pytest.approx(200.0)  # emax from plpess.dat
    assert b["emin"] == pytest.approx(0.0)  # no emin in ESS
    assert b["emax"] == pytest.approx(200.0)  # absolute emax from plpess.dat
    assert "eini" not in b  # eini not read from PLP files
    # Unified fields (no maintenance)
    assert b["bus"] == 1  # default bus
    assert b["pmax_discharge"] == pytest.approx(100.0)
    assert b["pmax_charge"] == pytest.approx(100.0)
    assert b["discharge_cost"] == pytest.approx(0.0)


def test_ess_takes_priority_over_battery(tmp_path):
    """When both ESS and battery parsers provided, ESS takes priority."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BAT1\n"
        " 1\n"
        " BAT1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  300.0  60.0  0\n",
    )
    writer = BatteryWriter(battery_parser=bp, ess_parser=ep)
    bats = writer.to_battery_array()

    # Only ESS1 – battery is silently ignored when ESS parser has entries
    assert len(bats) == 1
    assert bats[0]["name"] == "ESS1"
    assert bats[0]["capacity"] == pytest.approx(300.0)  # ESS emax


def test_ess_annual_standing_loss(tmp_path):
    """annual_standing_loss = -12·ln(1 - mloss/100).

    PLP genpdess.f, mloss in %/month.
    """
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.5  200.0  50.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    entries = writer._all_entries()  # pylint: disable=protected-access

    assert len(entries) == 1
    # Hand check: -12 * ln(0.985) = 0.181364...
    assert entries[0]["annual_standing_loss"] == pytest.approx(0.1813637, rel=1e-6)
    bats = writer.to_battery_array()
    assert bats[0]["annual_standing_loss"] == pytest.approx(0.1813637, rel=1e-6)


def test_mloss_to_annual_standing_loss_matches_plp_block_drain():
    """gtopt's per-block drain equals PLP's e_loss = -bd/730·ln(1-m/100)."""
    for mloss in (0.5, 1.0, 2.0, 4.0):
        al = mloss_to_annual_standing_loss(mloss)
        assert al is not None
        for bd in (1.0, 24.0, 730.0):
            plp = -bd / 730.0 * math.log(1.0 - mloss / 100.0)
            assert al / 8760.0 * bd == pytest.approx(plp, rel=1e-12)
    # 1 %/month ≈ 0.1206 p.u./year (≈ 0.12 · mloss)
    assert mloss_to_annual_standing_loss(1.0) == pytest.approx(0.120604, rel=1e-5)


def test_mloss_zero_or_absent_leaves_annual_standing_loss_unset():
    """mloss <= 0 → None so gtopt's 4 %/month battery default applies."""
    assert mloss_to_annual_standing_loss(0.0) is None
    assert mloss_to_annual_standing_loss(-1.0) is None


def test_ess_zero_mloss_omits_annual_standing_loss(tmp_path):
    """plpess.dat mloss = 0 → battery JSON has no annual_standing_loss key."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  0.0  200.0  50.0  0\n",
    )
    bats = BatteryWriter(ess_parser=ep).to_battery_array()
    assert len(bats) == 1
    assert "annual_standing_loss" not in bats[0]


def test_cenbat_omits_annual_standing_loss(tmp_path):
    """plpcenbat.dat has no loss field → annual_standing_loss omitted.

    gtopt's default applies.
    """
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BAT1\n"
        " 1\n"
        " BAT1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    bats = BatteryWriter(battery_parser=bp).to_battery_array()
    assert len(bats) == 1
    assert "annual_standing_loss" not in bats[0]


def test_process_with_ess(tmp_path):
    """process() with one ESS entry uses unified definition (no separate gen/dem/conv)."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.95  0.95  0.0  200.0  50.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep, options={"output_dir": tmp_path})
    result = writer.process(
        [{"uid": 1, "name": "Thermal1"}],
        [{"uid": 1, "name": "DemBus1"}],
        tmp_path,
    )

    assert len(result["battery_array"]) == 1
    bat = result["battery_array"][0]
    # Unified fields present
    assert "bus" in bat
    assert "pmax_discharge" in bat
    assert "pmax_charge" in bat
    assert "discharge_cost" in bat
    # No separate converter/generator/demand for battery
    assert "converter_array" not in result
    assert len(result["generator_array"]) == 1  # only thermal
    assert len(result["demand_array"]) == 1  # only demand


# ---------------------------------------------------------------------------
# Maintenance schedule tests (plpmanbat.dat / plpmaness.dat)
# ---------------------------------------------------------------------------


def test_battery_maintenance_sets_emin_emax_reference(tmp_path):
    """When manbat provides maintenance, battery emin/emax are file refs.

    plpmanbat.dat modifies Emin/Emax (energy bounds) in Fortran, which map
    to Battery emin/emax schedules in gtopt.  Since manbat does NOT modify
    DC power bounds, the unified battery fields (bus, pmax_*) are still set.
    """
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BESS1\n"
        " 1\n"
        " BESS1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    mp = _make_manbat_parser(
        tmp_path,
        "1\nBESS1\n2\n1  0.0  180.0\n2  10.0  150.0\n",
    )
    writer = BatteryWriter(battery_parser=bp, manbat_parser=mp)
    # before the files are written the battery keeps its scalar bounds
    assert writer.to_battery_array()[0]["emin"] == pytest.approx(0.0)
    bats = writer.process([], [], tmp_path)["battery_array"]

    assert len(bats) == 1
    b = bats[0]
    # With maintenance, emin/emax are file references
    assert b["emin"] == "emin"
    assert b["emax"] == "emax"
    # manbat does NOT affect DC bounds → unified fields present
    assert "bus" in b
    assert "pmax_discharge" in b
    assert "pmax_charge" in b
    assert "discharge_cost" in b


def test_maintenance_parquet_battery(tmp_path):
    """process() with battery maintenance writes Battery/emin.parquet and emax.parquet."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BESS1\n"
        " 1\n"
        " BESS1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    mp = _make_manbat_parser(
        tmp_path,
        "1\nBESS1\n2\n1  0.0  180.0\n2  10.0  150.0\n",
    )
    writer = BatteryWriter(battery_parser=bp, manbat_parser=mp)
    writer.process([], [], tmp_path)

    emin_path = tmp_path / "Battery" / "emin.parquet"
    assert emin_path.exists(), "Battery/emin.parquet not written"
    df_emin = pd.read_parquet(emin_path)
    # Long layout: [stage, uid, value]
    assert "uid" in df_emin.columns and "value" in df_emin.columns
    assert len(df_emin) == 2
    emin1 = df_emin[df_emin["uid"] == 1].reset_index(drop=True)
    # emin values are absolute (not normalized by capacity)
    assert emin1["value"].iloc[0] == pytest.approx(0.0)
    assert emin1["value"].iloc[1] == pytest.approx(10.0)

    emax_path = tmp_path / "Battery" / "emax.parquet"
    assert emax_path.exists(), "Battery/emax.parquet not written"
    df_emax = pd.read_parquet(emax_path)
    assert "uid" in df_emax.columns and "value" in df_emax.columns
    emax1 = df_emax[df_emax["uid"] == 1].reset_index(drop=True)
    # emax values are absolute (not normalized by capacity)
    assert emax1["value"].iloc[0] == pytest.approx(180.0)
    assert emax1["value"].iloc[1] == pytest.approx(150.0)


def test_no_maintenance_no_parquet(tmp_path):
    """process() without maintenance does not write maintenance parquet files."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n"
        " 1     BESS1\n"
        " 1\n"
        " BESS1_NEG     0.95\n"
        " 1     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)
    writer.process([], [], tmp_path)

    pmax_path = tmp_path / "Generator" / "pmax.parquet"
    assert not pmax_path.exists()
    emin_path = tmp_path / "Battery" / "emin.parquet"
    assert not emin_path.exists()


# ---------------------------------------------------------------------------
# co-located plant: standalone battery + ``charge <= plant`` coupling
# ---------------------------------------------------------------------------


def test_battery_cenbat_injection_couples_charge_to_plant(tmp_path):
    """plpcenbat.dat injection central → charge coupling, not source_generator.

    The plant keeps its own grid bus (PLP lets it split its output between
    the grid and the battery); the battery is a standalone unified battery
    and the coupling is a user constraint.
    """
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n 1     BESS1\n 1\n SOLAR1     0.95\n 3     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert "source_generator" not in b
    # Unified fields are still present (no DC maintenance)
    assert "bus" in b
    assert b["input_efficiency"] == pytest.approx(0.95)  # FPC from injection
    ucs = writer.charge_coupling_constraints(writer._all_entries())  # noqa: SLF001
    assert [uc["expression"] for uc in ucs] == [
        "demand('BESS1_dem').load - generator('SOLAR1').generation <= 0"
    ]


def test_battery_cenbat_no_injection_no_source_generator(tmp_path):
    """plpcenbat.dat with NIny=0 (standalone) does not set source_generator."""
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n 1     BESS1\n 0\n 3     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    # No injection centrals → no source_generator
    assert b.get("source_generator") is None
    assert "bus" in b  # still unified


def test_battery_cenbat_self_injection_no_source_generator(tmp_path):
    """plpcenbat.dat self-injection (battery name == injection name) is standalone.

    PLP cases such as plp_min_bess list the battery itself as its own
    injection central (e.g. ``BESS1 → BESS1``).  This is the
    standalone / unified auto-expand pattern, not generation coupling.
    Setting ``source_generator = <battery_name>`` would dangle: the
    discharge generator is created by ``System::expand_batteries`` at
    LP time, not in the JSON, so gtopt_check_json's reference check
    flags ``source_generator='BESS1'`` against the (absent) generator
    array as a CRITICAL broken reference.  Drop the self-reference so
    the unified path runs cleanly.
    """
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n 1     BESS1\n 1\n BESS1     0.95\n 3     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    # Self-reference must be dropped → standalone unified battery.
    assert b.get("source_generator") is None
    assert "bus" in b


def test_ess_dcmod1_no_source_generator_but_charge_coupling(tmp_path):
    """ESS dcmod=1 + cenpc: standalone battery + ``charge <= plant`` UC.

    PLP ``genpdess.f``: the ESS charge is a load at the ESS bus bounded by
    the CenCarga plant output; the plant keeps injecting all its output at
    its own bus.  So no ``source_generator`` (no internal bus) — the
    coupling is a user constraint on the synthetic ``<ESS>_dem``.
    """
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  10.0  1  SOLAR1\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b.get("source_generator") is None
    assert "bus" in b
    assert "pmax_discharge" in b

    ucs = writer.charge_coupling_constraints(writer._all_entries())  # noqa: SLF001
    assert len(ucs) == 1
    assert ucs[0]["name"] == "ESS1_charge_source"
    assert ucs[0]["expression"] == (
        "demand('ESS1_dem').load - generator('SOLAR1').generation <= 0"
    )


def test_ess_dcmod1_coupling_dropped_when_plant_has_no_generator(tmp_path):
    """A CenCarga with no generator in generator_array drops the coupling."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  10.0  1  SOLAR1\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    entries = writer._all_entries()  # noqa: SLF001
    assert not writer.charge_coupling_constraints(entries, {"OTHER"})
    assert len(writer.charge_coupling_constraints(entries, {"SOLAR1"})) == 1


def test_ess_dcmod0_no_charge_coupling(tmp_path):
    """DCMod=0 with a CenCarga: free grid charging, no coupling."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  10.0  0  SOLAR1\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    assert not writer.charge_coupling_constraints(writer._all_entries())  # noqa: SLF001


def test_ess_cencarga_unknown_central_is_dcmod0(tmp_path):
    """PLP LeeEss: an unknown CenCarga silently becomes DCMod=0."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  10.0  1  NOPE\n",
    )
    cp = type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {"name": "ESS1", "number": 5, "type": "bateria", "pmax": 10.0},
                {"name": "BAT2", "number": 6, "type": "bateria", "pmax": 10.0},
            ]
        },
    )()
    writer = BatteryWriter(ess_parser=ep, central_parser=cp)
    entries = writer._all_entries()  # noqa: SLF001
    assert not writer.charge_coupling_constraints(entries)

    # Another battery, or a ``<battery>_LOAD`` phantom, is not a plant.
    for cenpc in ("BAT2", "ESS1_LOAD"):
        ep2 = _make_ess_parser(
            tmp_path,
            f" 1\n  ESS1  0.90  0.90  1.0  200.0  10.0  1  {cenpc}\n",
        )
        w2 = BatteryWriter(ess_parser=ep2, central_parser=cp)
        assert not w2.charge_coupling_constraints(w2._all_entries())  # noqa: SLF001


def test_ess_maness_dcmod_restricts_coupling_blocks(tmp_path):
    """plpmaness.dat DCMod per block selects the coupled blocks.

    The DC-maintenance (legacy) path names the charge demand ``_chrg``.
    """
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.95  0.95  0.0  200.0  50.0  0  SOLAR1\n",
    )
    # base DCMod=0; maness switches it on in block 2 (explicit) and
    # block 3 (DCMod field absent → 1, LeeManEss default)
    mp = _make_maness_parser(
        tmp_path,
        "1\n'ESS1'\n3\n1  0.0  200.0  0.0  40.0  0\n"
        "2  0.0  200.0  0.0  40.0  1\n3  0.0  200.0  0.0  40.0\n",
    )
    writer = BatteryWriter(ess_parser=ep, maness_parser=mp)
    ucs = writer.charge_coupling_constraints(writer._all_entries())  # noqa: SLF001
    assert len(ucs) == 1
    assert ucs[0]["expression"] == (
        "demand('ESS1_dem').load - generator('SOLAR1').generation <= 0"
        ", for(block in {2, 3})"
    )


class _Blocks:  # pylint: disable=too-few-public-methods
    """Minimal block-parser stand-in (``items`` with ``number``)."""

    def __init__(self, n: int) -> None:
        self.items = [{"number": i} for i in range(1, n + 1)]


def test_ess_maness_dcmod_off_blocks_complement(tmp_path):
    """Base DCMod=1 with maness DCMod=0 blocks → coupling on the rest."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.95  0.95  0.0  200.0  50.0  1  SOLAR1\n",
    )
    mp = _make_maness_parser(
        tmp_path,
        "1\n'ESS1'\n1\n2  0.0  200.0  0.0  40.0  0\n",
    )
    writer = BatteryWriter(
        ess_parser=ep,
        maness_parser=mp,
        block_parser=_Blocks(4),  # type: ignore[arg-type]
    )
    ucs = writer.charge_coupling_constraints(writer._all_entries())  # noqa: SLF001
    assert ucs[0]["expression"].endswith(", for(block in {1, 3, 4})")

    # Unknown block list → coupling kept in every block (with a warning)
    writer2 = BatteryWriter(ess_parser=ep, maness_parser=mp)
    ucs2 = writer2.charge_coupling_constraints(writer2._all_entries())  # noqa: SLF001
    assert "for(" not in ucs2[0]["expression"]

    # maness rows that keep DCMod=1 everywhere → every block, no domain
    mp_on = _make_maness_parser(
        tmp_path,
        "1\n'ESS1'\n1\n2  0.0  200.0  0.0  40.0  1\n",
    )
    writer3 = BatteryWriter(ess_parser=ep, maness_parser=mp_on)
    ucs3 = writer3.charge_coupling_constraints(writer3._all_entries())  # noqa: SLF001
    assert "for(" not in ucs3[0]["expression"]


def test_process_emits_charge_coupling(tmp_path):
    """process() returns the ESS couplings for plant generators it knows."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  10.0  1  SOLAR1\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    res = writer.process([{"uid": 1, "name": "SOLAR1", "bus": 1}], [], tmp_path)
    assert len(res["charge_coupling_constraints"]) == 1
    res2 = writer.process([], [], tmp_path)
    assert "charge_coupling_constraints" not in res2


def test_ess_dcmod0_no_source_generator(tmp_path):
    """ESS with dcmod=0 (standalone) does not set source_generator."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  100.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b.get("source_generator") is None


def test_ess_dcmod1_self_cenpc_no_source_generator(tmp_path):
    """ESS dcmod=1 with cenpc == battery name is treated as standalone.

    Same self-reference pattern as ``plpcenbat`` self-injection: a
    battery whose ``cenpc`` field points back at the battery itself
    is not really generation-coupled — there is no external generator
    in the JSON to reference, so dropping the source_generator avoids
    the dangling-reference CRITICAL from gtopt_check_json.
    """
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  100.0  1  ESS1\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b.get("source_generator") is None


def test_ess_dcmod1_empty_cenpc_no_source_generator(tmp_path):
    """ESS with dcmod=1 but empty cenpc does not set source_generator."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.90  0.90  1.0  200.0  100.0  1\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    # cenpc is empty → no source_generator
    assert b.get("source_generator") is None


def test_source_generator_not_set_in_dc_maintenance(tmp_path):
    """A DC-maintenance ESS stays a unified battery without source_generator."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ESS1  0.95  0.95  0.0  200.0  50.0  1  SOLAR1\n",
    )
    mp = _make_maness_parser(
        tmp_path,
        "1\n'ESS1'\n2\n1  0.0  200.0  0.0  40.0  1\n2  0.0  180.0  0.0  35.0  1\n",
    )
    writer = BatteryWriter(ess_parser=ep, maness_parser=mp)
    bats = writer.to_battery_array()
    assert len(bats) == 1
    assert bats[0]["bus"] == 1
    assert "source_generator" not in bats[0]


# ---------------------------------------------------------------------------
# DCMod=2: regulation tank → hydro reservoir, not battery
# ---------------------------------------------------------------------------


def test_ess_dcmod2_excluded_from_battery_array(tmp_path):
    """ESS with dcmod=2 (regulation tank) is not included in battery_array.

    DCMod=2 entries have nc=nd=1.0 (water storage, no electrical losses)
    and are mapped to hydro Reservoir elements instead of Battery.
    """
    ep = _make_ess_parser(
        tmp_path,
        " 2\n"
        "  ANGOSTURA_ERD  1.0  1.0  2.0  800.0  328.1  2  ANGOSTURA\n"
        "  ALFALFAL_BESS  0.9  0.9  1.0  244.3   59.3  1  ALFALFAL\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    bats = writer.to_battery_array()

    # Only ALFALFAL_BESS should appear (dcmod=1), not ANGOSTURA_ERD (dcmod=2)
    assert len(bats) == 1
    assert bats[0]["name"] == "ALFALFAL_BESS"


def test_ess_dcmod2_generates_regulation_reservoir(tmp_path):
    """ESS with dcmod=2 produces a reservoir via get_regulation_reservoirs().

    The reservoir attaches to the paired generator's junction and uses
    the ESS emax as energy capacity.
    """
    # ESS with dcmod=2 paired to ANGOSTURA
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ANGOSTURA_ERD  1.0  1.0  2.0  800.0  328.1  2  ANGOSTURA\n",
    )
    # Mock central_parser: provides centrals list with number (junction UID)
    # and type for the paired generator and the BAT central
    mock_cp = type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {
                    "name": "ANGOSTURA",
                    "number": 68,
                    "type": "serie",
                    "pmax": 328.1,
                    "efficiency": 0.43,
                },
                {
                    "name": "ANGOSTURA_ERD",
                    "number": 1188,
                    "type": "bateria",
                    "pmax": 328.1,
                },
            ]
        },
    )()
    writer = BatteryWriter(ess_parser=ep, central_parser=mock_cp)
    reservoirs = writer.get_regulation_reservoirs()

    assert len(reservoirs) == 1
    r = reservoirs[0]
    assert r["name"] == "ANGOSTURA_ERD"
    assert r["uid"] == 1188
    assert r["junction"] == 68  # paired generator's central number
    # Emax 800 MWh at Rendi 0.43 MW/(m3/s) → 800/0.43 (m3/s)·h · 0.0036
    # = 6.6977 hm3 (was copied as 800 hm3).
    assert r["emax"] == pytest.approx(800.0 * 0.0036 / 0.43)
    assert r["capacity"] == pytest.approx(r["emax"])
    assert r["emin"] == pytest.approx(0.0)
    # mloss = 2 %/month → -12·ln(0.98) = 0.242433 p.u./year (was the
    # unit bug 2.0 * 12 = 24 p.u./year, i.e. 0.27 %/h).
    assert r["annual_standing_loss"] == pytest.approx(0.2424325, rel=1e-6)
    assert r["daily_cycle"] is True
    # no state between phases; signed extraction bounded by the tank's
    # flow capacity DCMax / pf = 328.1 MW / 0.43 MW/(m3/s) (pre-existing
    # master bug: free extraction column, default state variable)
    assert r["use_state_variable"] is False
    assert r["fmax"] == pytest.approx(328.1 / 0.43)
    assert r["fmin"] == pytest.approx(-328.1 / 0.43)
    assert "spillway_cost" not in r and "spillway_capacity" not in r


def test_ess_dcmod2_no_reservoir_without_cenpc(tmp_path):
    """ESS with dcmod=2 but no cenpc does not generate a reservoir."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  ORPHAN_ERD  1.0  1.0  2.0  500.0  100.0  2\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    reservoirs = writer.get_regulation_reservoirs()

    assert len(reservoirs) == 0


def test_ess_dcmod0_no_regulation_reservoir(tmp_path):
    """ESS with dcmod=0 does not generate regulation reservoirs."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  BAT_ARICA  0.9  0.9  1.0  2.0  2.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep)
    reservoirs = writer.get_regulation_reservoirs()

    assert len(reservoirs) == 0


def test_ess_dcmod2_rejects_non_hydro_central(tmp_path):
    """DCMod=2 paired with a non-hydro central (termica) raises ValueError."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  FAKE_ERD  1.0  1.0  2.0  100.0  50.0  2  THERMAL1\n",
    )
    mock_cp = type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {"name": "THERMAL1", "number": 99, "type": "termica", "pmax": 50.0},
                {"name": "FAKE_ERD", "number": 1000, "type": "bateria", "pmax": 50.0},
            ]
        },
    )()
    writer = BatteryWriter(ess_parser=ep, central_parser=mock_cp)

    with pytest.raises(ValueError, match="type 'termica'"):
        writer.get_regulation_reservoirs()


def test_ess_dcmod2_rejects_missing_central(tmp_path):
    """DCMod=2 paired with an unknown central raises ValueError."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  FAKE_ERD  1.0  1.0  2.0  100.0  50.0  2  UNKNOWN\n",
    )
    mock_cp = type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {"name": "FAKE_ERD", "number": 1000, "type": "bateria", "pmax": 50.0},
            ]
        },
    )()
    writer = BatteryWriter(ess_parser=ep, central_parser=mock_cp)

    with pytest.raises(ValueError, match="not found"):
        writer.get_regulation_reservoirs()


def test_ess_dcmod2_works_with_pasada_central(tmp_path):
    """DCMod=2 paired with a pasada (run-of-river) hydro central is valid.

    A pasada central has a junction and turbine but no reservoir.
    Adding a regulation reservoir to its junction correctly models
    the regulation tank: water balance at the junction sums the
    affluent inflow + reservoir extraction, and the turbine capacity
    enforces the joint power limit.
    """
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  PASADA_ERD  1.0  1.0  1.5  200.0  80.0  2  PASADA1\n",
    )
    mock_cp = type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {
                    "name": "PASADA1",
                    "number": 42,
                    "type": "pasada",
                    "pmax": 80.0,
                    "efficiency": 2.0,
                },
                {
                    "name": "PASADA_ERD",
                    "number": 900,
                    "type": "bateria",
                    "pmax": 80.0,
                },
            ]
        },
    )()
    writer = BatteryWriter(ess_parser=ep, central_parser=mock_cp)
    reservoirs = writer.get_regulation_reservoirs()

    assert len(reservoirs) == 1
    r = reservoirs[0]
    assert r["name"] == "PASADA_ERD"
    assert r["uid"] == 900
    assert r["junction"] == 42  # pasada central's junction
    assert r["emax"] == pytest.approx(200.0 * 0.0036 / 2.0)
    # mloss = 1.5 %/month → -12·ln(0.985) = 0.181364 p.u./year
    assert r["annual_standing_loss"] == pytest.approx(0.1813637, rel=1e-6)


def _erd_central_parser(turbine_ren, ess_ren=None):
    ess = {"name": "TANK_ERD", "number": 9, "type": "bateria", "pmax": 50.0}
    if ess_ren is not None:
        ess["efficiency"] = ess_ren
    return type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {
                    "name": "HYD",
                    "number": 7,
                    "type": "serie",
                    "pmax": 50.0,
                    "efficiency": turbine_ren,
                },
                ess,
            ]
        },
    )()


@pytest.mark.parametrize("turbine_ren", [0.0, -1.0, None, float("nan")])
def test_ess_dcmod2_rejects_nonpositive_production_factor(tmp_path, turbine_ren):
    """Without a turbine Rendi the MWh → hm³ conversion is undefined."""
    ep = _make_ess_parser(
        tmp_path, " 1\n  TANK_ERD  1.0  1.0  0.0  100.0  50.0  2  HYD\n"
    )
    writer = BatteryWriter(
        ess_parser=ep, central_parser=_erd_central_parser(turbine_ren)
    )
    with pytest.raises(ValueError, match="production factor"):
        writer.get_regulation_reservoirs()


@pytest.mark.parametrize(
    ("turbine_ren", "ess_ren", "expected_hm3"),
    [
        # PLP Emax 100 MWh; 1 MWh at pf MW/(m3/s) = 0.0036/pf hm3
        (1.0, None, 0.36),  # ESS Rendi absent → 1.0
        (0.25, 1.0, 1.44),
        (2.0, 1.0, 0.18),
        # ESS central Rendi 2: PLP ef is in MWh/2 → 200 MWh of energy
        (0.5, 2.0, 1.44),
    ],
)
def test_ess_dcmod2_volume_is_emax_mwh_in_hm3(
    tmp_path, turbine_ren, ess_ren, expected_hm3
):
    """Reservoir volume = Emax · Rendi_ess / Rendi_turbine · 0.0036 hm³."""
    ep = _make_ess_parser(
        tmp_path, " 1\n  TANK_ERD  1.0  1.0  0.0  100.0  50.0  2  HYD\n"
    )
    writer = BatteryWriter(
        ess_parser=ep, central_parser=_erd_central_parser(turbine_ren, ess_ren)
    )
    (r,) = writer.get_regulation_reservoirs()
    assert r["emax"] == pytest.approx(expected_hm3)
    assert r["capacity"] == pytest.approx(expected_hm3)
    assert r["emin"] == pytest.approx(0.0)


# ---------------------------------------------------------------------------
# Efficiency clamping: values > 1.0 are warned and clamped to 1.0
# ---------------------------------------------------------------------------


def test_ess_input_efficiency_clamped_to_one(tmp_path, caplog):
    """ESS with input_efficiency (nc) > 1.0 emits a warning and clamps to 1.0."""
    import logging

    # Format: Nombre nd nc mloss Emax DCMax DCMod — nc=5.23 (charge eff)
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  BAT_ALFALFAL  0.90  5.23  1.0  200.0  100.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep)

    with caplog.at_level(logging.DEBUG, logger="plp2gtopt.battery_writer"):
        bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b["input_efficiency"] == pytest.approx(1.0)
    assert b["output_efficiency"] == pytest.approx(0.90)

    # Check debug message was emitted
    warn_records = [r for r in caplog.records if "input_efficiency" in r.message]
    assert len(warn_records) == 1
    assert "5.23" in warn_records[0].message


def test_ess_efficiency_not_clamped_when_disabled(tmp_path, caplog):
    """With clamp_battery_efficiency=False, raw values pass through."""
    import logging

    ep = _make_ess_parser(
        tmp_path,
        " 1\n  BAT_X  0.90  5.23  1.0  200.0  100.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep, options={"clamp_battery_efficiency": False})

    with caplog.at_level(logging.DEBUG, logger="plp2gtopt.battery_writer"):
        bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    # Not clamped — raw value passes through
    assert b["input_efficiency"] == pytest.approx(5.23)
    assert b["output_efficiency"] == pytest.approx(0.90)

    # Debug message is still emitted
    warn_records = [r for r in caplog.records if "input_efficiency" in r.message]
    assert len(warn_records) == 1


def test_ess_output_efficiency_clamped_to_one(tmp_path, caplog):
    """ESS with output_efficiency (nd) > 1.0 emits a debug message and clamps to 1.0."""
    import logging

    # Format: Nombre nd nc mloss Emax DCMax DCMod — nd=1.50 (discharge eff)
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  BAT_TEST  1.50  0.95  1.0  200.0  100.0  0\n",
    )
    writer = BatteryWriter(ess_parser=ep)

    with caplog.at_level(logging.DEBUG, logger="plp2gtopt.battery_writer"):
        bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b["input_efficiency"] == pytest.approx(0.95)
    assert b["output_efficiency"] == pytest.approx(1.0)

    warn_records = [r for r in caplog.records if "output_efficiency" in r.message]
    assert len(warn_records) == 1
    assert "1.5" in warn_records[0].message


def test_cenbat_efficiency_clamped_to_one(tmp_path, caplog):
    """plpcenbat.dat with FPC > 1.0 emits a debug message and clamps to 1.0."""
    import logging

    # Format: NBat BatBus / BatInd BatName / NIny / InjName FPC / BatBar FPD EMin EMax
    # FPC=5.23 in injection, FPD=0.95
    bp = _make_battery_parser(
        tmp_path,
        " 1     1\n 1     BAT1\n 1\n SOLAR1     5.23\n 1     0.95     0.0     200.0\n",
    )
    writer = BatteryWriter(battery_parser=bp)

    with caplog.at_level(logging.DEBUG, logger="plp2gtopt.battery_writer"):
        bats = writer.to_battery_array()

    assert len(bats) == 1
    b = bats[0]
    assert b["input_efficiency"] == pytest.approx(1.0)
    assert b["output_efficiency"] == pytest.approx(0.95)

    warn_records = [r for r in caplog.records if "input_efficiency" in r.message]
    assert len(warn_records) == 1
    assert "5.23" in warn_records[0].message


def test_ess_dcmod2_without_dcmax_keeps_free_extraction(tmp_path, caplog):
    """DCMax 0: no flow capacity, the bounds are omitted with a warning."""
    ep = _make_ess_parser(
        tmp_path,
        " 1\n  P_ERD  1.0  1.0  0.0  200.0  0.0  2  P1\n",
    )
    mock_cp = type(
        "MockCentralParser",
        (),
        {
            "centrals": [
                {
                    "name": "P1",
                    "number": 42,
                    "type": "pasada",
                    "pmax": 80.0,
                    "efficiency": 2.0,
                },
                {"name": "P_ERD", "number": 900, "type": "bateria", "pmax": 80.0},
            ]
        },
    )()
    with caplog.at_level("WARNING"):
        r = BatteryWriter(ess_parser=ep, central_parser=mock_cp)
        reservoirs = r.get_regulation_reservoirs()
    assert reservoirs[0]["use_state_variable"] is False
    assert "fmin" not in reservoirs[0] and "fmax" not in reservoirs[0]
    assert "stays unbounded" in caplog.text
