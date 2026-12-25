# er_ieee300_reserve: 300-bus day-ahead energy and reserve dispatch

Source: M. Rodrigues, "Data for Multistage Day-Ahead Scheduling of
Energy and Reserves", IEEE DataPort, DOI
[10.21227/79ag-as92](https://doi.org/10.21227/79ag-as92), CC BY 4.0.
The 300-bus system is derived from the IEEE 300-bus test case (300
buses, 411 branches, 69 units); the dataset does not name it.

| File of the dataset | SHA-256 |
|---------------------|---------|
| `Datasets - Economic Dispatch.zip` | `d077a71cbe3f7bd1223e3e828b9d40ffb477bd5a34977b8db15eb9b2ed70c0ef` |

## How it was made

```bash
ercsv2gtopt "Datasets - Economic Dispatch/Dataset - 300 bus system" \
  --name er_ieee300_reserve --reference --no-case-credential \
  -o cases/er_ieee300_reserve
```

Changes made to the data: as `cases/er_3b_reserve` (10 % up / down
reserve, one deterministic day, reserve offer = min(Max_gen, Ramp_Limit)
(Ramp_Limit = Max_gen for every unit), no redispatch stage, \$).
Load 23,847.65 MW, capacity 36,077 MW.

## Result (HiGHS) vs the reference LP

12,965,559.15 \$ per day; up-reserve price 8.748 \$/MW·h, down-reserve
price 2.071 \$/MW·h; LMP 17.01-47.20 \$/MWh (congested).  Against the
independent SciPy-HiGHS LP (`er_ieee300_reserve_reference.csv`): max
deviation 5.5e-5 MW in generation, 4.8e-5 MW in flows, 3.7e-6 \$/MWh in
LMPs, 2.3e-7 \$/MW·h in reserve prices.  The dataset and its paper
publish no numbers for this case.
