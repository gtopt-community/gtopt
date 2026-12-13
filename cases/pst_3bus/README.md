# `pst_3bus` — controllable phase-shifting transformer (literature case)

Validation case of `Line.phase_shift_mode = "controllable"`: the DC-OPF
optimises the angle of a phase-shifting transformer (PST) within a
range.

## Source

The three-bus network of Kirschen and Strbac, *Fundamentals of Power
System Economics*, Wiley 2004, §6.3.2, Table 6.3, Table 6.4 and
Fig. 6.12 (doi [10.1002/0470020598](https://doi.org/10.1002/0470020598);
2nd ed. 2018, §5.3.2).  The worked example is reproduced in the
Kirschen–Tesfatsion slides, slides 52–68,
<https://faculty.sites.iastate.edu/tesfatsi/archive/econ458/tesfatsion/OPFTransConstraintsLMP.KS6.1-6.3.2.9.pdf>.

The book has no PST.  No small published DC-OPF case reports an
optimal PST angle with full data and linear costs (we checked Verboomen
et al. 2005/2008, Lima et al. 2003 and Santos & Steinke 2023).  This
case therefore adds a PST in series with line 1-2 of the published
system and derives its effect by hand, below.  The no-PST variant
reproduces the published optimum; the PST variants are checked against
the hand derivation and an independent scipy/HiGHS LP.

## System

| Element | Data |
|---------|------|
| Loads | bus 1: 50 MW; bus 2: 60 MW; bus 3: 300 MW |
| Generators | A (bus 1): 140 MW, 7.5 \$/MWh; B (bus 1): 285 MW, 6 \$/MWh; C (bus 2): 90 MW, 14 \$/MWh; D (bus 3): 85 MW, 10 \$/MWh |
| Lines | 1-2: x = 0.2 p.u., 126 MW; 1-3: x = 0.2 p.u., 250 MW; 2-3: x = 0.1 p.u., 130 MW |

Reactances are on 100 MVA (the book only uses their ratios): gtopt's
`reactance` with `V = 1` is `x / 100` [rad/MW].  No losses.

## Files

| File | PST on line 1-2 |
|------|-----------------|
| `pst_3bus_fixed.json` | none (the published case) |
| `pst_3bus.json` | controllable, \|φ\| ≤ 0.1 rad (5.7296°) |
| `pst_3bus_wide.json` | controllable, \|φ\| ≤ 30° |

## Results

Sign convention (gtopt = MATPOWER): `f12 = (θ1 − θ2 − φ)/x12`, so φ > 0
reduces the 1→2 flow.  The PST drives a loop flow 1→3→2→1 of
φ/(x12 + x13 + x23) = φ/0.5 p.u. = 200 MW per rad.

| Case | Cost \$/h | A / B / C / D [MW] | φ | f12 / f13 / f23 [MW] | LMP 1 / 2 / 3 [\$/MWh] |
|------|-----------|--------------------|---|----------------------|------------------------|
| no PST (published, eq. 6.58–6.62) | 2835.00 | 50 / 285 / 0 / 75 | — | 126 / 159 / 66 | 7.50 / 11.25 / 10.00 |
| \|φ\| ≤ 0.1 rad | 2710.00 | 100 / 285 / 0 / 25 | 0.1 rad (bound) | 126 / 209 / 66 | 7.50 / 11.25 / 10.00 |
| \|φ\| ≤ 30° | 2647.50 | 125 / 285 / 0 / 0 | any in [0.15, 0.23] rad | 126 / 234 / 66 at φ = 0.15 rad | 7.50 / 7.50 / 7.50 |

With the bounded range, 0.1 rad adds 20 MW of loop flow; the remaining
10 MW of the 30 MW overload of the economic dispatch is relieved by D at
0.4 MW of line 1-2 flow per MW of D, i.e. 25 MW.  The angle bound is
binding; its dual (the reduced cost of the PST angle,
`Line/phase_shift_angle_cost`) is −1250 \$/h per rad = −21.82 \$/(deg·h):
one more rad adds 200 MW of loop flow, which saves 500 MW of D at
(10 − 7.5) \$/MWh.  With the wide range the unconstrained economic
dispatch of the book (eq. 6.28, 2647.50 \$/h) is restored; the angle is
not unique (any φ in [8.59°, 13.18°] keeps lines 1-2 and 1-3 within
their limits), so only cost, dispatch and prices are checked.

The C++ test `Controllable PST - Kirschen-Strbac 3-bus literature case`
(`test/source/test_line_phase_shifter.cpp`) checks all three files under
both KVL forms (`node_angle`, `cycle_basis`); the e2e test
`e2e_pst_3bus_*` compares the `pst_3bus.json` outputs with the goldens in
`output/` (HiGHS).

## Running

```bash
cd cases/pst_3bus
gtopt pst_3bus.json --output-directory results --write-out all
```

The PST angle is in `results/Line/phase_shift_angle_sol_s0.csv`
[degrees] and its marginal value in
`results/Line/phase_shift_angle_cost_s0.csv` [\$/(deg·h)].
