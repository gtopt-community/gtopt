#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Sealed gtopt package (docs/security/sealed-install.md, "Published
# variants" / "Building at the site"), made from an already built build
# dir by RELINKING only.  It packages EVERY plugin the build produced
# (solver, NLP, sparse LU) with the libraries they load, all listed in the
# signed install manifest.  Run by .github/workflows/release.yml (public
# asset) and, with --site, by a site on its own build with all its
# solvers.
#
#   tools/package_sealed_release.sh --build-dir DIR --name NAME --out DIST
#       [--site] [--stage DIR] [--runtime-lib LIB]... [--sign-key KEY]
#       [--comment TEXT] [--highs-prefix DIR] [--highs-src DIR]
#       [--no-fetch-highs] [--allow-no-hipo]
#
#   --build-dir DIR    configured, built Ninja build dir (normal build)
#   --name NAME        package base name (gtopt-<tag>-linux-x86_64-sealed)
#   --out DIST         where NAME.tar.zst goes
#   --site             on-demand site package: GTOPT_SEALED_PUBLISH=OFF,
#                      proprietary plugins (CPLEX, Gurobi, MindOpt, cuOpt)
#                      and their vendor libraries are packaged and
#                      verified -- for the licensed site only, NEVER
#                      redistributed.  Default: publication package
#                      (GTOPT_SEALED_PUBLISH=ON): a proprietary plugin or
#                      library, or SCIP, fails (exit 1)
#   --stage DIR        staging dir (default DIST/../stage-sealed); the
#                      install prefix is STAGE/NAME
#   --runtime-lib LIB  library the executable needs (libspdlog.so.1.17):
#                      lib/ ($ORIGIN/../lib), listed in the manifest
#   --sign-key KEY     minisign secret key file for the install manifest
#                      (default: $GTOPT_RELEASE_MINISIGN_KEY, else unsigned)
#   --comment TEXT     minisign trusted-comment prefix
#   --highs-prefix DIR where the pinned HiGHS goes when the build has no
#                      LP solver plugin (default STAGE/.highs-<pin>)
#   --highs-src DIR    offline HiGHS checkout for that case
#   --no-fetch-highs   never build HiGHS: no LP solver plugin = exit 1
#   --allow-no-hipo    accept a packaged HiGHS without HiPO
#                      (libhighs_extras.so): a warning instead of exit 1
#
# Minimum contents (docs/security/sealed-install.md, "Minimum contents"):
# at least one LP solver (HiGHS guaranteed) and the built-in sparse LU.
#
# Steps:
#   0. minimum LP solver: when the build produced NO solver plugin, build
#      the pinned HiGHS (tools/build_sealed_deps.sh --highs-only) and its
#      plugin -- the only extra build this script ever does;
#   1. the plugins the build produced (<build>/plugins/libgtopt_*.so) and
#      the libraries they load (ldd; glibc / C++ runtime left to the
#      system);
#   2. reconfigure GTOPT_SEALED=ON, GTOPT_SEALED_PUBLISH, the libraries as
#      GTOPT_SEALED_EXTRA_LIBS (installed next to the plugins);
#   3. refuse (exit 3) if Ninja would compile anything for gtopt and those
#      plugins: the package is the build's objects relinked;
#   4. relink, install the gtopt project and the executable (plugins that
#      were configured but not built are skipped), SBOM, install manifest;
#   5. publication gate (not --site) and "nothing unlisted" check: every
#      file under bin/ and lib/ is a manifest subject; a packaged HiGHS
#      must be the pinned fork of tools/highs_pin.sh (the githash the
#      library reports, the check release.yml runs) with HiPO
#      (sealed_package.py highs-check; --allow-no-hipo for the latter);
#   6. sign share/gtopt/install-manifest.json (minisign);
#   7. from the installed tree (GTOPT_SEALED_REQUIRE_SIGNATURE=0: the
#      release key is not installed here): --solvers reports sealed mode, every
#      solver plugin loaded, no refusal, >= 1 LP solver; --list-linear-
#      solvers reports builtin (+ eigen when compiled in, + every packaged
#      LU plugin); every available LP solver solves cases/ieee_9b with
#      --verify-binary; a HiGHS packaged with libhighs_extras.so solves
#      it with barrier on HiPO (tools/check_hipo_smoke.sh);
#   8. reproducible NAME.tar.zst.
set -euo pipefail
umask 022

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
src=$(cd -- "$here/.." && pwd)
build="" name="" out="" stage="" comment="gtopt sealed package" site=0
sign_key="" highs_prefix="" highs_src="" fetch_highs=1 allow_no_hipo=0
runtime=()
while [ $# -gt 0 ]; do
  case "$1" in
    --build-dir) build=$2; shift 2 ;;
    --name) name=$2; shift 2 ;;
    --out) out=$2; shift 2 ;;
    --site) site=1; shift ;;
    --stage) stage=$2; shift 2 ;;
    --runtime-lib) runtime+=("$2"); shift 2 ;;
    --sign-key) sign_key=$2; shift 2 ;;
    --comment) comment=$2; shift 2 ;;
    --highs-prefix) highs_prefix=$2; shift 2 ;;
    --highs-src) highs_src=$2; shift 2 ;;
    --no-fetch-highs) fetch_highs=0; shift ;;
    --allow-no-hipo) allow_no_hipo=1; shift ;;
    -h | --help) sed -n '3,69p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done
[ -n "$build" ] && [ -n "$name" ] && [ -n "$out" ] || {
  echo "--build-dir, --name and --out are required" >&2
  exit 2
}
[ -f "$build/build.ninja" ] || { echo "$build: not a Ninja build dir" >&2; exit 2; }
build=$(cd -- "$build" && pwd)
mkdir -p "$out"
out=$(cd -- "$out" && pwd)
[ -n "$stage" ] || stage="$out/../stage-sealed"
mkdir -p "$stage"
stage=$(cd -- "$stage" && pwd)
prefix=$stage/$name
rm -rf "$prefix"
mkdir -p "$prefix/lib"
pkg() { python3 -I "$here/sealed_package.py" "$@"; }
say() { printf '\n== %s\n' "$*"; }
publish=ON
[ "$site" = 1 ] && publish=OFF

root_dir=$(dirname "$(find "$build" -path '*/plugins/cmake_install.cmake' \
  -not -path '*/standalone/*' -print -quit)")
root_dir=$(dirname "$root_dir")
[ -f "$root_dir/cmake_install.cmake" ] && [ -f "$build/standalone/cmake_install.cmake" ] || {
  echo "cannot find the gtopt project / standalone install scripts in $build" >&2
  exit 2
}

say "0. minimum contents: at least one LP solver plugin"
[ -n "$highs_prefix" ] || highs_prefix="$stage/.highs-1.16.1"
ens=(ensure-solver "$build" --highs-prefix "$highs_prefix")
if [ -n "$highs_src" ]; then ens+=(--highs-src "$highs_src"); fi
if [ "$fetch_highs" = 0 ]; then ens+=(--no-fetch-highs); fi
pkg "${ens[@]}"

say "1. plugins the build produced, and the libraries they load"
mapfile -t plugins < <(pkg plugins "$build/plugins")
[ ${#plugins[@]} -gt 0 ] || { echo "no plugin in $build/plugins" >&2; exit 1; }
printf '  %s\n' "${plugins[@]}"
mapfile -t targets < <(pkg targets "$build/plugins")
libdir=$stage/.deps-$name
rm -rf "$libdir" && mkdir -p "$libdir"
extra=()
deps=$(pkg deps "${plugins[@]}")
while IFS=$'\t' read -r soname path; do
  [ -n "$soname" ] || continue
  # Named by its soname (what the plugin's DT_NEEDED asks for).
  ln -sf "$(readlink -f "$path")" "$libdir/$soname"
  extra+=("$libdir/$soname")
  printf '  needs %s (%s)\n' "$soname" "$path"
done <<< "$deps"
manifest_files=()
for lib in "${runtime[@]}"; do
  base=$(basename "$lib")
  install -m 0644 "$(readlink -f "$lib")" "$prefix/lib/$base"
  manifest_files+=("lib/$base")
done

say "2. reconfigure: GTOPT_SEALED=ON, GTOPT_SEALED_PUBLISH=$publish"
extra_list=$(IFS=';'; echo "${extra[*]}")
files_list=$(IFS=';'; echo "${manifest_files[*]}")
cmake -DGTOPT_SEALED=ON "-DGTOPT_SEALED_PUBLISH=$publish" \
  "-DGTOPT_SEALED_EXTRA_LIBS=${extra_list}" \
  "-DGTOPT_SEALED_MANIFEST_FILES=${files_list}" "$build" > /dev/null

say "3. relink only: nothing may compile"
plan=$(ninja -C "$build" -n gtoptStandalone "${targets[@]}")
compiles=$(printf '%s\n' "$plan" | grep -E 'Building (C|CXX) object' || true)
if [ -n "$compiles" ]; then
  echo "package_sealed_release: Ninja would compile, not only relink:" >&2
  printf '%s\n' "$compiles" | head -n 20 >&2
  exit 3
fi
printf '%s\n' "$plan" | grep -E 'Linking' || true
ninja -C "$build" gtoptStandalone "${targets[@]}"

say "4. install the sealed tree -> $prefix"
cmake --install "$root_dir" --prefix "$prefix"
cmake --install "$build/standalone" --prefix "$prefix"
chmod -R go-w "$prefix"
test -s "$prefix/share/gtopt/install-manifest.json"
test -s "$prefix/share/gtopt/gtopt.cdx.json"
for p in "${plugins[@]}"; do
  test -f "$prefix/lib/gtopt/plugins/$(basename "$p")" || {
    echo "package_sealed_release: $(basename "$p") was not installed" >&2
    exit 1
  }
done

say "5. licence gate (publish=$publish) + nothing unlisted + HiGHS fork"
if [ "$publish" = ON ]; then
  pkg publish-check "$prefix"
fi
pkg unlisted "$prefix"
hcheck=(highs-check "$prefix")
if [ "$allow_no_hipo" = 1 ]; then hcheck+=(--allow-no-hipo); fi
pkg "${hcheck[@]}"

say "6. sign the install manifest"
sigdir=$(mktemp -d "${TMPDIR:-/tmp}/gtopt-sealed-sign.XXXXXX")
cp "$prefix/share/gtopt/install-manifest.json" "$sigdir/"
sign_args=(--comment "$comment")
if [ -n "$sign_key" ]; then sign_args+=(--key "$sign_key"); fi
bash "$here/sign_release.sh" "${sign_args[@]}" "$sigdir"
if [ -f "$sigdir/install-manifest.json.minisig" ]; then
  install -m 0644 "$sigdir/install-manifest.json.minisig" "$prefix/share/gtopt/"
fi
rm -rf "$sigdir"

say "7. verify every plugin + smoke solve per solver, from the installed tree"
# A sealed install requires a manifest signature verified by a key of
# /etc/gtopt/release_keys.d (#1214 H11); the staged tree is checked here
# before that key is installed anywhere (and is unsigned without
# --sign-key), so step 7 checks the plugin listing and hashes with the
# explicit opt-out.  The signature itself is minisign's (step 6).
export GTOPT_SEALED_REQUIRE_SIGNATURE=0
listing=$("$prefix/bin/gtopt" --solvers 2>&1)
printf '%s\n' "$listing"
grep -q 'Sealed gtopt: plugins load only after verification' <<< "$listing" || {
  echo "package_sealed_release: the installed gtopt is not sealed" >&2
  exit 1
}
if grep -q '\[sealed build\]' <<< "$listing"; then
  echo "package_sealed_release: a plugin was refused" >&2
  exit 1
fi
for p in "${plugins[@]}"; do
  case "$(basename "$p")" in
    libgtopt_solver_*)
      grep -q "lib/gtopt/plugins/$(basename "$p")" <<< "$listing" || {
        echo "package_sealed_release: $(basename "$p") did not load" >&2
        exit 1
      } ;;
  esac
done
mapfile -t solvers < <(pkg solvers <<< "$listing")
[ ${#solvers[@]} -gt 0 ] || {
  echo "package_sealed_release: no usable LP solver in the installed tree" >&2
  exit 1
}
# Sparse LU: builtin always; eigen when compiled in (opt-in
# -DGTOPT_SPARSE_LU_EIGEN=ON); every packaged KLU / SuperLU plugin (opt-in,
# packaged only when built).
lu_expect=()
if grep -qE '^GTOPT_SPARSE_LU_EIGEN:BOOL=(ON|TRUE|1|YES)$' "$build/CMakeCache.txt"; then
  lu_expect+=(--expect eigen)
fi
for p in "${plugins[@]}"; do
  case "$(basename "$p")" in
    libgtopt_sparse_lu_*)
      b=$(basename "$p" .so)
      lu_expect+=(--expect "${b#libgtopt_sparse_lu_}") ;;
  esac
done
lu_listing=$("$prefix/bin/gtopt" --list-linear-solvers 2>&1)
printf '%s\n' "$lu_listing"
pkg lu-check "${lu_expect[@]}" <<< "$lu_listing"
run=$(mktemp -d "${TMPDIR:-/tmp}/gtopt-sealed-run.XXXXXX")
for s in "${solvers[@]}"; do
  rm -rf "${run:?}/$s" && cp -r "$src/cases/ieee_9b" "$run/$s" && rm -rf "$run/$s/output"
  (cd "$run/$s" &&
    "$prefix/bin/gtopt" --verify-binary --solver "$s" ieee_9b.json -d output)
  test -s "$run/$s/output/solution.csv"
  echo "  solved ieee_9b with $s"
done
rm -rf "$run"
# HiPO (required since 1.4.0): a packaged HiGHS with libhighs_extras must
# run its barrier on HiPO from the installed tree.  Without it step 5
# already failed, unless --allow-no-hipo.
if [ -e "$prefix/lib/gtopt/plugins/libhighs_extras.so" ]; then
  bash "$here/check_hipo_smoke.sh" "$prefix/bin/gtopt" "$src/cases/ieee_9b"
elif printf '%s\n' "${solvers[@]}" | grep -qx highs; then
  echo "  WARNING: HiGHS packaged without libhighs_extras.so (no HiPO," \
       "--allow-no-hipo): barrier runs the serial IPX" >&2
fi

say "8. package"
SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-$(git -C "$src" log -1 --format=%ct)}
tar --sort=name --owner=0 --group=0 --numeric-owner \
  --mtime="@${SOURCE_DATE_EPOCH}" -C "$stage" -cf - "$name" |
  zstd -q -19 -T0 -o "$out/$name.tar.zst"
rm -rf "$libdir"
ls -la "$out/$name.tar.zst"
if [ "$site" = 1 ]; then
  echo "package_sealed_release: SITE package (proprietary solvers possible):" \
       "for this site only, never redistribute: $out/$name.tar.zst"
else
  echo "package_sealed_release: $out/$name.tar.zst"
fi
