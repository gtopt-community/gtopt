# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt readers of an existing case JSON accept .json.zst."""

from __future__ import annotations

import json

from plp2gtopt._plexos_overlay import _resolve_overlay_path
from plp2gtopt.seepage_audit import main as seepage_main
from gtopt_shared.committed_csv import zstd_compress


def test_overlay_dir_with_compressed_case(tmp_path):
    d = tmp_path / "PLEXOS1"
    d.mkdir()
    z = d / "PLEXOS1.json.zst"
    z.write_bytes(zstd_compress(b"{}"))
    assert _resolve_overlay_path(d) == z
    z.rename(d / "other.json.zst")
    assert _resolve_overlay_path(d) == d / "other.json.zst"


def test_seepage_audit_accepts_compressed_planning(tmp_path, capsys):
    z = tmp_path / "case.json.zst"
    z.write_bytes(zstd_compress(json.dumps({"system": {}}).encode()))
    assert seepage_main([str(z)]) == 0
    capsys.readouterr()
