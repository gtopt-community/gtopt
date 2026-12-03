# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for :mod:`gtopt_shared.download`."""

from __future__ import annotations

import urllib.request
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared import download


class _Resp:
    def __init__(self, body: bytes) -> None:
        self.body = body

    def __enter__(self) -> _Resp:
        return self

    def __exit__(self, *_exc: object) -> None:
        return None

    def read(self) -> bytes:
        return self.body


def test_user_cache_dir_env_override(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setenv("GTOPT_X_DIR", f"  {tmp_path}  ")
    assert download.user_cache_dir("x", "GTOPT_X_DIR") == tmp_path
    monkeypatch.setenv("GTOPT_X_DIR", "~/somewhere")
    assert download.user_cache_dir("x", "GTOPT_X_DIR") == (Path.home() / "somewhere")


def test_user_cache_dir_blank_env_falls_back_to_xdg(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    monkeypatch.setenv("GTOPT_X_DIR", "   ")
    monkeypatch.setenv("XDG_CACHE_HOME", str(tmp_path))
    assert download.user_cache_dir("x", "GTOPT_X_DIR") == tmp_path / "gtopt" / "x"
    # No env var name at all: XDG still applies.
    assert download.user_cache_dir("y") == tmp_path / "gtopt" / "y"


def test_user_cache_dir_home_default(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv("XDG_CACHE_HOME", raising=False)
    monkeypatch.delenv("GTOPT_X_DIR", raising=False)
    assert download.user_cache_dir("x", "GTOPT_X_DIR") == (
        Path.home() / ".cache" / "gtopt" / "x"
    )


@pytest.mark.parametrize(
    ("value", "expected"),
    [
        (None, False),
        ("", False),
        ("0", False),
        (" 0 ", False),
        ("1", True),
        ("yes", True),
    ],
)
def test_offline(
    monkeypatch: pytest.MonkeyPatch, value: str | None, expected: bool
) -> None:
    if value is None:
        monkeypatch.delenv("GTOPT_OFFLINE", raising=False)
    else:
        monkeypatch.setenv("GTOPT_OFFLINE", value)
    assert download.offline() is expected


def test_fetch_bytes_and_download_to(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    seen: dict[str, Any] = {}

    def fake_urlopen(url: str, timeout: float) -> _Resp:
        seen["url"], seen["timeout"] = url, timeout
        return _Resp(b"payload")

    monkeypatch.setattr(urllib.request, "urlopen", fake_urlopen)
    assert download.fetch_bytes("https://example.org/a", timeout=5.0) == b"payload"
    assert seen == {"url": "https://example.org/a", "timeout": 5.0}

    dest = tmp_path / "sub" / "a.csv"
    assert download.download_to("https://example.org/a", dest) == dest
    assert dest.read_bytes() == b"payload"
    assert seen["timeout"] == download.DEFAULT_TIMEOUT_S
    assert not dest.with_name("a.csv.part").exists()


def test_fetch_bytes_refuses_non_http(monkeypatch: pytest.MonkeyPatch) -> None:
    def never(*_a: object, **_k: object) -> _Resp:
        raise AssertionError("urlopen must not be called")

    monkeypatch.setattr(urllib.request, "urlopen", never)
    with pytest.raises(ValueError, match="refusing non-http"):
        download.fetch_bytes("file:///etc/passwd")


def test_download_to_keeps_old_file_on_failure(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    def boom(url: str, timeout: float) -> _Resp:
        raise OSError("network down")

    monkeypatch.setattr(urllib.request, "urlopen", boom)
    dest = tmp_path / "a.csv"
    dest.write_bytes(b"old")
    with pytest.raises(OSError, match="network down"):
        download.download_to("https://example.org/a", dest)
    assert dest.read_bytes() == b"old"
