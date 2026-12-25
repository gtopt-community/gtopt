"""Build ccuc_losses_rts_negative_price.json from cases/ccuc_losses_rts.

Run from the repository root: ``python cases/ccuc_losses_rts_negative_price/make_case.py``.
"""

import json
from pathlib import Path

SRC = Path("cases/ccuc_losses_rts/ccuc_losses_rts24.json")
DST = Path(__file__).with_name("ccuc_losses_rts_negative_price.json")

data = json.loads(SRC.read_text(encoding="utf-8"))
system = data["system"]
system["name"] = DST.stem
for key in ("commitment_array", "reserve_zone_array", "reserve_provision_array"):
    system.pop(key)
gens = system["generator_array"]
last = max(g["uid"] for g in gens)
for k, bus in enumerate(("b18", "b21", "b22"), 1):
    gens.append(
        {
            "uid": last + k,
            "name": f"ren_{bus}",
            "bus": bus,
            "pmin": 0.0,
            "pmax": [[800.0 if 9 <= h <= 18 else 0.0 for h in range(1, 25)]],
            "capacity": 800.0,
            "gcost": -20.0,
        }
    )
data["options"].pop("solver_options")
data["options"]["model_options"].update(
    line_losses_mode="tangent_signed_flow",
    loss_segments=8,
    line_losses_pwl="centered",
    loss_thermal_cost=1.0,
)
DST.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")
