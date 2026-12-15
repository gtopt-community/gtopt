# pncp_sic2006_2m — CNE OSE2000 node-price base, SIC October 2006, two months

The OSE2000 database the CNE published for the node-price process
(precio de nudo de corto plazo) of October 2006, SIC
(`Archivos_OSE2000_PNudo_SIC_Oct06_def.rar`,
<https://www.cne.cl/wp-content/uploads/2015/07/Archivos_OSE2000_PNudo_SIC_Oct06_def.rar>;
public CNE document, no licence stated), converted by `ose2gtopt` and
cut to its first two monthly stages (October and November 2006) and
hydrology 1, solved as one monolithic LP.  178 buses, 216 lines (DC with
losses), 149 generators, 25 reservoirs, 2 blocks per month.

## How it was built

```bash
unrar x Archivos_OSE2000_PNudo_SIC_Oct06_def.rar sic_oct06/
ose2gtopt convert "sic_oct06/Archivos OSE2000/Dat_Base" -o pncp_sic2006_2m \
  --name pncp_sic2006_2m --min-volume-cost 50000 \
  --method monolithic --last-stage 2006-11 --simulations 1
```

then the Parquet inputs moved to `pncp_sic2006_2m/` (`input_directory`),
`output_directory = "output"`, `output_format = "csv"`.

Regenerated on 2026-12-10 with the current `ose2gtopt`; the Parquet
inputs and the system are unchanged, two model options changed, and
the objective moved from 35,113,495.11 USD to 34,336,769.17 USD:

- `spill_om_cost` = 0.1 USD/hm³ (before: unset, gtopt's default
  1 USD/hm³): the converters now write the spill O&M tie-break
  explicitly;
- `demand_fail_cost` = 332.752 USD/MWh (before: 501.229 USD/MWh): the
  global VOLL is now the cheapest failure segment of the OSE2000
  database (every demand still carries its own failure-segment
  curve).

Regenerated again on 2026-12-10 with `--falla-segments first`, the new
`ose2gtopt` default: every demand's `fail_segments` is now one segment,
100 % of the load at the first failure unit's cost (332.752 USD/MWh),
instead of the four-unit curve (5 % / 5 % / 10 % / 80 % at 332.752 /
370.831 / 477.775 / 501.229 USD/MWh, now `--falla-segments all`).  The
Parquet inputs and every other field are unchanged.  The case has no
unserved energy, so the objective stays 34,336,769.17 USD (HiGHS and
CPLEX).

Regenerated again on 2026-12-10 (`fix/ose2gtopt-unlimited-line-overflow-cost`):
the 167 unlimited lines (OSE2000 `LinFMax` = F, `loss_envelope` = their
rating `LinPotMax`) now carry `loss_overflow_cost` = 0.1 USD/MWh
(`--unlimited-line-loss-overflow-cost`).  Before, their loss above the
rating was priced at gtopt's default, the `demand_fail_cost`: 15 lines
run above their rating (Araña 066 -> Rapel 066 up to 54.6 MW on a 15 MW
rating, the Santiago 110 kV ring up to 1.9x), about 4.6 GWh of overflow
loss at 332.752 USD/MWh, which made the objective move with the VOLL
although no demand goes unserved.  OSE2000 lets those flows through
without penalty.  Objective: 34,336,769.17 USD -> 32,800,152.52 USD,
now independent of `demand_fail_cost` (HiGHS and CPLEX agree).

Regenerated again on 2026-12-10 (`fix/equivalent-line-overflow-eps`,
owner decision: a line without a limit is a line without a limit,
without losses, with one flow variable): the 175 unlimited lines
(`LinFMax` = F; 167 of them lossy before) are gtopt's unlimited line, no
`tmax` and `line_losses_mode = none` (one free signed flow column per
block, no loss rows; KVL still holds on their reactance).  Parquet
inputs and the other elements unchanged.  Objective 32,800,152.52 USD
-> 31,122,890.76 USD (-1.68 M USD, the losses of those lines; HiGHS 1.16
and CPLEX agree), still independent of `demand_fail_cost` and with no
unserved energy; Araña 066 -> Rapel 066 carries up to 51 MW (15 MW
rating).
`--legacy-profile ose2000` (or `--unlimited-line-loss-envelope`) keeps
the previous lossy model.

## What the tests check (HiGHS 1.16 goldens)

`expected.json` (ctest `e2e_pncp_sic2006_2m_*`):

- objective 31,122,890.76 USD (rtol 1e-6; HiGHS and CPLEX agree)
  with the options `ose2gtopt` writes: `model_options.spill_om_cost`
  = 0.1 USD/hm³, `demand_fail_cost` = 332.752 USD/MWh and the unlimited
  lines lossless (see above);
- the bar-to-bar price structure: `Bus/balance_dual` of Diego de
  Almagro 220, Quillota 220 and Alto Jahuel 220 over Polpaico 220 in
  each month, Polpaico 220 and Diego de Almagro 220 themselves (sum of
  the two blocks, USD/MWh), and Charrua 220 / Puerto Montt 220 almost
  zero (the south spills water in October and November 2006).

`scripts/gtopt_node_price/tests/test_pncp_sic2006_e2e.py` (pytest,
`integration`, needs `GTOPT_BIN`) solves the case and runs
`gtopt_node_price` on it: no unserved energy, the expected nodal
marginal cost of Diego de Almagro 220 (45.71 / 45.79 USD/MWh in October
/ November, thermal units set it) and the two-month basic energy price
(PBE) of four bars.

A monolithic run of two months has no value for the water left at the
end, so these prices are far below the published OSE2000 expected
marginal costs of the same months (`Sal/BarSisCMgEta.csv`, an SDDP over
48 hydrologies): the case tests the conversion and the post-processing,
not the price level.  Solve time: under 2 s (HiGHS).
