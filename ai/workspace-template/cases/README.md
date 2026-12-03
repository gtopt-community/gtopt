# Cases

One folder per case:

```text
cases/<name>/
  <name>.json        the gtopt case (or planning) file
  <name>/            input data (Parquet / CSV), if any
  README.md          what the case is and how to run it
  provenance.yml     source, converter and version, options, date
```

Run a case from its folder: `gtopt <name>.json -d output`.
