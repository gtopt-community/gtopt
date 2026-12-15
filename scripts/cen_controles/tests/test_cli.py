# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""fetch -> census -> rank end to end against a fake API (no network)."""

from __future__ import annotations

import csv
import email.message
import io
import json
import runpy
import urllib.error
import zipfile
from pathlib import Path
from typing import Any

import pyarrow.parquet as pq
import pytest

from cen_controles import _census, _docs, cli
from cen_controles.tests import synthetic as syn


def _zip(name: str, body: bytes) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        zf.writestr(name, body)
    return buf.getvalue()


FILES = {
    "1/11": b"TEXT:" + syn.AVR_TEXT.encode(),
    "1/12": b"TEXT:" + syn.PSS_TEXT.encode(),
    "1/13": _zip(
        "gov.pdf", b"TEXT:pcu_BIG: Regulador de velocidad, inercia del agua Tw"
    ),
    "2/21": b"TEXT:" + syn.GAS_TEXT.encode(),
}


class FakeNet:
    """Answers the synthetic API; 404 for anything else."""

    def __init__(self) -> None:
        self.answers = syn.api_answers()
        for key, body in FILES.items():
            uid, doc = key.split("/")
            self.answers[f"{syn.API}/unidades-generadoras/{uid}/documentos/{doc}/"] = (
                body
            )
        self.urls: list[str] = []

    def __call__(self, url: str, **_: Any) -> bytes:
        self.urls.append(url)
        if url not in self.answers:
            raise urllib.error.HTTPError(url, 404, "nf", email.message.Message(), None)
        return self.answers[url]


def fake_pdftotext(cmd: list[str]) -> str:
    body = Path(cmd[-2]).read_bytes()
    return body.removeprefix(b"TEXT:").decode()


@pytest.fixture
def net(monkeypatch: pytest.MonkeyPatch) -> FakeNet:
    n = FakeNet()
    monkeypatch.setattr("gtopt_shared.infotecnica.urllib_get", n)
    monkeypatch.setattr(cli, "urllib_get", n)
    monkeypatch.setattr(_docs, "run_tool", fake_pdftotext)
    return n


def test_end_to_end(
    tmp_path: Path, net: FakeNet, capsys: pytest.CaptureFixture[str]
) -> None:
    data = tmp_path / "data"
    common = ["--data-dir", str(data), "--api", syn.API, "--pause", "0"]
    assert cli.main(["fetch", *common, "--top", "3"]) == 0
    assert (data / "pdf" / "1" / "11.pdf").exists()
    assert (data / "pdf" / "1" / "13.zip").exists()
    assert not (data / "pdf" / "1" / "14.pdf").exists()
    n = len(net.urls)
    assert cli.main(["-v", "fetch", *common, "--top", "3"]) == 0
    assert len(net.urls) == n  # fully cached rerun

    review = data / "census" / "review.csv"
    review.parent.mkdir(parents=True)
    with review.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=_census.REVIEW_COLUMNS)
        w.writeheader()
        w.writerow({"infotecnica_id": "2", "pss_model": "none", "confidence": "high"})
        w.writerow({"infotecnica_id": "x"})
    hand = data / "census" / "params" / "2.params.json"
    hand.parent.mkdir(parents=True)
    hand.write_text("{}", encoding="utf-8")
    dgs = tmp_path / "x.dgs"
    dgs.write_text(
        "$$ElmSym;FID(a:40);OP(a:1);loc_name(a:80)\n  A;C;HE BIG U1\n  B;C;OTHER\n",
        encoding="utf-8",
    )
    assert cli.main(["census", *common, "--dgs", str(dgs)]) == 0
    rows = {
        r["infotecnica_id"]: r
        for r in csv.DictReader((data / "census" / "census.csv").open())
    }
    assert set(rows) == {"1", "2", "4"}  # unit 3 (IBR) not in the sync group
    big = rows["1"]
    assert big["exciter_model"] == "vco_BIG [ALSEX]" and big["exciter_std"] == "ESST1A"
    assert big["governor_std"] == "HYGOV" and big["pss_std"] == "PSS2B"
    assert big["confidence"] == "medium" and big["params_available"] == "True"
    assert big["source_page"] == "2" and big["source_url"].endswith("/documentos/11/")
    assert big["dgs_name"] == "HE BIG U1" and big["droop_pct"] == "4.0"
    gas = rows["2"]
    assert gas["confidence"] == "high" and gas["pss_model"] == "none"
    assert (
        gas["how"].startswith("reviewed")
        and gas["params_file"] == "params/2.params.json"
    )
    assert (
        rows["4"]["confidence"] == "none"
        and rows["4"]["notes"] == _census.NOT_PUBLISHED
    )
    auto = json.loads((data / "census" / "params" / "1.auto.params.json").read_text())
    assert [p["std"] for p in auto["controllers"]["exciter"]] == [
        "KA",
        "TA",
        "TB",
        "TC",
    ]
    summary = json.loads((data / "census" / "summary.json").read_text())
    assert summary["units"] == 3 and summary["not_published"] == 1
    assert summary["dgs_unmatched_machines"] == ["OTHER"]
    assert [u.split(" (")[0] for u in summary["dgs_unmatched_units"]] == [
        "TER GAS U1", "TER SMALL U1",
    ]  # fmt: skip
    assert "plant not in DGS" in summary["dgs_unmatched_units"][0]
    assert summary["dgs_methods"]["none"] == 2
    assert len(summary["not_published_units"]) == 1
    assert pq.read_table(data / "census" / "census.parquet").num_rows == 3
    rank = list(csv.DictReader((data / "census" / "ranking.csv").open()))
    assert {"kind": "exciter", "standard": "ESST1A"}.items() <= rank[0].items()

    assert cli.main(["rank", *common, "--offline", "--group", "ibr"]) == 0
    assert json.loads(capsys.readouterr().out) == [
        {"id": 3, "name": "PFV SOL", "mw": 90.0}
    ]


def test_census_skips_unfetched_and_low(tmp_path: Path, net: FakeNet) -> None:
    data = tmp_path / "data"
    common = ["--data-dir", str(data), "--api", syn.API, "--pause", "0"]
    assert cli.main(["fetch", *common, "--top", "1", "--skip", "1"]) == 0  # unit 2 only
    (data / "pdf" / "2" / "21.pdf").write_bytes(b"TEXT:nothing useful")
    assert (
        cli.main(["census", *common, "--out-dir", str(tmp_path / "o"), "--jobs", "1"])
        == 0
    )
    rows = list(csv.DictReader((tmp_path / "o" / "census.csv").open()))
    assert [r["infotecnica_id"] for r in rows] == ["2"]
    assert rows[0]["confidence"] == "low"


def test_fetch_errors(tmp_path: Path, net: FakeNet) -> None:
    del net.answers[f"{syn.API}/unidades-generadoras/1/documentos/12/"]
    net.answers[f"{syn.API}/unidades-generadoras/2/documentos/"] = b"{}"
    data = tmp_path / "data"
    assert (
        cli.main(
            [
                "fetch",
                "--data-dir",
                str(data),
                "--api",
                syn.API,
                "--pause",
                "0",
                "--top",
                "2",
            ]
        )
        == 0
    )
    assert not (data / "pdf" / "1" / "12.pdf").exists()


def test_helpers(tmp_path: Path) -> None:
    with pytest.raises(OSError, match="offline"):
        cli._offline_get("u")
    client, _ = cli.make_clients(tmp_path, syn.API, 0, offline=True)
    assert cli.unit_mw(client, {"id": 9}) == 0.0
    assert _census.read_review(tmp_path / "none.csv") == {}
    assert _census.ranking([]) == []


def test_doc_get(monkeypatch: pytest.MonkeyPatch) -> None:
    seen: dict[str, Any] = {}

    def get(url: str, **kw: Any) -> bytes:
        seen.update(kw, url=url)
        return b"x"

    monkeypatch.setattr(cli, "urllib_get", get)
    assert cli._doc_get("https://x/") == b"x"
    assert seen["accept"] == "*/*"


def test_module_entry(monkeypatch: pytest.MonkeyPatch) -> None:
    import cen_controles  # noqa: PLC0415

    monkeypatch.setattr(cli, "main", lambda argv=None: 0)
    assert cen_controles.main() == 0
    monkeypatch.setattr("sys.argv", ["cen_controles", "--help"])
    with pytest.raises(SystemExit):
        runpy.run_module("cen_controles", run_name="__main__")
