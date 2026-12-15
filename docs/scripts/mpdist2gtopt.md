# mpdist2gtopt — MATPOWER distribution reconfiguration benchmarks

Options that name one element or a set of elements (name lists,
`NAME=VALUE` overrides, globs, unknown-name handling) follow the
[converter options convention](converter-options-convention.md).

`mpdist2gtopt` builds the published radial-distribution reconfiguration
benchmarks as gtopt LinDistFlow MIPs, solves them with gtopt and scores
the chosen configuration with an exact AC power flow
(the Newton of `gtopt_shared.acflow`) against the published optimum.

| Benchmark | System |
|-----------|--------|
| `case33bw` | Baran & Wu 33-bus, 12.66 kV feeder |
| `case69` | 69-bus feeder with its five ties |
| `case136ma` | Mantovani's 136-bus feeder |

Each case becomes a planning with
`model_options.network_model = "lindistflow"`, switchable branches and
`model_options.ldf_radiality` (the network stays a spanning tree rooted
at the substation).  The substation energy is priced and the loads are
fixed, so the objective is load plus losses.

The MATPOWER files are downloaded at run time from the pinned MATPOWER
release (8.0, BSD-3-Clause) and cached; the repository stores only the
derived `cases/ldf_recon33bw` planning (with its README).

## Installation

```bash
pip install ./scripts
mpdist2gtopt --help
```

`run` calls the compiled `gtopt` binary (`GTOPT_BIN`, `PATH` or the
build tree).  The first use of a benchmark needs network access to
fetch the MATPOWER file.

## Sub-commands

| Sub-command | What it does |
|-------------|--------------|
| `build BENCH -o FILE` | Write the gtopt planning JSON |
| `run BENCH --work DIR` | Build, solve with gtopt, score against the exact AC flow and the published optimum |
| `ac BENCH [--open B1,B2,...]` | Exact AC losses of a configuration (default: the normally open ties) |

Global option: `--cache DIR` (default `~/.cache/gtopt/matpower`).

## Build options (`build`, `run`)

| Option | Default | Meaning |
|--------|---------|---------|
| `--loss-segments N` | 32 | Segments of the piecewise P-loss model |
| `--q-loss-segments N` | 32 | Segments of the Q-loss model (`ldf_q_loss_segments`) |
| `--switchable {all,ties}` | `all` | Every branch switchable, or only the ties |
| `--rating-mva X` | 1.1 x total apparent load | Branch rating |
| `--vmin X` | case value | Override `vmin_pu` |
| `--radiality-form {scf,st_scf,mcf_st}` | `scf` | `model_options.ldf_radiality_form` |
| `--big-m {bounds,circuit}` | `bounds` | `model_options.ldf_big_m` |
| `--ac-check {off,report}` | `report` | `model_options.ldf_ac_check` |
| `--threads N` | 6 | Solver threads |

`build` also needs `-o`, `--output FILE`.  `run` adds:

| Option | Default | Meaning |
|--------|---------|---------|
| `--work DIR` | required | Work directory (`case.json`, `out/`) |
| `--solver NAME` | `highs` | LP / MIP solver plugin |
| `--json FILE` | — | Write the score as JSON |
| `--no-solve` | off | Score the existing `<work>/out` instead of solving again |

The LinDistFlow options are described in
[Planning options](../planning-options.md).

## Example

```bash
mpdist2gtopt build case33bw -o ldf_recon33bw.json \
  --ac-check off --loss-segments 16 --q-loss-segments 16 --threads 0
mpdist2gtopt run case33bw --solver highs --work recon33 --json score.json
mpdist2gtopt ac case33bw --open 7,9,14,32,37
```

For `case33bw` the MIP opens branches 7, 9, 14, 32 and 37, the
published loss-minimum configuration (139.55 kW exact AC losses).

## See also

- [Distribution expansion planning](../methods/distribution-expansion.md)
- [opendss2gtopt](opendss2gtopt.md) — OpenDSS feeders as LinDistFlow
  cases.
