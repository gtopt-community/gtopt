# gtopt workspace

Cases, results and notes for gtopt, set up by `install.sh --ai`.

- `cases/<name>/`: one folder per case: the case JSON, its input data,
  a `README.md` and a `provenance.yml` (source, converter and version,
  options, date).
- `AGENTS.md`, `CLAUDE.md`, `.claude/skills/`, `.cursor/rules/`: the
  gtopt assistant package.  Text inside the `gtopt-ai` marker blocks is
  refreshed by `install.sh --ai --update`; add your own notes outside
  them.
- `.gtopt-ai-env.json`: what the installer set up on this machine (not
  committed).

Parquet files are stored with Git LFS (`.gitattributes`).  Solver
outputs (`output/`) are not committed by default; commit results only
where the solver licence allows it.
