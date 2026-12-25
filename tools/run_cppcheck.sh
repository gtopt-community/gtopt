#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# tools/run_cppcheck.sh -- cppcheck as an extra, optional C++ static
# analyser (complements clang-tidy / clang-analyzer, the sanitizers and
# CodeQL).  Not a per-commit requirement; runs in the local nightly.
#
# Usage:
#   tools/run_cppcheck.sh [-p DB] [-j N] [opts] [file.cpp ...]  given files,
#                                       else *.cpp changed against HEAD
#   tools/run_cppcheck.sh [-p DB] [-j N] [opts] --base REF  files changed
#                                       since merge-base(REF, HEAD)
#   tools/run_cppcheck.sh [-p DB] [-j N] [opts] --all  every library TU
#                                       (source/, standalone/, plugins/)
#   tools/run_cppcheck.sh --configure [DIR]  create the compile DB
# Options:
#   --tests             with --all: also test/source/*.cpp
#   --fail-on LIST      severities that make the exit status 1
#                       [error,warning]; "none" = advisory, always rc 0
#   --exhaustive        --check-level=exhaustive (slower, more paths)
#   --reduced           --check-level=reduced; use it with --all (a file that
#                       includes the LP layer takes minutes at any level)
#   --report FILE       also write the findings (one per line) to FILE
#
# Compile DB: the same configure-only, non-unity DB as tools/run_tidy.sh
# (-p <dir|compile_commands.json>, else $GTOPT_CPPCHECK_DB, else
# $GTOPT_TIDY_DB, else ./build-tidy; created on first use with
# `run_tidy.sh --configure`).  A filtered copy is handed to cppcheck via
# --project: only the selected TUs, and only the project's own -I paths.
# The -isystem paths (CPM third-party: spdlog, daw_json_link, strong_type,
# ...) are dropped, so cppcheck neither parses nor reports on them (and a
# run stays minutes instead of hours); the standard library is modelled
# by cppcheck's std.cfg, never parsed.  Headers of include/gtopt are
# analysed through the TUs that include them.
#
# Checks: --enable=warning,performance,portability (error is always on).
# Deliberately NOT enabled (check-level decisions):
#   style          ~thousands of stylistic findings that overlap with the
#                  clang-tidy set (readability-*, modernize-*, misc-const-
#                  correctness) and .clang-format; no new bug class.
#   information    missingInclude* (third-party headers are dropped on
#                  purpose) and checker-limit notes.
#   unusedFunction needs whole-program analysis with -j 1 and reports
#                  every API entry point used only by tests / plugins.
# Dropped id (--suppress on the command line, not in cppcheck.supp):
#   duplInheritedMember  the element LP classes (GeneratorLP, LineLP,
#                  DemandLP, ...) shadow CapacityObjectBase::add_to_output
#                  on purpose and forward to it (static polymorphism; no
#                  virtual dispatch on that path).  All 20 hits on master
#                  (2026-12) were this idiom.
# --std: c++26 when the cppcheck build accepts it (>= 2.16), else c++20.
#
# Exit status: cppcheck itself runs without --error-exitcode; the
# findings are parsed (template "{file}:{line}:{column}: {severity}:
# {message} [{id}]") and the status is 1 only when a finding of a
# --fail-on severity remains (error,warning by default; performance and
# portability are advisory) or cppcheck gave up in a header.  2 = setup error.  A count per id is printed.
#
# Suppressions: tools/cppcheck.supp (one id[:file[:line]] per line, each
# with a one-line reason) and inline `// cppcheck-suppress id` comments
# (--inline-suppr).  No blanket (id-only, all-files) suppressions there
# unless the id is a parser limitation documented in that file.
#
# Cache: --cppcheck-build-dir=${GTOPT_CPPCHECK_BUILD_DIR:-
# ${TMPDIR:-/tmp}/cppcheck-$USER/<hash of checkout>}: unchanged TUs are
# not re-analysed.  GTOPT_CPPCHECK_NO_CACHE=1 disables it.
#
# Tool: $CPPCHECK, else `cppcheck` on PATH (needs >= 2.13 for
# --check-level; newer releases parse more C++23/26).
set -euo pipefail

repo_root=$(git rev-parse --show-toplevel)
db="${GTOPT_CPPCHECK_DB:-${GTOPT_TIDY_DB:-}}"
jobs=$(nproc)
mode=changed
base=""
tests=0
fail_on="error,warning"
check_level=normal
report=""
files=()
while [[ $# -gt 0 ]]; do
  case "$1" in
    -p) db="$2"; shift 2 ;;
    -j) jobs="$2"; shift 2 ;;
    -j*) jobs="${1#-j}"; shift ;;
    --all) mode=all; shift ;;
    --tests) tests=1; shift ;;
    --base) mode=base; base="$2"; shift 2 ;;
    --fail-on) fail_on="$2"; shift 2 ;;
    --exhaustive) check_level=exhaustive; shift ;;
    --reduced) check_level=reduced; shift ;;
    --report) report="$2"; shift 2 ;;
    --configure)
      shift
      exec bash "$repo_root/tools/run_tidy.sh" --configure "$@" ;;
    -h|--help) sed -n '3,67p' "$0"; exit 0 ;;
    *) files+=("$(realpath -m "$1")"); shift ;;
  esac
done

cppcheck_bin="${CPPCHECK:-$(command -v cppcheck || true)}"
if [[ -z "$cppcheck_bin" ]]; then
  echo "run_cppcheck: cppcheck not found (apt install cppcheck, or set" \
       "CPPCHECK)" >&2
  exit 2
fi
version=$("$cppcheck_bin" --version | awk '{print $2}')

# Default DB: ./build-tidy (shared with run_tidy.sh), created on first use.
if [[ -z "$db" ]]; then
  db="${repo_root}/build-tidy"
  if [[ ! -f "$db/compile_commands.json" ]]; then
    echo "run_cppcheck: creating the compile DB in $db (first use)"
    bash "$repo_root/tools/run_tidy.sh" --configure "$db"
  fi
fi
[[ -f "$db" ]] && db=$(dirname "$db")
if [[ ! -f "$db/compile_commands.json" ]]; then
  echo "run_cppcheck: no compile_commands.json in '$db'" \
       "(use -p, or create one with: $0 --configure)" >&2
  exit 2
fi

changed_cpp() {
  git -C "$repo_root" diff --name-only --diff-filter=d "$1" \
    | grep -E '\.(cpp|hpp)$' | sed "s|^|${repo_root}/|" || true
}
if [[ "$mode" == base ]]; then
  mapfile -t files < <(changed_cpp \
    "$(git -C "$repo_root" merge-base "$base" HEAD)")
elif [[ "$mode" == changed && ${#files[@]} -eq 0 ]]; then
  mapfile -t files < <(changed_cpp HEAD)
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/run_cppcheck.XXXXXX")
trap 'rm -rf "$work"' EXIT

# Filtered compile DB: selected TUs; -D / -I (project) / -std only.
filter_py=$(cat <<'EOF'
import json, os, shlex, sys
root, db_json, out_json, mode, tests, *want = sys.argv[1:]
root = os.path.realpath(root)
with open(db_json, encoding="utf-8") as fh:
    db = json.load(fh)

def path_of(e):
    return os.path.realpath(os.path.join(e.get("directory", ""), e["file"]))

def project_rel(f):
    rel = os.path.relpath(f, root)
    if rel.startswith(("..", "build", "cpm_modules", "_deps")):
        return None
    return rel

lib_dirs = ("source/", "standalone/", "plugins/")
by_path = {path_of(e): e for e in db}
selected = []
if mode == "all":
    for f in sorted(by_path):
        rel = project_rel(f)
        if rel is None or not rel.endswith(".cpp"):
            continue
        if rel.startswith(lib_dirs) or (tests == "1"
                                        and rel.startswith("test/source/")):
            selected.append(f)
else:
    by_name = {}
    for f in by_path:
        by_name.setdefault(os.path.basename(f), []).append(f)
    for w in want:
        if w.endswith(".hpp"):
            stem = os.path.basename(w)[: -len(".hpp")]
            for name in (f"{stem}.cpp", f"test_{stem}.cpp"):
                selected += [f for f in by_name.get(name, [])
                             if project_rel(f) is not None]
            continue
        f = os.path.realpath(w)
        if f in by_path:
            selected.append(f)
        else:
            print(f"run_cppcheck: not in the compile DB, skipped: "
                  f"{os.path.relpath(f, root)}", file=sys.stderr)
selected = list(dict.fromkeys(selected))

def keep_args(e):
    args = e.get("arguments") or shlex.split(e["command"])
    out = [args[0]]
    i = 1
    while i < len(args):
        a = args[i]
        if a in ("-I", "-D", "-U"):
            nxt = args[i + 1]
            if a != "-I" or project_rel(os.path.realpath(
                    os.path.join(e.get("directory", ""), nxt))) is not None \
                    or "/_deps/gtopt-build/" in nxt:
                out += [a, nxt]
            i += 2
            continue
        if a.startswith(("-D", "-U")) or a.startswith("-std="):
            out.append(a)
        elif a.startswith("-I"):
            p = os.path.realpath(os.path.join(e.get("directory", ""), a[2:]))
            # project includes + gtopt's generated headers in the build dir
            if project_rel(p) is not None or "/_deps/gtopt-build/" in a:
                out.append(a)
        elif a == "-isystem":
            i += 1  # third-party: dropped on purpose
        i += 1
    # cppcheck defines no compiler macros (__clang__, __GNUC__) and does
    # not see boost, so fmap.hpp's backend autodetection would hit its
    # #error: pin the backend the clang-22 DB compiles with.
    # (GTOPT_USE_ARROW is no backend: match the two backend macros only.)
    if not any("_FLAT_MAP" in a for a in out):
        out.append("-DGTOPT_USE_BOOST_FLAT_MAP")
    # cppcheck cannot parse `[]() consteval {`: the syntax error in
    # as_label.hpp made it skip every file that includes it.
    out.append("-Dconsteval=")
    return out + ["-c", path_of(e)]

entries = [{"directory": by_path[f].get("directory", root),
            "file": f, "arguments": keep_args(by_path[f])} for f in selected]
with open(out_json, "w", encoding="utf-8") as fh:
    json.dump(entries, fh, indent=1)
print(len(entries))
EOF
)
n=$(python3 -c "$filter_py" "$repo_root" "$db/compile_commands.json" \
  "$work/compile_commands.json" "$mode" "$tests" "${files[@]}")
if [[ "$n" == 0 ]]; then
  echo "run_cppcheck: no .cpp files to check"
  exit 0
fi

std=c++26
if ! echo 'int main() { return 0; }' > "$work/probe.cpp" \
   || ! "$cppcheck_bin" -q --std=c++26 "$work/probe.cpp" > /dev/null 2>&1; then
  std=c++20
fi

cache_args=()
if [[ "${GTOPT_CPPCHECK_NO_CACHE:-0}" != 1 ]]; then
  key=$(printf '%s' "$repo_root" | sha1sum | cut -c1-8)
  cache_dir="${GTOPT_CPPCHECK_BUILD_DIR:-${TMPDIR:-/tmp}/cppcheck-${USER:-user}/${key}}"
  mkdir -p "$cache_dir"
  cache_args=(--cppcheck-build-dir="$cache_dir")
fi

supp="$repo_root/tools/cppcheck.supp"
echo "run_cppcheck: cppcheck $version, $n TU(s), --std=$std," \
     "-j $jobs, check-level $check_level, DB $db"

out="$work/findings.txt"
t0=$(date +%s)
rc=0
"$cppcheck_bin" \
  --project="$work/compile_commands.json" \
  --enable=warning,performance,portability \
  --std="$std" --library=posix \
  --check-level="$check_level" \
  --inline-suppr --suppressions-list="$supp" \
  --suppress=duplInheritedMember \
  --template='{file}:{line}:{column}: {severity}: {message} [{id}]' \
  --quiet -j "$jobs" "${cache_args[@]}" \
  2> "$out" || rc=$?
dt=$(( $(date +%s) - t0 ))

# Keep only finding lines (drop the code excerpts some ids print).
grep -E '^[^ ]+:[0-9]+:[0-9]+: [a-z]+: .* \[[A-Za-z0-9_]+\]$' "$out" \
  | sed "s|^${repo_root}/||" | sort -u > "$work/all.txt" || true
# After a syntaxError / preprocessorErrorDirective cppcheck drops the rest
# of the file: that is a file it did not analyse, not a finding.
unread_re='\[(syntaxError|preprocessorErrorDirective)\]$'
grep -E "$unread_re" "$work/all.txt" > "$work/unread.txt" || true
grep -vE "$unread_re" "$work/all.txt" > "$work/hits.txt" || true
cat "$work/hits.txt"
[[ -n "$report" ]] && cp "$work/hits.txt" "$report"
if [[ $rc -ne 0 ]]; then
  echo "run_cppcheck: cppcheck exited with $rc" >&2
  grep -vE '^[^ ]+:[0-9]+:[0-9]+: ' "$out" | head -20 >&2 || true
  exit 2
fi

unread=$(wc -l < "$work/unread.txt")
if [[ "$unread" -gt 0 ]]; then
  echo "run_cppcheck: ${unread} place(s) where cppcheck gave up; every file" \
       "that contains or includes one was NOT analysed:"
  sed 's/^/  /' "$work/unread.txt"
fi
total=$(wc -l < "$work/hits.txt")
echo "run_cppcheck: ${total} finding(s) in ${dt} s"
if [[ "$total" -gt 0 ]]; then
  echo "run_cppcheck: by id:"
  sed -E 's/.*: ([a-z]+): .* \[([A-Za-z0-9_]+)\]$/\1 \2/' "$work/hits.txt" \
    | sort | uniq -c | sort -rn | sed 's/^/  /'
fi
# One unreadable header hides most of the project: never a pass.
if grep -qE '\.(hpp|h):' "$work/unread.txt"; then
  echo "run_cppcheck: FAIL (cppcheck cannot read a header)"
  exit 1
fi
[[ "$fail_on" == none ]] && exit 0
fail_re="$(echo "$fail_on" | tr ',' '|')"
if grep -qE ": (${fail_re}): " "$work/hits.txt"; then
  echo "run_cppcheck: FAIL (findings of severity ${fail_on})"
  exit 1
fi
exit 0
