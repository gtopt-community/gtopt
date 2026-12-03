#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Verify a downloaded gtopt release (docs/security.md, "Release signing").
#
#   tools/verify_release.sh [-p PUBKEY_FILE | -P PUBKEY] [--attestation]
#                           [--repo OWNER/NAME] DIR
#
# In DIR (the downloaded release assets):
#   1. SHA256SUMS must list every asset and every hash must match
#      (`sha256sum --strict -c`);
#   2. with a minisign public key -- -p FILE, -P "RW...", or by default
#      .github/release-signing/minisign.pub of this checkout when it exists
#      -- SHA256SUMS.minisig and the <asset>.minisig of every listed asset
#      must exist and verify;
#   3. with --attestation, `gh attestation verify` checks the GitHub build
#      provenance of every listed asset against --repo (default
#      gtopt-community/gtopt).  Needs the gh CLI.
#
# Exit 0 when every requested check passes, 1 otherwise, 2 on usage errors.
# Without a key and without --attestation only the hashes are checked (a
# notice says so): that proves integrity of the download, not its origin.

set -euo pipefail

usage() {
  sed -n '4,21p' "$0" | sed 's/^# \{0,1\}//'
}

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
pub_file=""
pub_key=""
attest=0
repo="gtopt-community/gtopt"
while [[ $# -gt 0 ]]; do
  case "$1" in
    -p) pub_file="${2:?-p needs a file}"; shift 2 ;;
    -P) pub_key="${2:?-P needs a key}"; shift 2 ;;
    --attestation) attest=1; shift ;;
    --repo) repo="${2:?--repo needs OWNER/NAME}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    --) shift; break ;;
    -*) echo "verify_release: unknown option $1" >&2; usage >&2; exit 2 ;;
    *) break ;;
  esac
done
if [[ $# -ne 1 ]]; then
  usage >&2
  exit 2
fi
dir="$1"
if [[ ! -d "$dir" ]]; then
  echo "verify_release: $dir is not a directory" >&2
  exit 2
fi
if [[ -n "$pub_file" ]]; then
  pub_file=$(cd "$(dirname "$pub_file")" && pwd)/$(basename "$pub_file")
elif [[ -z "$pub_key" && -f "$here/../.github/release-signing/minisign.pub" ]]; then
  pub_file="$here/../.github/release-signing/minisign.pub"
fi

cd "$dir"
if [[ ! -f SHA256SUMS ]]; then
  echo "verify_release: FAIL: no SHA256SUMS in $dir" >&2
  exit 1
fi

# ---- 1. hashes -------------------------------------------------------------
if ! sha256sum --strict --quiet -c SHA256SUMS; then
  echo "verify_release: FAIL: SHA256SUMS does not match the files" >&2
  exit 1
fi
mapfile -t assets < <(awk '{ sub(/^\*/, "", $2); print $2 }' SHA256SUMS)
# Every asset in the directory must be listed (no unhashed extra binary).
# Exact-name lookup in bash, not `printf | grep -q`: grep -q exits at the
# first match, the printf side can then die of SIGPIPE and, under
# `set -o pipefail`, a listed file would be reported as not listed.
declare -A listed=()
for a in "${assets[@]}"; do
  listed["$a"]=1
done
while IFS= read -r f; do
  if [[ -z "${listed["$f"]+x}" ]]; then
    echo "verify_release: FAIL: $f is not listed in SHA256SUMS" >&2
    exit 1
  fi
done < <(find . -maxdepth 1 -type f ! -name 'SHA256SUMS*' \
  ! -name '*.minisig' -printf '%f\n')
echo "verify_release: hashes OK (${#assets[@]} file(s))"

# ---- 2. minisign -----------------------------------------------------------
checked_origin=0
if [[ -n "$pub_file" || -n "$pub_key" ]]; then
  if ! command -v minisign >/dev/null 2>&1; then
    echo "verify_release: minisign not found (apt-get install minisign)" >&2
    exit 1
  fi
  key_args=()
  if [[ -n "$pub_key" ]]; then
    key_args=(-P "$pub_key")
  else
    key_args=(-p "$pub_file")
  fi
  for f in SHA256SUMS "${assets[@]}"; do
    if [[ ! -f "${f}.minisig" ]]; then
      echo "verify_release: FAIL: ${f}.minisig missing (unsigned release?)" >&2
      exit 1
    fi
    if ! minisign -V -q "${key_args[@]}" -m "$f" -x "${f}.minisig"; then
      echo "verify_release: FAIL: bad minisign signature on $f" >&2
      exit 1
    fi
  done
  echo "verify_release: minisign signatures OK"
  checked_origin=1
fi

# ---- 3. GitHub build provenance ---------------------------------------------
if [[ $attest -eq 1 ]]; then
  if ! command -v gh >/dev/null 2>&1; then
    echo "verify_release: gh CLI not found (needed for --attestation)" >&2
    exit 1
  fi
  for f in "${assets[@]}"; do
    if ! gh attestation verify "$f" -R "$repo" >/dev/null; then
      echo "verify_release: FAIL: no valid attestation for $f in $repo" >&2
      exit 1
    fi
  done
  echo "verify_release: build provenance attestations OK ($repo)"
  checked_origin=1
fi

if [[ $checked_origin -eq 0 ]]; then
  echo "verify_release: NOTE: only the hashes were checked; pass -p/-P (minisign) or --attestation to check the origin"
fi
