# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CEN real marginal costs (Chile) for the BESS siting screen.

The Coordinador Eléctrico Nacional publishes the monthly energy balance
on Plabacom (https://plabacom.coordinador.cl, menu *Descargas*).  The
``03 Bases de Datos_<YYMM>_BD01.zip`` of each month holds
``01 Cmg/cmg<YYMM>_15min_formateado.csv``: the real 15-minute marginal
cost of every bar (``nombre_barra;tension;FECHA;HORA;MINUTO;CMg[CLP/KWh];
CMg[USD/MWh];…;nombre_barra_cmg;USD``).

:func:`fetch_months` reads only that member, by HTTP Range, and stores
the hourly mean per bar as ``cmg_real_hourly_<YYMM>.parquet``.  The data
are the CEN's: they are downloaded at run time and never redistributed
by gtopt; cite the Plabacom URL when publishing aggregates.

:func:`load_hourly` turns those files into the generic hourly long
table read by :func:`._bess_prices.from_hourly_long` (hour 0–23 =
``HORA`` 1–24).
"""

from __future__ import annotations

import io
import json
import logging
import re
import time
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path
from typing import Callable, Iterable, Optional

import pandas as pd

_LOG = logging.getLogger("gtopt_marginal_units.bess_screen")

SITE = "https://plabacom.coordinador.cl/"
API = "https://plabacom.api.coordinador.cl/bff/api/presigned-urls"
_UA = {"User-Agent": "gtopt-bess-screen (read-only)"}
_COLS = ["nombre_barra", "tension", "FECHA", "HORA", "CMg[USD/MWh]", "nombre_barra_cmg"]
FILE_PATTERN = "cmg_real_hourly_*.parquet"

Getter = Callable[[str, Optional[dict]], bytes]


def _http_get(url: str, headers: Optional[dict] = None) -> bytes:  # network
    req = urllib.request.Request(url, headers={**_UA, **(headers or {})})  # noqa: S310
    with urllib.request.urlopen(req, timeout=300) as resp:  # noqa: S310
        return resp.read()


def public_key(get: Getter = _http_get) -> str:
    """The public ``user_key`` the Plabacom page ships in its JavaScript."""
    html = get(SITE, None).decode("utf-8", "replace")
    for js in re.findall(r'src="(main\.[0-9a-f]+\.js)"', html):
        src = get(SITE + js, None).decode("utf-8", "replace")
        m = re.search(r'user_key:"([0-9a-f]{32})"', src)
        if m:
            return m.group(1)
    raise RuntimeError("Plabacom user_key not found in the page JavaScript")


def listing(key: str, get: Getter = _http_get) -> list[dict]:
    """``[{"key": s3 path, "url": presigned GET}]`` of the energy balances."""
    q = urllib.parse.urlencode(
        {
            "tipo": "Energia",
            "clasificacion": "Definitivo",
            "version": "null",
            "ultima": "NO",
            "user_key": key,
        }
    )
    data = json.loads(get(f"{API}?{q}", None))
    return data if isinstance(data, list) else data.get("data", [])


def pick_bases_zip(items: Iterable[dict], yymm: str) -> Optional[dict]:
    """Latest ``03 Bases de Datos_<yymm>`` zip (top level beats ``v_N``)."""
    yy, mm = yymm[:2], yymm[2:]
    pat = re.compile(
        rf"/20{yy}/{mm}_[^/]*/Energia/Definitivo/(?:v_(\d+)/)?03 Bases de Datos_{yymm}_BD"
    )
    best, rank = None, -1
    for it in items:
        m = pat.search(it.get("key", ""))
        if m:
            r = 1000 if m.group(1) is None else int(m.group(1))
            if r > rank:
                best, rank = it, r
    return best


class RangeFile(io.RawIOBase):
    """Seekable read-only view of a remote file through HTTP Range."""

    def __init__(self, url: str, size: int, get: Getter = _http_get):
        super().__init__()
        self.url, self.size, self.pos, self._get = url, size, 0, get

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = 0) -> int:
        self.pos = {0: offset, 1: self.pos + offset, 2: self.size + offset}[whence]
        return self.pos

    def readinto(self, buf) -> int:
        n = min(len(buf), self.size - self.pos)
        if n <= 0:
            return 0
        data = self._get(self.url, {"Range": f"bytes={self.pos}-{self.pos + n - 1}"})
        buf[: len(data)] = data
        self.pos += len(data)
        return len(data)


def hourly_from_csv(stream: io.TextIOBase, chunksize: int = 2_000_000) -> pd.DataFrame:
    """Hourly mean per bar from the CEN 15-min CMg csv stream."""
    keys = ["nombre_barra_cmg", "nombre_barra", "tension", "FECHA", "HORA"]
    parts = []
    for chunk in pd.read_csv(stream, sep=";", usecols=_COLS, chunksize=chunksize):
        parts.append(
            chunk.groupby(keys, as_index=False)["CMg[USD/MWh]"].agg(["sum", "count"])
        )
    df = pd.concat(parts).groupby(keys, as_index=False)[["sum", "count"]].sum()
    df["cmg_usd_mwh"] = df["sum"] / df["count"]
    return df.rename(
        columns={
            "nombre_barra_cmg": "bus",
            "nombre_barra": "substation",
            "tension": "kv",
            "FECHA": "date",
            "HORA": "hour",
            "count": "n_quarters",
        }
    ).drop(columns="sum")


def fetch_month(
    items: list[dict],
    yymm: str,
    out_dir: Path,
    *,
    size_of: Optional[Callable[[str], int]] = None,
    get: Getter = _http_get,
) -> str:
    """Download one month's CMg member and store the hourly parquet."""
    dest = out_dir / f"cmg_real_hourly_{yymm}.parquet"
    if dest.exists():
        return f"{yymm}: already present"
    item = pick_bases_zip(items, yymm)
    if item is None:
        return f"{yymm}: no balance zip listed"
    size = (size_of or _remote_size)(item["url"])
    reader = io.BufferedReader(RangeFile(item["url"], size, get), 1 << 24)
    with zipfile.ZipFile(reader) as zf:
        members = [
            m
            for m in zf.infolist()
            if re.search(r"cmg.*15min.*\.csv$", m.filename, re.I)
        ]
        if not members:
            return f"{yymm}: no CMg member in {item['key']}"
        with zf.open(members[0]) as fh:
            df = hourly_from_csv(io.TextIOWrapper(fh, encoding="latin-1"))
    df["source_key"] = item["key"]
    out_dir.mkdir(parents=True, exist_ok=True)
    df.to_parquet(dest, index=False)
    return f"{yymm}: {len(df)} rows, {df['bus'].nunique()} bars"


def _remote_size(url: str) -> int:  # network
    """Size of a presigned object (the server honours Range, not HEAD)."""
    req = urllib.request.Request(url, headers={**_UA, "Range": "bytes=0-0"})  # noqa: S310
    with urllib.request.urlopen(req, timeout=60) as resp:  # noqa: S310
        return int(resp.headers["Content-Range"].rsplit("/", 1)[1])


def fetch_months(
    months: Iterable[str], out_dir: Path, pause_s: float = 0.5
) -> list[str]:
    """Fetch several months (``YYMM``) from Plabacom into ``out_dir``."""
    items = listing(public_key())
    msgs = []
    for yymm in months:
        msgs.append(fetch_month(items, yymm, out_dir))
        _LOG.info("%s", msgs[-1])
        time.sleep(pause_s)
    return msgs


def load_hourly(path: Path) -> pd.DataFrame:
    """Hourly long table (``bus, name, kv, date, hour, price``) from a
    directory of ``cmg_real_hourly_*.parquet`` files (or one file)."""
    files = sorted(path.glob(FILE_PATTERN)) if path.is_dir() else [path]
    if not files:
        raise FileNotFoundError(f"no {FILE_PATTERN} under {path}")
    df = pd.concat([pd.read_parquet(f) for f in files], ignore_index=True)
    out = pd.DataFrame(
        {
            "bus": df["bus"].astype(str),
            "name": df["substation"].astype(str),
            "kv": df["kv"].astype(float),
            "date": df["date"].astype(int),
            "hour": df["hour"].astype(int) - 1,
            "price": df["cmg_usd_mwh"].astype(float),
        }
    )
    return out
