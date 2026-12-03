# `n1_textbook` — 3-bus LODF example and PJM 5-bus with N-1

Literature cases for preventive N-1 branch contingencies (validation plan,
docs/analysis/security_constrained_dispatch.md §10, tier 2).

## Sources

* **`tri3`**: the line-outage distribution factor (LODF) of Wood &
  Wollenberg [1], ch. 7 (linear sensitivity factors), on a 3-bus triangle
  with equal reactances, so every number can be done by hand.
* **`pjm5`**: the PJM 5-bus system of Li & Bo [2] as distributed in
  MATPOWER / PowerModels.jl `case5` (same data as
  [`../pm_case5_asym`](../pm_case5_asym/README.md), branch angle limits not
  used).  The source has rate A = rate B = rate C, so the normal, LTE and
  STE limits coincide.

## Hand calculation (`tri3`)

Buses b1 (g1: 600 MW, 10 \$/MWh), b2 (g2: 600 MW, 50 \$/MWh), b3 (load
450 MW); three lines of x = 0.1.  `l1_2`: normal 200, LTE 250, STE 300;
`l1_3`, `l2_3`: 500 MW, no emergency rating (the post-contingency limit
falls back to normal, §12).

* PTDF of a 1 → 3 transfer: 2/3 on `l1_3`, 1/3 on `l1_2` and `l2_3`.
* LODF of the `l1_3` outage on `l1_2`:
  Φ(1-2, 1-3) / (1 − Φ(1-3, 1-3)) = (1/3) / (1 − 2/3) = **1**: after `l1_3`
  trips, all of g1 flows on `l1_2`.
* N-1 with STE: g1 ≤ 300, g2 = 150, cost 10·300 + 50·150 = **10 500**
  (without N-1: g1 = 450, **4 500**).  LMP b2 = b3 = 50, b1 = 10.

## Expected results (reference: `tools/n1_reference.py`)

| Variant | Objective | Dispatch | Binding (contingency → line) |
|---------|----------:|----------|------------------------------|
| `tri3_base` | 4 500.00 | g1 450 | — |
| `tri3_n1` (STE) | **10 500.00** | g1 300, g2 150 | `l1_3` → `l1_2` |
| `pjm5_base` | 17 479.90 | Alta 40, Park City 170, Solitude 323.49, Brighton 466.51 | — (= PowerModels DCP, `pm_case5_asym`) |
| `pjm5_n1` | **22 869.60** | Alta 40, Park City 170, Solitude 464.04, Sundance 85.96, Brighton 240 | `l1_4` → `l4_5`, `l1_5` → `l4_5` |

`pjm5_n1`: the loss of `l1_5` or `l1_4` pushes Brighton's output onto
`l4_5` (240 MW), so Brighton drops from 466.5 to 240 MW and the expensive
Sundance unit starts.  The reference CSVs list every post-contingency
flow, limit, rating used, loading and dual
(`reference/<variant>_post_contingency.csv`) and the dispatch and LMPs
(`reference/<variant>_dispatch.csv`).

## Running

```bash
cd cases/n1_textbook
gtopt tri3_n1.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case tri3_n1
```

CTest: `ctest -R '^e2e_n1_(tri3|pjm5)_'` (skipped until the binary has
`model_options.contingency_mode`).

## References

[1] A. J. Wood, B. F. Wollenberg, G. B. Sheblé, *Power Generation,
Operation, and Control*, 3rd ed., Wiley, 2014, ch. 7.
[2] F. Li, R. Bo, "Small test systems for power system economic
studies," IEEE PES General Meeting, 2010,
DOI [10.1109/PES.2010.5589973](https://doi.org/10.1109/PES.2010.5589973).
