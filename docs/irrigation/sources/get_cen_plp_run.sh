#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Download one monthly PLP run ("Programación Mensual", Base PLP) of the
# Coordinador Eléctrico Nacional (CEN) and unpack its irrigation-agreement
# files.
#
# Usage:
#   get_cen_plp_run.sh YYYY-MM [URL]
#
#   YYYY-MM  the run (month of the programme, e.g. 2026-10).
#   URL      the zip; default is the CEN pattern
#            https://www.coordinador.cl/wp-content/uploads/<Y'>/<M'>/
#            PLP<YYYYMM>_mensual.zip, where <Y'>/<M'> is the month after
#            the run (the CEN uploads it one month later).  Some months
#            use another name (e.g. PLP202507_mensual-1.zip): pass it.
#
# Index of the runs:
#   https://www.coordinador.cl/operacion/documentos/
#   estudios-de-la-programacion-de-la-operacion/programacion-mensual/
#
# Output: ${CEN_PLP_DIR:-$HOME/data/fuentes/cen/plp}/<YYYY-MM>/
#   PLP<YYYYMM>_mensual.zip   the archive as published
#   agreements/               plpmaulen, plplajam, plpralco, plpfilemb,
#                             plpmance, plpmaness and any *riego*/*conv*
# The CEN portal may only serve Chilean IP addresses.

set -euo pipefail

run=${1:?usage: get_cen_plp_run.sh YYYY-MM [URL]}
[[ $run =~ ^([0-9]{4})-([0-9]{2})$ ]] || {
  echo "bad run '$run' (want YYYY-MM)" >&2
  exit 2
}
year=${BASH_REMATCH[1]}
month=${BASH_REMATCH[2]}
next=$(date -d "${year}-${month}-01 +1 month" +%Y/%m)
url=${2:-https://www.coordinador.cl/wp-content/uploads/${next}/PLP${year}${month}_mensual.zip}

base=${CEN_PLP_DIR:-$HOME/data/fuentes/cen/plp}
dest=${base:?}/${run:?}
zip=${dest:?}/$(basename "${url:?}")
mkdir -p "$dest"

if [[ ! -s $zip ]]; then
  curl -fL --retry 3 -A "Mozilla/5.0" -o "${zip:?}.part" "$url"
  mv "${zip:?}.part" "$zip"
fi

# Unpack only the agreement files.  They may sit at the top level or in a
# nested zip (the 2025-2026 runs ship IPLP.zip = inputs, OPLP.zip =
# results; only IPLP is read).
work=$(mktemp -d)
trap 'rm -rf "${work:?}"' EXIT
pattern='(plpmaulen|plplajam|plpralco|plpfilemb|plpmance|plpmaness|riego|conv)'
extract_agreements() {
  local z=$1 f
  { unzip -Z1 "$z" | grep -i -E "$pattern" || true; } | while read -r f; do
    unzip -o -q -j "$z" "$f" -d "${work:?}"
  done
}
extract_agreements "$zip"
{ unzip -Z1 "$zip" | grep -i -E '(^|/)IPLP[^/]*\.zip$' || true; } |
  while read -r inner; do
    mkdir -p "${work:?}/inner"
    unzip -o -q -j "$zip" "$inner" -d "${work:?}/inner"
    extract_agreements "${work:?}/inner/$(basename "$inner")"
    rm -rf "${work:?}/inner"
  done
mkdir -p "${dest:?}/agreements"
find "${work:?}" -maxdepth 1 -type f -exec mv -f {} "${dest:?}/agreements/" \;
ls -l "${dest:?}/agreements"
sha256sum "$zip"
