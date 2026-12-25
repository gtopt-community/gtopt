# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Downloader (no network: a fake ``requests.get``) and the CLI."""

from __future__ import annotations

import argparse
import json
import re
import zipfile
from datetime import date
from pathlib import Path
from typing import Any, Self

import pytest

from gtopt_daily import fetch as F
from gtopt_daily.main import build_parser, main
from gtopt_daily.tests.synth import write_base, write_pcp

PAGE_2026 = """
<a href="https://www.coordinador.cl/wp-content/uploads/2026/10/PLP202609_mensual.zip">x</a>
<a href="https://www.coordinador.cl/wp-content/uploads/2026/11/PLP202610_mensual.zip">y</a>
<a href="https://www.coordinador.cl/wp-content/uploads/2026/11/PLEXOS202610_mensual.zip">z</a>
"""
PAGE_2025 = '<a href="https://www.coordinador.cl/wp-content/uploads/2025/12/plp202511_MENSUAL.zip">'


class FakeResp:
    """Minimal stand-in for a requests response."""

    def __init__(self, status: int = 200, text: str = "", body: bytes = b"") -> None:
        self.status_code = status
        self.text = text
        self.body = body

    def raise_for_status(self) -> None:
        if self.status_code >= 400:
            raise F.requests.HTTPError(f"status {self.status_code}")

    def iter_content(self, chunk_size: int = 1) -> Any:
        yield self.body
        yield b""

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *exc: object) -> None:
        return None


def fake_get(pages: dict[str, FakeResp]) -> Any:
    calls: list[str] = []

    def get(url: str, **_kw: Any) -> FakeResp:
        calls.append(url)
        for key, resp in pages.items():
            if key in url:
                return resp
        return FakeResp(404)

    get.calls = calls  # type: ignore[attr-defined]
    return get


def test_parse_and_pick() -> None:
    links = F.parse_monthly_links(PAGE_2026 + PAGE_2025)
    assert set(links) == {"202609", "202610", "202511"}
    assert F.pick_monthly(links, date(2026, 11, 3)) == ("202610", links["202610"])
    assert F.pick_monthly(links, date(2026, 10, 3)) == ("202610", links["202610"])
    assert F.pick_monthly(links, date(2025, 1, 1)) is None


def test_fetch_plp_monthly_and_sources(tmp_path: Path) -> None:
    get = fake_get(
        {
            "2026-programacion-mensual": FakeResp(text=PAGE_2026),
            "2025-programacion-mensual": FakeResp(404),
            "PLP202610_mensual.zip": FakeResp(body=b"zipbytes"),
            "PLP202609_mensual.zip": FakeResp(body=b"older"),
        }
    )
    rec = F.fetch_plp_monthly(date(2026, 11, 3), tmp_path, get)
    assert rec.path == "plp/2026-10/PLP202610_mensual.zip"
    assert rec.bytes == 8 and len(rec.sha256) == 64
    assert (tmp_path / rec.path).read_bytes() == b"zipbytes"
    assert not list((tmp_path / "plp" / "2026-10").glob(".dl-*"))
    # cached: no second download
    n = len(get.calls)
    F.fetch_plp_monthly(date(2026, 11, 3), tmp_path, get)
    assert not any("mensual.zip" in c for c in get.calls[n:])
    rec2 = F.fetch_plp_monthly(date(2026, 11, 3), tmp_path, get, month="202609")
    assert rec2.path.endswith("PLP202609_mensual.zip")
    with pytest.raises(FileNotFoundError):
        F.fetch_plp_monthly(date(2026, 11, 3), tmp_path, get, month="202001")
    with pytest.raises(FileNotFoundError):
        F.fetch_plp_monthly(date(2020, 1, 3), tmp_path, get)
    res = F.FetchResult(day="2026-11-03", records=[rec], problems=["p"])
    out = F.write_sources(res, tmp_path)
    txt = (out / "SOURCES.txt").read_text()
    assert "PLP202610_mensual.zip" in txt and "terms:" in txt and "# problem: p" in txt
    assert json.loads((out / "manifest.json").read_text())["records"][0]["bytes"] == 8


def test_download_failure_cleans_tmp(tmp_path: Path) -> None:
    get = fake_get({"x.zip": FakeResp(500)})
    with pytest.raises(F.requests.HTTPError):
        F.download("https://h/x.zip", tmp_path / "d" / "x.zip", get)
    assert not list((tmp_path / "d").iterdir())


def test_fetch_day_without_key(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    for var in ("GTOPT_CEN_PORTAL_KEY",):
        monkeypatch.delenv(var, raising=False)
    from cen2gtopt import pcp_archive  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(pcp_archive, "DEFAULT_INDEX_PATH", tmp_path / "no_index.json")
    get = fake_get(
        {
            "2026-programacion-mensual": FakeResp(text=PAGE_2026),
            "PLP202610_mensual.zip": FakeResp(body=b"z"),
        }
    )
    res = F.fetch_day(date(2026, 11, 3), tmp_path, get=get)
    assert any("GTOPT_CEN_PORTAL_KEY" in p for p in res.problems)
    assert [r.path for r in res.records] == ["plp/2026-10/PLP202610_mensual.zip"]
    assert (tmp_path / "daily" / "2026-11-03" / "SOURCES.txt").exists()


def test_fetch_day_local_and_failures(tmp_path: Path) -> None:
    src = tmp_path / "DATOS20261103.zip.xz"
    src.write_bytes(b"datos")
    get = fake_get({"programacion-mensual": FakeResp(500)})
    res = F.fetch_day(date(2026, 11, 3), tmp_path / "root", pcp_from=[src], get=get)
    assert res.records[0].path == "pcp/2026-11-03/DATOS20261103.zip.xz"
    assert res.records[0].url == "local"
    assert any("monthly PLP not fetched" in p for p in res.problems)
    res2 = F.fetch_day(date(2026, 11, 3), tmp_path / "r2", use_portal=False, get=get)
    assert not res2.records


def test_fetch_portal_errors(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    def boom(day: date, root: Path) -> list[F.SourceRecord]:
        raise FileNotFoundError("no PLEXOS bundle")

    monkeypatch.setattr(F, "fetch_portal", boom)
    get = fake_get({"programacion-mensual": FakeResp(404)})
    res = F.fetch_day(date(2026, 11, 3), tmp_path, get=get)
    assert any("portal fetch failed" in p for p in res.problems)


def test_fetch_portal_with_stub(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    from cen2gtopt import pcp_archive  # pylint: disable=import-outside-toplevel

    def fake_pcp_day(iso: str, dest: Path, files: Any = None) -> tuple[Path, Path]:
        dest.mkdir(parents=True, exist_ok=True)
        (dest / "DATOS.zip").write_bytes(b"d")
        (dest / "RES.zip").write_bytes(b"r")
        return dest / "DATOS.zip", dest / "RES.zip"

    class Plp:
        nombre = "IPLP20261101.zip"

    def fake_dl(f: Any, output_dir: Path) -> Path:
        output_dir.mkdir(parents=True, exist_ok=True)
        p = output_dir / f.nombre
        p.write_bytes(b"i")
        return p

    monkeypatch.setattr(pcp_archive, "fetch_index", list)
    monkeypatch.setattr(pcp_archive, "fetch_pcp_day", fake_pcp_day)
    monkeypatch.setattr(pcp_archive, "select_plp_bundle", lambda files, iso: Plp())
    monkeypatch.setattr(pcp_archive, "download_one", fake_dl)
    recs = F.fetch_portal(date(2026, 11, 3), tmp_path)
    assert [r.path for r in recs] == [
        "pcp/2026-11-03/DATOS.zip",
        "pcp/2026-11-03/RES.zip",
        "plp_portal/2026-11-03/IPLP20261101.zip",
    ]


def test_extract_zip(tmp_path: Path) -> None:
    z = tmp_path / "b.zip"
    with zipfile.ZipFile(z, "w") as zf:
        zf.writestr("a/plpblo.dat", "x")
    names = F.extract_zip(z, tmp_path / "out")
    assert names == ["a/plpblo.dat"]
    assert (tmp_path / "out" / "a" / "plpblo.dat").read_text() == "x"
    with pytest.raises(FileExistsError):
        F.extract_zip(z, tmp_path / "out")


def test_cli_build_and_errors(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", date(2026, 1, 5))
    out = tmp_path / "case"
    rc = main(
        [
            "build",
            "--date",
            "2026-01-05",
            "--plp-case",
            str(tmp_path / "base"),
            "--pcp-case",
            str(tmp_path / "pcp"),
            "-o",
            str(out),
            "--lp-iterations",
            "4",
        ]
    )
    assert rc == 0
    text = capsys.readouterr().out
    assert "phase  0 uc_week" in text and "map generator" in text
    assert (out / "daily_20260105.json").exists()
    levels = json.loads((out / "daily_20260105.json").read_text())["options"][
        "cascade_options"
    ]["level_array"]
    assert [lv["sddp_options"]["max_iterations"] for lv in levels[:-1]] == [4] * 5
    assert "max_iterations" not in levels[-1]["sddp_options"]
    rc = main(
        [
            "build",
            "--date",
            "2026-01-05",
            "--plp-case",
            str(tmp_path / "base"),
            "-o",
            str(out),
        ]
    )
    assert rc == 2
    assert "not empty" in capsys.readouterr().err
    rc = main(
        [
            "build",
            "--date",
            "2026-01-05",
            "--plp-case",
            str(tmp_path / "base"),
            "-o",
            str(out),
            "--force",
            "--horizon-months",
            "2",
        ]
    )
    assert rc == 0
    assert "note:" in capsys.readouterr().out
    levels = json.loads((out / "daily_20260105.json").read_text())["options"][
        "cascade_options"
    ]["level_array"]
    assert all("max_iterations" not in lv.get("sddp_options", {}) for lv in levels)
    with pytest.raises(SystemExit):
        main(["build", "--date", "nope", "--plp-case", "x", "-o", "y"])


def test_cli_fetch(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    rec = F.SourceRecord("p", "d", "u", "a" * 64, 10, "2026-11-30")
    monkeypatch.setattr(
        F, "fetch_day", lambda *a, **k: F.FetchResult("2026-11-03", [rec], ["no key"])
    )
    # [regresión] a partial failure (one file, one problem) returned 0
    argv = ["fetch", "--date", "2026-11-03", "--root", str(tmp_path)]
    assert main([*argv, "--no-portal"]) == 1
    io = capsys.readouterr()
    assert "p  0.0 MB" in io.out and "PROBLEM: no key" in io.err
    monkeypatch.setattr(
        F, "fetch_day", lambda *a, **k: F.FetchResult("2026-11-03", [rec])
    )
    assert main(argv) == 0
    monkeypatch.setattr(F, "fetch_day", lambda *a, **k: F.FetchResult("2026-11-03"))
    assert main(["fetch", "--date", "2026-11-03", "--root", str(tmp_path)]) == 1


def test_cli_build_social_costs(tmp_path: Path) -> None:
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", date(2026, 1, 5))
    out = tmp_path / "case"
    argv = [
        "build",
        "--date",
        "2026-01-05",
        "--plp-case",
        str(tmp_path / "base"),
        "--pcp-case",
        str(tmp_path / "pcp"),
        "-o",
        str(out),
    ]
    assert main([*argv, "--carbon-price-schedule", "psc-cl"]) == 0
    rep = json.loads((out / "daily_build_report.json").read_text(encoding="utf-8"))
    assert rep["social_costs"]["carbon_price_schedule"] == "psc-cl"
    # green-tax without a commune map is a usage error.
    assert main([*argv, "--force", "--local-pollutants", "green-tax"]) == 2


def test_build_carbon_schedule_help_names_only_build_flags():
    """`build --carbon-price-schedule` help names flags `build` has."""
    parser = build_parser()
    sub = next(
        a
        for a in parser._actions  # pylint: disable=protected-access
        if isinstance(a, argparse._SubParsersAction)  # pylint: disable=protected-access
    )
    build = sub.choices["build"]
    flags = {o for a in build._actions for o in a.option_strings}  # pylint: disable=protected-access
    action = next(
        a
        for a in build._actions  # pylint: disable=protected-access
        if "--carbon-price-schedule" in a.option_strings
    )
    help_text = action.help or ""
    named = set(re.findall(r"--[a-z][a-z0-9-]*", help_text))
    assert "--emission-price" in named
    assert named <= flags, named - flags
