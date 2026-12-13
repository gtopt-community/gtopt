# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_check_output finds and reads <name>.json.zst planning files."""

from __future__ import annotations

import argparse

from gtopt_check_output.main import _resolve_paths, load_run_planning
from gtopt_shared.committed_csv import zstd_compress


def _args(case_dir, **kw):
    base = {"case_dir": case_dir, "results_dir": None, "json_file": None}
    return argparse.Namespace(**(base | kw))


def test_resolve_paths_compressed_case_json(tmp_path):
    d = tmp_path / "c"
    (d / "results").mkdir(parents=True)
    z = d / "c.json.zst"
    z.write_bytes(zstd_compress(b'{"system": {}}'))
    results, json_path = _resolve_paths(_args(d))
    assert results == d / "results" and json_path == z
    z.rename(d / "other.json.zst")
    assert _resolve_paths(_args(d))[1] == d / "other.json.zst"


def test_load_run_planning_resolves_variant(tmp_path):
    (tmp_path / "planning.json.zst").write_bytes(zstd_compress(b'{"system": {"a": 1}}'))
    planning, path, reason = load_run_planning(
        [tmp_path / "nope.json", tmp_path / "planning.json"], tmp_path, None
    )
    assert planning == {"system": {"a": 1}} and reason is None
    assert path == tmp_path / "planning.json.zst"
