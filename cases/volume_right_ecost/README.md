# `volume_right_ecost` — VolumeRight `ecost` charged once per stage

End-to-end check of `VolumeRight.ecost_mode`.  PLP charges the Maule
Invernada economy cost (`EconInvernCosto`, `genpdmaule.f:529`,
`FO(vmdeif) = FVol · EconInvernCosto`) once per stage on the stage-end
economy volume.  gtopt does the same with `ecost_mode = "per_stage"`, the
VolumeRight default; `"per_block"` keeps the legacy charge on every
block's volume (N charges per N-block stage).

## Data

| | |
|---|---|
| network | 1 bus, demand 10 MW, `g1` 10 \$/MWh (20 MW) |
| time | 1 stage, 3 blocks of 1 h, 2 h, 3 h (6 h) |
| volume right | `vr_econ`: eini 4 hm³, emax 4 hm³, fmax 0 m³/s (frozen at 4 hm³), `ecost` 100 \$/hm³ |

Derived values:

* energy cost: 10 MW × 6 h × 10 \$/MWh = 600 \$;
* `per_stage`: 100 \$/hm³ × 4 hm³ (end stock) = 400 \$ → **1000 \$**;
* `per_block`: 3 blocks × 100 \$/hm³ × 4 hm³ = 1200 \$ → **1800 \$**;
* the per-block volume is 4 hm³ in each block (`energy_sol` sum 12 hm³).

## Cases

| JSON | `ecost_mode` | objective |
|---|---|---|
| `per_stage.json` | `per_stage` | 1000 \$ |
| `per_block.json` | `per_block` (legacy) | 1800 \$ |
| `default.json` | unset (= `per_stage`) | 1000 \$ |

Run: `gtopt per_stage.json`; checked by
`tools/check_expected_values.py` against `expected.json`
(CTest `e2e_vre_<case>_{solve,check}`).
