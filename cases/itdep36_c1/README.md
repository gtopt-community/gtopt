# itdep36_c1 — integrated T&D expansion, 36-node system (reduced)

A reduced instance of the 36-node test system of G. Muñoz-Delgado, J.
Contreras, J. M. Arroyo, A. Sánchez de la Nieta, M. Gibescu,
*Integrated transmission and distribution system expansion planning
under uncertainty*, IEEE Trans. Smart Grid 12(5), 2021
(doi:10.1109/TSG.2021.3071385): a Garver-based 6-node DC transmission
system with two 15-node LinDistFlow distribution systems, no DG.

It keeps the longest operating condition of each season for the 3
demand-growth scenarios (12 blocks of the 420), so its optimum is not
the paper's (the full case reproduces Table II; see
`docs/methods/distribution-expansion.md`, *Benchmark: integrated T&D
expansion*).  The MIP has 28 binaries: 8 transmission circuits
(disjunctive KVL), 10 feeder replacements (`Line.replaces`) and 10 new
feeders, with `ldf_radiality`, the mixed DC/LinDistFlow model, the box
MVA limits (`mva_polygon_sides = 4`) and an investment-budget user
constraint.

Input data: electronic companion of N.-U.-R. Chowdhury, G.
Muñoz-Delgado, N. Alguacil, J. Contreras, Zenodo,
doi:10.5281/zenodo.16452440, CC BY 4.0.  Generated with

```bash
opendss2gtopt-bench-itdep -o . --conditions 1 --name itdep36_c1
gtopt itdep36_c1.json -d out
```

`output/` holds the golden solution checked by the e2e test.

The case sets `solver_options.mip_gap = 1e-9` (added to the generated
JSON by hand) so every MIP solver proves
the same optimum: 101 254 889.088 $ (HiGHS 1.16 and CPLEX 22.1.1 agree
to 1e-14; at the default 1e-4 gap they stop 3e-6 apart).  The golden
`output/solution.csv` holds only the objective, because the feeder plan
is degenerate across solvers.
