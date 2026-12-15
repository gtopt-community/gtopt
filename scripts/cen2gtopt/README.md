# cen2gtopt

Tools that read data published by the Coordinador Eléctrico Nacional (CEN,
Chile).  The main `cen2gtopt` command and its `cen2gtopt-*` siblings are
described in [docs/scripts-guide.md](../../docs/scripts-guide.md).  This file
documents the opt-in `heat-rate` sub-command.

## `cen2gtopt heat-rate`: declared net specific-consumption curves

CEN tests each thermal unit at seven or more load levels, from the technical
minimum to the maximum power.  At each level it measures the net specific
consumption (*Consumo Específico Neto*, CEN):
`CEN = fuel · PCS / P_net` in kcal/kWh, on the higher heating value and net
of auxiliaries.  The method is set by the CNE technical annex
[Determinación de Consumos Específicos de Unidades Generadoras][annex]
(NTSyCS, Arts. 18-20).  CEN publishes the results in an establishment letter
("carta DE nnnnn-yy").  The letter holds one table per feasible
configuration (TG, TG+TV, duct firing) and per fuel.  Each configuration is
a separate *Unidad Generadora Térmica Equivalente* (NT CyO Costos Variables,
Art. 2-38).  The letters are annexes of the units in the public
[Infotécnica API][api] (no login).  Field `11.1.41` of the unit's technical
sheet names the letter in force.

```bash
cen2gtopt heat-rate fetch --cache ~/tmp/cen-hr/cache --central 'EXAMPLE'
cen2gtopt heat-rate parse --cache ~/tmp/cen-hr/cache --out ~/tmp/cen-hr/out
cen2gtopt heat-rate emit  --out ~/tmp/cen-hr/out --name-map map.csv
cen2gtopt heat-rate apply --patch ~/tmp/cen-hr/out/heat_rate_patch.json \
    --case case.json --output case_hr.json
```

(`cen2gtopt-heat-rate` is the same command.)

- **fetch**: selects the units by name, plant or technology regex (the
  default is thermal technologies).  It reads field 11.1.41 and downloads
  the candidate letters into an on-disk cache.  It sends a generic
  User-Agent and waits at least 2 s between requests.  Downloaded files stay
  in the cache.  Do not commit or redistribute them.
- **parse**: reads each letter with `pdftotext -layout` (poppler-utils).  It
  writes `cen_points.csv` (unit, configuration, fuel, P_net, CEN, letter
  reference, letter date, entry-into-force date, source document) and a
  status per table, document and unit.  Parsing is strict.  A scanned letter
  is reported `no_text_needs_ocr`.  A table with an ambiguous number, no
  fuel or an implausible value gets its own status.  Nothing is guessed.
- **emit**: for each (unit, configuration, fuel) it keeps the table from the
  latest letter.  It computes the fuel use `F(P) = CEN·P` [Mcal/h] and takes
  the lower convex hull of `F`, because gtopt needs strictly increasing
  incremental heat rates.  It writes:
  - `heat_rate_summary.csv`, which flags non-convex inputs and reports the
    maximum deviation of the declared points from the hull;
  - `heat_rate_segments.csv`;
  - (the CSV tables of `parse` / `emit` are written as `.csv.zst` when
    >= 4 KiB, `--compress-csv {auto,never,always}` before the
    subcommand, default `auto`; readers resolve `x.csv` to it);
  - `heat_rate_patch.json`, keyed by unit (`--name-map` CSV
    `cen_unit,configuration,fuel,generator`).

  The intercept of the first hull segment is the no-load fuel:
  `Commitment.noload_fuel`.  gtopt's fuel burn,
  `noload_fuel·u + h₁·P + Σₖ (hₖ₊₁ − hₖ)·max(0, P − pmax_segmentsₖ)`,
  therefore reproduces `F` at every hull vertex for a committed unit.
  `--no-load origin` builds a curve through the origin, for units without a
  Commitment.  A duct-firing (*fuegos adicionales*) block is incremental:
  its extra MW above the combined-cycle maximum, at its own CEN.  It is
  appended to the base curve as `CC+FA`.  If the duct-firing fuel differs
  from the main fuel, the curve is marked `mixed_fuel`.

  The default heat unit is Mcal/MWh, which equals kcal/kWh.  `--heat-unit GJ`
  and `--heat-unit MMBtu` convert it.  For a physical fuel unit, give
  `--heat-unit m3 --pcs gas=<kcal per m3>`.
- **apply**: sets `pmax_segments` and `heat_rate_segments` on the mapped
  generators and drops their scalar `heat_rate`.  It also sets
  `noload_fuel` on their Commitment.  gtopt does not price `noload_fuel`, so
  put `noload_fuel × fuel price` in `Commitment.noload_cost` yourself.

Scope: CEN's own dispatch uses one CEN value in force per unit (the PCP
model has a single heat-rate band).  This curve is therefore a sensitivity
or a refinement of reserve and part-load costs, and it is opt-in.  No
converter default changes.

[api]: https://api-infotecnica.coordinador.cl/v1
[annex]: https://www.cne.cl/wp-content/uploads/2015/06/DETERMINACI%C3%93N-DE-CONSUMOS-ESPEC%C3%8DFICOS-DE-UNIDADES-GENERADORAS.pdf
