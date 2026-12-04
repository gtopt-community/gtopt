#!/usr/bin/env bash
# Allocate a fresh scratch build directory for agent/background builds.
# mktemp is atomic so concurrent agents never collide on the same path.
#
# Default: builds live under ~/tmp/ (or $TMPDIR when set) — never under
# /tmp/, since WSL2 /tmp/ has historically been tmpfs-backed (RAM-eating)
# and the SDDP WorkPool starved when /tmp/ filled.  See the
# project_tmp_tmpfs_to_disk and feedback_build_in_home_tmp notes.
#
# --in-tree [TAG]: create the dir inside the current git checkout instead,
# as <checkout>/build-<TAG>-XXXX (TAG defaults to "scratch"; ignored by
# git via the /build* rule).  Every such dir sits at the same position
# inside its checkout, so ccache (base_dir = common root, see
# cmake_local/Ccache.cmake) sees the same relative paths in every worktree
# and shares objects between them.  A dir under ~/tmp/ is a sibling of
# the worktree whose relative path contains the worktree name, so a new
# worktree starts from an empty cache (6 hits of 223 library compiles,
# vs 218 of 223 in-tree).  Delete the dir when done, as with the default.
#
# Usage:
#   BUILD_DIR=$(bash tools/mk_scratch_build.sh)
#   BUILD_DIR=$(bash tools/mk_scratch_build.sh --in-tree [TAG])
#   cmake -S all -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=CIFast ...
set -euo pipefail

if [[ "${1:-}" == "--in-tree" ]]; then
  tag="${2:-scratch}"
  if [[ ! "$tag" =~ ^[A-Za-z0-9._-]+$ ]]; then
    echo "mk_scratch_build.sh: bad TAG '$tag' (letters, digits, . _ - only)" >&2
    exit 2
  fi
  root=$(git rev-parse --show-toplevel)
  exec mktemp -d -p "$root" "build-${tag}-XXXX"
elif [[ $# -gt 0 ]]; then
  echo "usage: mk_scratch_build.sh [--in-tree [TAG]]" >&2
  exit 2
fi

BASE="${TMPDIR:-$HOME/tmp}"
mkdir -p "$BASE"
exec mktemp -d -p "$BASE" gtopt-build-XXXX
