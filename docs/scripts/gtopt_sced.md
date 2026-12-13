# gtopt_sced — sub-hourly re-dispatch around a solved case

`gtopt_sced` re-dispatches a solved gtopt case at intervals of 1 to 60
minutes.  It has two sub-commands:

- `gtopt_sced sced` — a rolling look-ahead security-constrained
  economic dispatch (SCED).  The commitments come from an upstream
  hourly unit-commitment run, the forecasts are resampled to the
  interval grid, and each window is one gtopt LP.  The first `binding`
  intervals of a window are kept (dispatch, LMPs, storage); the rest are
  advisory.  The window then rolls forward and the binding results
  become the next window's initial state.
- `gtopt_sced agc` — a 1-minute optimal AGC.  It moves the regulating
  units inside their regulation bands around the SCED base points to
  cancel the area control error (ACE), at the last SCED prices.  It
  solves no LP.

Field inputs (state estimator, SCADA, AGC / ACE) enter only through a
recorded measurement file.  The package opens no network connection.
The operation simulator [`gtopt_opsim`](gtopt_opsim.md) can drive the
`sced` engine in a closed loop.

## Installation

Installed with the scripts package:

```bash
pip install ./scripts
gtopt_sced --help
```

The `sced` sub-command runs the compiled `gtopt` binary (found with the
usual discovery: `GTOPT_BIN`, `PATH`, build directories) unless
`--gtopt` names one.

## How a SCED window is built

- **Commitments**: each interval gets the upstream run's
  `Commitment/status_sol` of the block that holds it, as a fixed
  status.  The commitment-only rows (min up / down, start counts) are
  dropped.  `--recommit fast|all` re-commits units instead (MIP).
- **Ramps**: the upstream `Commitment.ramp_up` / `ramp_down` [MW/h] are
  kept; `--ramps` adds or overrides rates.
- **Initial power**: the previous binding output (first window: the
  upstream output of the block that holds the start minute).
- **Storage**: `eini` is the previous binding end state.  The window end
  is coupled to the upstream trajectory (`--storage-coupling`):
  `target` sets `efin` to the upstream level, `value` makes the same
  target soft and prices the shortfall at the upstream storage dual
  (the water value), `free` leaves it open.
- **Forecasts**: every time-varying field of the case is resampled from
  the upstream blocks to the interval grid (`--resample step|linear`).
  Measurements from `--snapshots` replace the binding interval;
  `--forecast-correction persist` also biases the look-ahead by the
  same error.

A window whose LP is not optimal keeps the previous set points (the
fallback of a dispatcher that misses its deadline) and is flagged in
`intervals.csv`.

## `gtopt_sced sced` options

```text
gtopt_sced [-v] sced CASE --upstream-out DIR --out DIR [options]
```

`-v, --verbose` (before the sub-command) enables verbose logs.

| Option | Default | Meaning |
|--------|---------|---------|
| `CASE` | — | Upstream planning JSON |
| `--upstream-out DIR` | required | Output directory of the solved upstream case |
| `--solve-upstream` | off | Solve the upstream case into `--upstream-out` first |
| `--interval-minutes N` | 5 | Interval length [min], a divisor of 60 |
| `--horizon N` | 12 | Intervals per window |
| `--binding N` | 1 | Binding intervals per window |
| `--far-minutes N` | — | Coarse look-ahead interval [min] after the near horizon |
| `--far-count N` | 0 | Number of coarse look-ahead intervals |
| `--start-minute M` | 0 | Start of the first window |
| `--steps N` | 1 | Windows to roll |
| `--resample {step,linear}` | `step` | Forecast resampling to the interval grid |
| `--storage-coupling {target,value,free}` | `value` | Window-end storage coupling |
| `--forecast-correction {none,persist}` | `none` | Bias the look-ahead by the measured error |
| `--scenario-index N` | 0 | Upstream scenario to follow |
| `--ramps CSV` | — | Ramp rates, columns `name,ramp_up,ramp_down` |
| `--ramp-unit {mw_per_min,mw_per_h}` | `mw_per_min` | Unit of `--ramps` |
| `--snapshots CSV` | — | Recorded measurement stream (see below) |
| `--warm-basis` | off | Warm-start each window from the previous basis (dual simplex) |
| `--recommit {off,fast,all}` | `off` | `off`: fixed upstream schedule (LP); `fast`: re-commit units with min up / down <= `--fast-start-hours` (MIP); `all`: every unit |
| `--fast-start-hours H` | 1 | Min up / down limit of a fast-start unit |
| `--recommit-on-shortfall [MW]` | off (1e-3 when given bare) | Solve the LP SCED; re-solve a window as a fast-start MIP only when it leaves more than MW unserved in its binding intervals, or fails |
| `--work-dir DIR` | `<out>/steps` | Where the per-window cases are written |
| `--out DIR` | required | Result directory |
| `--gtopt BIN` | discovered | gtopt binary |
| `--solver NAME` | gtopt default | LP solver plugin passed to gtopt |
| `--set KEY=VALUE` | — | Extra `gtopt --set` for every window (repeatable) |

Outputs in `--out`, one CSV per table: `intervals.csv` (one row per
binding interval, with the solve status), `dispatch.csv`
(`minute,generator,mw`), `lmp.csv` (`minute,bus,lmp`) and
`storage.csv`.

## `gtopt_sced agc` options

```text
gtopt_sced agc --sced-out DIR --units CSV --snapshots CSV --out CSV
```

| Option | Default | Meaning |
|--------|---------|---------|
| `--sced-out DIR` | required | Result directory of a `sced` run (reads `dispatch.csv`, `lmp.csv`) |
| `--units CSV` | required | Regulating units: `name,reg_up,reg_down,ramp_mw_min[,offer,pf,pmin,pmax]` |
| `--snapshots CSV` | required | Measurement stream with `ace` rows |
| `--mode {economic,participation}` | `economic` | Allocation by price order or by participation factor `pf` |
| `--profile {ramp,step}` | `ramp` | Base-point profile between SCED intervals |
| `--minutes M` | 1 | AGC step [min] |
| `--out CSV` | required | Set-point table |

## Measurement stream

`--snapshots` is a long-form CSV (optionally `.gz`) with the columns
`minute,kind,name,value`.  `kind` is one of `demand`, `gen_avail`,
`gen_mw`, `status`, `offer` or `ace`.  Rows with the same `minute` form
one snapshot.

## Example

```bash
# 5-min SCED over two hours (24 windows of 12 intervals, 1 binding)
gtopt_sced sced case.json --upstream-out output --solve-upstream \
  --interval-minutes 5 --horizon 12 --steps 24 --out sced_out

# 1-min AGC on the SCED base points
gtopt_sced agc --sced-out sced_out --units agc_units.csv \
  --snapshots measurements.csv --out agc_setpoints.csv
```

## See also

- [gtopt_opsim](gtopt_opsim.md) — closed-loop operation simulator that
  drives this engine.
- [Unit commitment](../unit-commitment.md) — the upstream hourly UC.
