# `n1_rts24` — IEEE RTS-96 (one area) with RTS-GMLC emergency ratings

Area 1 (buses 101–124, 38 branches) of the IEEE Reliability Test System
[1] as updated in RTS-GMLC [2] v0.2.3, which publishes **Cont / LTE /
STE ratings** per branch.  The data are **not redistributed**:

```bash
python tools/n1_cases.py --case n1_rts24     # downloads into ~/.cache/gtopt/n1_rts24
```

writes `rts24_*.json` here (git-ignored); `expected.json` and
`reference/` are committed.

## Conversion (`tools/n1_cases.py::rts24`)

* branch X and the Cont / LTE / STE ratings, all scaled by **0.8** so that
  N-1 binds (with the published ratings at peak load no N-1 row is
  binding except around the radial bus 107);
* dispatchable units (CT, CC, STEAM, NUCLEAR, HYDRO) at PMax, pmin 0 (an
  LP snapshot, no commitment), linear cost = fuel price × HR_avg_0 /
  1000 + VOM; PV / wind / storage / synchronous condenser left out;
* bus loads at the peak (`MW Load`), 2 850 MW; shedding 1 000 \$/MWh.
* N-1 list: every branch except `A11` (107–108), whose outage islands
  bus 107.

## Expected results (reference: `tools/n1_reference.py`)

| Variant | Objective | Binding |
|---------|----------:|---------|
| `rts24_base` | 72 237.52 | — |
| `rts24_n1_ste` | 72 237.52 | none: STE never binds |
| `rts24_n1_lte` | 72 237.52 | none |
| `rts24_n1_normal` | **75 484.52** | `A11` (bus 107 export) under every outage; `A23` (114–116) after `A7` / `A26` |

The `rts24_n1_normal` optimum is not unique (several units can swap
output at equal cost), so `expected.json` pins its objective and the
values that are unique on the optimal face only; the binding list above
is that of the reference solution (`reference/`), not a golden.

The STE and LTE ratings of RTS-GMLC are generous (10–25 % above Cont),
so the N-1 cost appears only with the normal rating, which is the
NTSyCS Art. 5-30 point of the `ntsycs_ste_15min` case on a real system.
No published DC N-1 SCED objective exists for this exact data set; a
UnitCommitment.jl cross-check is future work (Julia is optional).

## Running

```bash
cd cases/n1_rts24
gtopt rts24_n1_normal.json --output-directory results --write-out all
python3 ../../tools/check_expected_values.py --output-dir results \
  --expected expected.json --case rts24_n1_normal
```

## References

[1] C. Grigg et al., "The IEEE Reliability Test System-1996," IEEE
Trans. Power Syst. 14(3), 1999,
DOI [10.1109/59.780914](https://doi.org/10.1109/59.780914).
[2] C. Barrows et al., "The IEEE Reliability Test System: a proposed 2019
update," IEEE Trans. Power Syst. 35(1), 2020,
DOI [10.1109/TPWRS.2019.2925557](https://doi.org/10.1109/TPWRS.2019.2925557);
data <https://github.com/GridMod/RTS-GMLC/tree/v0.2.3/RTS_Data>.
