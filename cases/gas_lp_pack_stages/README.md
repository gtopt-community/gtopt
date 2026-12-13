# gas_lp_pack_stages — line pack carried across stages

The [`gas_lp_pack`](../gas_lp_pack/README.md) case (one 80 km pipe with
line pack, a city peak in hour 3) with its four hourly blocks cut into
four one-hour stages of one phase.  Linear program.

## Source

Written for GTOpt from `cases/gas_lp_pack/gas_lp_pack.json`: the same
system, every per-block schedule split per stage.  The unit test
[`test/source/test_gas_linepack_stages.cpp`](../../test/source/test_gas_linepack_stages.cpp)
checks the same property on an 8-hour variant in 1, 2 and 4 stages,
cyclic and open.

## Results

The line pack is a stock: each stage starts from the previous stage's
closing pack and the horizon closes with at least `linepack_ini`, so
cutting the horizon into stages does not change the model.  The
objective is gas_lp_pack's **271755.08 $** (to 1e-6 relative).

Before the stage chain was fixed every stage restarted from
`linepack_ini` and closed at it, so the pack built before the peak could
not be carried into the peak stage.

## Run

```bash
cd cases/gas_lp_pack_stages
ulimit -c unlimited
gtopt gas_lp_pack_stages.json
```
