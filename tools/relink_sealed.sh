#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Turn a built gtopt build directory into the sealed variant by RELINKING
# only (docs/security/sealed-install.md, "Published variants"), then
# install it.  GTOPT_SEALED is a link-time switch of the gtopt executable
# (cmake_local/SealedBuild.cmake), so the compiled objects are reused.
#
#   tools/relink_sealed.sh -B BUILD_DIR --prefix PREFIX
#                          [--extra-lib LIB]... [--sign-key KEY]
#
#   -B BUILD_DIR     a configured and fully built Ninja build dir; it
#                    becomes a sealed build (use a copy / dedicated dir)
#   --prefix DIR     install prefix (must not exist or be empty)
#   --extra-lib LIB  shared library a plugin needs, named by its soname
#                    (e.g. .../libhighs.so.1); installed next to the
#                    plugins and hashed into the install manifest
#   --sign-key KEY   minisign secret key for the install manifest
#
# Refuses (exit 3) when Ninja would compile anything: the variant must be
# made from the already compiled objects.  Exit 0 = installed sealed gtopt
# that reports sealed mode.
set -euo pipefail

build="" prefix="" sign_key=""
extra=()
while [ $# -gt 0 ]; do
  case "$1" in
    -B) build=$2; shift 2 ;;
    --prefix) prefix=$2; shift 2 ;;
    --extra-lib) extra+=("$2"); shift 2 ;;
    --sign-key) sign_key=$2; shift 2 ;;
    -h | --help) sed -n '3,22p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$build" ] && [ -n "$prefix" ] || {
  echo "-B BUILD_DIR and --prefix DIR are required" >&2
  exit 2
}
[ -f "$build/build.ninja" ] || {
  echo "$build is not a configured Ninja build directory" >&2
  exit 2
}
if [ -e "$prefix" ] && [ -n "$(ls -A "$prefix" 2>/dev/null)" ]; then
  echo "$prefix exists and is not empty" >&2
  exit 2
fi
for lib in "${extra[@]}"; do
  [ -e "$lib" ] || { echo "--extra-lib $lib does not exist" >&2; exit 2; }
done

extra_list=$(IFS=';'; echo "${extra[*]}")
cfg=(-DGTOPT_SEALED=ON "-DGTOPT_SEALED_EXTRA_LIBS=${extra_list}")
[ -n "$sign_key" ] && cfg+=("-DGTOPT_INSTALL_SIGN_KEY=${sign_key}")
cmake "${cfg[@]}" "$build" > /dev/null

# Relink only: list what Ninja would run and refuse any compile step.
plan=$(ninja -C "$build" -n)
compiles=$(printf '%s\n' "$plan" | grep -E 'Building (C|CXX) object' || true)
if [ -n "$compiles" ]; then
  echo "relink_sealed: Ninja would compile, not only relink:" >&2
  printf '%s\n' "$compiles" | head -n 20 >&2
  exit 3
fi
printf '%s\n' "$plan" | grep -E 'Linking' || true
cmake --build "$build"

cmake --install "$build" --prefix "$prefix"
out=$("$prefix/bin/gtopt" --solvers)
printf '%s\n' "$out"
grep -q 'Sealed gtopt: plugins load only after verification' <<< "$out" || {
  echo "relink_sealed: the installed gtopt does not report sealed mode" >&2
  exit 1
}
echo "relink_sealed: sealed gtopt installed in $prefix"
