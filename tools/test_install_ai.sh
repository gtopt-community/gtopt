#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Unit tests for `install.sh --ai`: option parsing,
# profiles and --skip, the marker-block merge of the assistant package
# (--update keeps user edits), idempotency of a full run, AI-tool / gh
# detection, MCP registration (configs preserved, backups, idempotent),
# the prebuilt-release platform check and --dry-run.  Offline: a fake
# gtopt, fake AI tools and a throwaway HOME; nothing is installed.
#
#   bash tools/test_install_ai.sh
#
# Exit status 0 = all tests passed.

# shellcheck disable=SC2016,SC2001
set -uo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
script="$here/install.sh"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
pass=0 fail=0

check() {  # check <name> <output> <grep -E pattern> [!]
  local name=$1 out=$2 pat=$3 neg=${4:-}
  if { [[ -z $neg ]] && grep -qE -- "$pat" <<<"$out"; } ||
    { [[ -n $neg ]] && ! grep -qE -- "$pat" <<<"$out"; }; then
    pass=$((pass + 1))
  else
    fail=$((fail + 1))
    printf 'FAIL: %s\n  expected %s/%s/\n  got:\n%s\n' "$name" "${neg:+not }" "$pat" \
      "$(sed 's/^/    /' <<<"$out" | head -40)"
  fi
}
ok() {  # ok <name> <command...>: passes when the command succeeds
  local name=$1
  shift
  if "$@" >/dev/null 2>&1; then pass=$((pass + 1)); else
    fail=$((fail + 1))
    printf 'FAIL: %s\n  command failed: %s\n' "$name" "$*"
  fi
}

# ---- fixtures -------------------------------------------------------------
bin="$work/bin"
mkdir -p "$bin"
cat >"$bin/gtopt" <<'EOF'
#!/bin/sh
case "$1" in
  --version) echo "9.9.9-test (fake)"; exit 0 ;;
  --solvers) printf 'Available LP solvers:\n  highs\n  clp\n\nPlugin details:\n  osi: x\n'; exit 0 ;;
esac
out=output
while [ $# -gt 0 ]; do [ "$1" = -d ] && out=$2; shift; done
[ -f ieee_4b_ori.json ] || exit 2
mkdir -p "$out"
printf 'scene,phase,status,status_name,obj_value\n0,0,0,optimal,1\n' >"$out/solution.csv"
EOF
# apt-get / sudo / curl that only record their calls.
for t in apt-get sudo curl; do
  printf '#!/bin/sh\necho "%s $*" >>"$CALLS"\n' "$t" >"$bin/$t"
done
chmod +x "$bin"/*
# Only what the installer needs from the system: no claude/gh/uv/... here.
sysbin="$work/sysbin"
mkdir -p "$sysbin"
for t in bash sh env git awk sed grep cmp mktemp tar find sort cat cp mv rm \
  mkdir rmdir ln chmod dirname basename date uname head tail tr diff ls \
  python3 readlink sleep kill cut wc touch setsid install tee id getent; do
  p=$(command -v "$t") && ln -sf "$p" "$sysbin/$t"
done
PATHBASE="$bin:$sysbin"

# Run install.sh in a throwaway HOME.  Usage: inst HOME [VAR=v ...] -- ARGS
inst() {
  local h=$1
  shift
  local -a envs=()
  while [[ $1 != -- ]]; do envs+=("$1"); shift; done
  shift
  mkdir -p "$h"
  env -i HOME="$h" PATH="$PATHBASE" CALLS="$work/calls" LANG=C \
    GIT_CONFIG_NOSYSTEM=1 GIT_AUTHOR_NAME=t GIT_AUTHOR_EMAIL=t@example.invalid \
    "${envs[@]}" bash "$script" "$@" 2>&1
}

# Source install.sh and run a snippet.  Usage: fn HOME 'snippet' [VAR=v ...]
fn() {
  local h=$1 code=$2
  shift 2
  mkdir -p "$h"
  env -i HOME="$h" PATH="$PATHBASE" CALLS="$work/calls" LANG=C \
    GTOPT_INSTALL_NO_MAIN=1 "$@" bash -c '
      source "$0"
      prefix=$HOME/.local repo=none ref=master src=$HOME/src
      '"$code" "$script" 2>&1
}

# ---- assistant package lint -------------------------------------------------------
for f in "$here"/ai/skills/*/SKILL.md; do
  d=$(basename "$(dirname "$f")")
  check "skill $d: front matter opens" "$(head -1 "$f")" '^---$'
  check "skill $d: name matches its folder" "$(sed -n '2,/^---$/p' "$f")" "^name: $d$"
  check "skill $d: has a description" "$(sed -n '2,/^---$/p' "$f")" '^description: .{40,}'
  check "skill $d: no marker text in the source" "$(cat "$f")" 'gtopt-ai:(begin|end)' !
done
# Every gtopt command the package cites exists: a console script of
# scripts/pyproject.toml, or gtopt / gtopt_guisrv / the installers.
cited=$(cat "$here"/ai/AGENTS.md "$here"/ai/skills/*/SKILL.md |
  grep -oE '\b(gtopt[_-][a-z_-]+|[a-z0-9]+2gtopt|run_gtopt)\b' | sort -u)
known=$(sed -n '/^\[project.scripts\]/,/^\[/p' "$here/scripts/pyproject.toml" |
  sed -n 's/^\([A-Za-z0-9_-]*\) *=.*/\1/p')
for c in $cited; do
  case $c in
    gtopt-cases | gtopt-community | gtopt-workspace | gtopt-mcp | gtopt-ai-env | gtopt_guisrv | \
      gtopt-guiservice | gtopt-install | gtopt-wsl-setup | gtopt-gui | gtopt-results | \
      gtopt-team-repo | gtopt-contribute | gtopt-scripts | gtopt-bin | gtopt-bak) continue ;;
  esac
  check "cited command exists: $c" "$known" "^$c$"
done

# ---- option parsing ---------------------------------------------------------
out=$(bash "$script" --yes 2>&1)
check "--yes without --ai is rejected" "$out" 'need --ai'
out=$(bash "$script" --profile minimal --mcp 2>&1)
check "--profile/--mcp without --ai rejected" "$out" '--profile --mcp need --ai'
out=$(bash "$script" --ai --yes --profile foo 2>&1)
check "unknown profile" "$out" "unknown profile 'foo'"
out=$(bash "$script" --ai --yes --skip gtopt,bogus 2>&1)
check "unknown --skip step" "$out" "unknown step 'bogus'"
out=$(bash "$script" --ai --yes --gui-port 99999 2>&1)
check "--gui-port range" "$out" 'needs a port number'
out=$(bash "$script" --ai --workspace 2>&1)
check "--workspace needs a value" "$out" 'needs a value'
out=$(bash "$script" --help --ai)
check "--help --ai shows the AI help" "$out" 'AI working environment mode'
check "AI help lists profiles" "$out" 'minimal +gtopt'
out=$(bash "$script" --help)
check "plain --help unchanged, mentions --ai" "$out" '^  --ai '
out=$(env -i HOME="$work/nohome" PATH="$PATHBASE" setsid -w bash "$script" --ai </dev/null 2>&1 | head -3)
check "no tty and no --yes: clear error" "$out" 'no terminal|rerun with --yes'

# ---- profiles and --skip ---------------------------------------------------
steps() { fn "$work/h0" "${1:-:}"'; ai_resolve_steps; echo "[${AI_ENABLED}] ws=$AI_WORKSPACE"'; }
out=$(steps AI_PROFILE=minimal)
check "minimal steps" "$out" '^\[ gtopt tools package workspace examples verify \]'
check "default workspace" "$out" "ws=$work/h0/gtopt-workspace$"
out=$(steps)
check "default profile is analyst" "$out" '^\[ gtopt python tools package workspace examples gui verify \]'
out=$(steps AI_PROFILE=team)
check "team steps" "$out" '^\[ gtopt python tools package workspace examples gui verify \]'
out=$(steps 'AI_PROFILE=dev AI_SKIP=gui,examples')
check "--skip removes steps" "$out" '^\[ gtopt python tools package workspace verify \]'
out=$(steps 'AI_UPDATE=1 AI_PROFILE=analyst')
check "--update: package + verify only" "$out" '^\[ package verify \]'
out=$(steps 'AI_MCP=1 AI_PROFILE=minimal')
check "--mcp adds the python and mcp steps in order" "$out" '^\[ gtopt python tools package workspace examples mcp verify \]'
out=$(steps 'AI_MCP=1 AI_UPDATE=1')
check "--update --mcp: no python step" "$out" '^\[ package mcp verify \]'
out=$(fn "$work/h0" 'AI_MCP_MAX_JOBS=x; ai_resolve_steps')
check "--mcp-max-jobs must be a number" "$out" 'needs a positive number'
out=$(bash "$script" --mcp-allow-run 2>&1)
check "--mcp-allow-run without --ai rejected" "$out" 'need --ai'
out=$(steps AI_WORKSPACE=rel/ws)
check "relative workspace made absolute" "$out" "ws=/.*/rel/ws$"

# ---- marker-block merge ------------------------------------------------------
m="$work/merge"
mkdir -p "$m"
printf -- '---\nname: s\ndescription: d1\n---\n\n# Skill\nv1 text\n' >"$m/src.md"
merge() {
  env -i HOME="$work/h0" PATH="$PATHBASE" GTOPT_INSTALL_NO_MAIN=1 V="${3:-1}" bash -c '
    source "$0"; AI_VERSION=$V; ai_merge_managed "$1" "$2"' "$script" "$1" "$2" 2>&1
}
out=$(merge "$m/src.md" "$m/dst.md")
check "merge: new file" "$out" '^new$'
dst=$(cat "$m/dst.md")
check "merge: front matter first" "$(head -1 "$m/dst.md")" '^---$'
check "merge: begin marker after front matter" "$(sed -n 5p "$m/dst.md")" '^<!-- gtopt-ai:begin version=1'
check "merge: body inside block" "$dst" 'v1 text'
out=$(merge "$m/src.md" "$m/dst.md")
check "merge: second run unchanged" "$out" '^unchanged$'
# The user adds text before and after the block, then the package changes.
sed -i 's/^<!-- gtopt-ai:begin/My note above.\n&/' "$m/dst.md"
printf '\nMy own section below.\n' >>"$m/dst.md"
printf -- '---\nname: s\ndescription: d2\n---\n\n# Skill\nv2 text\n' >"$m/src.md"
out=$(merge "$m/src.md" "$m/dst.md" 2)
check "merge: update reports updated" "$out" '^updated$'
dst=$(cat "$m/dst.md")
check "update: new text in" "$dst" 'v2 text'
check "update: old text out" "$dst" 'v1 text' !
check "update: front matter refreshed" "$dst" '^description: d2$'
check "update: user text above kept" "$dst" '^My note above\.$'
check "update: user text below kept" "$dst" '^My own section below\.$'
check "update: version in marker" "$dst" 'gtopt-ai:begin version=2'
check "update: one block only" "$(grep -c 'gtopt-ai:begin' "$m/dst.md")" '^1$'
out=$(merge "$m/src.md" "$m/dst.md" 2)
check "update: idempotent" "$out" '^unchanged$'
# A file of the user without markers: block first, user text kept.
printf '# Our team notes\nKeep this.\n' >"$m/user.md"
printf '# Pkg\nPackage text.\n' >"$m/pkg.md"
out=$(merge "$m/pkg.md" "$m/user.md")
check "merge into user file: updated" "$out" '^updated$'
check "merge into user file: user text kept" "$(cat "$m/user.md")" '^Keep this\.$'
check "merge into user file: block added" "$(cat "$m/user.md")" 'Package text\.'
# Broken block (begin without end): untouched, error.
printf '<!-- gtopt-ai:begin version=1 -->\nhalf\n' >"$m/broken.md"
cp "$m/broken.md" "$m/broken.orig"
out=$(merge "$m/pkg.md" "$m/broken.md")
check "broken block: warning" "$out" 'without an end marker'
ok "broken block: file untouched" cmp -s "$m/broken.md" "$m/broken.orig"

# ---- full run: minimal profile, twice, then --update -------------------------
H="$work/h1" ws="$work/h1/ws"
mkdir -p "$H/.local/bin"
out=$(inst "$H" -- --ai --yes --profile minimal --workspace "$ws")
rc=$?
check "minimal run: exit 0" "$rc" '^0$'
check "minimal run: existing gtopt kept" "$out" 'gtopt found: .*/bin/gtopt'
check "minimal run: smoke ok" "$out" 'smoke case ieee_4b_ori: ok'
check "minimal run: no python step" "$out" 'Python tools' !
check "minimal run: login command printed, not run" "$out" 'Install Claude Code \(optional\)'
check "minimal run: nothing installed without --install-tools" "$(cat "$work/calls" 2>/dev/null)" 'apt-get|curl' !
ok "minimal run: gtopt kept elsewhere -> no GTOPT_HOME created" test ! -e "$H/opt/gtopt"
ok "minimal run: no shell rc written" test ! -e "$H/.bashrc"
for f in AGENTS.md CLAUDE.md .cursor/rules/gtopt.mdc README.md .gitattributes \
  cases/README.md .gtopt-ai-env.json; do
  ok "minimal run: $f exists" test -f "$ws/$f"
done
for s in gtopt-install gtopt-wsl-setup gtopt-gui gtopt-cases gtopt-results \
  gtopt-team-repo gtopt-contribute; do
  ok "skill $s installed" test -f "$ws/.claude/skills/$s/SKILL.md"
done
check "skill keeps its front matter" "$(head -2 "$ws/.claude/skills/gtopt-cases/SKILL.md")" '^name: gtopt-cases$'
check "cursor rule front matter" "$(head -5 "$ws/.cursor/rules/gtopt.mdc")" '^alwaysApply: true$'
check "cursor rule from AGENTS.md" "$(cat "$ws/.cursor/rules/gtopt.mdc")" 'You are a gtopt assistant'
ok "examples copied" test -f "$ws/cases/ieee_9b/ieee_9b.json"
ok "examples without output dirs" test ! -e "$ws/cases/ieee_9b/output"
ok "workspace is a git repo" test -d "$ws/.git"
check "report excluded from git" "$(cat "$ws/.git/info/exclude")" '^\.gtopt-ai-env\.json$'
check ".gitattributes: parquet in LFS" "$(cat "$ws/.gitattributes")" '^\*\.parquet filter=lfs'
ok "report is valid JSON" python3 -m json.tool "$ws/.gtopt-ai-env.json"
rep=$(cat "$ws/.gtopt-ai-env.json")
check "report: profile" "$rep" '"profile": "minimal"'
check "report: gtopt version" "$rep" '"version": "9.9.9-test \(fake\)"'
check "report: solvers" "$rep" '"solvers": \["highs", "clp"\]'
check "report: smoke ok" "$rep" '"smoke": "ok"'
check "report: package version" "$rep" "\"version\": \"$(cat "$here/ai/VERSION")\""
check "report: no secrets fields" "$rep" 'token|password|api_key' !

# The user edits AGENTS.md and a skill outside the blocks.
printf '\n## Our team rules\nUse HiGHS for final runs.\n' >>"$ws/AGENTS.md"
printf '\nLocal note.\n' >>"$ws/.claude/skills/gtopt-cases/SKILL.md"
cp "$ws/README.md" "$work/readme.before"
echo "my readme line" >>"$ws/README.md"
out=$(inst "$H" -- --ai --yes --profile minimal --workspace "$ws")
check "second run: package unchanged... except edited" "$out" 'CLAUDE.md:unchanged'
check "second run: examples not recopied" "$out" 'Example cases copied: 0'
check "second run: user README kept" "$(tail -1 "$ws/README.md")" '^my readme line$'
check "second run: user section kept" "$(cat "$ws/AGENTS.md")" '^Use HiGHS for final runs\.$'

# A newer package (other source): --update replaces the block, keeps edits.
pkg2="$work/src2"
mkdir -p "$pkg2"
cp -r "$here/ai" "$pkg2/ai"
echo 9.9.9 >"$pkg2/ai/VERSION"
sed -i 's/^You are a gtopt assistant\./You are the gtopt assistant v2./' "$pkg2/ai/AGENTS.md"
out=$(inst "$H" GTOPT_AI_SRC="$pkg2" -- --ai --yes --update --workspace "$ws")
check "--update: only package + verify" "$out" 'Steps: package verify$'
check "--update: AGENTS.md updated" "$out" 'AGENTS.md:updated'
a=$(cat "$ws/AGENTS.md")
check "--update: new text" "$a" 'You are the gtopt assistant v2\.'
check "--update: old text gone" "$a" '^You are a gtopt assistant\.' !
check "--update: user section kept" "$a" '^Use HiGHS for final runs\.$'
check "--update: marker version" "$a" 'gtopt-ai:begin version=9\.9\.9'
check "--update: skill note kept" "$(cat "$ws/.claude/skills/gtopt-cases/SKILL.md")" '^Local note\.$'
check "--update: report version" "$(cat "$ws/.gtopt-ai-env.json")" '"version": "9\.9\.9"'
out=$(inst "$H" GTOPT_AI_SRC="$pkg2" -- --ai --yes --update --workspace "$ws")
check "--update twice: all unchanged" "$out" ':(new|updated)' !

# ---- AI tools and gh detection --------------------------------------------------
H2="$work/h2"
tb="$work/toolbin"
mkdir -p "$tb"
for t in gh claude codex; do printf '#!/bin/sh\nexit 0\n' >"$tb/$t"; done
chmod +x "$tb"/*
: >"$work/calls"
tools() {
  fn "$H2" 'AI_PROFILE=analyst AI_YES=1 AI_WORKSPACE=$HOME/ws; ai_step_tools; printf "NEXT %s\n" "${AI_NEXT[@]}"' \
    PATH="$tb:$PATHBASE"
}
out1=$(tools)
out2=$(tools)
check "detect: gh found" "$out1" "gh +$tb/gh"
check "detect: claude found" "$out1" "claude +$tb/claude"
check "detect: cursor missing" "$out1" 'cursor +not found'
check "gh present: gh auth login is printed" "$out1" "NEXT To file issues or PRs to gtopt-community/gtopt: run 'gh auth login' yourself"
check "codex present: codex login printed" "$out1" "codex login"
ok "detection is idempotent" test "$out1" == "$out2"
check "gh present: no install attempted" "$(cat "$work/calls")" 'apt-get install.* gh' !
rm "$tb/gh"
: >"$work/calls"
out=$(tools)
check "gh missing, --yes: only reported" "$out" 'NEXT Install the GitHub CLI'
check "gh missing, --yes: no apt-get" "$(cat "$work/calls")" 'apt-get' !
out=$(fn "$H2" 'AI_PROFILE=analyst AI_YES=1 AI_INSTALL_TOOLS=1 AI_WORKSPACE=$HOME/ws; ai_step_tools' \
  PATH="$tb:$PATHBASE")
check "gh missing, --install-tools: apt-get install gh" "$(cat "$work/calls")" 'apt-get install -y -q --no-install-recommends gh'
out=$(fn "$H2" 'AI_PROFILE=minimal AI_YES=1 AI_WORKSPACE=$HOME/ws; ai_step_tools; printf "NEXT %s\n" "${AI_NEXT[@]}"' \
  PATH="$tb:$PATHBASE")
check "minimal profile: gh not offered" "$out" 'GitHub CLI' !

# ---- MCP registration ------------------------------------------------------------
H3="$work/h3"
venv="$H3/.local/share/gtopt/venv"
out=$(fn "$H3" 'AI_YES=1 AI_WORKSPACE=$HOME/ws; ai_step_mcp; echo "rc=$? status=$AI_MCP_STATUS"')
check "mcp: not installed is a skip, not an error" "$out" 'rc=0 status=not-installed'
check "mcp: clear message" "$out" 'gtopt-mcp .* is not installed; skipping'
check "mcp: install hint" "$out" "install.sh --ai --mcp"
mkdir -p "$venv/bin" "$H3/.cursor" "$H3/.codex" "$H3/.config/Claude" "$work/mcpbin"
ln -sf "$(command -v python3)" "$venv/bin/python"
cat >"$venv/bin/gtopt-mcp" <<'EOF'
#!/bin/sh
for a in "$@"; do [ "$a" = --list-tools ] && { echo '{"tools": []}'; exit 0; }; done
exit 0
EOF
cat >"$work/mcpbin/claude" <<EOF
#!/bin/sh
echo "claude \$*" >>"$work/claude.calls"
if [ "\$1 \$2" = "mcp get" ]; then [ -f "$work/claude.registered" ]; exit \$?; fi
if [ "\$1 \$2" = "mcp add" ]; then touch "$work/claude.registered"; fi
exit 0
EOF
chmod +x "$work/mcpbin/claude" "$venv/bin/gtopt-mcp"
printf '{\n  "mcpServers": {\n    "other": {"command": "x"}\n  },\n  "theme": "dark"\n}\n' >"$H3/.cursor/mcp.json"
printf 'model = "o3"\n\n[mcp_servers.other]\ncommand = "y"\n' >"$H3/.codex/config.toml"
mcp() {
  fn "$H3" 'AI_YES=1 AI_WORKSPACE=$HOME/ws; ai_step_mcp; echo "registered=${AI_MCP_REGISTERED[*]}"' \
    PATH="$work/mcpbin:$PATHBASE"
}
out=$(mcp)
check "mcp: list-tools check ok" "$out" 'gtopt-mcp --list-tools: ok'
check "mcp: claude mcp add called" "$(cat "$work/claude.calls")" "^claude mcp add -s user gtopt -- $venv/bin/gtopt-mcp --root $H3/ws --gtopt-bin $bin/gtopt$"
check "mcp: read-only by default (no --allow-run)" "$(cat "$H3/.cursor/mcp.json")" 'allow-run|allow-network' !
check "mcp: diff shown" "$out" 'proposed change to .*mcp.json'
check "mcp: registered list" "$out" 'registered=claude-code Claude Desktop Cursor Codex'
c=$(cat "$H3/.cursor/mcp.json")
check "cursor: other server kept" "$c" '"other"'
check "cursor: other keys kept" "$c" '"theme": "dark"'
check "cursor: gtopt added" "$c" "\"command\": \"$venv/bin/gtopt-mcp\""
ok "cursor: valid JSON" python3 -m json.tool "$H3/.cursor/mcp.json"
ok "cursor: backup kept" compgen -G "$H3/.cursor/mcp.json.gtopt-bak-*"
ok "claude desktop: config created" python3 -m json.tool "$H3/.config/Claude/claude_desktop_config.json"
t=$(cat "$H3/.codex/config.toml")
check "codex: user table kept" "$t" '^\[mcp_servers\.other\]$'
check "codex: model kept" "$t" '^model = "o3"$'
check "codex: gtopt table" "$t" '^\[mcp_servers\.gtopt\]$'
ok "codex: valid TOML" python3 -c 'import sys, tomllib; tomllib.load(open(sys.argv[1], "rb"))' "$H3/.codex/config.toml"
nbak() { local f n=0; for f in "$H3"/.cursor/mcp.json.gtopt-bak-*; do [[ -e $f ]] && n=$((n + 1)); done; echo "$n"; }
nb=$(nbak)
out=$(mcp)
check "mcp second run: claude already registered" "$out" 'Claude Code: gtopt MCP server already registered'
check "mcp second run: cursor already registered" "$out" 'Cursor: gtopt MCP server already registered'
check "mcp second run: codex already registered" "$out" 'Codex: gtopt MCP server already registered'
check "mcp second run: claude add not repeated" "$(grep -c 'mcp add' "$work/claude.calls")" '^1$'
check "mcp second run: no new backup" "$(nbak)" "^$nb$"
check "mcp second run: one gtopt table" "$(grep -c '^\[mcp_servers\.gtopt\]' "$H3/.codex/config.toml")" '^1$'
printf '[mcp_servers.gtopt]\ncommand = "mine"\n' >"$H3/.codex/config.toml"
out=$(mcp)
check "codex: user-managed gtopt table left alone" "$out" 'has its own \[mcp_servers.gtopt\]; not changed'
printf '{broken' >"$H3/.cursor/mcp.json"
out=$(mcp)
check "cursor: invalid JSON left alone" "$out" 'Cursor: cannot read'
check "cursor: invalid JSON untouched" "$(cat "$H3/.cursor/mcp.json")" '^\{broken$'

# --list-tools exit 2 (the mcp extra is missing): skip with the hint.
H5="$work/h5"
v5="$H5/.local/share/gtopt/venv"
mkdir -p "$v5/bin" "$H5/.cursor"
ln -sf "$(command -v python3)" "$v5/bin/python"
printf '#!/bin/sh\necho "the mcp extra is missing: pip install gtopt-scripts[mcp]" >&2\nexit 2\n' >"$v5/bin/gtopt-mcp"
chmod +x "$v5/bin/gtopt-mcp"
out=$(fn "$H5" 'AI_YES=1 AI_WORKSPACE=$HOME/ws; ai_step_mcp; echo "rc=$? status=$AI_MCP_STATUS"')
check "mcp extra missing: skip, rc 0" "$out" 'rc=0 status=extra-missing'
check "mcp extra missing: hint shown" "$out" 'pip install gtopt-scripts\[mcp\]'
ok "mcp extra missing: cursor not touched" test ! -e "$H5/.cursor/mcp.json"
# Options in the registered command: --allow-run, --allow-network, --max-jobs.
cp "$venv/bin/gtopt-mcp" "$v5/bin/gtopt-mcp"
out=$(fn "$H5" 'AI_YES=1 AI_WORKSPACE=$HOME/ws AI_MCP_ALLOW_RUN=1 AI_MCP_ALLOW_NETWORK=1 AI_MCP_MAX_JOBS=3; ai_step_mcp')
c=$(python3 -c 'import json, sys; print(" ".join(json.load(open(sys.argv[1]))["mcpServers"]["gtopt"]["args"]))' "$H5/.cursor/mcp.json")
check "mcp options in the command" "$c" "^--root $H5/ws --gtopt-bin $bin/gtopt --allow-run --allow-network --max-jobs 3$"

# ---- python step installs gtopt-scripts[mcp] with --mcp ----------------------------
uvb="$work/uvbin"
mkdir -p "$uvb"
printf '#!/bin/sh\necho "uv $*" >>"$CALLS"\n' >"$uvb/uv"
chmod +x "$uvb/uv"
: >"$work/calls"
out=$(fn "$work/h6" 'AI_YES=1 AI_MCP=1 AI_PROFILE=minimal AI_SRC=/src; ai_step_python' PATH="$uvb:$PATHBASE")
check "--mcp: python step installs scripts[mcp]" "$(cat "$work/calls")" 'uv pip install -q --python .* /src/scripts\[mcp\]'
: >"$work/calls"
out=$(fn "$work/h6" 'AI_YES=1 AI_PROFILE=analyst AI_SRC=/src; ai_step_python' PATH="$uvb:$PATHBASE")
check "analyst: MCP server offered" "$out" 'Also install the gtopt MCP server.*\[y/N\] no'
check "analyst, --yes, no --mcp: plain scripts" "$(cat "$work/calls")" 'scripts\[mcp\]' !
check "analyst: guiservice requirements" "$(cat "$work/calls")" 'guiservice/requirements.txt'

# Default layout: the venv under GTOPT_HOME, launchers in GTOPT_HOME/bin,
# nothing in ~/.local; uv (if installed) goes to the build cache.
: >"$work/calls"
out=$(fn "$work/h7" 'prefix=$HOME/opt/gtopt AI_YES=1 AI_PROFILE=minimal AI_SRC=/src; ai_step_python; echo "LB=$(launcher_dir)"' PATH="$uvb:$PATHBASE")
check "layout: venv under GTOPT_HOME" "$(cat "$work/calls")" "uv venv -q $work/h7/opt/gtopt/share/gtopt/venv"
check "layout: launchers in GTOPT_HOME/bin" "$out" "^LB=$work/h7/opt/gtopt/bin$"
ok "layout: nothing in ~/.local" test ! -e "$work/h7/.local"
out=$(fn "$work/h8" 'prefix=$HOME/opt/gtopt AI_YES=1 AI_INSTALL_TOOLS=1 AI_PROFILE=minimal AI_SRC=/src; ai_step_python' PATH="$PATHBASE")
check "layout: uv prompt names the cache dir" "$out" "into $work/h8/.cache/gtopt/uv"

# ---- prebuilt release platform check -----------------------------------------------
osr() {  # osr ID VERSION_ID ARCH -> yes|no
  local r="$work/os-$1-$2-$3"
  mkdir -p "$r/etc"
  printf 'ID=%s\nVERSION_ID="%s"\n' "$1" "$2" >"$r/etc/os-release"
  fn "$work/h0" 'if ai_prebuilt_supported; then echo yes; else echo no; fi' \
    GTOPT_INSTALL_ROOT="$r" GTOPT_INSTALL_ARCH="$3"
}
check "prebuilt: Ubuntu 24.04 x86_64" "$(osr ubuntu 24.04 x86_64)" '^yes$'
check "prebuilt: Ubuntu 26.04 x86_64" "$(osr ubuntu 26.04 x86_64)" '^yes$'
check "prebuilt: Ubuntu 25.10 (not LTS)" "$(osr ubuntu 25.10 x86_64)" '^no$'
check "prebuilt: Ubuntu 22.04 (too old)" "$(osr ubuntu 22.04 x86_64)" '^no$'
check "prebuilt: Debian 13" "$(osr debian 13 x86_64)" '^no$'
check "prebuilt: Ubuntu 24.04 arm64" "$(osr ubuntu 24.04 aarch64)" '^no$'

# ---- --dry-run ------------------------------------------------------------------------
H4="$work/h4"
out=$(inst "$H4" SHELL=/bin/zsh -- --ai --yes --dry-run --profile analyst --workspace "$H4/ws" --skip gtopt)
check "dry-run: exit ok" "$?" '^0$'
check "dry-run: prints commands" "$out" '\+ (git|mkdir|cp)'
ok "dry-run: no workspace created" test ! -e "$H4/ws"
ok "dry-run: no venv created" test ! -e "$H4/.local/share/gtopt"
check "dry-run: venv under GTOPT_HOME" "$out" "$H4/opt/gtopt/share/gtopt/venv"
check "dry-run: rc block printed for zsh" "$out" "Would write this block into $H4/\.zshrc"
check "dry-run: block sources env" "$out" "if \[ -f '$H4/opt/gtopt/env' \]; then \. '$H4/opt/gtopt/env'; fi"
ok "dry-run: no GTOPT_HOME created" test ! -e "$H4/opt"
ok "dry-run: no rc written" test ! -e "$H4/.zshrc"
out=$(inst "$H4" -- --ai --yes --dry-run --legacy-layout --profile analyst --workspace "$H4/ws" --skip gtopt)
check "--legacy-layout --ai: venv in ~/.local/share" "$out" "$H4/\.local/share/gtopt/venv"
check "--legacy-layout --ai: no shell setup" "$out" 'Would write this block' !

printf '%d passed, %d failed\n' "$pass" "$fail"
((fail == 0))
