# `emin_ramp_hydro_thermal` — emin ramp from a low initial volume

End-to-end case of `Reservoir.emin_ramp = "from_eini"`: a reservoir that
starts **below** its minimum volume while `emin` is a hard bound
(`model_options.strict_storage_emin = true`).

## Source

* **System**: the *Hydro_thermal* example of SDDP.jl
  (<https://sddp.dev/stable/examples/Hydro_thermal/>, MPL-2.0,
  O. Dowson), as a finite three-stage problem: reservoir `x ∈ [5, 15]`,
  thermal cost `1, 2, 3` in stage `t`, hydro at zero cost with production
  factor 1, demand 7.5, 1-h stages (`flow_conversion_rate = 1`, so the
  volume is in MWh-equivalent units).  Same mapping as the sibling
  e-flow case of the SDDP.jl example (Waterway `ww_turb` + `Turbine`,
  spill `ww_spill`, river reach `ww_river`).
* **Derived** (not in the source): initial volume `x0 = 2 < emin = 5`,
  and the dry inflow raised from 0 to 1 (with 0 the deliverable floor of
  the dry hydrology is `eini` itself and the `inflow` ramp is flat).  No
  published case was found with a minimum storage, an initial storage
  below it and result tables, so the results are checked against the
  independent LP `reference_lp.py` (scipy / HiGHS), written from the
  equations below and not from gtopt.

## Model

```
x_t = x_{t-1} + w_t − g_t − s_t,   x_{-1} = eini = 2
g_t + th_t = 7.5,  floor_t ≤ x_t ≤ 15,  min Σ c_t th_t
w ∈ {1, 3, 10} (dry / mid / wet, p = 1/3)
```

| File | Reservoir fields | floor_t | Result |
|------|------------------|---------|--------|
| `noramp.json` | — | 5, 5, 5 | infeasible (dry: 2 + 1 < 5) |
| `rate.json` | `emin_ramp: from_eini`, `emin_ramp_rate: 0.5` | 2.5, 3.0, 3.5 | 21.0 |
| `inflow.json` | `emin_ramp: from_eini`, `emin_ramp_mode: inflow` | 3, 4, 5 | 24.0 |
| `rate_sddp.json` | as `rate`, SDDP 3 × 3 × 3 tree (apertures) | 2.5, 3.0, 3.5 | 25.1667 / 3 (scene first_dry) |
| `inflow_sddp.json` | as `inflow`, SDDP tree | 3, 4, 5 | 28.1667 / 3 (scene first_dry) |

`rate`: `floor_t = min(emin, eini + rate · hours)`.  `inflow`: the
level rises by the scenario-minimum inflow (1 per hour, every
hydrology including the aperture sources) until it reaches `emin`.
The SDDP objectives (phase 1 of scene first_dry, incl. alpha, weighted
by the scene probability 1/3) are the tree values conditional on a dry first
stage (`reference_lp.py`, `tree_hd_by_first_stage[0]`): the per-scene
floor is the same in every scene and phase (computed once from the case
`eini`), and it is deliverable in every aperture.  No penalty or slack
column is added: the floor is the deliverable level.

## Run

```bash
python gen_case.py                 # regenerate the JSONs
python reference_lp.py > reference.json
gtopt rate.json -d out_rate        # (HiGHS)
python ../../tools/check_expected_values.py --output-dir out_rate \
    --expected expected.json --case rate
```

CTest: `e2e_emin_ramp_{rate,inflow,rate_sddp,inflow_sddp}_{solve,check}`
and `e2e_emin_ramp_noramp_infeasible` (expected to fail).
