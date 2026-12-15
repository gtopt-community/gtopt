# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""run_gtopt runs cases stored as <name>.json.zst / .json.gz."""

from __future__ import annotations

import gzip
import json
from pathlib import Path
from unittest.mock import patch

from gtopt_shared.committed_csv import zstd_compress
from run_gtopt._detect import CaseType, detect_case_type
from run_gtopt._paths import find_planning_json, resolve_output_dir
from run_gtopt._runner import _find_case_json, _resolve_log_dir
from run_gtopt._sanitize import (
    certified_overrides,
    is_certified_case,
    sanitize_json,
    sanitized_path_for,
)
from run_gtopt.main import main

_DOC = {
    "options": {"output_directory": "res", "log_directory": "lg"},
    "simulation": {},
    "system": {"name": "z"},
}


def _case(tmp_path: Path, codec: str = "zst") -> Path:
    d = tmp_path / "zc"
    d.mkdir()
    raw = json.dumps(_DOC).encode()
    if codec == "zst":
        (d / "zc.json.zst").write_bytes(zstd_compress(raw))
    else:
        (d / "zc.json.gz").write_bytes(gzip.compress(raw))
    return d


def test_detect_and_find(tmp_path):
    d = _case(tmp_path)
    assert detect_case_type(d) == CaseType.GTOPT
    assert find_planning_json(d) == d / "zc.json.zst"
    assert find_planning_json(d / "zc.json.zst") == d / "zc.json.zst"
    assert _find_case_json(d) == d / "zc.json.zst"
    assert _find_case_json(d / "zc.json.zst") == d / "zc.json.zst"
    assert resolve_output_dir(d, []) == d / "res"
    assert _resolve_log_dir(d) == d / "lg"


def test_find_skips_sanitized_and_takes_any(tmp_path):
    d = tmp_path / "other"
    d.mkdir()
    (d / "x_sanitized.json.zst").write_bytes(zstd_compress(b"{}"))
    (d / "y.json.gz").write_bytes(gzip.compress(b"{}"))
    assert find_planning_json(d) == d / "y.json.gz"
    assert _find_case_json(d) == d / "x_sanitized.json.zst"


def test_sanitized_copy_is_plain(tmp_path):
    d = _case(tmp_path, "gz")
    src = d / "zc.json.gz"
    assert sanitized_path_for(src) == d / "zc_sanitized.json"
    assert sanitized_path_for(d / "zc.json") == d / "zc_sanitized.json"
    out = sanitize_json(src, threads=3)
    assert out == d / "zc_sanitized.json"
    assert json.loads(out.read_text(encoding="utf-8"))["system"]["name"] == "z"
    assert not is_certified_case(src)
    assert certified_overrides(src) is not None


def test_dry_run_compressed_case_dir(tmp_path, capsys):
    d = _case(tmp_path)
    with patch("run_gtopt.main.find_gtopt_binary", return_value="/usr/bin/gtopt"):
        main([str(d), "--dry-run", "--no-check"])
    out = capsys.readouterr().out
    assert "[dry-run] /usr/bin/gtopt" in out
