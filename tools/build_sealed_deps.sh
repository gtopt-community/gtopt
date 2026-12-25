#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# build_sealed_deps.sh -- build the pinned, static, position-independent
# dependencies of a sealed gtopt (-DGTOPT_STATIC_BUILD=ON) into one prefix:
#
#   * Apache Arrow / Parquet  (the tools/dep_audit.lock pin), MINIMAL:
#     Parquet, CSV and the codecs gtopt reads (zstd, lz4, snappy, zlib,
#     brotli, bz2); no S3 / GCS / Azure / Flight / OpenTelemetry / curl /
#     OpenSSL / JSON / ORC / dataset.  The distribution's libarrow.a pulls
#     all of those in (and their own static chains); a sealed binary must
#     not carry network clients it never uses.
#   * HiGHS: the gtopt fork gtopt-community/HiGHS-dse at the tag and
#     commit tools/highs_pin.sh pins (what every release ships: upstream
#     ERGO-Code/HiGHS 1.16.1 + DSE weight carry-over + the MIP user
#     interrupt forwarded to the inner LP solves), commit-verified,
#     static, WITH HiPO (the parallel
#     interior point of gtopt's `barrier`, required since gtopt 1.4.0):
#     -DHIPO=ON -DBUILD_OPENBLAS=ON -DBUILD_SHARED_EXTRAS_LIB=OFF, so the
#     prefix holds libhighs.a, libhighs_extras.a (HiPO, METIS, AMD, RCM,
#     QDLDL) and libopenblas.a (OpenBLAS 0.3.30, CBLAS only, no Fortran,
#     commit-verified), all linked into the sealed binary
#     (cmake_local/FindHiGHS.cmake adds the two archives).
#
# --highs-only builds just the pinned HiGHS, as a SHARED library with
# HiPO (libhighs_extras.so, OpenBLAS linked in, next to libhighs; for the
# HiGHS solver plugin): tools/package_sealed_release.sh uses it when a
# build produced no LP solver plugin at all.
#
# COIN-OR CLP / CBC, Boost, zstd, lz4, snappy, zlib, brotli, bz2,
# libsodium and jemalloc come from the distribution's static archives
# (Ubuntu / Debian: the -dev packages ship them; libgfortran-<gcc>-dev for
# the LAPACK that CoinUtils calls).  See docs/security/sealed-install.md.
#
# Every download is checked against a pinned digest before it is used:
# the Arrow release tarball against its SHA-512 (Apache publishes it next
# to the tarball), the HiGHS fork against the commit its tag must point to.
#
# Usage:
#   tools/build_sealed_deps.sh --prefix DIR [--work DIR] [-j N]
#                              [--cc gcc-15] [--cxx g++-15]
#                              [--arrow-tarball FILE]   # offline build
#                              [--highs-src DIR]        # offline build
#                              [--openblas-src DIR]     # offline build
#                              [--highs-only]           # shared HiGHS only
# Then:
#   cmake -S all -B build-sealed -DGTOPT_STATIC_BUILD=ON \
#     -DCMAKE_PREFIX_PATH=DIR ...
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
ARROW_VERSION=$(awk '$1 == "pkg-config:arrow" {print $2}' "$ROOT/tools/dep_audit.lock")
# SHA-512 of apache-arrow-${ARROW_VERSION}.tar.gz (from the .sha512 file
# Apache publishes; bump together with the dep_audit.lock pin).
# shellcheck disable=SC2034  # read indirectly: ${!var} below
ARROW_SHA512_26_0_1=2ee7efc6ae5b1a2d2c4f2daa52110d16d2e64c02f27f341b462459341528bdcdc796c043c4834baa80dbcb4bac0219d1c705741485973e9207656124f83e74dd
# The HiGHS pin (fork tag + commit): tools/highs_pin.sh, one place.
# shellcheck source=tools/highs_pin.sh
. "$ROOT/tools/highs_pin.sh"
HIGHS_TAG=$HIGHS_FORK_TAG
HIGHS_COMMIT=$HIGHS_FORK_COMMIT
HIGHS_URL=$HIGHS_FORK_URL
# The OpenBLAS HiGHS 1.16.1 (and so the fork) builds for HiPO (cmake/FindHipoDeps.cmake
# fetches tag v0.3.30 unverified; we fetch it ourselves and verify the
# commit, then hand it to HiGHS as FETCHCONTENT_SOURCE_DIR_OPENBLAS).
# Pinned in tools/highs_pin.sh with the HiGHS fork.
OPENBLAS_TAG=$HIGHS_OPENBLAS_TAG
OPENBLAS_COMMIT=$HIGHS_OPENBLAS_COMMIT

PREFIX=""
WORK=""
JOBS=$(($(nproc) < 16 ? $(nproc) : 16))
CC_BIN=${CC:-gcc}
CXX_BIN=${CXX:-g++}
ARROW_TARBALL=""
HIGHS_SRC=""
OPENBLAS_SRC=""
HIGHS_ONLY=0
while [ $# -gt 0 ]; do
  case "$1" in
    --prefix) PREFIX=$2; shift ;;
    --work) WORK=$2; shift ;;
    -j) JOBS=$2; shift ;;
    --cc) CC_BIN=$2; shift ;;
    --cxx) CXX_BIN=$2; shift ;;
    --arrow-tarball) ARROW_TARBALL=$2; shift ;;
    --highs-src) HIGHS_SRC=$2; shift ;;
    --openblas-src) OPENBLAS_SRC=$2; shift ;;
    --highs-only) HIGHS_ONLY=1 ;;
    -h | --help) sed -n '2,48p' "$0"; exit 0 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
  shift
done
if [ -z "$PREFIX" ]; then
  echo "error: --prefix DIR is required" >&2
  exit 2
fi
mkdir -p "$PREFIX"
PREFIX=$(cd "$PREFIX" && pwd)
WORK=${WORK:-$PREFIX/.work}
mkdir -p "$WORK"

say() { printf '==> %s\n' "$*" >&2; }

# Reproducible archives and paths (the same settings as the sealed gtopt).
export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-0}
common_flags="-O2 -fPIC -ffile-prefix-map=$WORK=."

# ---- Arrow / Parquet -------------------------------------------------------
if [ "$HIGHS_ONLY" = 0 ]; then
var="ARROW_SHA512_${ARROW_VERSION//./_}"
want=${!var:-}
if [ -z "$want" ]; then
  echo "error: no pinned SHA-512 for Arrow $ARROW_VERSION in $0" >&2
  exit 2
fi
tarball=${ARROW_TARBALL:-$WORK/apache-arrow-${ARROW_VERSION}.tar.gz}
if [ ! -f "$tarball" ]; then
  say "Downloading Apache Arrow $ARROW_VERSION"
  curl -fsSL -o "$tarball.part" \
    "https://archive.apache.org/dist/arrow/arrow-${ARROW_VERSION}/apache-arrow-${ARROW_VERSION}.tar.gz"
  mv "$tarball.part" "$tarball"
fi
got=$(sha512sum "$tarball" | cut -d' ' -f1)
if [ "$got" != "$want" ]; then
  echo "error: $tarball SHA-512 $got, expected $want" >&2
  exit 1
fi
say "Arrow $ARROW_VERSION tarball verified (SHA-512)"
src=$WORK/apache-arrow-${ARROW_VERSION}
[ -d "$src" ] || tar -C "$WORK" -xzf "$tarball"

cmake -S "$src/cpp" -B "$WORK/arrow-build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$CC_BIN" -DCMAKE_CXX_COMPILER="$CXX_BIN" \
  -DCMAKE_C_FLAGS="$common_flags" -DCMAKE_CXX_FLAGS="$common_flags" \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
  -DARROW_BUILD_STATIC=ON -DARROW_BUILD_SHARED=OFF \
  -DARROW_PARQUET=ON -DARROW_CSV=ON -DARROW_COMPUTE=OFF \
  -DARROW_FILESYSTEM=OFF -DARROW_JSON=OFF -DARROW_DATASET=OFF \
  -DARROW_ACERO=OFF -DARROW_S3=OFF -DARROW_GCS=OFF -DARROW_AZURE=OFF \
  -DARROW_HDFS=OFF -DARROW_FLIGHT=OFF -DARROW_ORC=OFF \
  -DARROW_SUBSTRAIT=OFF -DARROW_GANDIVA=OFF -DARROW_IPC=ON \
  -DARROW_WITH_OPENTELEMETRY=OFF -DPARQUET_REQUIRE_ENCRYPTION=OFF \
  -DARROW_JEMALLOC=OFF -DARROW_MIMALLOC=OFF \
  -DARROW_WITH_ZSTD=ON -DARROW_WITH_LZ4=ON -DARROW_WITH_SNAPPY=ON \
  -DARROW_WITH_ZLIB=ON -DARROW_WITH_BROTLI=ON -DARROW_WITH_BZ2=ON \
  -DARROW_WITH_RE2=OFF -DARROW_WITH_UTF8PROC=OFF \
  -DARROW_ZSTD_USE_SHARED=OFF -DARROW_LZ4_USE_SHARED=OFF \
  -DARROW_SNAPPY_USE_SHARED=OFF -DARROW_BROTLI_USE_SHARED=OFF \
  -DARROW_BZ2_USE_SHARED=OFF -DARROW_ZLIB_USE_SHARED=OFF \
  -DARROW_DEPENDENCY_SOURCE=SYSTEM -DThrift_SOURCE=BUNDLED \
  -Dxsimd_SOURCE=BUNDLED -DRapidJSON_SOURCE=BUNDLED -Dsimdjson_SOURCE=BUNDLED \
  -Duriparser_SOURCE=BUNDLED -Dlz4_SOURCE=BUNDLED \
  -DARROW_BUILD_TESTS=OFF -DARROW_BUILD_BENCHMARKS=OFF \
  -DARROW_BUILD_UTILITIES=OFF -DPARQUET_BUILD_EXECUTABLES=OFF
cmake --build "$WORK/arrow-build" -j "$JOBS"
cmake --install "$WORK/arrow-build"

fi  # HIGHS_ONLY

# ---- HiGHS -------------------------------------------------------------------
highs_shared=OFF
[ "$HIGHS_ONLY" = 1 ] && highs_shared=ON
hsrc=${HIGHS_SRC:-$WORK/HiGHS}
if [ ! -d "$hsrc" ]; then
  say "Cloning HiGHS $HIGHS_TAG"
  git clone -q --depth 1 --branch "$HIGHS_TAG" "$HIGHS_URL" "$hsrc"
fi
if [ -d "$hsrc/.git" ]; then
  got=$(git -C "$hsrc" rev-parse HEAD)
  if [ "$got" != "$HIGHS_COMMIT" ]; then
    echo "error: HiGHS $HIGHS_TAG is commit $got, expected $HIGHS_COMMIT" >&2
    exit 1
  fi
  say "HiGHS $HIGHS_TAG verified (commit $HIGHS_COMMIT)"
  # HIGHS_GITHASH = `git describe --always`: the commit, not the tag name.
  git -C "$hsrc" tag -d "$HIGHS_TAG" >/dev/null 2>&1 || true
  git -C "$hsrc" config core.abbrev 9
fi
obsrc=${OPENBLAS_SRC:-$WORK/OpenBLAS}
if [ ! -d "$obsrc" ]; then
  say "Cloning OpenBLAS $OPENBLAS_TAG (HiPO's BLAS)"
  git clone -q --depth 1 --branch "$OPENBLAS_TAG" \
    https://github.com/OpenMathLib/OpenBLAS.git "$obsrc"
fi
if [ -d "$obsrc/.git" ]; then
  got=$(git -C "$obsrc" rev-parse HEAD)
  if [ "$got" != "$OPENBLAS_COMMIT" ]; then
    echo "error: OpenBLAS $OPENBLAS_TAG is commit $got, expected $OPENBLAS_COMMIT" >&2
    exit 1
  fi
  say "OpenBLAS $OPENBLAS_TAG verified (commit $OPENBLAS_COMMIT)"
fi
# Static: HiPO's extras linked into libhighs's consumers (one binary);
# shared (--highs-only): libhighs_extras.so loaded by libhighs at run
# time, with OpenBLAS linked into it and hidden, as tools/build_highs_hipo.sh
# does (a shared libopenblas.so.0 clashes with the distro OpenBLAS).
blas_private=()
if [ "$highs_shared" = ON ]; then
  blas_private=(-DBUILD_STATIC_LIBS=ON
    "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--exclude-libs,libopenblas.a")
fi
# gtopt-lu in HiGHS (solver_options.basis_lu), shared build only: in the
# static one gtopt's own gtopt-lu would be linked twice.
gtlu_args=("-DHIGHS_WITH_GTLU=$highs_shared")
cmake -S "$hsrc" -B "$WORK/highs-build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER="$CC_BIN" -DCMAKE_CXX_COMPILER="$CXX_BIN" \
  -DCMAKE_C_FLAGS="$common_flags" -DCMAKE_CXX_FLAGS="$common_flags" \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
  -DBUILD_SHARED_LIBS=$highs_shared -DFAST_BUILD=ON -DBUILD_TESTING=OFF \
  -DBUILD_EXAMPLES=OFF -DBUILD_CXX_EXE=OFF -DHIPO=ON -DBUILD_OPENBLAS=ON \
  -DFETCHCONTENT_SOURCE_DIR_OPENBLAS="$obsrc" \
  -DBUILD_SHARED_EXTRAS_LIB=$highs_shared "${blas_private[@]}" \
  "${gtlu_args[@]}" \
  -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "$WORK/highs-build" -j "$JOBS"
cmake --install "$WORK/highs-build"
if [ "$highs_shared" = ON ]; then
  rm -f "$PREFIX"/lib/libopenblas.so*  # linked into libhighs_extras.so
fi

say "Sealed dependencies installed in $PREFIX"
say "  configure gtopt with -DGTOPT_STATIC_BUILD=ON -DCMAKE_PREFIX_PATH=$PREFIX"
