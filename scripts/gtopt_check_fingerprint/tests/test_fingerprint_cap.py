# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compressed LP files read by the fingerprint checker are size-capped."""

from __future__ import annotations

import gzip
import lzma
from pathlib import Path

import pytest

from gtopt_check_fingerprint._fingerprint import _read_lp_file
from gtopt_shared.input_limits import ENV_MAX_INPUT_FILE_SIZE, DecompressedSizeError

zstandard = pytest.importorskip("zstandard")

LIMIT = 64 * 1024
BOMB = b"\\ comment\n" * 200_000
PACK = {
    ".gz": gzip.compress,
    ".xz": lzma.compress,
    ".zst": lambda d: zstandard.ZstdCompressor().compress(d),
}


@pytest.mark.parametrize("suffix", sorted(PACK))
def test_read_lp_file_bomb_raises(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, suffix: str
) -> None:
    monkeypatch.setenv(ENV_MAX_INPUT_FILE_SIZE, str(LIMIT))
    path = tmp_path / f"model.lp{suffix}"
    path.write_bytes(PACK[suffix](BOMB))
    with pytest.raises(DecompressedSizeError, match="model.lp"):
        _read_lp_file(path)
