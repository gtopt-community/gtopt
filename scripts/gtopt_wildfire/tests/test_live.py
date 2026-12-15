# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Issue-keyed live cache."""

from pathlib import Path

import pytest

from gtopt_wildfire._live import LiveCache, OfflineMiss, Provenance
from gtopt_wildfire.tests._fixtures import FakeNet


def test_fetch_once_per_issue_then_offline(tmp_path: Path) -> None:
    net = FakeNet({"x.test": lambda u: u.encode()})
    c = LiveCache(tmp_path, "src", get=net, pause=0.0)
    a = c.fetch("prod", "2026-12-04T08", "https://x.test/a", ".txt")
    b = c.fetch("prod", "2026-12-04T08", "https://x.test/a", ".txt")
    assert a.body == b.body == b"https://x.test/a"
    assert len(net.urls) == 1
    assert a.fetched_at == b.fetched_at and a.issue == "2026-12-04T08"
    c.fetch("prod", "2026-12-04T20", "https://x.test/b", ".txt")
    assert (tmp_path / "src" / "cache" / "prod__2026-12-04T20.txt").exists()

    off = LiveCache(tmp_path, "src", offline=True, get=net)
    got = off.fetch("prod", "ignored", "https://x.test/c", ".txt")
    assert got.issue == "2026-12-04T20" and got.body == b"https://x.test/b"
    assert got.url == "https://x.test/b"
    assert len(net.urls) == 2


def test_meta_rewritten_when_missing(tmp_path: Path) -> None:
    net = FakeNet({"x.test": lambda u: b"1"})
    c = LiveCache(tmp_path, "src", get=net, pause=0.0)
    c.fetch("p", "i1", "https://x.test/", ".bin")
    meta = tmp_path / "src" / "cache" / "p__i1.bin.meta.json"
    meta.unlink()
    assert c.fetch("p", "i1", "https://x.test/", ".bin").fetched_at
    assert meta.exists()
    meta.unlink()
    got = LiveCache(tmp_path, "src", offline=True).latest("p", ".bin")
    assert got.fetched_at == "" and got.url == ""


def test_offline_json_skips_meta(tmp_path: Path) -> None:
    net = FakeNet({"x.test": lambda u: b"{}"})
    LiveCache(tmp_path, "src", get=net, pause=0.0).fetch(
        "p", "i1", "https://x.test/", ".json"
    )
    got = LiveCache(tmp_path, "src", offline=True).latest("p", ".json")
    assert got.body == b"{}" and got.issue == "i1"


def test_offline_miss(tmp_path: Path) -> None:
    with pytest.raises(OfflineMiss, match="nothing cached"):
        LiveCache(tmp_path, "src", offline=True).fetch("p", "i", "https://x/", ".x")


def test_provenance_json() -> None:
    p = Provenance("s", "p", "i", "t", "u", "a")
    assert p.to_json()["attribution"] == "a"
