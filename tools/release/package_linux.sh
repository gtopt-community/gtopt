#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Package a configured + built gtopt standalone tree into a relocatable
# binary release:
#
#   gtopt-<version>-linux-x86_64/
#     bin/gtopt
#     lib/libspdlog.so.*, lib/<bundled shared libs>
#     lib/libhighs.so.1, lib/libhighs_extras.so (HiPO, OpenBLAS linked in)
#     lib/gtopt/plugins/libgtopt_solver_{osi,highs}.so
#     share/gtopt/{naming,unit}_dialects.json
#     share/gtopt/examples/c0/
#     share/doc/gtopt/third_party/<lib>.copyright (Debian packages),
#       <cpm-name>.LICENSE* (compiled-in CPM deps, copy_cpm_licenses.sh)
#     LICENSE* LICENSING.md THIRD_PARTY_NOTICES.md ... README-binary.txt
#
# Every shared library the binary or the open solver plugins need, except
# the glibc core and OpenSSL 3, which every supported distribution ships,
# is copied into lib/ and given an `$ORIGIN` RUNPATH, so the tarball runs
# without Apache Arrow, HiGHS or COIN-OR installed.  The GCC runtime
# (libstdc++ / libgcc_s) is bundled too with --bundle-gcc-runtime (the
# release does: it is built with a GCC newer than the target systems'),
# else it is a system dependency.  Commercial solver plugins are never
# packaged.  A bundled library keeps the build host's version and gets no
# distribution security updates: tools/release/check_bundled_libs.py
# refuses one below its floor in tools/release/bundled_lib_floors.txt
# (libzstd, CVE-2026-124851) and lists what ships in
# share/doc/gtopt/third_party/BUNDLED-VERSIONS.txt.
#
# HiPO, HiGHS's parallel interior point: libhighs dlopen()s
# libhighs_extras.so from its own directory (no DT_NEEDED, so ldd never
# lists it).  When the libhighs that ldd resolves has that companion next
# to it, it is copied into lib/ next to libhighs.so.1.  Its OpenBLAS is
# linked in, private (tools/build_highs_hipo.sh): a
# libhighs_extras.so that needs a shared libopenblas.so.0 is refused, as
# that soname clashes with the distro OpenBLAS of liblapack.so.3 (the
# CLP/CBC plugin then fails to load after HiGHS).  --require-hipo fails
# the packaging when there is no HiPO (a HiGHS built without -DHIPO=ON):
# the release must ship HiPO, or `barrier_solver: hipo` silently runs the
# serial IPX.
#
# Debug info is split into a separate tarball
# (gtopt-<version>-linux-x86_64-debug.tar.zst) and linked back with
# .gnu_debuglink.
#
# Usage:
#   tools/release/package_linux.sh --build-dir BUILD --version 1.1.0 \
#       --out-dir dist [--highs-license /path/to/HiGHS/LICENSE.txt] \
#       [--openblas-license /path/to/OpenBLAS/LICENSE] \
#       [--bundle-gcc-runtime] [--require-hipo]
#
# Requires: cmake, patchelf, objcopy/strip (binutils), ldd, tar, zstd,
# gzip; dpkg (optional, for third-party copyright files).

# $ORIGIN in single quotes is literal on purpose (expanded by ld.so).
# shellcheck disable=SC2016

set -euo pipefail

die() { printf 'error: %s\n' "$*" >&2; exit 1; }
say() { printf '==> %s\n' "$*"; }

build_dir="" version="" out_dir="" highs_license="" openblas_license=""
bundle_gcc_runtime=0 require_hipo=0
while (($#)); do
  case $1 in
    --build-dir) build_dir=$2; shift 2 ;;
    --version) version=$2; shift 2 ;;
    --out-dir) out_dir=$2; shift 2 ;;
    --highs-license) highs_license=$2; shift 2 ;;
    --openblas-license) openblas_license=$2; shift 2 ;;
    --require-hipo) require_hipo=1; shift ;;
    --bundle-gcc-runtime) bundle_gcc_runtime=1; shift ;;
    *) die "unknown option: $1" ;;
  esac
done
[[ -n $build_dir && -n $version && -n $out_dir ]] ||
  die "usage: $0 --build-dir DIR --version X.Y.Z --out-dir DIR [--highs-license FILE] [--openblas-license FILE] [--bundle-gcc-runtime] [--require-hipo]"

for tool in cmake patchelf objcopy strip ldd tar zstd gzip; do
  command -v "$tool" >/dev/null || die "missing tool: $tool"
done

src_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
build_dir=$(cd "$build_dir" && pwd)
mkdir -p "$out_dir"
out_dir=$(cd "$out_dir" && pwd)

name="gtopt-${version}-linux-x86_64"
work=$(mktemp -d "${TMPDIR:-/tmp}/gtopt-pkg-XXXXXX")
trap 'rm -rf "$work"' EXIT
stage="$work/$name"
dbg="$work/${name}-debug"

# Open-source plugins allowed in the binary release.  Anything else that
# the build happened to produce (CPLEX, Gurobi, MindOpt, cuOpt, SCIP) is
# dropped: commercial solvers are never redistributed.
allowed_plugins=(libgtopt_solver_osi.so libgtopt_solver_highs.so)

# Libraries every target system provides; never bundled.  OpenSSL
# (libssl3/libssl3t64, pulled in by Arrow) stays a system dependency so it
# keeps receiving distribution security updates.
system_lib_re='^(linux-vdso|ld-linux|libc|libm|libmvec|libdl|libpthread|librt|libresolv|libutil|libstdc\+\+|libgcc_s|libssl|libcrypto)\.so'
# --bundle-gcc-runtime: the build compiler's libstdc++ / libgcc_s are newer
# than the target distribution's (GCC 15 from the toolchain PPA on Ubuntu
# 24.04), so they are copied into lib/ like any other dependency.
if ((bundle_gcc_runtime)); then
  system_lib_re='^(linux-vdso|ld-linux|libc|libm|libmvec|libdl|libpthread|librt|libresolv|libutil|libssl|libcrypto)\.so'
fi

say "Installing into staging tree"
cmake --install "$build_dir" --prefix "$stage" >/dev/null

[[ -x $stage/bin/gtopt ]] || die "cmake --install did not produce bin/gtopt"

# Drop anything a release does not need: headers, CMake package files,
# static libs, and non-allowlisted plugins.
rm -rf "${stage:?}/include" "${stage:?}/lib/cmake" "${stage:?}/lib/pkgconfig" \
  "${stage:?}/share/cmake" "${stage:?}/lib64"
find "$stage" -name '*.a' -delete
shopt -s nullglob
for plugin in "$stage"/lib/gtopt/plugins/*.so; do
  base=$(basename "$plugin")
  keep=0
  for ok in "${allowed_plugins[@]}"; do [[ $base == "$ok" ]] && keep=1; done
  if ((keep == 0)); then
    say "Removing non-redistributable plugin $base"
    rm -f "$plugin"
  fi
done
for ok in "${allowed_plugins[@]}"; do
  [[ -f $stage/lib/gtopt/plugins/$ok ]] || die "plugin $ok was not built"
done

say "Bundling shared library dependencies"
mkdir -p "$stage/share/doc/gtopt/third_party"
declare -A seen_pkg=()
declare -A bundled_from=()  # soname -> path it was copied from
bundle_from() {
  local elf=$1 line soname path
  while IFS= read -r line; do
    # "  libfoo.so.1 => /path/libfoo.so.1 (0x...)"
    [[ $line == *"=>"* ]] || continue
    soname=$(awk '{print $1}' <<<"$line")
    path=$(awk '{print $3}' <<<"$line")
    [[ $path == "not" ]] && die "$elf: unresolved dependency $soname"
    [[ $soname =~ $system_lib_re ]] && continue
    [[ -e $stage/lib/$soname ]] && continue
    cp -L "$path" "$stage/lib/$soname"
    chmod 0644 "$stage/lib/$soname"
    bundled_from[$soname]=$path
    printf '    %-34s <- %s\n' "$soname" "$path"
    # Ship the Debian copyright file of the package that owns the lib.
    if command -v dpkg >/dev/null; then
      local pkg
      pkg=$(dpkg -S "$(readlink -f "$path")" 2>/dev/null | head -1 | cut -d: -f1) || true
      if [[ -z $pkg ]]; then
        pkg=$(dpkg -S "$path" 2>/dev/null | head -1 | cut -d: -f1) || true
      fi
      if [[ -n $pkg && -z ${seen_pkg[$pkg]:-} && -r /usr/share/doc/$pkg/copyright ]]; then
        cp "/usr/share/doc/$pkg/copyright" \
          "$stage/share/doc/gtopt/third_party/$pkg.copyright"
        seen_pkg[$pkg]=1
      fi
    fi
  done < <(LD_LIBRARY_PATH="$stage/lib" ldd "$elf")
}
# ldd lists the full transitive closure, so one pass per root suffices.
bundle_from "$stage/bin/gtopt"
for plugin in "$stage"/lib/gtopt/plugins/*.so; do
  bundle_from "$plugin"
done

# HiPO: libhighs_extras.so is dlopen()ed by libhighs from its own
# directory, so take it from next to the libhighs just bundled.
hipo=0
if [[ -n ${bundled_from[libhighs.so.1]:-} ]]; then
  highs_dir=$(dirname "$(readlink -f "${bundled_from[libhighs.so.1]}")")
  extras=$highs_dir/libhighs_extras.so
  if [[ -e $extras ]]; then
    if readelf -d "$extras" | grep -q 'NEEDED.*\[libopenblas'; then
      die "$extras needs a shared libopenblas: its soname clashes with the" \
        "distro OpenBLAS (the CLP/CBC plugin fails to load after HiGHS);" \
        "rebuild HiGHS with tools/build_highs_hipo.sh (OpenBLAS linked in)"
    fi
    cp -L "$extras" "$stage/lib/libhighs_extras.so"
    chmod 0644 "$stage/lib/libhighs_extras.so"
    printf '    %-34s <- %s\n' libhighs_extras.so "$extras"
    bundle_from "$extras"
    hipo=1
  fi
fi
if ((hipo)) && ! grep -aq OPENBLAS_NUM_THREADS "$stage/lib/libhighs_extras.so"; then
  # A libhighs_extras without OpenBLAS is HiGHS's stub (built without
  # -DHIPO=ON): it carries no HiPO.
  say "libhighs_extras.so holds no OpenBLAS: HiGHS was built without HiPO"
  hipo=0
fi
if ((require_hipo && !hipo)); then
  die "--require-hipo: no HiPO (libhighs_extras.so + OpenBLAS) next to ${bundled_from[libhighs.so.1]:-libhighs.so.1}; build HiGHS with -DHIPO=ON -DBUILD_OPENBLAS=ON"
fi

# A bundled library never receives the distribution's security updates:
# refuse one below its audited floor (libzstd CVE-2026-124851, ...) and
# record what ships (package and version on the build host).
say "Checking bundled library versions against tools/release/bundled_lib_floors.txt"
for soname in "${!bundled_from[@]}"; do
  printf '%s %s\n' "$soname" "${bundled_from[$soname]}"
done | python3 -I "$src_dir/tools/release/check_bundled_libs.py" \
  --floors "$src_dir/tools/release/bundled_lib_floors.txt" \
  --report "$stage/share/doc/gtopt/third_party/BUNDLED-VERSIONS.txt" ||
  die "a bundled library is below its security floor (see above)"

# Licences of libraries that do not come from a Debian package.
if [[ -n $highs_license && -r $highs_license ]]; then
  cp "$highs_license" "$stage/share/doc/gtopt/third_party/HiGHS.LICENSE.txt"
fi
if ((hipo)); then
  # HiPO's other components compiled into libhighs_extras.so -- AMD
  # (BSD-3-Clause), RCM (MIT), METIS and QDLDL (Apache-2.0) -- need their
  # licence texts in a binary distribution too.  The
  # texts of the pinned fork are kept in tools/release/third_party/hipo.
  hipo_lic="$src_dir/tools/release/third_party/hipo"
  for f in NOTICE.txt AMD.License.txt RCM.LICENSE Apache-2.0.txt; do
    [[ -r $hipo_lic/$f ]] || die "HiPO licence text missing: $hipo_lic/$f"
  done
  mkdir -p "$stage/share/doc/gtopt/third_party/HiPO"
  cp "$hipo_lic"/{NOTICE.txt,AMD.License.txt,RCM.LICENSE,Apache-2.0.txt} \
    "$stage/share/doc/gtopt/third_party/HiPO/"
  # OpenBLAS is linked into libhighs_extras.so.  BSD-3-Clause: a binary
  # distribution reproduces the licence text.
  if [[ -n $openblas_license && -r $openblas_license ]]; then
    cp "$openblas_license" "$stage/share/doc/gtopt/third_party/OpenBLAS.LICENSE"
  elif ((require_hipo)); then
    die "OpenBLAS is bundled (in libhighs_extras.so): pass its licence with --openblas-license FILE"
  else
    say "warning: OpenBLAS bundled without --openblas-license"
  fi
fi
# Every CPM dependency compiled into the binary (spdlog, DAW JSON Link,
# strong_type, xxHash, gtopt-lu -- MIT OR Apache-2.0 --, ...): its
# licence files, or the packaging fails.
bash "$(dirname "${BASH_SOURCE[0]}")/copy_cpm_licenses.sh" "$build_dir" \
  "$stage/share/doc/gtopt/third_party" || die "CPM dependency licences missing"

say "Splitting debug info and stripping"
mkdir -p "$dbg"
split_debug() {
  local elf=$1 rel dfile
  rel=${elf#"$stage"/}
  dfile="$dbg/$rel.debug"
  mkdir -p "$(dirname "$dfile")"
  objcopy --only-keep-debug --compress-debug-sections "$elf" "$dfile"
  if [[ $elf == */bin/* ]]; then
    strip --strip-all "$elf"
  else
    strip --strip-unneeded "$elf"
  fi
  objcopy --add-gnu-debuglink="$dfile" "$elf"
}
split_debug "$stage/bin/gtopt"
for plugin in "$stage"/lib/gtopt/plugins/*.so; do split_debug "$plugin"; done
# Bundled third-party libs: strip only (their debug info is in the distro
# -dbgsym packages).
for lib in "$stage"/lib/*.so*; do
  [[ -L $lib ]] || strip --strip-unneeded "$lib" 2>/dev/null || true
done

# Clean RUNPATHs (after stripping: patchelf output must not be re-stripped).
# This drops the absolute build-host directories that
# configure_install_rpath() recorded.
say "Rewriting RUNPATHs to \$ORIGIN-relative"
patchelf --set-rpath '$ORIGIN/../lib' "$stage/bin/gtopt"
for plugin in "$stage"/lib/gtopt/plugins/*.so; do
  patchelf --set-rpath '$ORIGIN:$ORIGIN/../..' "$plugin"
done
for lib in "$stage"/lib/*.so*; do
  [[ -L $lib ]] || patchelf --set-rpath '$ORIGIN' "$lib"
done

say "Verifying the staged tree resolves without the build host"
# libhighs_extras.so too: nothing loads it at ldd time (dlopen).
for elf in "$stage/bin/gtopt" "$stage"/lib/gtopt/plugins/*.so \
  "$stage"/lib/libhighs_extras.so*; do
  if env -u LD_LIBRARY_PATH ldd "$elf" | grep -q 'not found'; then
    env -u LD_LIBRARY_PATH ldd "$elf" | grep 'not found' >&2
    die "$(basename "$elf") has unresolved libraries"
  fi
done

say "Refreshing the install manifest after stripping and patchelf"
# The install step hashed the binaries before they were stripped and their
# RUNPATHs rewritten; gtopt refuses an install whose files differ from
# share/gtopt/install-manifest.json.  Re-hash every listed file (the rest
# of the manifest -- provenance, build-ids -- is unchanged: strip keeps the
# GNU build-id note).  A signature over the old manifest would no longer
# verify, so an unsigned package carries none.
python3 - "$stage" <<'PY'
import hashlib, json, pathlib, sys
prefix = pathlib.Path(sys.argv[1])
gdir = prefix / "share" / "gtopt"
man_p = gdir / "install-manifest.json"
if not man_p.exists():
    sys.exit(0)
def sha(rel):
    return hashlib.sha256((prefix / rel).read_bytes()).hexdigest()
man = json.loads(man_p.read_text(encoding="utf-8"))
# Files the packaging removed (plugins that are not redistributable) leave
# the manifest: a listed file that is missing fails the install check.
def shipped(rel):
    if (prefix / rel).exists():
        return True
    print(f"manifest: dropped {rel} (not packaged)", file=sys.stderr)
    return False
man["subject"] = [s for s in man.get("subject", []) if shipped(s["name"])]
for subj in man["subject"]:
    subj["digest"]["sha256"] = sha(subj["name"])
man_p.write_text(json.dumps(man, indent=2) + "\n", encoding="utf-8")
sums_p = gdir / "install-SHA256SUMS"
if sums_p.exists():
    lines = []
    for line in sums_p.read_text(encoding="utf-8").splitlines():
        _, rel = line.split("  ", 1)
        if (prefix / rel).exists():
            lines.append(f"{sha(rel)}  {rel}")
    sums_p.write_text("\n".join(lines) + "\n", encoding="utf-8")
for sig in gdir.glob("install-*.minisig"):
    sig.unlink()
    print(f"removed stale signature {sig.name}", file=sys.stderr)
PY

say "Adding licences, docs and the c0 example"
for f in LICENSE LICENSE-APACHE-2.0 LICENSE-EXCEPTION.md LICENSE-COMMERCIAL.md \
  LICENSING.md THIRD_PARTY_NOTICES.md TRADEMARKS.md CHANGELOG.md README.md \
  CITATION.cff; do
  [[ -f $src_dir/$f ]] && cp "$src_dir/$f" "$stage/"
done
mkdir -p "$stage/share/gtopt/examples"
cp -r "$src_dir/cases/c0" "$stage/share/gtopt/examples/c0"
rm -rf "$stage/share/gtopt/examples/c0/output"

glibc=$(objdump -T "$stage/bin/gtopt" "$stage"/lib/*.so* \
  "$stage"/lib/gtopt/plugins/*.so 2>/dev/null |
  grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
glibcxx=$(objdump -T "$stage/bin/gtopt" "$stage"/lib/*.so* \
  "$stage"/lib/gtopt/plugins/*.so 2>/dev/null |
  grep -o 'GLIBCXX_[0-9.]*' | sort -uV | tail -1)
bundled=$(find "$stage/lib" -maxdepth 1 -name '*.so*' -printf '  %f\n' | sort)
# The template's `@if NAME` / `@else` / `@endif` lines (NAME =
# bundle_gcc_runtime or hipo) keep the text of what this package ships.
sed -e "s|@VERSION@|$version|g" -e "s|@GLIBC@|${glibc#GLIBC_}|g" \
  -e "s|@GLIBCXX@|${glibcxx#GLIBCXX_}|g" \
  -e "s|@GIT_REVISION@|$(git -C "$src_dir" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)|g" \
  "$src_dir/tools/release/README-binary.txt.in" |
  awk -v bundle_gcc_runtime="$bundle_gcc_runtime" -v hipo="$hipo" '
    /^@if [a-z_]+$/ {
      if ($2 != "bundle_gcc_runtime" && $2 != "hipo") {
        print "README-binary.txt.in: unknown condition " $2 > "/dev/stderr"
        exit 2
      }
      depth++; cond[depth] = ($2 == "hipo") ? hipo : bundle_gcc_runtime
      next
    }
    /^@else$/ { cond[depth] = !cond[depth]; next }
    /^@endif$/ { depth--; next }
    {
      for (i = 1; i <= depth; i++) if (!cond[i]) next
      print
    }
    END { if (depth != 0) { print "README-binary.txt.in: unbalanced @if" > "/dev/stderr"; exit 2 } }
  ' >"$stage/README-binary.txt"
{
  echo
  echo "Bundled shared libraries (lib/):"
  echo "$bundled"
} >>"$stage/README-binary.txt"

say "Creating archives"
(
  cd "$work"
  tar --owner=0 --group=0 --numeric-owner --sort=name -cf "$work/$name.tar" "$name"
  zstd -q -19 -T0 -f "$work/$name.tar" -o "$out_dir/$name.tar.zst"
  gzip -9 -n -c "$work/$name.tar" >"$out_dir/$name.tar.gz"
  tar --owner=0 --group=0 --numeric-owner --sort=name -cf - "${name}-debug" |
    zstd -q -19 -T0 -f -o "$out_dir/${name}-debug.tar.zst"
)

if ((bundle_gcc_runtime)); then
  say "Done: GLIBC requirement ${glibc}; GCC runtime bundled (${glibcxx}); HiPO: $([[ $hipo == 1 ]] && echo yes || echo no)"
else
  say "Done: GLIBC requirement ${glibc}, ${glibcxx}; HiPO: $([[ $hipo == 1 ]] && echo yes || echo no)"
fi
ls -l "$out_dir"/"$name"*
