# `emission_cap_window` — a CO₂ budget per window of stages

Four one-hour stages with a CO₂ cap of 50 t per window of two stages
(`EmissionZone.cap_window = 2`).  The zone carries the running total of
the window's emissions (`EmissionZone/cumulative`) and binds it at the
last stage of each window, so the stage-1 headroom can be used in
stage 2.  Linear program.

## Source

Written for GTOpt.  The unit test
[`test/source/test_emission_cap_window.cpp`](../../test/source/test_emission_cap_window.cpp)
builds the same system, solves it monolithic and with SDDP (one stage
per phase, cuts on the cumulative-emissions state) and compares it with
the equivalent `AllowancePool`.

## System

| Element | Data |
|---|---|
| `d1` | 10, 50, 10, 50 MW in stages 1–4 |
| `dirty` | 10 $/MWh, 1 tCO₂/MWh |
| `clean` | 100 $/MWh, no emissions |
| zone `z` | `cap` 50 t per window, `cap_window` 2 (stages 1–2, 3–4) |

## Results

Each window needs 60 MWh and may emit 50 t: `dirty` runs 50 MWh and
`clean` 10 MWh, i.e. 50·10 + 10·100 = 1500 $ per window, objective
**3000 $**.  Which stage of a window takes the clean MWh is a tie (HiGHS
puts it in the first stage: `dirty` 0 + 50 MW, cumulative emissions 0,
50, 0, 50 t); the total reaches 50 t at each window's end and restarts
in stage 3.  The cap rows of stages 2 and 4 have dual
100 − 10 = 90 $/t (`EmissionZone/cap_dual` −90).  With a per-stage cap of 25 t instead the stage-1
headroom is lost and the objective is 5700 $.

## Run

```bash
cd cases/emission_cap_window
gtopt emission_cap_window.json --output-directory results --write-out all
```

The SDDP variant: add four one-stage phases and `--set method=sddp`.
