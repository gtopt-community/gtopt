# bound_check_4b — bound inversions caught at load time

4-bus case (IEEE 4-bus topology) carrying two data errors of the kind
that make a converted operational case infeasible only after a long LP
build (synthetic units and values):

- `g_thermal_1`: a PLP-style `pmin` schedule (30 MW every block,
  `Generator/pmin.csv`) against a `pmax` schedule that takes the unit
  out of service in blocks 3–4 (`Generator/pmax.csv`, 0 MW).
- `uc_g_thermal_2`: a `must_run` commitment with `pmin` 26 MW on a
  generator of capacity / `pmax` 25 MW (`initial_power` 27 MW).

With the default `sanity_options.bound_check = strict` gtopt names both
units and exits with code 2 before any LP is built; with
`--set sanity_options.bound_check=warn` it reports them and goes on
(`--lp-only` then builds the LP).  Registered in
`integration_test/CMakeLists.txt` as `cli_bound_check_4b_*`.
