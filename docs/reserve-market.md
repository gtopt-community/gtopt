# Reserve Market

`ReserveMarket` models a day-ahead reserve (ancillary services) auction on
top of the reserve model (`ReserveZone`, `ReserveProvision`).  The element
is the **offer book**; how it clears is chosen by engine options.  Without
a `ReserveMarket` element nothing changes: the LP is the same as before.

The LP formulation is in
[Mathematical Formulation §5.9 bis](formulation/mathematical-formulation.md#59-bis-reserve-market-offer-book-priority-pay-as-bid).

## 1. Concepts

| Term | gtopt meaning |
|------|---------------|
| service | one direction (`up` "+", `dn` "−") of one `ReserveZone` |
| configuration | a unit that may bid: a `Generator` (and its `ReserveProvision`), one technology |
| reserve variable | the provision column `r` of that `ReserveProvision` (one per direction, shared by every zone of the provision) |
| bidder | a configuration with a kept offer in (service, offer block) |
| non-bidder | every other provision of the zone |
| offer block | a clock-hour range of the auction day (CEN: B1 00–06, B2 06–10, B3 10–17, B4 17–21, B5 21–24) |
| θ | cap per technology and service |
| δ | operator margin on the non-pivotal cap (confidential, separate input) |

## 2. The offer book (`system.reserve_market_array`)

The book is a normal gtopt input.  Each table is an inline JSON array or,
through `<table>_table`, an input table read from
`<input_directory>/ReserveMarket/<name>.parquet` (CSV and compressed
variants as for every input table).  Tables are recorded in the run
manifest (`input_table`), so they are hashed, and a signed run policy pins
them with `input_sha256` like any other input file.  There is no book
specific hash or signature.

| Member | Type | Meaning |
|--------|------|---------|
| `uid`, `name`, `active`, `description` | | standard |
| `rules` | `"generic"` (default) \| `"cen"` | operator rule profile |
| `auction_day`, `bases_version`, `resolution_ids` | text | header (provenance) |
| `start_hour` | number | clock hour of the first block of the horizon (default 0) |
| `block_array` | `{name, start_hour, end_hour}` | offer blocks (generic; default one block `ALL`; `cen` fixes five) |
| `service_array` | `{name, reserve_zone, direction, gamma?, min_mw?, market_id?}` | services; `gamma` = activations per hour of a "−" service priced per MW per event; `min_mw` = minimum award |
| `participant_array` / `participant_table` | `{name, group}` | participants and business group |
| `configuration_array` / `configuration_table` | `{name, participant, generator, reserve_provision?, technology, status?, nominal_capacity?, market_id?}` | units; `status` = `in_force` (default), `testing`, `unavailable`, `not_in_force` |
| `capacity_array` / `capacity_table` | `{configuration, service, enabled?, max_mw, limitation?, available?, day?}` | Ō = `max_mw − limitation`: the computed availability, the quantity of a price-only offer |
| `theta_array` / `theta_table` | `{technology, service, theta}` | caps θ |
| `offer_array` / `offer_table` | `{configuration, service, block, price, day?, mw?}` | price-only offers (default); `mw` only with `offer_quantity_source = "offer"` ([offer quantity](#offer-quantity-offer_quantity_source)) |
| `pivotal_array` / `pivotal_table` | `{service, block, group, day?}` | optional pivotal flags; replace the computed RSI3 for that (service, block) |
| `raw_offer_table` | table name | raw bidder offers (section 7), joined through `market_id`; exclusive with `offer_array` / `offer_table` |

### Offer quantity (`offer_quantity_source`)

Where the quantity of an offer comes from:

- **`availability`** (default; CEN SSCC): offers are **price only**.
  The quantity is the computed availability Ō of the configuration's
  capacity row, derated per hour by `d = min(1, gub/P_nom)` and bounded
  by the provision column and the unit's operating range:
  `a = min(Ō·d, c·ub, c·(gub − pmin))`.  An offer needs a capacity row
  of its day; an `mw` on an offer (or an `mw` column in a raw table) is
  an error naming the option.
- **`offer`** (other markets): every offer carries `mw`, the **maximum**
  it offers in each hour of its block and day; it is divisible, not a
  fixed quantity.  The award satisfies
  `0 ≤ award ≤ min(mw, Ō·d, c·ub, c·(gub − pmin))`; without a capacity
  row the Ō term drops (the model's availability and the provision
  bound remain).  Different blocks of one day may offer different MW.
  The eligibility (`no_capacity` when the quantity is 0) and the RSI3
  offered quantity use `min(mw, Ō)`.

All-or-nothing (block) offers are not modelled; the offered MW is a
divisible maximum.

### Per-day books (`day`)

A multi-day horizon (e.g. a 168 h week) can carry a different book per
auction day.  Offers, capacities and pivotal flags take an optional
integer `day`: the 0-based auction day of the market's day partition,
`day = floor((start_hour + t) / 24)` with `t` the hours from the start of
the horizon (the `day` column of the audit files).  With `start_hour` 0
a week starting on Monday has days 0 (Monday) to 6.  Tables take an
optional integer `day` column.

- A row **without** `day` applies to every day (the behaviour of a
  one-day book; fully backward compatible).
- An offer with `day = d` exists only on day d: it is audited, capped
  and cleared only there, and it gets its stage-1 cost, offer bound and
  priority-cut term only in the hours of day d.  On the other days the
  unit is a non-bidder.  Nothing is created for out-of-scope days (no
  column fixed at 0).
- A capacity row with `day = d` replaces the unscoped row of the same
  (configuration, service) on day d.  An unscoped offer on a day without
  any capacity row is discarded on that day (`no_capacity`).
- The pivotal flags of day d are its own rows plus the unscoped ones.
- RSI3, the caps and the per-day audit use only the offers in scope on
  that day.
- Checks: `day < 0`, a day outside the horizon, two offers of the same
  (configuration, service, block) on the same day (an unscoped offer
  overlaps every day), duplicate capacity per (configuration, service,
  day), a scoped offer without a capacity row for its day.

`reserve_market_options.offer_time_scope` (default `true`) switches the
scope on; `false` ignores every `day` field (each row applies to every
day, as before per-day books) and warns when a row carries one.

The day index (not a date) is used because it is the partition the
engine already computes RSI3 and the caps on, it needs no calendar and
it is what a raw per-day offer table expands into.

Engine choices are **not** members of the book: a book with
`priority_rhs`, `clearing_rule` or `delta_*` fails the strict JSON parse.

### Content checks (errors: the case does not run)

- unknown service, block, configuration, participant or zone; a
  non-existent generator / provision;
- duplicate service, participant, configuration, capacity, θ or offer;
- negative or non-finite price, θ, capacity; `available ≠ max − limitation`;
- a participant without group, a configuration without technology, a
  technology without θ for a service it bids in, a unit declared with two
  technologies;
- `rules: "cen"`: prices with more than two decimals, a "−" service
  without `gamma`, a "+" service with `gamma`, other blocks than the five
  CEN blocks;
- a service on a zone direction with a plane-based (dynamic) requirement.

Warning: `min_mw` above the available capacity (never awardable).

## 3. Caps, RSI3 and the audit

Per (auction day, service, offer block): the eligible offers (in force,
enabled, quantity > 0: Ō, or min(mw, Ō) with `offer_quantity_source =
"offer"`) are summed by business group; `RSI3 = (Q − Q_top3) / Req`
with `Req` the largest hourly requirement of the block within that day.
The auction day is `floor(clock hour / 24)` (clock hour = `start_hour` +
stage start + block offsets).  As in the Bases SSCC v7 (one auction per
operating day N, processed on N−1; Paso 1 "para cada bloque de subasta de
cada subcategoría"), RSI3 and the caps are recomputed for every day of a
multi-day horizon, so the pivotal set and the removed offers can differ
from day to day.  *Assumption:* `Req` is the largest hourly requirement of
the block in that day; the requirement used in the formula is defined by
CNE Res. Ex. 443/2020, pending confirmation.  When `RSI3 < 1` the three
largest groups are pivotal and capped at θ; every other offer at
`VMres = θ·(1 + cap_margin) + δ`.  An offer above its cap is **removed**
(it then clears as a non-bidder).  Unlike the operator, gtopt reports
every decision:

These market tables are CSV files written by Arrow (a name with a comma
or a quote is quoted, an empty cell is an empty field); the offer audit
reaches offers × days rows (~850k a year for a CEN-size book).

- `ReserveMarket/<market>_offer_audit` (internal, contains δ): one row
  per (day, offer) with price, θ, δ, VMres, RSI3, pivotal, cap, decision
  (`kept` / `removed` / `discarded`; offers scoped to another day have no
  row for that day) and reason (`pivotal_gt_theta`,
  `nonpivotal_gt_vmres`, `status_<status>`, `not_enabled`, `no_capacity`);
- `ReserveMarket/<market>_public_summary`: per (day, service, block) offered
  MW, requirement, counts and the pivotal groups only of blocks with
  removed offers (no δ).  With sealed inputs the offered MW is bidder
  data, sealed like a price: it leaves the public summary for
  `<market>_offered_mw` (sealed);
- a log WARNING with the counts per day and (service, block).

## 4. Engine options (`options.reserve_market_options`)

| Option | Default | Meaning |
|--------|---------|---------|
| `clearing_rule` | `hard_priority` | how bidders get priority (below) |
| `priority_rhs` | `committed` | `hard_priority` only: `committed` (A = Σ Ō·d·u) or `constant` (A = Σ Ō·d) |
| `epsilon` | 0.1 | ε [$/MW·h] of the stage-1 reserve cost |
| `bid_cost` | `scaled` | `hard_priority` bidder cost: `scaled` = ε·b/T_max, `price` = b |
| `semicontinuous` | true | model `min_mw` with a binary per column and hour |
| `settlement` | true | run the stage-2 pay-as-bid settlement (monolithic; SDDP / cascade skip it with a warning) |
| `settlement_nonbidder_cost` | 0.001 | stage-2 tie-break cost of non-bidder reserve |
| `cap_margin` | 0 | m of VMres = θ(1 + m) + δ |
| `delta_array` | [] | operator δ rows `{market?, service, block, delta}` |
| `delta_table` | unset | input table with more δ rows |
| `offer_time_scope` | true | honour the `day` of offers, capacities and pivotal flags ([per-day books](#per-day-books-day)); `false` = every row on every day |
| `offer_quantity_source` | `availability` | `availability`: price-only offers, quantity = computed availability Ō·d; `offer`: offers carry `mw`, a divisible maximum, award ≤ min(mw, availability) ([offer quantity](#offer-quantity-offer_quantity_source)) |
| `raw_bands` | `first` | raw offers: band > 1 rows dropped (`first`) or invalid (`error`) |
| `raw_zero_price` | `keep` | raw offers priced 0: `keep` or `drop` |
| `raw_invalid_rows` | `error` (`discard` with sealed inputs) | invalid raw rows stop the run or are dropped into the rejects audit |
| `raw_hour_base` | 0 | first hour number of the raw `hour` column (0 or 1) |
| `publish_requirement_dual` | false | sealed inputs only: publish the reserve-requirement duals and `clearing_price_sol` in plaintext (otherwise sealed: under pay-as-bid they reveal the marginal offer price; see [Encrypted inputs](security/encrypted-inputs.md#6-outputs)) |

The options reference lists the same fields with their types:
[Planning Options — ReserveMarketOptions Fields](planning-options.md#reservemarketoptions-fields).

### Two ways to give bidders priority

Both rules give bidders priority over non-bidders: one hard, one soft.

- **`hard_priority`** (default): the priority is a hard cut,
  `Σ_bidders r ≥ min(Σ Ō·d·u, Req)` per (service, hour), linearised with
  one binary `z`.  Non-bidders cost ε, bidders less (ε·b/T_max keeps the
  merit order).  With `priority_rhs: committed` the right-hand side uses
  the commitment status, so the cut never *requires* an offline bidder
  to be switched on (`constant` does).  The cut can still make
  committing a bidder pay: its offer takes over part of the bidder
  share that an online bidder would otherwise hold back from energy.
  That cost is real redispatch, never a fictitious penalty, and
  `committed` never commits more than `constant`.
- **`cap_penalty`** (the CEN rule today, Bases SSCC v7): the priority is
  soft, paid for with a cost distortion.  Non-bidders are penalised at the
  cap θ of their technology (a phantom cost: they are never paid it),
  bidders cost their offer price.  A non-bidder whose technology has no θ
  for the service (or that is not in the book) is penalised at the
  largest θ of that service, with a warning naming the unit, technology
  and service.  No cut, no `z`; `priority_rhs` does not
  apply (a warning when set).  The phantom θ enters the energy dispatch
  and the commitment: units are committed or redispatched only to avoid
  it.

The caps / RSI3 filter, the audit and the stage-2 settlement are the same
under both rules.

The operator δ is confidential: keep it out of the book, in its own
planning file (merged like any planning file, so hashed in the manifest
and signable) or in a `delta_table`.  Without it δ = 0.

## 5. Stage 2: pay-as-bid settlement

By default (`settlement: true`; `false` turns it off), with the
monolithic method, after the stage-1 solve the
engine clones the LP, fixes every column except the market's reserve
columns (energy, commitment and `z` keep their stage-1 values) and solves:

1. maximise the bidder reserve `W ≤ Req` per (service, hour) — this is
   `min(Σ D, Req)` with `D = min(Ō·d, headroom)`, jointly for shared
   headrooms;
2. holding `W`, minimise `Σ b·r` over bidders (+ a tie-break ν on
   non-bidders).

Outputs (`ReserveMarket/`):

| File | Per | Meaning |
|------|-----|---------|
| `stage1_award_sol` | offer (`<configuration>/<service>`) | stage-1 MW |
| `award_sol` | offer | stage-2 awarded MW |
| `payment_sol` | offer | b·MW·hours [$] |
| `requirement_sol` | service | requirement [MW] |
| `bidder_mw_sol` | service | W [MW] |
| `clearing_price_sol` | service | highest accepted model price |
| `payment_total_sol` | service | Σ payments [$] |
| `priority_dual` | service | dual of the priority cut |

## 6. Example

```json
{"options": {"reserve_market_options": {"clearing_rule": "hard_priority"}},
 "system": {
  "reserve_market_array": [{
    "uid": 1, "name": "sscc", "rules": "generic",
    "service_array": [
      {"name": "R+", "reserve_zone": "z1", "direction": "up"},
      {"name": "R-", "reserve_zone": "z1", "direction": "dn", "gamma": 0.5}],
    "participant_array": [{"name": "p1", "group": "G1"}],
    "configuration_array": [{"name": "c1", "participant": "p1",
                             "generator": "g1", "technology": "ccgt"}],
    "capacity_array": [{"configuration": "c1", "service": "R+",
                        "max_mw": 20}],
    "theta_array": [{"technology": "ccgt", "service": "R+", "theta": 4}],
    "offer_array": [{"configuration": "c1", "service": "R+",
                     "block": "ALL", "price": 2.0}]}]}}
```

Worked cases: `test/source/test_reserve_market.cpp` (3-bus tiny case with
hand-computed objectives and awards under both rules) and
`test/source/test_reserve_market_ieee14.cpp` (IEEE 14-bus, synthetic
offers); the e2e cases `cases/rm_4b_{hard,cap}{,_nosettle}` (a synthetic
4-bus day under both clearing rules, with and without the settlement;
`cases/rm_4b_hard/README.md`) and the integration test
`slow_reserve_market_ieee118` (`tools/check_reserve_market_ieee118.py`:
a synthetic market day on IEEE 118).

## 7. Encrypted (sealed) offer book

Offer prices and the operator δ are confidential.  The book can be
supplied encrypted to the operator's X25519 key and is then decrypted in
memory only ([details and threat model](security/encrypted-inputs.md)):

```bash
gtopt-seal keygen --out operator   # once: operator.key (0600) + .pub
gtopt-seal encrypt --to operator.pub book.json            # -> book.json.gtseal
gtopt-seal encrypt --to operator.pub \
    input/ReserveMarket/sscc_offers.parquet               # -> .parquet.gtseal
gtopt case.json book.json.gtseal --decrypt-key-file operator.key
```

- Plaintext is the default and the validation mode: everything below
  also runs in the clear (with every debug feature); sealing is the
  production option.
- Recommended production form: the bidders' **raw offers** (one row per
  configuration id, service, hour or block, band, day, price, in the
  market's own ids; plus the offered maximum `mw` with
  `offer_quantity_source = "offer"`) in `raw_offer_table`, plus the plaintext mapping
  (`market_id` on configurations and services, participants, θ, blocks).
  gtopt joins them in memory; schema, expansion rules and the `raw_*`
  options are in
  [encrypted-inputs.md](security/encrypted-inputs.md#raw-offers-and-the-plaintext-mapping-recommended).
  `gtopt-rm-mapping check case.json` checks the mapping without reading
  any offer.

  Raw offer table, schema `reserve_market_raw_prices/1` (default,
  price only) or `reserve_market_raw_offers/1` (`offer_quantity_source =
  "offer"`, with `mw`)
  (`<input_directory>/ReserveMarket/<raw_offer_table>.{parquet,csv}`,
  optionally `.gtseal`).  The capacity rows (Ō) stay in the plaintext
  mapping:

  | Column | Type | Required |
  |--------|------|----------|
  | `config_id` | string (configuration `market_id`, else name) | yes |
  | `service` | string (service `market_id`, else name) | yes |
  | `hour` / `block` | integer clock hour (`raw_hour_base` 0 or 1) / block name | one of them |
  | `band` | integer (default 1) | no |
  | `price` | number | yes |
  | `mw` | number, offered maximum per hour of the block | `offer` mode: required; default mode: a schema error |
  | `day` | integer, 0-based auction-day index | no |
  | `owner` | participant name (checked) | no |
- A sealed planning file (`*.json.gtseal`) is merged like a plain one; a
  sealed table `<name>.parquet.gtseal` is read in place of
  `<name>.parquet` (Parquet only; a plaintext twin next to it is an
  error).
- The first sealed input switches on **confidential market mode**: no
  LP / MPS files, no solver logs, no IIS, no debug logging; asking for
  any of them is a startup error.
- Public outputs: clearing prices, requirements, bidder MW and the
  awards of awarded offers (same values as a plaintext run).  Prices,
  payments, reduced costs, priority duals and the audit go to sealed
  `*.gtseal` files (`integrity_options.confidential_audit = "sealed"`,
  default) or are not written (`"omit"`).
- `integrity_options.encrypt_outputs = true` seals every output file.

## 8. Limitations

- One reserve variable per unit and direction (r↑, r↓), as in
  `ReserveProvision`: it counts in every zone that contains the unit
  (e.g. a system and a local zone).  There are no per-zone copies and no
  Σ zones ≤ cap row; a configuration bidding in two services of the same
  direction holds that one `r`, bounded by its tightest offer, with the
  stage-1 cost summed over the services.  The settlement awards and pays
  each zone's service from that shared `r`.
- Fixed requirements only (no plane-based `ReserveZone` requirement).
- The settlement runs with the monolithic method; SDDP / cascade skip it
  (validation warning) and report the stage-1 awards only.
- The settlement fixes every non-market column except the BESS split
  parts (`r_dis`, `r_chg`).  A bidding battery competes in the
  reallocation like any bidder; its stage-1 state of charge stays fixed
  and bounds its award through the reserve-energy rows
  (`Battery.reserve_sustain_hours`).
- `d = pmax_h / P_nom`, with `P_nom` = `nominal_capacity` or the largest
  pmax of the stage.
