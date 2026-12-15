# osemosys_utopia — the OSeMOSYS UTOPIA test model

UTOPIA is the test model shipped with OSeMOSYS, the open-source energy
modelling system: one region, 21 years (1990–2010), 6 time slices
(intermediate, summer and winter, day and night), 7 fuels (coal HCO,
crude OIL, diesel DSL, gasoline GSL, uranium URN, hydro HYD,
electricity ELC) and 3 service demands (residential heating RH,
lighting RL, transport TX), with 21 technologies: imports, coal /
nuclear / hydro / diesel plants, a pumped-hydro plant with a dam
(two modes), a refinery with two outputs, and the heating, lighting
and transport technologies that compete to serve the demands.  It is
the first literature validation case of GTOpt's multi-carrier
long-term expansion.

## Source and licence

- Data: `tests/utopia.txt` of
  [OSeMOSYS/OSeMOSYS_GNU_MathProg](https://github.com/OSeMOSYS/OSeMOSYS_GNU_MathProg)
  (commit ff62b5f6dac3507ce772ab4a29a397a37700413a), copied unchanged to
  [`source/utopia.txt`](source/utopia.txt).
- Licence: Apache License 2.0 ([`source/LICENSE-Apache-2.0`](source/LICENSE-Apache-2.0)).
  Copyright the OSeMOSYS contributors.  The GTOpt case
  `osemosys_utopia.json` is derived from that data by
  `scripts/osemosys2gtopt`.
- Reference results: [`reference/`](reference/) holds the result tables
  of the OSeMOSYS model (`src/osemosys.txt`) solved with GLPK 5.0
  (`glpsol -m osemosys.txt -d utopia.txt`), objective
  2.944686269e+04 M$.

## Regenerate and run

```bash
osemosys2gtopt convert source/utopia.txt -o .        # from this directory
gtopt osemosys_utopia.json
osemosys2gtopt compare output --data source/utopia.txt
```

The mapping (fuels → `CommodityNode`, ELC → `Bus`, technologies →
`CarrierProcess`, DAM → `CommodityStorage`, demands →
`CommodityDemand`, ReserveMargin → `UserConstraint`) and the cost
conventions are in
[docs/design/osemosys-mapping.md](../../docs/design/osemosys-mapping.md).

## Expected results

Upstream (`tests/test_gnu_mathprog.py` of OSeMOSYS_GNU_MathProg):

| Quantity | Value |
|----------|-------|
| Objective (total discounted cost) | 29446.86269 M$ |
| TotalTechnologyModelPeriodActivity E01 / E31 / E51 | 301.572 / 30.987 / 56.292 PJ |
| TotalTechnologyModelPeriodActivity RHE / RHO / RL1 / TXD | 204.751 / 623.699 / 184.1 / 170.895 PJ |
| NewCapacity E01 / E31 / RHE / RHO / RL1 / SRE / TXD | 2.2798 / 0.11 / 46.868 / 46.135 / 34.304 / 0.1 / 17.79 (GW; RH/RL/TX technologies in PJ/yr) |
| CapitalInvestment E01 / E31 / RHE / RHO / SRE / TXD | 2845.54 / 330 / 4218.10 / 4613.52 / 10 / 18572.76 M$ |
| AnnualEmissions CO2 / NOX | 163.517 / 170.895 Mt |

`expected.json` asserts the objective (rtol 1e-6) and key activities
and 2010 capacities from the glpsol solution; the e2e test is
`e2e_osemosys_utopia_*` (`integration_test/CMakeLists.txt`).
Imports and RIV have no GTOpt capacity (their OSeMOSYS capacity costs
nothing and is degenerate); `compare` skips their capacity rows.
