# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the CEN real-CMg reader (no network: fake HTTP)."""

from __future__ import annotations

import io
import json
import zipfile

import pandas as pd
import pytest

from gtopt_marginal_units import _bess_cen as cen

HEADER = (
    "nombre_barra;tension;FECHA;HORA;MINUTO;CMg[CLP/KWh];CMg[USD/MWh];"
    "INTERVALO;Cuarto de Hora;nombre_barra_cmg;USD\n"
)


def _csv(days: int = 1) -> str:
    rows = [HEADER]
    for d in range(days):
        for h in range(1, 25):
            for q, minute in enumerate((0, 15, 30, 45)):
                for bar_name, kv, base in (
                    ("P.AZUCAR", 220, 50.0),
                    ("ANCOA", 500, 20.0),
                ):
                    usd = base + h + q  # hourly mean = base + h + 1.5
                    rows.append(
                        f"{bar_name};{kv};2026090{d + 1};{h};{minute};1;{usd};15;{q + 1};"
                        f"{bar_name}_{kv:03d};929\n"
                    )
    return "".join(rows)


def _zip_bytes(with_member: bool = True) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("03 Bases/02 Medidas/x.txt", "x")
        if with_member:
            zf.writestr(
                "03 Bases/01 Cmg/cmg2609_15min_formateado.csv",
                _csv(2).encode("latin-1"),
            )
    return buf.getvalue()


class FakeHttp:
    """Serves the Plabacom page, its JS, the listing and a zip by Range."""

    def __init__(self, blob: bytes, items: list[dict]):
        self.blob, self.items, self.calls = blob, items, 0

    def __call__(self, url: str, headers=None) -> bytes:
        self.calls += 1
        if headers and "Range" in headers:
            a, b = headers["Range"].split("=")[1].split("-")
            return self.blob[int(a) : int(b) + 1]
        if url == cen.SITE:
            return b'<script src="main.0123abcd.js"></script>'
        if url.endswith(".js"):
            return b'x={user_key:"' + b"a" * 32 + b'"}'
        if url.startswith(cen.API):
            return json.dumps(self.items).encode()
        raise AssertionError(url)


ITEMS = [
    {
        "key": "PLABACOM/2026/09_Septiembre/Energia/Definitivo/v_1/03 Bases de Datos_2609_BD01.zip",
        "url": "u1",
    },
    {
        "key": "PLABACOM/2026/09_Septiembre/Energia/Definitivo/03 Bases de Datos_2609_BD01.zip",
        "url": "u2",
    },
    {
        "key": "PLABACOM/2026/09_Septiembre/Energia/Definitivo/v_1/01 Resultados_2609_BD01.zip",
        "url": "u3",
    },
]


def test_public_key_and_listing():
    http = FakeHttp(b"", ITEMS)
    key = cen.public_key(http)
    assert key == "a" * 32
    assert cen.listing(key, http) == ITEMS
    wrapped = FakeHttp(b"", ITEMS)
    wrapped.items = {"data": ITEMS}  # type: ignore[assignment]
    assert cen.listing(key, wrapped) == ITEMS


def test_public_key_missing():
    def get(url, headers=None):
        return b"<html></html>"

    with pytest.raises(RuntimeError):
        cen.public_key(get)


def test_pick_bases_zip_prefers_latest():
    assert cen.pick_bases_zip(ITEMS, "2609")["url"] == "u2"
    assert cen.pick_bases_zip(ITEMS[:1] + ITEMS[2:], "2609")["url"] == "u1"
    assert cen.pick_bases_zip(ITEMS, "2610") is None


def test_fetch_month_and_load(tmp_path):
    blob = _zip_bytes()
    http = FakeHttp(blob, ITEMS)
    msg = cen.fetch_month(
        ITEMS, "2609", tmp_path, size_of=lambda u: len(blob), get=http
    )
    assert "rows" in msg
    assert "already" in cen.fetch_month(ITEMS, "2609", tmp_path, size_of=len, get=http)
    assert "no balance zip" in cen.fetch_month(ITEMS, "2610", tmp_path, get=http)
    raw = pd.read_parquet(tmp_path / "cmg_real_hourly_2609.parquet")
    assert set(raw["n_quarters"]) == {4}
    df = cen.load_hourly(tmp_path)
    assert df["hour"].between(0, 23).all()
    row = df[
        (df["bus"] == "P.AZUCAR_220") & (df["date"] == 20260901) & (df["hour"] == 0)
    ]
    assert row["price"].iloc[0] == pytest.approx(50.0 + 1 + 1.5)
    assert set(df["kv"]) == {220.0, 500.0}
    one = cen.load_hourly(tmp_path / "cmg_real_hourly_2609.parquet")
    assert len(one) == len(df)
    with pytest.raises(FileNotFoundError):
        cen.load_hourly(tmp_path / "empty_dir_missing")


def test_fetch_month_without_member(tmp_path):
    blob = _zip_bytes(with_member=False)
    http = FakeHttp(blob, ITEMS)
    msg = cen.fetch_month(
        ITEMS, "2609", tmp_path, size_of=lambda u: len(blob), get=http
    )
    assert "no CMg member" in msg


def test_range_file_seek_and_eof():
    blob = b"0123456789"
    rf = cen.RangeFile("u", len(blob), FakeHttp(blob, []))
    assert rf.readable() and rf.seekable()
    rf.seek(-3, 2)
    assert rf.tell() == 7
    assert rf.read(10) == b"789"
    assert rf.read(1) == b""
    rf.seek(2)
    rf.seek(1, 1)
    assert rf.read(2) == b"34"


class _Resp:
    def __init__(self, body: bytes = b"ok", headers=None):
        self.body, self.headers = body, headers or {}

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False

    def read(self) -> bytes:
        return self.body


def test_http_helpers(monkeypatch):
    seen = []

    def fake_urlopen(req, timeout):
        seen.append(req.get_header("Range"))
        return _Resp(b"body", {"Content-Range": "bytes 0-0/1234"})

    monkeypatch.setattr(cen.urllib.request, "urlopen", fake_urlopen)
    assert cen._http_get("http://x", {"Range": "bytes=0-1"}) == b"body"
    assert cen._remote_size("http://x") == 1234
    assert seen == ["bytes=0-1", "bytes=0-0"]


def test_fetch_months(monkeypatch, tmp_path):
    monkeypatch.setattr(cen, "public_key", lambda: "k")
    monkeypatch.setattr(cen, "listing", lambda key: ITEMS)
    monkeypatch.setattr(cen, "fetch_month", lambda items, m, out: f"{m}: ok")
    assert cen.fetch_months(["2609", "2610"], tmp_path, pause_s=0) == [
        "2609: ok",
        "2610: ok",
    ]
