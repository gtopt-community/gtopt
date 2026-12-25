#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# package_release_tarball.sh -- the open release tarball
# (gtopt-<tag>-linux-x86_64.tar.gz) in the INSTALL layout, made with
# `cmake --install` from an already built build dir (no compile):
#
#   <name>/bin/gtopt
#   <name>/lib/libspdlog.so.<soname>          ($ORIGIN/../lib of bin/gtopt)
#   <name>/lib/gtopt/plugins/libgtopt_solver_highs.so (+ .build-id)
#   <name>/lib/gtopt/plugins/libhighs.so.1, libhighs_extras.so (HiPO,
#                            OpenBLAS linked in; next to the plugin, $ORIGIN)
#   <name>/share/gtopt/gtopt-defaults.conf, install-manifest.json, ...
#   <name>/LICENSE*, README.md, THIRD_PARTY_NOTICES.md
#
# gtopt reads its defaults file at the fixed install-relative path
# <exe_dir>/../share/gtopt (#592) and loads plugins only from
# <prefix>/lib/gtopt/plugins (closed by default), so a flat tarball can
# not solve.  Only the plugins the build produced are installed
# (GTOPT_INSTALL_BUILT_PLUGINS_ONLY).  The HiGHS libraries are installed
# and hashed into the install manifest (GTOPT_SEALED_EXTRA_LIBS).
#
#   tools/package_release_tarball.sh --build-dir DIR --highs-prefix DIR
#       --name NAME --out DIST [--stage DIR] [--no-smoke]
#
# Checks: HiGHS ships with HiPO; the tarball, extracted elsewhere, runs
# --version and solves cases/ieee_9b with barrier on HiPO
# (tools/check_hipo_smoke.sh) from another directory.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
src=$(dirname "$here")
build="" highs_prefix="" name="" out="" stage="" smoke=1
while [ $# -gt 0 ]; do
  case "$1" in
    --build-dir) build=$2; shift 2 ;;
    --highs-prefix) highs_prefix=$2; shift 2 ;;
    --name) name=$2; shift 2 ;;
    --out) out=$2; shift 2 ;;
    --stage) stage=$2; shift 2 ;;
    --no-smoke) smoke=0; shift ;;
    -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
    *) echo "package_release_tarball: unknown option $1" >&2; exit 2 ;;
  esac
done
for v in build highs_prefix name out; do
  [ -n "${!v}" ] || { echo "package_release_tarball: --${v//_/-} is required" >&2; exit 2; }
done
build=$(cd -- "$build" && pwd)
mkdir -p "$out"
out=$(cd -- "$out" && pwd)
[ -n "$stage" ] || stage="$out/../stage"
mkdir -p "$stage"
stage=$(cd -- "$stage" && pwd)
prefix=$stage/$name
rm -rf "$prefix"
tmp=$(mktemp -d -p "${RUNNER_TEMP:-${TMPDIR:-$HOME/tmp}}" gtopt-release.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
say() { printf '\n== %s\n' "$*"; }

say "1. HiGHS libraries with HiPO (named by soname)"
python3 -I "$here/sealed_package.py" hipo-libs "$highs_prefix/lib" > "$tmp/hipo-libs.txt"
mkdir -p "$tmp/libs"
extra=()
while IFS=$'\t' read -r lib path; do
  ln -sf "$path" "$tmp/libs/$lib"
  extra+=("$tmp/libs/$lib")
  printf '  %s (%s)\n' "$lib" "$path"
done < "$tmp/hipo-libs.txt"

say "2. reconfigure: built plugins only, HiGHS libraries in the manifest"
extra_list=$(IFS=';'; echo "${extra[*]}")
cmake -DGTOPT_INSTALL_BUILT_PLUGINS_ONLY=ON \
  "-DGTOPT_SEALED_EXTRA_LIBS=${extra_list}" \
  "-DGTOPT_SEALED_MANIFEST_FILES=" "$build" > /dev/null

say "3. install -> $prefix"
root_dir=$(dirname "$(find "$build" -path '*/plugins/cmake_install.cmake' \
  -not -path '*/standalone/*' -print -quit)")
root_dir=$(dirname "$root_dir")
cmake --install "$root_dir" --prefix "$prefix" > "$tmp/install-root.log"
cmake --install "$build/standalone" --prefix "$prefix" > "$tmp/install-exe.log"
cp "$src"/LICENSE "$src"/LICENSE-* "$src"/README.md \
   "$src"/THIRD_PARTY_NOTICES.md "$prefix/"
chmod -R go-w "$prefix"
for f in bin/gtopt share/gtopt/gtopt-defaults.conf \
         share/gtopt/install-manifest.json \
         lib/gtopt/plugins/libgtopt_solver_highs.so \
         lib/gtopt/plugins/libhighs.so.1 lib/gtopt/plugins/libhighs_extras.so; do
  test -e "$prefix/$f" || { echo "package_release_tarball: $f missing" >&2; exit 1; }
done
ls "$prefix"/lib/libspdlog.so.* > /dev/null 2>&1 || {
  echo "package_release_tarball: lib/libspdlog.so.* missing" >&2; exit 1; }
# Nothing from CPM dependencies' own install rules (headers, CMake
# packages, pkg-config files, unversioned dev symlinks).
leaks=$(cd "$prefix" && find include lib/cmake lib/pkgconfig -print 2>/dev/null || true)
leaks+=$(cd "$prefix" && find lib -maxdepth 1 -name '*.so' -print)
if [ -n "$leaks" ]; then
  echo "package_release_tarball: development files leaked into the install:" >&2
  printf '%s\n' "$leaks" >&2
  exit 1
fi
for f in libhighs.so.1 libhighs_extras.so; do
  readelf -d "$prefix/lib/gtopt/plugins/$f" | grep -qE "R(UN)?PATH.*[$]ORIGIN" || {
    echo "package_release_tarball: $f has no \$ORIGIN RUNPATH" >&2; exit 1; }
done
(cd "$prefix" && find . -type f -o -type l | sort | sed 's|^\./|  |')

say "4. tarball"
SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-$(git -C "$src" log -1 --format=%ct)}
tar --sort=name --owner=0 --group=0 --numeric-owner \
  --mtime="@${SOURCE_DATE_EPOCH}" -C "$stage" -czf "$out/$name.tar.gz" "$name"
ls -la "$out/$name.tar.gz"

if [ "$smoke" = 1 ]; then
  say "5. smoke from the extracted tarball (another directory)"
  mkdir -p "$tmp/x" "$tmp/cwd"
  tar -xzf "$out/$name.tar.gz" -C "$tmp/x"
  (cd "$tmp/cwd" && "$tmp/x/$name/bin/gtopt" --version)
  (cd "$tmp/cwd" && bash "$here/check_hipo_smoke.sh" \
     "$tmp/x/$name/bin/gtopt" "$src/cases/ieee_9b")
fi
echo "package_release_tarball: $out/$name.tar.gz"
