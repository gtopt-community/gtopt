"""RES ``.accdb`` extraction cache: no temp-dir leak.
Synthetic RES bundles only (a few bytes each), no CEN data.
"""

from __future__ import annotations

import io
import lzma
import os
import tempfile
import zipfile
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared import safe_archive
from plexos2gtopt import compare_with_plexos as cwp
from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt import plexos_block_layout as pbl

_DB = "Model M Solution/Model M Solution.accdb"


def _res_zip(path: Path, members: dict[str, bytes] | None = None) -> Path:
    with zipfile.ZipFile(path, "w") as zf:
        for name, data in (members or {_DB: b"accdb"}).items():
            zf.writestr(name, data)
    return path


def _res_xz(path: Path, plain: Path) -> Path:
    with lzma.open(path, "wb") as fh:
        fh.write(plain.read_bytes())
    return path


def _tree(root: Path) -> list[str]:
    if not root.exists():
        return []
    return sorted(p.relative_to(root).as_posix() for p in root.rglob("*"))


@pytest.fixture(name="tmp_guard")
def _tmp_guard(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    """HOME -> ``tmp_path/home``; ``tempfile.tempdir`` -> a dir that must stay empty."""
    guard = tmp_path / "system_tmp"
    guard.mkdir()
    monkeypatch.setenv("HOME", str(tmp_path / "home"))
    monkeypatch.setattr(tempfile, "tempdir", str(guard))
    monkeypatch.setenv("TMPDIR", str(guard))
    assert tempfile.gettempdir() == str(guard)
    return guard


def test_two_calls_share_one_entry_without_reextracting(
    tmp_path: Path, tmp_guard: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    src = _res_xz(tmp_path / "RES1.zip.xz", _res_zip(tmp_path / "plain.zip"))
    root = tmp_path / "cache"
    first = pbl.extract_accdb_from_res_zip(src, root)
    assert first is not None and first.read_bytes() == b"accdb"
    entries = list(root.iterdir())
    assert len(entries) == 1 and entries[0].name == pbl.res_accdb_cache_key(src)
    # Only the db stays: no decompressed bundle, no staging dir.
    assert _tree(root) == sorted(
        [
            entries[0].name,
            f"{entries[0].name}/Model M Solution",
            f"{entries[0].name}/{_DB}",
        ]
    )

    def _boom(*_a: Any, **_kw: Any) -> None:
        raise AssertionError("re-extracted a cached bundle")

    monkeypatch.setattr(pbl.safe_archive, "copy_file_limited", _boom)
    monkeypatch.setattr(pbl.safe_archive, "extract_zip_member", _boom)
    second = pbl.extract_accdb_from_res_zip(src, root)
    assert second == first
    assert len(list(root.iterdir())) == 1
    assert not list(tmp_guard.iterdir())


def test_changed_mtime_gives_new_entry(tmp_path: Path, tmp_guard: Path) -> None:
    src = _res_zip(tmp_path / "RES.zip")
    root = tmp_path / "cache"
    first = pbl.extract_accdb_from_res_zip(src, root)
    st = src.stat()
    os.utime(src, ns=(st.st_atime_ns, st.st_mtime_ns + 1_000_000_000))
    second = pbl.extract_accdb_from_res_zip(src, root)
    assert first is not None and second is not None
    assert first.parent.parent != second.parent.parent
    assert len(list(root.iterdir())) == 2
    assert not list(tmp_guard.iterdir())


def test_default_root_is_home_tmp_never_system_tmp(
    tmp_path: Path, tmp_guard: Path
) -> None:
    home_root = tmp_path / "home" / "tmp" / "gtopt" / "plexos_layout"
    assert pbl.default_res_accdb_cache_root() == home_root
    got = pbl.extract_accdb_from_res_zip(_res_zip(tmp_path / "RES.zip"))
    assert got is not None and got.is_relative_to(home_root)
    # Every created component is private (0o700).
    for comp in (home_root.parent.parent, home_root.parent, home_root):
        assert comp.stat().st_mode & 0o777 == 0o700
    assert not list(tmp_guard.iterdir())


def test_corrupt_xz_leaves_nothing(tmp_path: Path, tmp_guard: Path) -> None:
    bad = tmp_path / "RES.zip.xz"
    bad.write_bytes(b"not an xz stream")
    root = tmp_path / "cache"
    assert pbl.extract_accdb_from_res_zip(bad, root) is None
    assert _tree(root) == []
    assert not list(tmp_guard.iterdir())


@pytest.mark.parametrize(
    ("members", "plain"),
    [
        ({"readme.txt": b"x"}, False),  # no solution db inside
        (None, True),  # not a zip at all
    ],
)
def test_failures_leave_nothing(
    tmp_path: Path,
    tmp_guard: Path,
    members: dict[str, bytes] | None,
    plain: bool,
) -> None:
    src = tmp_path / "RES.zip"
    if plain:
        src.write_bytes(b"nope")
    else:
        _res_zip(src, members)
    root = tmp_path / "cache"
    assert pbl.extract_accdb_from_res_zip(src, root) is None
    assert _tree(root) == []
    assert not list(tmp_guard.iterdir())


def test_size_limit_leaves_nothing(
    tmp_path: Path, tmp_guard: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    src = _res_xz(tmp_path / "RES.zip.xz", _res_zip(tmp_path / "plain.zip"))
    monkeypatch.setenv(safe_archive.ENV_MAX_BYTES, "8")
    root = tmp_path / "cache"
    with pytest.raises(safe_archive.ArchiveLimitError):
        pbl.materialize_res_accdb(src, root)
    assert _tree(root) == []
    assert not list(tmp_guard.iterdir())


def test_exception_mid_extraction_leaves_nothing(
    tmp_path: Path, tmp_guard: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """An interrupt after the .xz layer was decompressed: staging removed."""
    src = _res_xz(tmp_path / "RES.zip.xz", _res_zip(tmp_path / "plain.zip"))
    root = tmp_path / "cache"

    def _interrupted(zf: zipfile.ZipFile, name: str, dest: Path) -> None:
        (dest / "partial.accdb").write_bytes(b"half")
        raise KeyboardInterrupt

    monkeypatch.setattr(pbl.safe_archive, "extract_zip_member", _interrupted)
    with pytest.raises(KeyboardInterrupt):
        pbl.extract_accdb_from_res_zip(src, root)
    assert _tree(root) == []
    assert not list(tmp_guard.iterdir())


def test_normal_run_leaves_no_staging(tmp_path: Path, tmp_guard: Path) -> None:
    src = _res_xz(tmp_path / "RES.zip.xz", _res_zip(tmp_path / "plain.zip"))
    root = tmp_path / "cache"
    assert pbl.extract_accdb_from_res_zip(src, root) is not None
    names = _tree(root)
    assert not [n for n in names if ".staging-" in n or n.endswith(".zip")]
    assert not list(tmp_guard.iterdir())


def test_entry_without_db_is_rebuilt(tmp_path: Path) -> None:
    src = _res_zip(tmp_path / "RES.zip")
    root = tmp_path / "cache"
    stale = root / pbl.res_accdb_cache_key(src)
    stale.mkdir(parents=True)
    (stale / "junk.txt").write_text("x", encoding="utf-8")
    got = pbl.extract_accdb_from_res_zip(src, root)
    assert got is not None and got.read_bytes() == b"accdb"
    assert not (stale / "junk.txt").exists()


def test_concurrent_publisher_wins(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Another run renamed the same key first: its entry is reused."""
    src = _res_zip(tmp_path / "RES.zip")
    root = tmp_path / "cache"
    entry = root / pbl.res_accdb_cache_key(src)
    real_extract = pbl.safe_archive.extract_zip_member

    def _race(zf: zipfile.ZipFile, name: str, dest: Path) -> Path:
        out = real_extract(zf, name, dest)
        (entry / "Model M Solution").mkdir(parents=True)
        (entry / _DB).write_bytes(b"theirs")
        return out

    monkeypatch.setattr(pbl.safe_archive, "extract_zip_member", _race)
    got = pbl.extract_accdb_from_res_zip(src, root)
    assert got == entry / _DB and got.read_bytes() == b"theirs"
    assert [p.name for p in root.iterdir()] == [entry.name]


def test_rename_failure_without_publisher_cleans_up(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    src = _res_zip(tmp_path / "RES.zip")
    root = tmp_path / "cache"

    def _fail(self: Path, target: Path) -> Path:
        raise OSError("rename refused")

    monkeypatch.setattr(Path, "rename", _fail)
    assert pbl.extract_accdb_from_res_zip(src, root) is None
    assert _tree(root) == []


def test_load_block_layout_from_res_zip_uses_cache_root(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: list[Path] = []
    monkeypatch.setattr(
        pbl, "load_block_layout_from_accdb", lambda p: seen.append(p) or ((1,),)
    )
    root = tmp_path / "cache"
    assert pbl.load_block_layout_from_res_zip(_res_zip(tmp_path / "R.zip"), root) == (
        (1,),
    )
    assert seen and seen[0].is_relative_to(root)


def test_converter_cache_root_only_with_explicit_output_dir(tmp_path: Path) -> None:
    assert p2g._res_accdb_cache_root({}) is None
    out = tmp_path / "out"
    assert p2g._res_accdb_cache_root({"output_dir": out}) == (
        out / "plexos_cache" / "res_accdb"
    )


def test_resolve_solution_accdb_default_home_tmp(
    tmp_path: Path, tmp_guard: Path
) -> None:
    datos = tmp_path / "DATOS20261201.zip"
    datos.write_bytes(b"")
    _res_zip(tmp_path / "RES20261201.zip")
    got = p2g._resolve_solution_accdb(datos, {})
    assert got is not None
    assert got.is_relative_to(tmp_path / "home" / "tmp" / "gtopt" / "plexos_layout")
    assert not list(tmp_guard.iterdir())


def test_resolve_solution_accdb_extracts_under_output_dir(
    tmp_path: Path, tmp_guard: Path
) -> None:
    datos = tmp_path / "DATOS20261201.zip"
    datos.write_bytes(b"")
    _res_zip(tmp_path / "RES20261201.zip")
    out = tmp_path / "out"
    got = p2g._resolve_solution_accdb(datos, {"output_dir": out})
    assert got is not None and got.is_relative_to(out / "plexos_cache" / "res_accdb")
    assert not list(tmp_guard.iterdir())


def _log_bundle(path: Path) -> Path:
    inner = io.BytesIO()
    with zipfile.ZipFile(inner, "w") as zf:
        zf.writestr("Model M Log.txt", "log text")
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("Model M Solution/Model M Solution.zip", inner.getvalue())
    return path


def test_compare_log_cached_and_no_leak(
    tmp_path: Path, tmp_guard: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    src = _res_xz(tmp_path / "RES.zip.xz", _log_bundle(tmp_path / "plain.zip"))
    root = tmp_path / "cache"
    log = cwp.find_plexos_log_in_res_bundle(src, root)
    assert log.read_text(encoding="utf-8") == "log text"
    assert _tree(root) == [log.name]

    def _boom(*_a: Any, **_kw: Any) -> None:
        raise AssertionError("re-extracted a cached log")

    monkeypatch.setattr(cwp, "_extract_plexos_log", _boom)
    assert cwp.find_plexos_log_in_res_bundle(src, root) == log
    assert not list(tmp_guard.iterdir())


def test_compare_log_failure_leaves_nothing(tmp_path: Path, tmp_guard: Path) -> None:
    src = _res_zip(tmp_path / "RES.zip", {"readme.txt": b"x"})
    root = tmp_path / "cache"
    with pytest.raises(FileNotFoundError, match="no Log.txt"):
        cwp.find_plexos_log_in_res_bundle(src, root)
    assert _tree(root) == []
    assert not list(tmp_guard.iterdir())


def test_compare_accdb_wrapper_uses_cache(tmp_path: Path, tmp_guard: Path) -> None:
    src = _res_zip(tmp_path / "RES.zip")
    root = tmp_path / "cache"
    got = cwp._extract_accdb_from_res_zip(src, root)
    assert got.is_relative_to(root) and got.read_bytes() == b"accdb"
    with pytest.raises(FileNotFoundError, match="not found"):
        cwp._extract_accdb_from_res_zip(tmp_path / "missing.zip", root)
    assert not list(tmp_guard.iterdir())
