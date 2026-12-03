#!/usr/bin/env python3
"""Stressed IEEE 118 variant for the reactive calibration (`ac_check_calibrate`).

From ../ac_check_ieee118_tep/ac_check_ieee118_tep.json: |V| band tightened to 0.95-1.05 p.u. at the load buses
(0.94-1.05 at the generator buses: case118 holds b76 at vset 0.943),
switched capacitor candidates (5 MVAr steps, 3000 $/MVAr-yr) at every load
bus without a generator, and three reserve zones by bus number (assumed:
1-39 + 113-117, 40-76 + 116, 77-112 + 118) with a provision per generator.
The zones carry no reactive field: `ac_check_calibrate_zones = reserve`
(default) gives each a calibrated reactive requirement and attaches the
banks of its buses.  Writes ac_check_ieee118_calibrate.json.
"""

import json
from pathlib import Path


def zone_of(bus: int) -> int:
    if bus <= 39 or bus in (113, 114, 115, 117):
        return 1
    if bus <= 76 or bus == 116:
        return 2
    return 3


here = Path(__file__).parent
case = json.loads(
    (here.parent / "ac_check_ieee118_tep" / "ac_check_ieee118_tep.json").read_text()
)
system = case["system"]
system["name"] = "ac_check_ieee118_calibrate"
gen_buses = {g["bus"] for g in system["generator_array"]}
for b in system["bus_array"]:
    # generator buses keep 0.94: case118 holds b76 at vset 0.943
    b["vmin_pu"], b["vmax_pu"] = (0.94 if b["uid"] in gen_buses else 0.95), 1.05
load_buses = sorted({d["bus"] for d in system["demand_array"]} - gen_buses)
system["capacitor_array"] = [
    {
        "uid": k,
        "name": f"cap_b{b}",
        "bus": b,
        "capacity": 0,
        "expcap": 1,
        "expmod": 100,
        "capmax": 100,
        "annual_capcost": 3000,
        "q_step": 5,
        "switched": True,
        "vmin_pu": 0.95,
        "vmax_pu": 1.05,
    }
    for k, b in enumerate(load_buses, start=1)
]
buses = [b["uid"] for b in system["bus_array"]]
system["reserve_zone_array"] = [
    {"uid": z, "name": f"z{z}", "buses": [b for b in buses if zone_of(b) == z]}
    for z in (1, 2, 3)
]
system["reserve_provision_array"] = [
    {
        "uid": g["uid"],
        "name": f"{g['name']}_q",
        "generator": g["uid"],
        "reserve_zones": [zone_of(g["bus"])],
    }
    for g in system["generator_array"]
]
mo = case["options"]["model_options"]
mo |= {
    "ac_check_calibrate": "voltage",
    "ac_check_iterations": 10,
    "ac_check_shunt_control": True,
    # pinned so the golden does not track the global default
    "loss_segments": 4,
}
(here / "ac_check_ieee118_calibrate.json").write_text(json.dumps(case, indent=1) + "\n")
