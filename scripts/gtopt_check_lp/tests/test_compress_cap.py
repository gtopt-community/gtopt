# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compressed LP readers are capped at the decompressed-size limit."""

from __future__ import annotations

import contextlib
import gzip
from pathlib import Path

import pytest

from gtopt_check_lp._compress import as_plain_lp, read_lp_text
from gtopt_shared.input_limits import ENV_MAX_INPUT_FILE_SIZE, DecompressedSizeError

zstandard = pytest.importorskip("zstandard")

LIMIT = 64 * 1024
LP = b"Minimize\n obj: x\nSubject To\n c1: x >= 1\nEnd\n"
BOMB = b"\\ comment\n" * 200_000


def _pack(path: Path, data: bytes) -> Path:
    if path.suffix == ".zst":
        path.write_bytes(zstandard.ZstdCompressor().compress(data))
    else:
        path.write_bytes(gzip.compress(data))
    return path


@pytest.fixture(name="small_limit", autouse=True)
def fixture_small_limit(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, str(LIMIT))


@pytest.mark.parametrize("suffix", [".zst", ".gz", ".gzip"])
def test_read_lp_text_bomb_raises(tmp_path: Path, suffix: str) -> None:
    path = _pack(tmp_path / f"error_0.lp{suffix}", BOMB)
    with pytest.raises(DecompressedSizeError, match="error_0.lp"):
        read_lp_text(path)
    with contextlib.ExitStack() as stack, pytest.raises(DecompressedSizeError):
        stack.enter_context(as_plain_lp(path))


@pytest.mark.parametrize("suffix", [".zst", ".gz"])
def test_read_lp_text_under_limit(tmp_path: Path, suffix: str) -> None:
    path = _pack(tmp_path / f"m.lp{suffix}", LP)
    assert read_lp_text(path) == LP.decode()
