# gtopt MCP server (`gtopt-mcp`)

`gtopt-mcp` is a [Model Context Protocol](https://modelcontextprotocol.io)
server. It gives AI assistants a typed interface to gtopt's tools:
validation, background runs, result summaries, Excel export, unit
economics, and case diff and derivation. Supported clients include
Claude Code, Claude Desktop, Cursor, Codex, VS Code agents and any other
MCP client.

It is a thin wrapper. Every tool calls existing gtopt code: the gtopt
binary, `gtopt_check_json`, the sanity report, `run_gtopt`,
`gtopt_results_summary`, `gtopt_timeseries_export` and
`gtopt_cost_recovery`. It adds no solver logic. Results are JSON objects
with a declared output schema, so the assistant does not have to parse
CLI text.

- [Install](#install)
- [Register it with a client](#register-it-with-a-client)
- [Security model](#security-model)
- [Tool reference](#tool-reference)
- [Resources](#resources)

## Install

The server lives in the `gtopt-scripts` Python package, behind the `mcp`
extra, which installs the official MCP Python SDK (`mcp` 2.x, Python ≥ 3.10):

```bash
pip install "./scripts[mcp]"          # from a gtopt checkout
uv pip install -e "./scripts[mcp]"    # editable, with uv
gtopt-mcp --version
gtopt-mcp --root ~/gtopt-workspace --list-tools   # quick check, no client
```

The `install.sh --ai` installer sets this up and registers the server
with each AI tool it finds.

gtopt itself is found through `--gtopt-bin`, then `$GTOPT_BIN`, then `gtopt`
on `PATH`, then the in-tree build directories (`build/standalone/gtopt`).

## Register it with a client

`--root` names the workspace the assistant may use, and is required.
Add `--allow-run` to let the assistant run gtopt and write files.

**Claude Code**

```bash
claude mcp add -s user gtopt -- /path/to/venv/bin/gtopt-mcp --root ~/gtopt-workspace
# with runs enabled
claude mcp add -s user gtopt -- /path/to/venv/bin/gtopt-mcp \
    --root ~/gtopt-workspace --allow-run
```

**Claude Desktop** (`claude_desktop_config.json`; on Windows the server
runs inside WSL):

```json
{
  "mcpServers": {
    "gtopt": {
      "command": "/path/to/venv/bin/gtopt-mcp",
      "args": ["--root", "/path/to/gtopt-workspace", "--allow-run"]
    }
  }
}
```

```json
{
  "mcpServers": {
    "gtopt": {
      "command": "wsl.exe",
      "args": ["-e", "/path/to/venv/bin/gtopt-mcp",
               "--root", "/path/to/gtopt-workspace"]
    }
  }
}
```

**Cursor** (`~/.cursor/mcp.json` or `<project>/.cursor/mcp.json`):

```json
{
  "mcpServers": {
    "gtopt": {
      "command": "/path/to/venv/bin/gtopt-mcp",
      "args": ["--root", "/path/to/gtopt-workspace"]
    }
  }
}
```

**Codex CLI** (`~/.codex/config.toml`):

```toml
[mcp_servers.gtopt]
command = "/path/to/venv/bin/gtopt-mcp"
args = ["--root", "/path/to/gtopt-workspace"]
```

**Streamable HTTP** (for clients that cannot start a process). The server
binds to 127.0.0.1 only and every request needs a bearer token, read from
an environment variable:

```bash
export GTOPT_MCP_TOKEN=$(openssl rand -hex 24)
gtopt-mcp --root ~/gtopt-workspace --http --port 8765
# client: URL http://127.0.0.1:8765/mcp, header "Authorization: Bearer $GTOPT_MCP_TOKEN"
```

## Command-line options

| Option | Effect |
|---|---|
| `--root DIR` | Allowed directory; repeatable and required. Every path must resolve inside a root |
| `--examples DIR` | Extra read-only example-case directory; repeatable |
| `--no-bundled-examples` | Do not add the checkout's `cases/` as a read-only root |
| `--allow-run` | Enable the tools that write files or run gtopt |
| `--allow-network` | Enable `fetch_examples` |
| `--max-jobs N` | Number of gtopt runs at the same time (default 1); further runs wait in a queue |
| `--gtopt-bin PATH` | gtopt binary |
| `--docs-dir DIR` | gtopt `docs/` directory used for the resources |
| `--max-read-mb MB` | Largest case or results tree a tool reads or copies (default 2048) |
| `--max-json-mb MB` | Largest JSON file a tool reads (default 64) |
| `--http`, `--port N`, `--token-env NAME` | Streamable HTTP on 127.0.0.1 (port default 8765) with a bearer token from `$NAME` (default `GTOPT_MCP_TOKEN`, at least 16 characters) |
| `--list-tools` | Print the tools as JSON and exit |
| `--check-options`, `--version` | Validate the options and print them as JSON / print the version, and exit |

## Security model

- **Allowlisted roots.** Every path argument is resolved, with symlinks
  followed, and must stay inside a `--root` or an example root. The
  server refuses `..` components, `~`, control characters and empty
  paths. A symlink that leads out of the roots is refused, whether it is
  the path itself, a parent directory, or a file inside a case or results
  tree. A directory symlink inside a tree is refused as well.
- **Case paths.** Path-like strings in a planning JSON (`input_directory`,
  `*_file` / `*_directory` options, file-backed schedules) must also
  resolve inside the roots, so a case cannot make a tool read elsewhere.
- **Read-only by default.** The read-only tools carry
  `readOnlyHint: true`. The tools that write files or run gtopt carry
  `readOnlyHint: false` and are refused unless the server was started with
  `--allow-run`. Example roots are always read-only: `derive_case` copies
  an example into a root first. Without `--allow-run`, `validate_case`
  runs only the static checks.
- **No shell.** Every subprocess is an argument list: gtopt, and `git`
  for `fetch_examples`. `run_case` passes options only as
  `--set key=value`. It refuses option keys that set a path (any key
  containing `directory`, `file` or `path`), because the server chooses
  every output path.
- **Size caps.** JSON files are read up to `--max-json-mb`. Case and
  results trees are read or copied up to `--max-read-mb`, with at most
  200,000 files. Documents are served up to 4 MiB, and log tails read at
  most the last 1 MiB. No tool extracts archives: results must be a
  directory, not a ZIP.
- **Network.** Nothing reaches the network except `fetch_examples`, and
  only with `--allow-network`. It clones the public
  [gtopt-cases](https://github.com/gtopt-community/gtopt-cases)
  repository at the pinned release tag (`v1.0.0`). The URL is fixed and
  is not a tool argument.
- **Jobs.** gtopt runs in its own session and is killed with the server
  (Linux). There is **no timeout on solves**: a run lasts until gtopt
  ends or `cancel_job` stops it. `--max-jobs` caps how many run at once.
- **HTTP.** The server binds to `127.0.0.1` only and requires a bearer
  token, compared in constant time. It never listens on another
  interface.

## Tool reference

Read-only tools (`readOnlyHint: true`):

| Tool | Arguments | Result |
|---|---|---|
| `gtopt_info` | (none) | gtopt binary, where it was found, version, LP solver plugins (`gtopt --solvers`), roots and permissions |
| `list_cases` | `root?`, `source = local \| examples`, `max_depth = 4` | Case directories (a directory holding a planning JSON), with `json`, `has_output`; for a fetched gtopt-cases checkout, entries from its `catalog.json` |
| `validate_case` | `path`, `engine = true` | `ok`, counts by severity, `issues` (source `check_json` / `sanity` / `engine`, `check`, `severity`, `element_type`, `element`, `field`, `message`, `action`, `details`) and the `engine` step (`gtopt --lp-only`: load-time C++ validation, including the bound check when the binary has it, then the LP build without a solve; needs `--allow-run`) |
| `job_status` | `job_id` | `state` (queued / running / finished / failed / cancelled), command, exit description, elapsed time, log path; once ended, `solution` (status, objective) from `solution.csv` |
| `job_log` | `job_id`, `tail = 50` | Last lines gtopt printed (stdout + stderr) |
| `list_jobs` | (none) | Every job of this server session |
| `summarize_results` | `output_dir`, `top = 20` | `kpi` (status, objective, generation cost, load, unserved energy, LMP min/max/mean, element counts), `dispatch` per generator, `investments` (installed capacity of every `capainst_sol`, last stage; probability-weighted over the scenes of an SDDP run), `emissions` (totals of the `Emission*` tables), `tables`, `notes` |
| `unit_economics` | `output_dir`, `unit` (name or uid), `planning?`, `per_year = false` | `unit`: the cost-recovery record (revenue, opex, fixed O&M, capex, margin, profit, make-whole, capacity / failure rent, value per unit); `bus`, `energy_mwh`, `capture_price`, `mean_lmp`, `capture_ratio`; `assumptions` |
| `diff_cases` | `a`, `b`, `max_changes = 200` | Changes between the two planning JSON files, with elements matched by name: added / removed / changed fields, with counts per array |

Tools that write or run (`readOnlyHint: false`, need `--allow-run`):

| Tool | Arguments | Result |
|---|---|---|
| `run_case` | `path`, `output_dir?` (default `<case>/results`), `solver?`, `options?` (`{"model_options.use_single_bus": true}`) | The job (`job_id`, state, command). The case must lie in a writable root |
| `cancel_job` | `job_id` | The job after SIGTERM (a queued job is dropped) |
| `export_excel` | `output_dir`, `out_path` (`.xlsx`), `tables?` (e.g. `["Bus/balance_dual"]`), `overwrite = false` | Workbook path, tables, size. Overview sheet plus one sheet per table; cells that look like formulas are neutralised |
| `derive_case` | `base`, `dest` (new directory), `changes?`, `validate = true`, `add_unit?` | The new case. The tool copies the base without its `output*` / `results*` / `logs*` directories, applies the edits, optionally adds one unit, writes `provenance.yml` and validates |
| `fetch_examples` | `dest = gtopt-cases` | Clones the public example cases; also needs `--allow-network` |

**`derive_case` edits** are JSON-pointer operations applied in order:
`add`, `replace`, `remove` (as in RFC 6902) and `set` (replace or add). An
array step is an index, `-` (append), or a `field=value` selector that
must match exactly one element:

```json
[
  {"op": "set", "path": "/system/generator_array/name=g1/pmax", "value": 400},
  {"op": "add", "path": "/system/demand_array/-",
   "value": {"uid": 9, "name": "d9", "bus": "b4", "lmax": 50}},
  {"op": "remove", "path": "/system/line_array/name=l2_3"}
]
```

`add_unit` adds one new unit through `gtopt_shared.derive_case`. It takes
`kind` (solar, wind, thermal, gas or bess), `bus`, `capacity`, and
optionally `energy`, `gcost`, `efficiency`, `profile_from`, `cf`,
`capex`, `energy_capex`, `fixed_om`, `life`, `wacc`, `name` and `uid`.
The profile of a solar or wind unit is copied from a donor generator of
the same type.

**`unit_economics` assumptions** (also returned with every result):

- prices are the bus balance duals (LMPs);
- money is weighted by scenario probability × stage discount factor ×
  block duration;
- revenue is LMP × output at the unit's bus;
- opex uses `srmc_sol` when written, else `gcost`;
- capex is the LP annuity of the new capacity;
- existing units have no capex.

For a private investor's view (WACC, taxes, market rules), use
`gtopt_private_eval`.

## Resources

| URI | Content |
|---|---|
| `gtopt://schema/case` | JSON schema of the planning file (`gtopt --json-schema`); without a binary, the bundled JSON-contract snapshot |
| `gtopt://schema/json-contracts` | Field names of every element type (bundled snapshot) |
| `gtopt://docs/planning-options` | [planning-options.md](planning-options.md) |
| `gtopt://docs/formulation` | [mathematical-formulation.md](formulation/mathematical-formulation.md) |
| `gtopt://docs/mcp` | This page |

Without a local `docs/` directory (a wheel install), the doc resources
return a link to the public docs.
