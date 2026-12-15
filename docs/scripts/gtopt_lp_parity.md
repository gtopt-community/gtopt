# gtopt_lp_parity — PLP vs gtopt Phase-LP Parity Report

Compares the LP that PLP (the Fortran SDDP of the CEN) builds for one
(stage, scenario) with the LP gtopt builds for the same phase, **class by
class**.  Both inputs are CPLEX-LP-format dumps.  Every column and row is
assigned to a model class (`generation`, `bus_balance`, `kirchhoff`,
`reservoir_balance`, ...) and the tool reports, per class and per side:

- counts: columns or rows, distinct elements, matrix nonzeros;
- bounds: fixed (`lb = ub`), fixed at zero, free, boxed, lower only, upper
  only, and the *active* (not fixed) columns;
- ranges: min / max absolute objective and matrix coefficients, row
  senses (`=`, `<=`, `>=`, ranged), rows with a nonzero RHS, rows without
  any column;
- the differences `gtopt - PLP` of every count for the classes found on
  both sides, and which coefficient ranges differ;
- what does not map: classes found on one side only and names without a
  class (listed by signature with their count, never dropped);
- issues: integer / binary / semi-continuous / SOS / PWL / indicator
  content, a quadratic objective, commitment elements, or too many
  unclassified names.  An SDDP phase LP must be a continuous LP without
  commitment elements.

It needs no solver.  Parsing a 2-5 MB LP file takes about one second.

For the modelling background of the two formulations see
[PLP vs gtopt LP Comparison](../lp-comparison.md).

---

## Usage

```bash
gtopt_lp_parity PLP_LP GTOPT_LP [options]

gtopt_lp_parity 01-f1P-026-01-00.lp gtopt_s1_p26_i0.lp
gtopt_lp_parity plp.lp gtopt.lp --strict                 # exit 1 on any issue
gtopt_lp_parity plp.lp gtopt.lp -q --json parity.json --csv parity.csv
gtopt_lp_parity plp.lp.gz gtopt.lp.zst --markdown parity.md
gtopt_lp_parity before.lp after.lp --left-dialect gtopt  # gtopt vs gtopt
```

| Option | Effect |
|--------|--------|
| `--json FILE` | Whole report: both summaries, every class, unclassified signatures, issues |
| `--csv FILE` | One row per class: `plp_*` / `gtopt_*` statistics and `diff_*` |
| `--markdown FILE` | The printed tables as GitHub-flavoured Markdown |
| `--strict` | Exit 1 when the report has an issue |
| `--min-classified PCT` | Minimum share of classified columns and of rows (default 99 %); below it is an issue |
| `--limit N` | Unclassified signatures printed per side (default 20; `--json` has all) |
| `--left-dialect`, `--right-dialect` | Naming tables of each file: `plp` or `gtopt` (default `plp`, `gtopt`) |
| `-q`, `--quiet` | Do not print the tables |

Exit codes: `0` report written, `1` issues found with `--strict`, `2`
unreadable or malformed input (or a missing `zstandard` module for a
`.zst` file) or an output file that cannot be written.  Issues are always
printed on stderr.  Output files are written atomically.

Where the dumps come from: PLP's LP dump of the stage, and gtopt's
`--lp-debug` LP files (see [usage](../usage.md)).  Compare the same stage,
scenario and iteration: the cuts differ between iterations.

---

## Output

The printed report has these sections:

| Section | Content |
|---------|---------|
| Summary | Columns, rows, nonzeros and the classified share of each side |
| Columns by class | `n`, elements, active columns, nonzeros, `d* = gtopt - PLP`, status |
| Column bounds and coefficient ranges | `fixed/fixed at 0/free/boxed/lower only/upper only`, objective and matrix ranges, `ranges` flag |
| Rows by class | `n`, nonzeros, senses `E/L/G/R`, nonzero RHS, empty rows, matrix range, `ranges` flag, status |
| Classes on one side only | With the reason when the table has one |
| Unclassified names | Name or row signatures with their count |
| Notes | Known modelling differences of the mapped classes |
| Issues | What `--strict` fails on |

`status` is `match`, `differs`, `plp_only` or `gtopt_only`.  A class is a
`match` only when every count is equal: for columns the count, elements,
active columns, nonzeros, each bound kind and the columns with an
objective coefficient; for rows the count, elements, nonzeros, each sense,
the rows with a nonzero RHS and the empty rows.  `--csv` and `--json` hold
each difference (`diff_*`).

The `ranges` flag lists the ranges whose min or max absolute value differs
by more than 1e-6 (relative): `obj`, `coef` (matrix), `rhs`; `=` means
none.  It is informational and does not change the status: PLP and gtopt
scale the objective and some columns differently.

A ranged row (`lo <= row <= hi`) counts under `R` and has a nonzero RHS
when either limit is nonzero.  Bounds and row limits of 1e20 or more in
absolute value are infinite (solvers write "no bound" as 1e20 or 1e30).

Counts are per LP, so a class that is per block on one side and per
stage on the other differs by the number of blocks (e.g. the reservoir
balance: PLP one per stage, gtopt one per block).  The `elem` column
(distinct element ids; a name without an index is one element) is the
comparable figure there.

---

## How names are classified

A *name key* is the LP name without its indices:

| LP name | Key |
|---------|-----|
| PLP `g12_3` | `gN_N` |
| PLP `l35fp2_1` | `lNfpN_N` |
| gtopt `generator_generation_12_51_26_136` | `generator_generation` |
| gtopt `line_flowp_seg_35_51_26_136_2` | `line_flowp_seg` |

The mapping lives in three data tables of
`scripts/gtopt_lp_parity/_classes.py`:

- `COLUMN_CLASSES`: parity class ← PLP keys and gtopt keys (regular
  expressions matched against the whole key);
- `ROW_CLASSES`: the same for rows whose name carries a class (gtopt);
- `ROW_RULES`: for rows without one (PLP names its rows `cN`).  A row is
  classified from the classes of its columns; the first matching rule
  wins.

| Rule | Row contains |
|------|--------------|
| `kirchhoff` | bus angles, and only line flows besides |
| `bus_balance` | generation or line flows, and only turbine flows / load besides |
| `battery_energy_balance` | battery energy, and only battery columns |
| `hydro_balance` | turbine flow and spill, and only hydro columns |
| `reservoir_balance` | reservoir volume with extraction or spill |
| `optimality_cut` | the future-cost column |
| `irrigation` | any irrigation column (after the rules above) |

(The table in the code is the reference; it has a few more rules.)

The forbidden classes are matched first: every name of the gtopt classes
`commitment`, `simplecommitment` and `linecommitment` (status, startup,
shutdown, logic, ...) is a commitment element, also when it is relaxed
to a continuous 0..1 column, and no other pattern can claim it.

A gtopt name of a known element class (`generator_...`, `line_...`,
`reservezone_...`) that no table entry lists is reported as a class of
its own on the gtopt side.  Anything else is *unclassified* and listed
with its key (columns) or the keys of its columns (rows).

To support a new name, add its key to the table entry of its class (or
add an entry); to support a new PLP row shape, add a `RowRule`.

---

## Python API

```python
from gtopt_lp_parity import compare

report = compare("plp.lp", "gtopt.lp")       # -> ParityReport
print(report.ok, report.issues)
for cls in report.of_kind("row"):
    print(cls.name, cls.status, cls.diff())  # {'count': .., 'nnz': ..}
balance = report.get("row", "bus_balance")
print(balance.plp.count, balance.gtopt.count)
print(report.plp.unclassified_rows)          # signature -> count
```

`read_lp(path)` returns the parsed `LpModel` (columns with bounds and
objective, rows with terms, integrality sections) for other analyses.

---

## Limits

- Classification is by name.  PLP `g` covers thermal, renewable, failure
  (unserved energy) and battery-discharge units; they are one class.
- Classes are compared by counts, bound kinds and ranges, not element by
  element: element ids are not the same on both sides for every class.
- The LP reader handles linear models as CPLEX, HiGHS, CLP and gtopt
  write them, including ranged rows (`-1 <= x + y <= 2`) and columns on
  the right-hand side (`x + y >= z`, moved to the left).  Duplicate
  columns of a row are summed and zero coefficients dropped.  A quadratic
  objective is only detected; quadratic rows are an error.  A row without
  a label must start on its own line.
