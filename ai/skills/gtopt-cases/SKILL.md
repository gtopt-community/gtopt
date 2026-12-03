---
name: gtopt-cases
description: List, fetch, build, validate and run gtopt cases - bundled examples, the public gtopt-cases repository, conversions from PLP, PLEXOS, pandapower/MATPOWER and PSS/E, and new cases derived from existing ones. Use when the user wants to run a case, get a case, convert data, change a case, or check a case before solving.
---

# gtopt cases

Cases live in `cases/<name>/` of the workspace, each with a
`README.md` and a `provenance.yml`.

## Bundled examples

The installer copies `c0`, `ieee_4b_ori`, `ieee_9b` and `ieee_14b` into
`cases/`. Run one from its folder:

```bash
cd cases/ieee_9b
gtopt ieee_9b.json -d output
cat output/solution.csv        # status_name "optimal", obj_value
```

`run_gtopt <case dir>` wraps the solver with pre- and post-checks and a
progress view (`run_gtopt --help`).

## Real systems: gtopt-cases

The public repository `gtopt-community/gtopt-cases` has cases built
from data published by system operators (Australia, Chile, Guatemala,
Ireland, Peru, Poland) and benchmark systems, **inputs only, AS IS**.

```bash
git clone https://github.com/gtopt-community/gtopt-cases
```

Read its `README.md`, `DISCLAIMER.md` and `LICENSING.md` and the case
README before running. Some cases are fetched from the publisher on
demand (`tools/get_case.py fetch <case>` in that repository); their data
are not redistributed, so never commit them to a shared repository.

## Convert from other tools

| Source | Command |
|--------|---------|
| PLP (`plp*.dat`) | `plp2gtopt -i <plp dir> -o <out dir>` |
| PLEXOS (XML / bundle) | `plexos2gtopt -i <bundle> -o <out dir>` |
| pandapower / MATPOWER | `pp2gtopt -f <net.json>` or `--matpower <case.m>`, `-o <case.json>`; `pp2gtopt --list-networks` lists built-in networks |
| PSS/E RAW | `psse2gtopt --raw <case.raw> -o <out dir>` |
| PSR SDDP | `sddp2gtopt --help` |

Each converter has `--help`; the gtopt docs (`docs/scripts/`) describe
them. Write the command, converter version (`<tool> --version` where
available) and date into `provenance.yml`.

## Derive a new case

1. Copy: `cp -r cases/ieee_9b cases/ieee_9b_solar100`, rename the JSON.
2. Edit the JSON (or the Parquet inputs) for the change, for example a
   new generator element with `pmax` 100 on a bus.
3. Write `provenance.yml`: base case, what changed, why, date.
4. Validate, then solve, then compare with the base
   (`gtopt_compare_runs <base out> <new out>`; skill `gtopt-results`).

Options can also change per run without editing the file:
`gtopt case.json --set model_options.use_single_bus=true`.

## Validate before solving (cheap first)

```bash
gtopt_check_json case.json            # structure and references
gtopt_check_json --info case.json     # size: elements, blocks, stages
gtopt case.json --lp-only             # build the LP, do not solve
gtopt_diagram case.json --format svg -o topology.svg   # network picture
```

Report problems by element name and field. For a large case, estimate
memory and time from `--info` and warn the user before solving. Never
put a timeout on a solve.

After solving, `gtopt_check_output <case dir>` checks the results
(unserved load, balance, congestion, prices).

## Data licences

Operator data are linked and downloaded by the case-prep scripts, not
copied into shared repositories, unless the source allows it. Ask before
sending any case data outside the machine.
