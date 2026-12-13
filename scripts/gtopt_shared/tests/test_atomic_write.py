"""Tests of gtopt_shared.atomic_write (the Python atomic file writer)."""

from __future__ import annotations

import os
import stat
import threading
from pathlib import Path

import pytest

from gtopt_shared import atomic_write as aw


def _tmp_leftovers(d: Path) -> list[Path]:
    return [p for p in d.rglob("*") if p.name.endswith(".tmp")]


def test_text_and_bytes_roundtrip(tmp_path: Path) -> None:
    f = tmp_path / "a" / "b.json"
    assert aw.write_text_atomic(f, "first, longer") == f
    aw.write_text_atomic(f, "second")
    assert f.read_text(encoding="utf-8") == "second"
    g = tmp_path / "c.bin"
    aw.write_bytes_atomic(g, b"\x00\x01")
    assert g.read_bytes() == b"\x00\x01"
    assert not _tmp_leftovers(tmp_path)


def test_default_mode_follows_umask_and_explicit_mode(tmp_path: Path) -> None:
    old = os.umask(0o027)
    try:
        f = aw.write_text_atomic(tmp_path / "u.txt", "x")
        assert stat.S_IMODE(f.stat().st_mode) == 0o640
    finally:
        os.umask(old)
    g = aw.write_bytes_atomic(tmp_path / "p.bin", b"x", mode=0o600)
    assert stat.S_IMODE(g.stat().st_mode) == 0o600


def test_exception_keeps_target_and_removes_temp(tmp_path: Path) -> None:
    f = tmp_path / "keep.txt"
    f.write_text("old", encoding="utf-8")
    with pytest.raises(RuntimeError):
        with aw.atomic_writer(f) as out:
            out.write("partial")
            raise RuntimeError("boom")
    assert f.read_text(encoding="utf-8") == "old"
    with pytest.raises(ValueError):
        with aw.atomic_path(f) as tmp:
            tmp.write_text("partial", encoding="utf-8")
            raise ValueError("boom")
    assert f.read_text(encoding="utf-8") == "old"
    assert not _tmp_leftovers(tmp_path)


def test_atomic_path_for_name_writers(tmp_path: Path) -> None:
    f = tmp_path / "t.parquet"
    with aw.atomic_path(f) as tmp:
        assert tmp.parent == tmp_path
        assert tmp.name.startswith(".t.parquet.")
        assert tmp.name.endswith(".tmp")
        assert not f.exists()
        tmp.write_bytes(b"payload")
    assert f.read_bytes() == b"payload"
    assert not _tmp_leftovers(tmp_path)


def test_rename_onto_directory_fails_cleanly(tmp_path: Path) -> None:
    d = tmp_path / "dir"
    (d / "child").mkdir(parents=True)
    with pytest.raises(OSError):
        aw.write_text_atomic(d, "x")
    assert not _tmp_leftovers(tmp_path)


def test_concurrent_writers_never_publish_partial(tmp_path: Path) -> None:
    f = tmp_path / "status.json"
    aw.write_text_atomic(f, "w0|" + "a" * 100)
    bad: list[str] = []

    def writer(w: int) -> None:
        for s in range(20):
            aw.write_text_atomic(f, f"w{w}|" + chr(97 + w) * (100 + s * 37))
            doc = f.read_text(encoding="utf-8")
            head, _, body = doc.partition("|")
            if not head.startswith("w") or len(set(body)) != 1:
                bad.append(doc[:20])

    threads = [threading.Thread(target=writer, args=(w,)) for w in range(8)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not bad
    assert not _tmp_leftovers(tmp_path)


def test_current_umask_fallback(monkeypatch: pytest.MonkeyPatch) -> None:
    def broken_open(*_a: object, **_k: object) -> None:
        raise OSError("no /proc")

    monkeypatch.setattr("builtins.open", broken_open)
    assert aw._current_umask() == 0o022  # pylint: disable=protected-access


def test_current_umask_without_umask_line(
    monkeypatch: pytest.MonkeyPatch, tmp_path: Path
) -> None:
    fake = tmp_path / "status"
    fake.write_text("Name:\tpython\n", encoding="ascii")
    real_open = open

    def fake_open(path: object, *a: object, **k: object) -> object:
        if path == "/proc/self/status":
            return real_open(fake, *a, **k)  # type: ignore[call-overload]
        return real_open(path, *a, **k)  # type: ignore[call-overload]

    monkeypatch.setattr("builtins.open", fake_open)
    assert aw._current_umask() == 0o022  # pylint: disable=protected-access
