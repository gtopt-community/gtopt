# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared Infotécnica client: cache, politeness, pagination."""

from __future__ import annotations

import email.message
import json
import urllib.error
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared import infotecnica as it


class Getter:
    """Records URLs; answers from a dict or raises."""

    def __init__(self, answers: dict[str, Any]) -> None:
        self.answers = answers
        self.urls: list[str] = []

    def __call__(self, url: str) -> bytes:
        self.urls.append(url)
        a = self.answers[url]
        if isinstance(a, list) and a and isinstance(a[0], BaseException):
            raise a.pop(0)
        if isinstance(a, BaseException):
            raise a
        return json.dumps(a).encode()


def _http(code: int) -> urllib.error.HTTPError:
    return urllib.error.HTTPError("u", code, "x", email.message.Message(), None)


def test_cache_hits_and_pause(tmp_path: Path) -> None:
    sleeps: list[float] = []
    g = Getter({"u1": {"a": 1}, "u2": [1]})
    c = it.PoliteCache(tmp_path, get=g, pause=1.0, sleep=sleeps.append)
    assert json.loads(c.fetch("k1", "u1")) == {"a": 1}
    assert json.loads(c.fetch("k1", "u1")) == {"a": 1}
    c.fetch("d/k2", "u2")
    assert g.urls == ["u1", "u2"]
    assert c.requests == 2 and c.hits == 1
    assert sleeps and sleeps[0] > 0  # second request waited
    assert not list(tmp_path.rglob("*.part"))
    assert c.forget("k1") and not c.forget("k1")


def test_retries_then_success(tmp_path: Path) -> None:
    sleeps: list[float] = []
    g = Getter({"u": [_http(503), OSError("reset"), {"ok": True}]})

    def get(url: str) -> bytes:
        a = g.answers[url]
        if isinstance(a[0], BaseException):
            raise a.pop(0)
        return json.dumps(a[0]).encode()

    c = it.PoliteCache(
        tmp_path, get=get, pause=0.0, sleep=sleeps.append, retries=2, backoff=1.0
    )
    assert json.loads(c.fetch("k", "u")) == {"ok": True}
    assert sleeps == [1.0, 2.0]


def test_permanent_and_exhausted_errors(tmp_path: Path) -> None:
    c = it.PoliteCache(tmp_path, get=Getter({"u": _http(404)}), pause=0.0, retries=3)
    with pytest.raises(urllib.error.HTTPError):
        c.fetch("k", "u")
    c = it.PoliteCache(
        tmp_path,
        get=Getter({"u": _http(429)}),
        pause=0.0,
        retries=1,
        sleep=lambda _s: None,
    )
    with pytest.raises(urllib.error.HTTPError):
        c.fetch("k", "u")


def test_cache_key() -> None:
    assert it.cache_key("/barras/?id=1") == "infotecnica/barrasid1.json"
    assert it.cache_key("/Paños/") == "infotecnica/panos.json"


def test_client_lists_and_pages(tmp_path: Path) -> None:
    base = "https://x/v1"
    g = Getter(
        {
            f"{base}/plain/": [{"id": 1}],
            f"{base}/paged/": {"count": 3, "next": "n", "results": [{"id": 0}]},
            f"{base}/paged/?page=1&page_size=2": {
                "next": "n",
                "results": [{"id": 1}, {"id": 2}],
            },
            f"{base}/paged/?page=2&page_size=2": {"next": None, "results": [{"id": 3}]},
            f"{base}/one/?a=1": {"count": 1, "next": None, "results": [{"id": 9}]},
            f"{base}/odd/": {"detail": "x"},
            f"{base}/e/1/fichas-tecnicas/general/": {"r": {"nombre_concepto": "x"}},
            f"{base}/e/2/fichas-tecnicas/general/": _http(404),
            f"{base}/e/3/fichas-tecnicas/general/": _http(500),
        }
    )
    cl = it.InfotecnicaClient(it.PoliteCache(tmp_path, get=g, pause=0.0), base + "/")
    assert cl.list_all("/plain/") == [{"id": 1}]
    assert [r["id"] for r in cl.list_all("/paged/", page_size=2)] == [1, 2, 3]
    assert cl.list_all("/one/?a=1") == [{"id": 9}]
    assert cl.list_all("/odd/") == []
    assert cl.ficha("e", 1) == {"r": {"nombre_concepto": "x"}}
    assert cl.ficha("e", 2) == {}
    with pytest.raises(urllib.error.HTTPError):
        cl.ficha("e", 3)
    assert cl.forget("/plain/")
    assert cl.quote("A B") == "A%20B"


def test_urllib_get(monkeypatch: pytest.MonkeyPatch) -> None:
    seen: dict[str, Any] = {}

    class Resp:
        def __enter__(self) -> Any:
            return self

        def __exit__(self, *a: object) -> None:
            return None

        def read(self) -> bytes:
            return b"[]"

    def fake_urlopen(req: Any, timeout: float, context: Any = None) -> Resp:
        seen["ua"] = req.get_header("User-agent")
        seen["accept"] = req.get_header("Accept")
        seen["timeout"] = timeout
        seen["verified"] = context is not None
        return Resp()

    monkeypatch.setattr(it.urllib.request, "urlopen", fake_urlopen)
    assert it.urllib_get("https://x/", timeout=5) == b"[]"
    assert seen == {
        "ua": it.USER_AGENT,
        "accept": "application/json",
        "timeout": 5,
        "verified": True,
    }
    assert it.urllib_get("https://x/", accept="*/*") == b"[]"
    assert seen["accept"] == "*/*"
    assert "gtopt" in it.USER_AGENT and "@" not in it.USER_AGENT
    with pytest.raises(ValueError, match="non-http"):
        it.urllib_get("file:///etc/passwd")


def test_urllib_get_tls_failure(monkeypatch: pytest.MonkeyPatch) -> None:
    def fail(req: Any, timeout: float, context: Any = None) -> Any:
        raise OSError("boom")

    monkeypatch.setattr(it.urllib.request, "urlopen", fail)
    with pytest.raises(OSError, match="boom"):
        it.urllib_get("https://x/")
