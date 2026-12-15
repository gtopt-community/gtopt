"""Pure run-of-river (pasada) centrals that receive water get a junction.

PLP has no water balance row for a ``pasada`` central (its flow column is
bounded by its own inflow only), so plp2gtopt used to emit it as a
flow-turbine -- or, with zero own inflow, as a plain generator free up to
``PotMax`` -- and sent a plpfilemb filtration aimed at it to a synthetic
drain.  A pasada fed by a filtration, an extraction or the ``SerHid`` /
``SerVer`` of another central now gets its own junction + turbine, so its
generation is bounded by the water it receives (Colombia: PRADO4 below
PRADO's filtration, 0.498 MW/(m3/s) x 4.84 m3/s = 2.41 MW, not 3.1 MW).
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from plp2gtopt.junction_writer import water_receiving_pasadas
from plp2gtopt.tech_detect import detect_technology

from .test_cov_junction_writer import _TWO, _convert, _filemb


def _by_name(system: dict[str, Any], key: str) -> dict[str, dict[str, Any]]:
    return {str(e["name"]): e for e in system.get(key, [])}


def _cnfce_ror(afluen: float, ser_hid_turbine_a: int = 0) -> str:
    """``plp_hydro_4b`` plpcnfce.dat with HydroRoR's Afluen / TurbineA SerHid."""
    return f"""\
# Archivo de configuracion de las centrales (plpcnfce.dat)
# Num.Centrales  Num.Embalses Num.Serie Num.Fallas Num.Pas.Pur. Num.BAT
     5            1           1         1          1            0
# Interm Min.Tec. Cos.Arr.Det. FFaseSinMT EtapaCambioFase
  F      F        F            F          00
# Caracteristicas Centrales
# Centrales de Embalse
                                                  IPot MinTec  Inter   FCAD    Cen_MTTdHrz Hid_Indep  Cen_NEtaArr Cen_NEtaDet
    1 'LakeA'                                        1    F       F       F       F              F          0           0
          PotMin PotMax VertMin VertMax
             0.0  100.0   000.0   000.0
           Start   Stop ON(t<0) NEta_OnOff
             0.0    0.0 F       0               Pot.           Volumen    Volumen    Volumen    Volumen  Factor
          CosVar  Rendi  Barra Genera Vertim    t<0  Afluen    Inicial      Final     Minimo     Maximo  Escala EmbCFUE
             0.0  1.000      1      2      0    0.0  0030.0     600.0      500.0      100.0     1200.0  1.0E+6       T
# Centrales Pasada Serie
                                                  IPot MinTec  Inter   FCAD    Cen_MTTdHrz Hid_Indep  Cen_NEtaArr Cen_NEtaDet
    2 'TurbineA'                                     1    F       F       F       F             F          0           0
          PotMin PotMax VertMin VertMax
             0.0  100.0   000.0   000.0
           Start   Stop ON(t<0) NEta_OnOff
             0.0    0.0 F       0
          CosVar  Rendi  Barra SerHid SerVer    t<0  Afluen
             0.0  1.000      1      {ser_hid_turbine_a}      0    0.0  0000.0
# Centrales Pasada Pura
                                                  IPot MinTec  Inter   FCAD     Cen_MTTdHrz Hid_Indep  Cen_NEtaArr Cen_NEtaDet
    3 'HydroRoR'                                     1    F       F       F        F              F          0           0
          PotMin PotMax VertMin VertMax
             0.0   50.0   000.0  9999.0
           Start   Stop ON(t<0) NEta_OnOff
             0.0    0.0 F       0
          CosVar  Rendi  Barra SerHid SerVer    t<0  Afluen
             0.0  0.498      2      0      0    0.0  {afluen:07.1f}
# Centrales Termicas y de Falla
                                                  IPot MinTec  Inter   FCAD    Cen_MTTdHrz Hid_Indep  Cen_NEtaArr Cen_NEtaDet
    4 'Thermal1'                                     1    F       F       F       F              F          0           0
          PotMin PotMax
             0.0  200.0
           Start   Stop ON(t<0) NEta_OnOff
             0.0    0.0 F       0
          CosVar  Rendi  Barra SerHid SerVer    t<0  Afluen
            50.0  1.000      2      0      0    0.0  0000.0
                                                  IPot MinTec  Inter   FCAD    Cen_MTTdHrz Hid_Indep  Cen_NEtaArr Cen_NEtaDet
    5 'Falla1'                                       1    F       F       F       F              F          0           0
          PotMin PotMax
             0.0 9999.0
           Start   Stop ON(t<0) NEta_OnOff
             0.0    0.0 F       0
          CosVar  Rendi  Barra SerHid SerVer    t<0  Afluen
         500.0  1.000      1      0      0    0.0  0000.0
"""


_CONST_FILT = [(0.0, 0.0, 4.84)]


def _assert_junction_turbine(system: dict[str, Any], name: str) -> None:
    """``name`` has a junction and a turbine drawing from it, no flow-turbine."""
    junctions = _by_name(system, "junction_array")
    assert name in junctions
    turbines = [t for t in system["turbine_array"] if t["name"] == name]
    assert len(turbines) == 1
    assert turbines[0]["junction_a"] == name
    assert "flow" not in turbines[0]
    assert turbines[0]["production_factor"] == pytest.approx(0.498)


def test_zero_inflow_pasada_takes_the_filtration(tmp_path: Path) -> None:
    """PRADO4 case: Afluen 0, no aflce, fed only by a filtration."""
    files = {
        "plpcnfce.dat": _cnfce_ror(afluen=0.0),
        "plpfilemb.dat": _filemb([("LakeA", _CONST_FILT, "HydroRoR")]),
    }
    system = _convert(tmp_path, files)
    _assert_junction_turbine(system, "HydroRoR")
    # The filtration ends in the pasada's junction, not in a drain.
    filt = [w for w in system["waterway_array"] if w["name"].startswith("filt_")]
    assert [w["junction_b"] for w in filt] == ["HydroRoR"]
    assert not any(j["name"].endswith("_filt_ocean") for j in system["junction_array"])
    # No own inflow: no Flow, so the turbine gets only the filtration.
    assert "HydroRoR" not in _by_name(system, "flow_array")
    # The unused filtration may still spill (the junction drains).
    assert _by_name(system, "junction_array")["HydroRoR"]["drain"] is True


def test_pasada_with_inflow_keeps_it_on_its_junction(tmp_path: Path) -> None:
    """A pasada with own inflow AND a filtration sums both on its junction."""
    files = {
        "plpcnfce.dat": _cnfce_ror(afluen=15.0),
        "plpfilemb.dat": _filemb([("LakeA", _TWO, "HydroRoR")]),
    }
    system = _convert(tmp_path, files)
    _assert_junction_turbine(system, "HydroRoR")
    flow = _by_name(system, "flow_array")["HydroRoR"]
    assert flow["junction"] == "HydroRoR"
    assert flow["discharge"] == pytest.approx(15.0)
    # Exactly one Flow / Turbine per uid (no flow-turbine duplicate).
    assert [f["name"] for f in system["flow_array"]].count("HydroRoR") == 1


def test_pasada_fed_by_ser_hid(tmp_path: Path) -> None:
    """TurbineA discharges (SerHid) into the pasada HydroRoR."""
    files = {"plpcnfce.dat": _cnfce_ror(afluen=0.0, ser_hid_turbine_a=3)}
    system = _convert(tmp_path, files)
    _assert_junction_turbine(system, "HydroRoR")
    upstream = next(t for t in system["turbine_array"] if t["name"] == "TurbineA")
    assert upstream.get("junction_b") == "HydroRoR"


def test_pasada_without_received_water_stays_flow_turbine(tmp_path: Path) -> None:
    """No filtration / SerHid / extraction into it: unchanged flow-turbine."""
    files = {
        "plpcnfce.dat": _cnfce_ror(afluen=15.0),
        "plpfilemb.dat": _filemb([("LakeA", _TWO, "TurbineA")]),
    }
    system = _convert(tmp_path, files)
    turbine = next(t for t in system["turbine_array"] if t["name"] == "HydroRoR")
    assert turbine.get("flow") == "HydroRoR"
    assert "HydroRoR" not in _by_name(system, "junction_array")


class _Parser:
    """Minimal CentralParser stand-in for ``water_receiving_pasadas``."""

    def __init__(self, centrals: list[dict[str, Any]]) -> None:
        self.centrals = centrals
        self.centrals_of_type: dict[str, list[dict[str, Any]]] = {}
        for c in centrals:
            self.centrals_of_type.setdefault(c["type"], []).append(c)


class _Seepages:
    def __init__(self, seepages: list[dict[str, Any]]) -> None:
        self.seepages = seepages


class _Extracs:
    def __init__(self, extracs: list[dict[str, Any]]) -> None:
        self.extracs = extracs


def _central(
    number: int, name: str, ctype: str, bus: int = 1, ser_hid: int = 0
) -> dict[str, Any]:
    return {
        "number": number,
        "name": name,
        "type": ctype,
        "bus": bus,
        "ser_hid": ser_hid,
        "ser_ver": 0,
    }


def test_water_receiving_pasadas_sources_and_filters() -> None:
    parser: Any = _Parser(
        [
            _central(1, "DAM", "embalse", ser_hid=2),
            _central(2, "ROR_HID", "pasada"),
            _central(3, "ROR_FILT", "pasada"),
            _central(4, "ROR_EXT", "pasada"),
            _central(5, "ROR_NOBUS", "pasada", bus=0),
            _central(6, "ROR_SOLO", "pasada"),
            _central(7, "ROR_SELF", "pasada", ser_hid=7),
        ]
    )
    filemb: Any = _Seepages(
        [
            {"embalse": "DAM", "central": "ROR_FILT"},
            {"embalse": "DAM", "central": "ROR_NOBUS"},
            {"embalse": "DAM", "central": "GHOST"},
        ]
    )
    extrac: Any = _Extracs([{"name": "DAM", "downstream": "ROR_EXT"}])
    got = water_receiving_pasadas(parser, filemb, extrac)
    assert got == {"ROR_HID", "ROR_FILT", "ROR_EXT"}
    # Only the hydro-routed pasadas (not solar / wind profile ones).
    assert water_receiving_pasadas(
        parser, filemb, extrac, eligible_names={"ROR_FILT"}
    ) == {"ROR_FILT"}
    assert water_receiving_pasadas(None) == set()
    dam_only: Any = _Parser([_central(1, "DAM", "embalse")])
    assert water_receiving_pasadas(dam_only) == set()


@pytest.mark.parametrize(
    ("plp_type", "name", "expected"),
    [
        ("termica", "AGUAFRESCA", "thermal"),
        ("termica", "ENAP_ACONCAGUA", "thermal"),
        ("termica", "SAN_GREGORIO", "thermal"),
        ("termica", "MINIHIDRO_X", "thermal"),
        ("termica", "SOLAR_X", "solar"),
        ("pasada", "AGUAFRESCA", "hydro_ror"),
        ("pasada", "MINIHIDRO_X", "hydro_small"),
    ],
)
def test_termica_never_typed_hydro_by_name(
    plp_type: str, name: str, expected: str
) -> None:
    """A PLP termica has no water model: no ``hydro_*`` label from its name."""
    assert detect_technology(plp_type, name, auto_detect=True) == expected


def test_zero_cost_small_termica_is_renewable_hydro(tmp_path: Path) -> None:
    """AGUAFRESCA-like termica (CosVar 0, small): ``renewable:hydro``."""
    text = _cnfce_ror(afluen=15.0).replace("'Thermal1'", "'AGUAFRESCA'")
    text = text.replace(
        "            50.0  1.000      2      0      0    0.0  0000.0",
        "             0.0  1.000      2      0      0    0.0  0000.0",
    )
    text = text.replace("             0.0  200.0", "             0.0    4.7")
    files = {"plpcnfce.dat": text}
    system = _convert(tmp_path, files, auto_detect_tech=True)
    gen = _by_name(system, "generator_array")["AGUAFRESCA"]
    assert gen["type"] == "renewable:hydro"
    assert "AGUAFRESCA" not in _by_name(system, "turbine_array")
