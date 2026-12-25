# pdftables2gtopt — LNG tube-trailer case from its PDF tables

`pdftables2gtopt` rebuilds `cases/lng_trailer_pgds33/` (the 33-bus
integrated power-gas distribution system with LNG tube trailers, IEEE
DataPort DOI 10.21227/zda8-j670, CC BY 4.0) from the printed tables of the
dataset's `DataGTT.pdf`.  The tables are read with `pdftotext -layout`
(poppler-utils), so the PDF must keep its text layer.  The PDF is dataset
content and is not in the repository: pass its path (or the dataset's
`DataGTT.zip`).

```bash
pdftables2gtopt write cases/ --pdf DataGTT.zip   # (re)write cases/lng_trailer_pgds33/*.json
pdftables2gtopt travel --pdf DataGTT.pdf         # trailer-to-station travel times
```

## Options

| Option | Default | Meaning |
|--------|---------|---------|
| `write CASES_DIR` | — | write the case JSON under `CASES_DIR/lng_trailer_pgds33/` and print the trailer → fixed LNG tank assignment |
| `travel` | — | print the shortest travel time (minutes) from each trailer start to each storage station |
| `--pdf PDF` | required | `DataGTT.pdf`, or the dataset's `DataGTT.zip` (both subcommands) |
| `--check-options` | off | validate the options, print them as JSON and exit |
