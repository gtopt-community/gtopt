#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# copy_cpm_licenses.sh -- copy the licence files of every CPM dependency
# compiled into the shipped binary into a package's third_party/ dir.
#
#   tools/release/copy_cpm_licenses.sh BUILD_DIR DEST_DIR
#
# The dependencies are the CPMAddPackage calls of the top-level
# CMakeLists.txt (tools/generate_sbom.py --required-cpm-names: spdlog,
# DAW JSON Link and its header libraries, strong_type, xxHash, gtopt-lu,
# ...).  Each one's source tree is CPM_PACKAGE_<name>_SOURCE_DIR in
# BUILD_DIR/CMakeCache.txt; its LICENSE* / COPYING* / NOTICE* files go to
# DEST_DIR/<name>.<file> (spdlog -> spdlog.LICENSE, gtopt_lu ->
# gtopt_lu.LICENSE-MIT + gtopt_lu.LICENSE-APACHE).  MIT, BSD and
# Apache-2.0 require the notice in binary distributions: a dependency
# with no licence file found fails the packaging (rc 1), so a new CPM
# dependency cannot ship without its licence.  Used by
# tools/release/package_linux.sh and the Windows packaging job.
set -euo pipefail

die() { echo "copy_cpm_licenses.sh: $*" >&2; exit 1; }
(($# == 2)) || die "usage: $0 BUILD_DIR DEST_DIR"
build_dir=$1 dest=$2
cache=$build_dir/CMakeCache.txt
[[ -r $cache ]] || die "$cache not found"
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
mkdir -p "$dest"

names=$(python3 "$repo/tools/generate_sbom.py" --required-cpm-names)
[[ -n $names ]] || die "no CPM dependency found in $repo/CMakeLists.txt"
missing=()
while IFS= read -r name; do
  src=$(sed -n "s/^CPM_PACKAGE_${name}_SOURCE_DIR:[A-Z]*=//p" "$cache" | head -n1)
  [[ -n $src ]] || src=$(sed -n "s/^${name}_SOURCE_DIR:[A-Z]*=//p" "$cache" | head -n1)
  found=0
  if [[ -n $src && -d $src ]]; then
    for f in "$src"/LICENSE* "$src"/LICENCE* "$src"/COPYING* "$src"/NOTICE*; do
      [[ -f $f ]] || continue
      cp "$f" "$dest/$name.$(basename "$f")"
      printf '    %-34s <- %s\n' "$name.$(basename "$f")" "$f"
      found=1
    done
  fi
  ((found)) || missing+=("$name (source dir '${src:-not in CMakeCache}')")
done <<<"$names"
if ((${#missing[@]})); then
  die "no licence file for: ${missing[*]}"
fi
