#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Sign the files of a gtopt release with minisign (docs/security.md,
# "Release signing").
#
#   tools/sign_release.sh [--require-key] [--key FILE] [--comment TEXT] DIR
#
# In DIR (the release assets: binary tarball, gtopt.cdx.json SBOM, ...):
#   1. writes SHA256SUMS over every regular file (except SHA256SUMS* and
#      *.minisig), in `sha256sum` format;
#   2. when a minisign secret key is available, signs SHA256SUMS and every
#      listed file: <file>.minisig (Ed25519, prehashed, the trusted comment
#      names the release).
#
# The secret key comes from --key FILE or from $GTOPT_RELEASE_MINISIGN_KEY
# (the key file CONTENT, as stored in the GitHub repository secret of the
# same name).  Its password, when the key has one, comes from
# $GTOPT_RELEASE_MINISIGN_PASSWORD (passed on stdin, never on argv).  The
# key is written to a private temporary file (umask 077) removed on exit.
#
# Without a key the script writes SHA256SUMS only, prints a notice and
# exits 0 (dry runs).  --require-key turns a missing key into exit 1: the
# release workflow passes it on every tag push, so a tagged release is
# never published unsigned (it is also attested there).
#
# Verify with tools/verify_release.sh.

set -euo pipefail

usage() {
  sed -n '4,25p' "$0" | sed 's/^# \{0,1\}//'
}

require_key=0
key_file=""
comment=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --require-key) require_key=1; shift ;;
    --key) key_file="${2:?--key needs a file}"; shift 2 ;;
    --comment) comment="${2:?--comment needs a text}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    --) shift; break ;;
    -*) echo "sign_release: unknown option $1" >&2; usage >&2; exit 2 ;;
    *) break ;;
  esac
done
if [[ $# -ne 1 ]]; then
  usage >&2
  exit 2
fi
dir="$1"
if [[ ! -d "$dir" ]]; then
  echo "sign_release: $dir is not a directory" >&2
  exit 2
fi

cd "$dir"

# ---- 1. SHA256SUMS ---------------------------------------------------------
mapfile -t assets < <(find . -maxdepth 1 -type f \
  ! -name 'SHA256SUMS*' ! -name '*.minisig' -printf '%f\n' | LC_ALL=C sort)
if [[ ${#assets[@]} -eq 0 ]]; then
  echo "sign_release: no files to sign in $dir" >&2
  exit 1
fi
sha256sum -- "${assets[@]}" > SHA256SUMS
echo "sign_release: SHA256SUMS over ${#assets[@]} file(s)"

# ---- 2. minisign -----------------------------------------------------------
tmp_key=""
cleanup() {
  if [[ -n "$tmp_key" ]]; then
    rm -f -- "$tmp_key"
  fi
}
trap cleanup EXIT

if [[ -z "$key_file" && -n "${GTOPT_RELEASE_MINISIGN_KEY:-}" ]]; then
  tmp_key=$(umask 077 && mktemp "${TMPDIR:-/tmp}/gtopt-release-key.XXXXXX")
  printf '%s\n' "$GTOPT_RELEASE_MINISIGN_KEY" > "$tmp_key"
  key_file="$tmp_key"
fi

if [[ -z "$key_file" ]]; then
  msg="no minisign key (secret GTOPT_RELEASE_MINISIGN_KEY not set): SHA256SUMS written, assets NOT signed"
  if [[ $require_key -eq 1 ]]; then
    echo "sign_release: ERROR: $msg" >&2
    exit 1
  fi
  echo "sign_release: $msg"
  exit 0
fi
if ! command -v minisign >/dev/null 2>&1; then
  echo "sign_release: minisign not found (apt-get install minisign)" >&2
  exit 1
fi
if [[ ! -r "$key_file" ]]; then
  echo "sign_release: cannot read the key file $key_file" >&2
  exit 1
fi

if [[ -z "$comment" ]]; then
  comment="gtopt release"
fi

sign_one() {
  local file="$1"
  local sha
  sha=$(sha256sum -- "$file" | cut -d' ' -f1)
  local tc="${comment} file:${file} sha256:${sha}"
  # The password goes on stdin; an empty stdin suits a key made with -W.
  # A here-string, not `printf | minisign`: minisign never reads stdin for
  # a key made with -W and may exit before printf writes, and the printf
  # side then dies of SIGPIPE -- rc 141 under `set -o pipefail` although
  # the signature was written.  The here-string sends the same bytes
  # (value + newline) without a writer process; still never on argv.
  minisign -S -s "$key_file" -m "$file" -x "${file}.minisig" \
    -t "$tc" >/dev/null <<< "${GTOPT_RELEASE_MINISIGN_PASSWORD:-}"
}

for f in SHA256SUMS "${assets[@]}"; do
  sign_one "$f"
done
echo "sign_release: signed SHA256SUMS and ${#assets[@]} file(s) with minisign"
