# ac_check_garver_qinv — reactive investment from voltage deficits

The [ac_check_garver](../ac_check_garver/README.md) case (Garver 6-bus,
continuous circuits, two stages, three blocks each, same AC data) with
the AC check derating the plan instead of only reporting it:

| Option | Value |
|--------|-------|
| `ac_check` | `derate` (20 iterations) |
| `ac_check_loss_update` | `loss_factors` |
| `ac_check_voltage_rows` | `true` |
| `ac_check_voltage_row_cost` | 1e6 \$/p.u.h (soft rows) |
| `ac_check_reactive_candidates` | `true` |
| `ac_check_reactive_invest` | `true` |

The case has no reactive device besides the generators.  With
`ac_check_reactive_invest = false` the soft voltage rows of the low
blocks keep a deficit (nothing can raise |V| at b2 / b4 / b5): the plan
pays the 1e6 \$/p.u.h penalty and stage 2, block 1 ends at 0.80 p.u.
With it, each row left with a deficit gets a switched capacitor at its
bus with the largest ∂|V|/∂Q, priced at
`ac_check_reactive_candidate_cost` (2000 \$/MVAr-year when 0) over the
stage's hours, and the LP is re-solved:

```bash
gtopt ac_check_garver_qinv.json --solver highs --output-directory output
```

Results (HiGHS 1.16 and CPLEX 22.1 give the same plan):

| Run | Objective [\$] | V min .. V max [p.u.] |
|-----|----------------|------------------------|
| report only ([ac_check_garver](../ac_check_garver/README.md)) | 303,636,315 | 0.88 .. 1.05, block 4 AC-infeasible |
| derate, no reactive investment | 1,231,036,947 | 0.80 .. 1.05 (voltage deficits paid) |
| derate + `ac_check_reactive_invest` | 279,091,504 | 0.95 .. 1.05 on all six blocks (20 iterations, gap 0.58 MW) |

Built support (`ac_check_reactive_invest_s0_p0.csv`):

installed (new) MVAr; a bank persists, stage 2 adds its increment:

| Bank | Stage 1 [MVAr] | Stage 2 [MVAr] |
|------|----------------|----------------|
| b2 | 49.3 (49.3) | 95.8 (46.5) |
| b4 | 37.6 (37.6) | 69.6 (32.0) |
| b5 | 23.7 (23.7) | 69.2 (45.6) |

The derated objective is below the report-only plan because the
`loss_factors` update replaces the DC loss model's losses (about three
times the AC ones here) with the AC losses.
