# gas_dewolf_belgium_lng — Belgian network with Zeebrugge as an LNG terminal

**Pending**: needs `LngTerminal.gas_node` (branch
feat/lng-terminal-gas-node).  Until it lands, gtopt rejects these files
and their pytest cases skip; they are not registered in CTest yet.

## Source

The network, data and published optimum of
[`../gas_dewolf_belgium`](../gas_dewolf_belgium/README.md) (De Wolf &
Smeers 2000; MINLPLib / GAMS `gastrans`).  In that network Zeebrugge is
the LNG import terminal (Bakhouya & De Wolf: the Algerian gas "comes in
LNG form at the Zeebrugge terminal"); the paper models it as a supply of
8.870–11.594 Mm³/d at 2.28 \$/MBTU.

## Model

The Zeebrugge `GasSupply` is replaced by an `LngTerminal` with
`gas_node: Zeebrugge`:

- `regas_factor` 0.6 km³ of gas per m³ of LNG (1 m³ LNG ≈ 600 Sm³);
- `sendout_min` / `sendout_max` 615.97 / 805.14 m³ LNG/h (the paper's
  8.870 / 11.594 Mm³/d);
- LNG bought as one continuous spot cargo (≤ 25 000 m³) at the paper's
  price per m³ of gas: `spot_cost = 2.28e-3 $/km³ × 0.6 = 1.368e-3`
  \$/m³ LNG;
- tank 0–400 000 m³ (illustrative, not binding), empty at the start.

| File | Change | Expected objective |
|------|--------|--------------------|
| `gas_dewolf_belgium_lng.json` | spot LNG only | 89.08584 (published) |
| `gas_dewolf_belgium_lng_stock.json` | + delivered cargo of 12 000 m³ LNG (7.2 Mm³ of gas, sunk cost) | 89.08584 − 2.28 × 7.2 = 72.66984 |

The first reproduces the published optimum through the LNG path (same
price, same send-out range); the second checks that gas already in the
tank (sunk cost, zero marginal value here) is sent out before any
2.28 \$/MBTU supply.
