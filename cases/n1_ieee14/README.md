# `n1_ieee14` — IEEE 14-bus with every non-islanding branch outage

The network, costs and normal limits of
[`../ieee_14b_ori`](../ieee_14b_ori/README.md) (IEEE 14-bus, MATPOWER
`case14` topology) with an explicit N-1 list of the 19 branches whose
outage does not island a bus.  `l7_8` feeds bus 8 (g8) radially and is
left out; `ieee14_n1_auto` checks that `contingency_auto = lines` skips
it with a warning and gives the same result (§12, item 7).

MATPOWER `case14` has no emergency ratings.  The case sets synthetic
ones: **LTE = 110 %** and **STE = 125 %** of the normal limit of each
branch.

## Expected results (reference: `tools/n1_reference.py`)

| Variant | Objective | Dispatch [MW] | Binding |
|---------|----------:|---------------|---------|
| `ieee14_base` (no N-1) | 5 600.63 | g1 216.94, g3 42.06 | — |
| `ieee14_n1_ste` | **7 008.75** | g1 93.75, g2 35.25, g3 130 | `l1_2` → `l1_5` |
| `ieee14_n1_lte` | **7 177.50** | g1 82.5, g2 46.5, g3 130 | `l1_2` → `l1_5` |
| `ieee14_n1_normal` | **7 290.00** | g1 75, g2 54, g3 130 | `l1_2` → `l1_5` |
| `ieee14_n1_auto` | 7 008.75 | as `_ste` | `l7_8` skipped (islanding) |

Hand check: after `l1_2` trips, all of g1 leaves bus 1 on `l1_5`, so g1
equals the post-contingency limit of `l1_5` (75 · 1.25 = 93.75, 75 · 1.1 =
82.5, 75).  The base case equals the `ieee_14b_ori` golden (5 600.628).
Every post-contingency flow was also recomputed with pandapower
`rundcpp` on the outaged network (`reference/pandapower_check.csv`).

## Running

```bash
cd cases/n1_ieee14
gtopt ieee14_n1_ste.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case ieee14_n1_ste
```

CTest: `ctest -R '^e2e_n1_ieee14_'`.  This is the single e2e 14-bus N-1
case of the feature.
