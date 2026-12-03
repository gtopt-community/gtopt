#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Extract the irrigation-agreement files of past CEN monthly PLP runs.

The CEN "Programación Mensual" bases are zips of 0.6-0.9 GB.  This
script never downloads a whole zip: it reads the outer central
directory with HTTP range requests and then

* extracts a wanted member stored at the top level with one ranged
  read, or
* for the inputs nested in an inner zip (``IPLP.zip`` and similar),
  streams only that member, inflates it on the fly, walks the inner
  local headers and stops as soon as every wanted file was seen.

Wanted files: every small file whose name contains ``maule``,
``ahorro`` or ``laja`` -- ``plpmaulen.dat`` / ``plplajam.dat`` (from 2019-09)
or ``plpmaule.dat`` / ``plplaja.dat`` (keyword format, to 2019-08),
and the reservoir block of ``plpcnfce.dat`` (initial volumes of Laguna
del Maule, Invernada, Melado and Colbún), saved as
``plpcnfce_embalses.dat``, and ``plpminembh.dat`` (minimum-volume
trajectories with slack, which hold the Colbún minimum).

Usage::

    get_cen_plp_history.py RUNS.csv [--out DIR] [--only YYYY-MM ...]
                           [--csv SERIES.csv] [--no-fetch]

``RUNS.csv`` has one ``run_month,url`` row per run (``#`` comments
allowed); ``maule_plp_history_runs.csv`` next to this script is the
list used in docs/irrigation/analysis/maule_savings_history_from_plp.md.
Output: ``DIR/<YYYY-MM>/<file>`` plus one ``DIR/SOURCES.txt`` line per
file (default DIR: ``~/data/fuentes/cen/plp_hist``).  Files already
present are skipped.  Public CEN data; the portal may only answer
Chilean IP addresses.
"""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import logging
import re
import struct
import sys
import urllib.request
import zlib
from pathlib import Path

UA = "Mozilla/5.0 (gtopt plp history)"
WANTED = re.compile(r"(?i)maule|ahorro|laja|(^|/)plp(cnfce|minembh)\.dat$")
MINEMB = "plpminembh.dat"  # Colbún minimum-volume trajectory
CNFCE = "plpcnfce.dat"  # kept only up to the end of the reservoir block
CNFCE_HEAD = "plpcnfce_embalses.dat"
MAULE = re.compile(r"(?i)^plpmaule[n]?\.dat$")
LAJA = re.compile(r"(?i)^plplaja[m]?\.dat$")


def _complete(names) -> bool:
    """True when a Maule and a Laja agreement file were found."""
    return any(MAULE.match(n) for n in names) and any(LAJA.match(n) for n in names)


def _has_maule(names) -> bool:
    return any(MAULE.match(n) for n in names)


INNER = re.compile(r"(?i)(^|/)(IPLP[^/]*|[^/]*entrada[^/]*)\.zip$")
MAX_SMALL = 4_000_000  # never extract a large "maule*" file


def _store_name(base: str, data: bytes) -> tuple[str, bytes]:
    """Map plpcnfce.dat to its reservoir block (initial volumes)."""
    if base.lower() != CNFCE:
        return base, data
    cut = data.find(b"# Centrales Serie")
    return CNFCE_HEAD, data if cut < 0 else data[:cut]


def _get(url: str, start: int | None = None, end: int | None = None) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    if start is not None:
        rng = f"bytes={start}-" + ("" if end is None else str(end))
        req.add_header("Range", rng)
    with urllib.request.urlopen(req, timeout=120) as rsp:
        if start is not None and rsp.status != 206:
            raise RuntimeError(f"{url}: server ignored Range")
        return rsp.read()


def _size(url: str) -> int:
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=60) as rsp:
        return int(rsp.headers["Content-Length"])


def _central_directory(url: str) -> list[dict]:
    """Return the outer zip members (name, method, sizes, header offset)."""
    size = _size(url)
    tail = _get(url, max(0, size - 65_557), size - 1)
    pos = tail.rfind(b"PK\x05\x06")
    if pos < 0:
        raise RuntimeError(f"{url}: no end of central directory")
    _, _, _, _, count, cd_size, cd_off, _ = struct.unpack(
        "<IHHHHIIH", tail[pos : pos + 22]
    )
    loc = tail.rfind(b"PK\x06\x07")
    if cd_off == 0xFFFFFFFF and loc >= 0:  # zip64
        z64 = struct.unpack("<Q", tail[loc + 8 : loc + 16])[0]
        rec = _get(url, z64, z64 + 55)
        count, cd_size, cd_off = struct.unpack("<QQQ", rec[32:56])
    cd = _get(url, cd_off, cd_off + cd_size - 1)
    members, p = [], 0
    for _ in range(count):
        hdr = struct.unpack("<IHHHHHHIIIHHHHHII", cd[p : p + 46])
        nlen, xlen, clen = hdr[10], hdr[11], hdr[12]
        name = cd[p + 46 : p + 46 + nlen].decode("cp437")
        csize, usize, off = hdr[8], hdr[9], hdr[16]
        extra = cd[p + 46 + nlen : p + 46 + nlen + xlen]
        if 0xFFFFFFFF in (csize, usize, off):
            csize, usize, off = _zip64_extra(extra, csize, usize, off)
        members.append(
            {
                "name": name,
                "method": hdr[4],
                "csize": csize,
                "usize": usize,
                "offset": off,
            }
        )
        p += 46 + nlen + xlen + clen
    return members


def _zip64_extra(extra: bytes, csize: int, usize: int, off: int):
    q = 0
    while q + 4 <= len(extra):
        tag, ln = struct.unpack("<HH", extra[q : q + 4])
        if tag == 1:
            vals = list(struct.unpack(f"<{ln // 8}Q", extra[q + 4 : q + 4 + ln]))
            if usize == 0xFFFFFFFF:
                usize = vals.pop(0)
            if csize == 0xFFFFFFFF:
                csize = vals.pop(0)
            if off == 0xFFFFFFFF:
                off = vals.pop(0)
        q += 4 + ln
    return csize, usize, off


def _data_start(url: str, member: dict) -> int:
    hdr = _get(url, member["offset"], member["offset"] + 29)
    nlen, xlen = struct.unpack("<HH", hdr[26:30])
    return member["offset"] + 30 + nlen + xlen


def _inflate(data: bytes, method: int) -> bytes:
    if method == 0:
        return data
    if method == 8:
        return zlib.decompress(data, -15)
    raise RuntimeError(f"unsupported compression method {method}")


def _stream(url: str, start: int, length: int, method: int):
    """Yield the inflated bytes of an outer member, chunk by chunk."""
    req = urllib.request.Request(
        url,
        headers={"User-Agent": UA, "Range": f"bytes={start}-{start + length - 1}"},
    )
    dec = zlib.decompressobj(-15) if method == 8 else None
    with urllib.request.urlopen(req, timeout=300) as rsp:
        while chunk := rsp.read(1 << 20):
            yield dec.decompress(chunk) if dec else chunk


class _Buf:
    """Pull-style reader over a byte-chunk generator."""

    def __init__(self, gen) -> None:
        self.gen, self.buf, self.eof = gen, bytearray(), False

    def need(self, n: int) -> bool:
        while len(self.buf) < n and not self.eof:
            try:
                self.buf += next(self.gen)
            except StopIteration:
                self.eof = True
        return len(self.buf) >= n

    def take(self, n: int) -> bytes:
        self.need(n)
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out


def _scan_inner(url: str, member: dict, done: set[str]) -> dict[str, bytes]:
    """Walk the inner zip's local headers; return the wanted members."""
    start = _data_start(url, member)
    buf = _Buf(_stream(url, start, member["csize"], member["method"]))
    found: dict[str, bytes] = {}
    while buf.need(30) and buf.buf[:4] == b"PK\x03\x04":
        hdr = struct.unpack("<IHHHHHIIIHH", buf.take(30))
        flag, method, csize, usize = hdr[2], hdr[3], hdr[7], hdr[8]
        name = buf.take(hdr[9]).decode("cp437")
        extra = buf.take(hdr[10])
        if 0xFFFFFFFF in (csize, usize):
            csize, usize, _ = _zip64_extra(extra, csize, usize, 0)
        base = name.rsplit("/", 1)[-1]
        want = bool(WANTED.search(name)) and base not in done
        if flag & 8:  # sizes after the data: inflate to find the end
            dec = zlib.decompressobj(-15)
            out = bytearray()
            while not dec.eof:
                if not buf.need(1):
                    return found
                piece = buf.take(len(buf.buf))
                part = dec.decompress(piece)
                if want:
                    out += part
                if dec.unused_data:
                    buf.buf[:0] = dec.unused_data
            sig = buf.take(4)
            buf.take(12 if sig == b"PK\x07\x08" else 8)
            data = bytes(out)
        else:
            raw = buf.take(csize)
            data = _inflate(raw, method) if want and usize <= MAX_SMALL else b""
        if want and data:
            found[base] = data
        if _complete(set(found) | done) and {CNFCE, MINEMB} <= set(found) | done:
            break
    return found


def fetch_run(run: str, url: str, out: Path) -> list[str]:
    dest = out / run
    have = {p.name for p in dest.glob("*")} if dest.is_dir() else set()
    if _has_maule(have) and {CNFCE_HEAD, MINEMB} <= have:
        return []
    members = _central_directory(url)
    files: dict[str, bytes] = {}
    for m in members:
        base = m["name"].rsplit("/", 1)[-1]
        if WANTED.search(m["name"]) and 0 < m["usize"] <= MAX_SMALL:
            raw = _get(url, s := _data_start(url, m), s + m["csize"] - 1)
            files[base] = _inflate(raw, m["method"])
    if not _has_maule(files) or not {CNFCE, MINEMB} <= set(files):
        for m in members:
            if INNER.search(m["name"]):
                files.update(_scan_inner(url, m, set(files)))
                if _has_maule(files) and {CNFCE, MINEMB} <= set(files):
                    break
    dest.mkdir(parents=True, exist_ok=True)
    today = dt.date.today().isoformat()
    lines = []
    for base, data in sorted(files.items()):
        base, data = _store_name(base, data)
        if (dest / base).exists():
            continue
        target = dest / base
        part = target.with_name(base + ".part")
        part.write_bytes(data)
        part.replace(target)
        lines.append(f"{run}/{base} | CEN PLP run {run} | {url} | retrieved {today}")
    if lines:
        with open(out / "SOURCES.txt", "a", encoding="utf-8") as fh:
            fh.write("\n".join(lines) + "\n")
    return [line.split(" | ", 1)[0] for line in lines]


# ----------------------------------------------------------------------
# Series: one CSV row per run month
# ----------------------------------------------------------------------

#: Keyword file (plpmaule.dat, to 2019-08), CEN65 plp-maule0.f.  Values
#: in Dm3 (10^3 m3); written to the CSV in hm3.
KEYWORDS = {
    "VolResMauEND": "kw_vol_res_mau_end",
    "VolResMauRie": "kw_vol_res_mau_rie",
    "VolDisResOrdEND": "kw_vol_dis_res_ord_end",
    "VolDisResOrdRie": "kw_vol_dis_res_ord_rie",
    "VolCompEND": "kw_vol_comp_end",
    "VolEcoInv": "kw_vol_eco_inv",
    "VolResCuoExt": "kw_vol_res_cuo_ext",
    "VolMaxEND": "v_der_elect_anu_max",
    "VolCompENDMax": "v_comp_elec_max",
    "VolResExtMax": "v_reserva_extraord",
    "VolResOrdMax": "v_reserva_ordinaria",
    "VolMaxRie": "v_der_riego_temp_max",
}

#: Line-format fields taken from plp2gtopt.maule_parser (hm3 there).
PARSER_FIELDS = (
    "v_reserva_extraord",
    "v_reserva_ordinaria",
    "v_der_riego_temp_max",
    "v_der_elect_anu_max",
    "v_der_elect_anu_min",
    "v_comp_elec_max",
    "v_gasto_elec_men_ini",
    "v_gasto_elec_anu_ini",
    "v_gasto_riego_ini",
    "v_gasto_rext_elec_ini",
    "v_gasto_rext_riego_ini",
    "v_der_rext_elec_ini",
    "v_der_rext_riego_ini",
    "v_comp_elec_ini",
    "v_econ_inver_ini",
    "econ_inver_uso_reserva",
    "econ_inver_acumulables",
    "econ_inver_activas",
    "v_cota_425",
    "acuerdo_optim_activo",
    "v_umbral_septiembre",
    "v_ahorro_colbun_ini",
    "valor_riego_ahorro",
    "factor_devolucion_max",
    "mod_devolucion_ahorro",
    "pct_riego_mensual",
)

RESERVOIRS = {
    "LMAULE": "vol_lmaule_ini",
    "CIPRESES": "vol_invernada_ini",
    "PEHUENCHE": "vol_melado_ini",
    "COLBUN": "vol_colbun_ini",
}

COLUMNS = (
    ("run_month", "format", "n_data_lines")
    + tuple(dict.fromkeys(list(KEYWORDS.values()) + list(PARSER_FIELDS)))
    + tuple(RESERVOIRS.values())
    + ("colbun_vmin_eta1", "colbun_vmin_max", "colbun_vmin_n_eta")
)


def _colbun_vmin(path: Path) -> dict:
    """Colbún minimum volume (hm3): stage 1, maximum, stage count."""
    lines = [
        ln.split()
        for ln in path.read_text("latin-1").splitlines()
        if ln.strip() and not ln.lstrip().startswith("#")
    ]
    for i, tok in enumerate(lines):
        if tok and tok[0].strip("'").upper() == "COLBUN":
            count = int(lines[i + 1][0])
            vals = [float(t[1]) * 1000.0 for t in lines[i + 2 : i + 2 + count]]
            first = vals[0] if lines[i + 2][0].lstrip("0") == "1" else None
            return {
                "colbun_vmin_eta1": first,
                "colbun_vmin_max": max(vals),
                "colbun_vmin_n_eta": count,
            }
    return {}


def _keyword_file(path: Path) -> dict:
    lines = [ln.strip() for ln in path.read_text("latin-1").splitlines()]
    row: dict = {}
    for i, ln in enumerate(lines[:-1]):
        key = ln.strip("'")
        if ln.startswith("'") and key in KEYWORDS:
            row[KEYWORDS[key]] = float(lines[i + 1].split()[0]) / 1000.0
    return row


def _initial_volumes(path: Path) -> dict:
    """Initial volume (hm3) = Volumen Inicial x Escala / 1e6."""
    row: dict = {}
    lines = path.read_text("latin-1").splitlines()
    for i, ln in enumerate(lines):
        m = re.match(r"\s*\d+\s+'([^']+)'", ln)
        if not m or m.group(1) not in RESERVOIRS:
            continue
        for nxt in lines[i + 1 : i + 8]:
            tok = nxt.split()
            if len(tok) >= 13 and re.match(r"[0-9.]+E[+-]?\d+", tok[11], re.IGNORECASE):
                row[RESERVOIRS[m.group(1)]] = round(
                    float(tok[7]) * float(tok[11]) / 1e6, 3
                )
                break
    return row


def _fmt(value) -> str:
    if value is None:
        return ""
    if isinstance(value, bool):
        return "T" if value else "F"
    if isinstance(value, (list, tuple)):
        return " ".join(_fmt(v) for v in value)
    if isinstance(value, float):
        return f"{value:.3f}".rstrip("0").rstrip(".")
    return str(value)


def build_csv(src: Path, csv_path: Path, repo: Path) -> int:
    """Parse every DIR/<YYYY-MM>/plpmaule*.dat into one CSV."""
    sys.path.insert(0, str(repo / "scripts"))
    from plp2gtopt.maule_parser import MauleParser

    logging.disable(logging.WARNING)
    rows = []
    for d in sorted(p for p in src.iterdir() if p.is_dir()):
        row: dict = {"run_month": d.name}
        line_fmt, kw_fmt = d / "plpmaulen.dat", d / "plpmaule.dat"
        if line_fmt.exists():
            parser = MauleParser(line_fmt)
            parser.parse()
            cfg = parser.config
            row["format"] = (
                "line-2026" if cfg.get("v_der_elect_anu_min") is not None else "line"
            )
            row["n_data_lines"] = len(parser._lines)
            row.update({k: cfg.get(k) for k in PARSER_FIELDS})
        elif kw_fmt.exists():
            row["format"] = "keyword"
            row.update(_keyword_file(kw_fmt))
        else:
            continue
        head = d / CNFCE_HEAD
        if head.exists():
            row.update(_initial_volumes(head))
        if (d / MINEMB).exists():
            row.update(_colbun_vmin(d / MINEMB))
        rows.append(row)
    with open(csv_path, "w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh, lineterminator="\n")
        writer.writerow(COLUMNS)
        for row in rows:
            writer.writerow([_fmt(row.get(c)) for c in COLUMNS])
    return len(rows)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("runs", type=Path, help="CSV run_month,url")
    ap.add_argument(
        "--out", type=Path, default=Path.home() / "data/fuentes/cen/plp_hist"
    )
    ap.add_argument("--only", nargs="*", default=None)
    ap.add_argument(
        "--csv",
        type=Path,
        default=None,
        help="after fetching, write the per-run series here",
    )
    ap.add_argument("--no-fetch", action="store_true")
    args = ap.parse_args()
    if args.no_fetch and args.csv:
        repo = Path(__file__).resolve().parents[3]
        print(f"{build_csv(args.out, args.csv, repo)} runs -> {args.csv}")
        return 0
    rows = []
    for line in args.runs.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith(("#", "run_month")):
            continue
        run, url = (x.strip() for x in line.split(",", 1))
        if url and (args.only is None or run in args.only):
            rows.append((run, url))
    args.out.mkdir(parents=True, exist_ok=True)
    rc = 0
    for run, url in rows:
        try:
            got = fetch_run(run, url, args.out)
            print(f"{run}: {', '.join(got) or 'cached'}", flush=True)
        except Exception as exc:  # noqa: BLE001 - report and go on
            print(f"{run}: FAILED {exc}", file=sys.stderr, flush=True)
            rc = 1
    if args.csv:
        repo = Path(__file__).resolve().parents[3]
        print(f"{build_csv(args.out, args.csv, repo)} runs -> {args.csv}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
