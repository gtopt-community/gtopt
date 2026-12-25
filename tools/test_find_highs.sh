#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# test_find_highs.sh -- configure tests of cmake_local/FindHiGHS.cmake on
# fake HiGHS prefixes (no compiler, no HiGHS build; a few seconds):
#   * HIGHS_ROOT_DIR wins COMPLETELY over a HiGHS in CMAKE_PREFIX_PATH
#     (headers AND library; CMake searches CMAKE_PREFIX_PATH before HINTS);
#   * HIGHS_ROOT_DIR unset: the general search (CMAKE_PREFIX_PATH);
#   * ~/opt/highs-<pin>-hipo is preferred over ~/opt/highs-<pin>;
#   * a static HiGHS with HiPO links libhighs_extras.a + libopenblas.a
#     from its own root;
#   * headers and library from two installs: FATAL_ERROR naming both;
#   * symlinks (a ~/.local/lib -> <prefix>/lib chain, a symlinked ~/opt)
#     into ONE install pass: roots are compared after realpath.
# Usage: bash tools/test_find_highs.sh   (exit 1 on any failure)
set -uo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(dirname "$here")
base=${TMPDIR:-$HOME/tmp}
mkdir -p "$base"
work=$(mktemp -d -p "$base" test-find-highs.XXXXXX)
trap 'rm -rf "$work"' EXIT
pass=0 fail=0

# mkpfx DIR hipo|nohipo shared|static
mkpfx() {
  local d=$1
  mkdir -p "$d/include/highs" "$d/lib"
  : >"$d/include/highs/Highs.h"
  {
    printf '#define HIGHS_VERSION_MAJOR 1\n#define HIGHS_VERSION_MINOR 16\n'
    printf '#define HIGHS_VERSION_PATCH 1\n'
    if [ "$2" = hipo ]; then printf '#define HIPO\n'; else printf '/* #undef HIPO */\n'; fi
    if [ "$3" = shared ]; then printf '#define HIGHS_SHARED_EXTRAS_LIBRARY\n'; fi
  } >"$d/include/highs/HConfig.h"
  if [ "$3" = shared ]; then
    : >"$d/lib/libhighs.so.1.16.1"
    ln -sfn libhighs.so.1.16.1 "$d/lib/libhighs.so"
    : >"$d/lib/libhighs_extras.so"
  else
    : >"$d/lib/libhighs.a"
    if [ "$2" = hipo ]; then
      : >"$d/lib/libhighs_extras.a"
      : >"$d/lib/libopenblas.a"
    fi
  fi
}

proj=$work/proj
mkdir -p "$proj"
cat >"$proj/CMakeLists.txt" <<EOF
cmake_minimum_required(VERSION 3.25)
project(find_highs_test NONE)
set(CMAKE_FIND_LIBRARY_PREFIXES lib)
set(CMAKE_FIND_LIBRARY_SUFFIXES .so .a)
list(APPEND CMAKE_MODULE_PATH "$root/cmake_local")
find_package(HiGHS MODULE)
message(STATUS "T_INC=\${HIGHS_INCLUDE_DIR}")
message(STATUS "T_LIB=\${HIGHS_LIBRARY}")
message(STATUS "T_LIBS=\${HIGHS_LIBRARIES}")
EOF

# conf NAME [env VAR=...] -- [cmake args]: output in $out, rc in $rc
conf() {
  local name=$1
  shift
  local -a envs=()
  while [ "$1" != -- ]; do envs+=("$1"); shift; done
  shift
  rm -rf "$work/b-$name"
  out=$(env -u HIGHS_ROOT_DIR -u HiGHS_ROOT HOME="$work/home-$name" "${envs[@]}" \
    cmake -S "$proj" -B "$work/b-$name" "$@" 2>&1)
  rc=$?
}
check() {  # check NAME PATTERN [!]
  if grep -qE -- "$2" <<<"$out"; then
    [ "${3:-}" = '!' ] && { echo "FAIL: $1"; fail=$((fail + 1)); return; }
  else
    [ "${3:-}" != '!' ] && { echo "FAIL: $1 (no /$2/)"; printf '%s\n' "$out" | tail -n 15; fail=$((fail + 1)); return; }
  fi
  pass=$((pass + 1))
}

hipo=$work/highs-hipo nohipo=$work/dotlocal static=$work/highs-static
mkpfx "$hipo" hipo shared
mkpfx "$nohipo" nohipo shared
mkpfx "$static" hipo static

conf root -- -DHIGHS_ROOT_DIR="$hipo" -DCMAKE_PREFIX_PATH="$nohipo"
check "explicit root: configure ok" "Configuring done"
check "explicit root: include from HIGHS_ROOT_DIR" "T_INC=$hipo/include/highs$"
check "explicit root: library from HIGHS_ROOT_DIR" "T_LIB=$hipo/lib/libhighs.so$"
check "explicit root: nothing from CMAKE_PREFIX_PATH" "T_(INC|LIB)=$nohipo" !

conf envroot HIGHS_ROOT_DIR="$hipo" -- -DCMAKE_PREFIX_PATH="$nohipo"
check "env HIGHS_ROOT_DIR: library from it" "T_LIB=$hipo/lib/libhighs.so$"
conf hgroot -- -DHiGHS_ROOT="$hipo" -DCMAKE_PREFIX_PATH="$nohipo"
check "HiGHS_ROOT: library from it" "T_LIB=$hipo/lib/libhighs.so$"

conf unset -- -DCMAKE_PREFIX_PATH="$nohipo"
check "no root: general search finds CMAKE_PREFIX_PATH include" "T_INC=$nohipo/include/highs$"
check "no root: general search finds CMAKE_PREFIX_PATH library" "T_LIB=$nohipo/lib/libhighs.so$"

conf empty -- -DHIGHS_ROOT_DIR="$work/no-highs" -DCMAKE_PREFIX_PATH="$nohipo"
check "root without HiGHS: falls back to the general search" "T_LIB=$nohipo/lib/libhighs.so$"

mkpfx "$work/home-pref/opt/highs-1.16.1" nohipo shared
mkpfx "$work/home-pref/opt/highs-1.16.1-hipo" hipo shared
conf pref --
check "-hipo prefix preferred: include" "T_INC=$work/home-pref/opt/highs-1.16.1-hipo/include/highs$"
check "-hipo prefix preferred: library" "T_LIB=$work/home-pref/opt/highs-1.16.1-hipo/lib/libhighs.so$"
mkpfx "$work/home-plain/opt/highs-1.16.1" hipo shared
conf plain --
check "plain pin prefix when no -hipo" "T_LIB=$work/home-plain/opt/highs-1.16.1/lib/libhighs.so$"

conf static -- -DHIGHS_ROOT_DIR="$static" -DCMAKE_PREFIX_PATH="$nohipo"
check "static HiPO: libhighs.a from its root" "T_LIB=$static/lib/libhighs.a$"
check "static HiPO: extras + openblas from the same root" \
  "T_LIBS=$static/lib/libhighs.a;$static/lib/libhighs_extras.a;$static/lib/libopenblas.a$"

conf mixed -- -DHIGHS_INCLUDE_DIR="$hipo/include/highs" \
  -DHIGHS_LIBRARY="$nohipo/lib/libhighs.so"
check "mixed include/library: configure fails" "different installs"
check "mixed: names the include" "HIGHS_INCLUDE_DIR = $hipo/include/highs"
check "mixed: names the library" "HIGHS_LIBRARY     = $nohipo/lib/libhighs.so"
if [ "$rc" != 0 ]; then pass=$((pass + 1)); else echo "FAIL: mixed rc 0"; fail=$((fail + 1)); fi

check "mixed: hints at a stale cache" "delete the HIGHS_"

# false positive seen on a shared host: ~/.local/lib/libhighs.so -> libhighs.so.1 ->
# <prefix>/lib/libhighs.so.1 is the SAME install as <prefix>/include.
real=$work/real-opt/highs-1.16.1
mkpfx "$real" hipo shared
ln -sfn libhighs.so.1.16.1 "$real/lib/libhighs.so.1"
mkdir -p "$work/dotlocal2/lib"
ln -sfn "$real/lib/libhighs.so.1" "$work/dotlocal2/lib/libhighs.so.1"
ln -sfn libhighs.so.1 "$work/dotlocal2/lib/libhighs.so"
conf chain -- -DHIGHS_INCLUDE_DIR="$real/include/highs" \
  -DHIGHS_LIBRARY="$work/dotlocal2/lib/libhighs.so"
check "symlink chain into the same prefix: configure ok" "Configuring done"
check "symlink chain: no mixed-install error" "different installs" !

# A symlinked prefix (~/opt -> /home/<user>/opt): include through the
# link, library through the real path, and both through the link.
ln -sfn "$work/real-opt" "$work/opt-link"
conf linkpfx -- -DHIGHS_INCLUDE_DIR="$work/opt-link/highs-1.16.1/include/highs" \
  -DHIGHS_LIBRARY="$real/lib/libhighs.so"
check "symlinked prefix vs real path: configure ok" "Configuring done"
conf linkroot -- -DHIGHS_ROOT_DIR="$work/opt-link/highs-1.16.1"
check "symlinked HIGHS_ROOT_DIR: configure ok" "Configuring done"
check "symlinked HIGHS_ROOT_DIR: library found" "T_LIB=$work/opt-link/highs-1.16.1/lib/libhighs.so$"

# Two REAL different installs, one reached through a symlink: still FATAL.
mkdir -p "$work/dotlocal3/lib"
ln -sfn "$nohipo/lib/libhighs.so" "$work/dotlocal3/lib/libhighs.so"
conf chainmixed -- -DHIGHS_INCLUDE_DIR="$real/include/highs" \
  -DHIGHS_LIBRARY="$work/dotlocal3/lib/libhighs.so"
check "symlink into another install: still FATAL" "different installs"
if [ "$rc" != 0 ]; then pass=$((pass + 1)); else echo "FAIL: chainmixed rc 0"; fail=$((fail + 1)); fi

echo "$pass passed, $fail failed"
[ "$fail" = 0 ]
