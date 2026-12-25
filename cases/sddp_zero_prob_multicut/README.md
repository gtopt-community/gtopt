# `sddp_zero_prob_multicut` — a scene with probability 0 under multicut

`sddp_hydro_3phase` (one reservoir, a hydro and a thermal unit, three
phases of 24 hourly blocks) with two scenes: scene `scene_p0` has a
wetter inflow (20 per hour) and probability 0, scene `scene_p1` is the
original case (inflow 10 per hour) with probability 1.  The cut sharing
is `multicut`.

Under multicut every scene-LP carries one future-cost column per scene,
priced at the owning scene's probability.  The zero-probability scene
must price its columns 0: it then adds nothing to the lower bound, and
the converged bounds are those of `sddp_hydro_3phase`,
LB = UB = 323 100 (`golden_iter50.json`).

## Source

Written for GTOpt.

## Running

```bash
cd cases/sddp_zero_prob_multicut
gtopt sddp_zero_prob_multicut.json --set output_directory=results \
  --set sddp_options.max_iterations=50
```
