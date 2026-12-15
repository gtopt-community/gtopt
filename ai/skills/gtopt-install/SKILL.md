---
name: gtopt-install
description: Install, update or repair gtopt and its tools on Linux or WSL2 (prebuilt release on Ubuntu LTS x86_64, source build elsewhere), add solver plugins, and verify the installation with a smoke case. Use when gtopt is missing, a command is not found, the user asks to install or update, or a solver is not listed.
---

# Install gtopt

Read `.gtopt-ai-env.json` in the workspace first: it lists what the
installer set up (gtopt path and version, solvers, Python venv, tools).

## Check what is there

```bash
gtopt --version
gtopt --solvers            # the LP/MIP backends gtopt can load
command -v gtopt_check_json run_gtopt gtopt_guisrv
cat /etc/os-release; uname -m
grep -qi microsoft /proc/sys/kernel/osrelease && echo WSL
```

## Install or update

One entry point, `install.sh --ai`. It asks before every step and can
be rerun at any time (idempotent):

```bash
curl -fsSL https://raw.githubusercontent.com/gtopt-community/gtopt/master/install.sh \
  | bash -s -- --ai
```

- Profiles: `--profile minimal|analyst|team|dev` (default `analyst`).
- Unattended: `--yes`; add `--install-tools` to also install missing
  third-party tools (Claude Code, uv, gh, git-lfs).
- Skip steps: `--skip gtopt,gui` (steps: gtopt, python, tools, package,
  workspace, examples, gui, mcp, verify).
- Refresh only the assistant package: `install.sh --ai --update`.

gtopt itself: the installer keeps a gtopt it finds; otherwise it
installs the prebuilt release (Ubuntu LTS 24.04 or newer, x86_64,
native or WSL) into `~/opt/gtopt` (`GTOPT_HOME`; the Python tools venv,
their launchers and the GUI go there too), after checking `SHA256SUMS`.
Other systems build from source
(`install.sh --ai --from-source` forces it); the plain build installer
documents its options in `install.sh --help`, and `BUILDING.md` covers
other platforms.

The installer adds one marked block (`# >>> gtopt >>>`) to the user's
shell rc file that sources `~/opt/gtopt/env` (`env.csh`, `env.fish`); a
new terminal then has gtopt on `PATH`. In the current shell, or in job
scripts:

```bash
. ~/opt/gtopt/env        # exports GTOPT_HOME, puts ~/opt/gtopt/bin on PATH
```

`--no-shell-setup` (or `--no-modify-path`) leaves the rc file alone, and
so does a side install into another `--prefix` unless `--shell-setup rc`; `install.sh --uninstall`
removes the block and the install. An old install in `~/.local` keeps
working until removed; `install.sh --check` lists it.

## Solvers

- The prebuilt release includes HiGHS and COIN-OR CLP/CBC.
- Commercial solvers (CPLEX, Gurobi, MindOpt) are optional plugins built
  from source against the user's own licensed installation:
  `install.sh --solvers highs,cbc,cplex` with the solver installed (see
  `install.sh --help` for the search paths). Never ask for licence keys
  or passwords; tell the user where the solver's own documentation says
  to put them.
- Pick a backend per run with `gtopt <case>.json --solver highs`.

## MCP server (other AI tools)

`gtopt-mcp` gives gtopt to Claude Desktop, Cursor, Codex and other MCP
clients. It is the optional extra `gtopt-scripts[mcp]`:

```bash
install.sh --ai --mcp                  # install + register (asks per tool)
gtopt-mcp --root ~/gtopt-workspace --list-tools   # JSON list, exit 0
claude mcp get gtopt                   # Claude Code registration
```

Exit 2 from `gtopt-mcp` means the extra is missing (it prints the
install command). The registered command is
`gtopt-mcp --root <workspace> --gtopt-bin <gtopt>`, read-only. Only with
the user's OK add `--allow-run` (solves; installer `--mcp-allow-run`),
`--allow-network` (downloads; `--mcp-allow-network`) or `--max-jobs N`
(`--mcp-max-jobs N`). Each config is changed after a diff and a backup
(`*.gtopt-bak-<time>`).

## Verify

```bash
cp -r ~/gtopt-workspace/cases/ieee_4b_ori /tmp/smoke && cd /tmp/smoke
gtopt ieee_4b_ori.json -d out
cat out/solution.csv          # status_name must be "optimal"
```

If something fails, show the last lines of the output, check
`gtopt --solvers`, and rerun `install.sh --ai` for the missing step.
Do not put a timeout on a solve.
