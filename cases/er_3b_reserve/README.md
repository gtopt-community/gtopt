# er_3b_reserve: 3-bus day-ahead energy and reserve dispatch

Source: M. Rodrigues, "Data for Multistage Day-Ahead Scheduling of
Energy and Reserves", IEEE DataPort, DOI
[10.21227/79ag-as92](https://doi.org/10.21227/79ag-as92), CC BY 4.0.

| File of the dataset | SHA-256 |
|---------------------|---------|
| `Datasets - Economic Dispatch.zip` | `d077a71cbe3f7bd1223e3e828b9d40ffb477bd5a34977b8db15eb9b2ed70c0ef` |

## How it was made

```bash
ercsv2gtopt "Datasets - Economic Dispatch/Dataset - 3bus system" \
  --name er_3b_reserve --reference --no-case-credential -o cases/er_3b_reserve
```

Changes made to the data:

- The dataset has no reserve requirement and no results: the case uses
  10 % of the hourly demand up and down (12 MW), priced at the
  shortage cost 1,000 \$/MW·h when short.
- One deterministic day (24 hourly blocks at the nominal demand d0 =
  120 MW).  The dataset's demand samples (S, K: the stochastic
  multistage tree) are not used.
- Reserve offer = min(Max_gen, Ramp_Limit); Redispatch_Cost is not
  used (no second stage).  The currency is not stated: \$.

## Result (HiGHS) = hand solution = reference LP

g1 100 MW, g2 20 MW, g3 0 MW; up reserve 12 MW from g2, down reserve
12 MW from g1; LMP 150 \$/MWh at every bus; up-reserve price
75 \$/MW·h, down-reserve price 50 \$/MW·h; 348,000 \$ per day.
`er_3b_reserve_reference.csv` is the independent SciPy-HiGHS LP
(`gtopt_shared.dc_reference`); gtopt matches it exactly.
