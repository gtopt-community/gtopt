# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_mcp reads cases stored as <name>.json.zst / .json.gz."""

from __future__ import annotations

import gzip
import json
import shutil
from pathlib import Path

import pytest

from gtopt_mcp._policy import PolicyError
from gtopt_mcp._tools import _sniff_planning
from gtopt_shared.committed_csv import zstd_compress

from .conftest import CASES


def _zst_case(ws: Path, name: str = "ieee_4b_ori") -> Path:
    dest = ws / "zcase"
    shutil.copytree(CASES / name, dest)
    plain = dest / f"{name}.json"
    (dest / f"{name}.json.zst").write_bytes(zstd_compress(plain.read_bytes()))
    plain.unlink()
    zdir = ws / "zcase_named"
    dest.rename(zdir)
    (zdir / f"{name}.json.zst").rename(zdir / "zcase_named.json.zst")
    return zdir


def test_load_case_from_dir_and_file(make_tools, ws: Path) -> None:
    zdir = _zst_case(ws)
    tools = make_tools()
    case = tools._load_case(str(zdir))  # pylint: disable=protected-access
    assert case.json.name == "zcase_named.json.zst"
    assert case.planning["system"]["generator_array"]
    direct = tools._load_case(str(zdir / "zcase_named.json.zst"))  # pylint: disable=protected-access
    assert direct.planning == case.planning
    with pytest.raises(PolicyError, match=r"\.json\.zst"):
        tools._load_case(str(zdir / "README.md"))  # pylint: disable=protected-access


def test_list_cases_finds_compressed_case(make_tools, ws: Path) -> None:
    _zst_case(ws)
    res = make_tools().list_cases(root=str(ws))
    assert any(c["json"].endswith("zcase_named.json.zst") for c in res["cases"])


def test_read_json_caps_the_decompressed_size(make_tools, ws: Path) -> None:
    big = json.dumps({"system": {"name": "x" * (3 << 20)}}).encode()
    (ws / "bomb.json.zst").write_bytes(zstd_compress(big))
    tools = make_tools(max_json_bytes=1 << 20)
    with pytest.raises(PolicyError, match="exceeds"):
        tools.policy.read_json(ws / "bomb.json.zst")


def test_sniff_planning_compressed(tmp_path: Path) -> None:
    doc = b'{"system": {}, "simulation": {}}'
    (tmp_path / "a.json.gz").write_bytes(gzip.compress(doc))
    (tmp_path / "b.json.zst").write_bytes(b"not zstd")
    assert _sniff_planning(tmp_path / "a.json.gz", 1 << 20)
    assert not _sniff_planning(tmp_path / "b.json.zst", 1 << 20)


def test_derive_from_compressed_writes_plain(make_tools, ws: Path) -> None:
    zdir = _zst_case(ws)
    tools = make_tools(allow_run=True)
    res = tools.derive_case(str(zdir), "derived", validate=False)
    dest = Path(res["path"])
    assert (dest / "zcase_named.json").is_file()
    assert not (dest / "zcase_named.json.zst").exists()
    planning = json.loads((dest / "zcase_named.json").read_text(encoding="utf-8"))
    assert planning["system"]["generator_array"]
