# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fingerprint v2: value Merkle tree check and element-level diff."""

from __future__ import annotations

import copy
import hashlib
import json
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_fingerprint._cli import main
from gtopt_check_fingerprint._fingerprint import FingerprintError, load_fingerprint_json
from gtopt_check_fingerprint._values import diff_values, load_values
from gtopt_shared.gtopt_binary import find_gtopt_binary


def _h(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


def _seal(values: dict[str, Any]) -> dict[str, Any]:
    """Recompute class digests and roots the way gtopt does."""
    for variant in ("exact", "rounded"):
        for c in values["classes"]:
            c[variant] = _h(
                "".join(
                    f"{e['uid']}:{e[variant]}\n"
                    for e in sorted(c["elements"], key=lambda e: e["uid"])
                )
            )
        values[variant] = _h(
            "".join(
                f"{c['class']}:{c[variant]}\n"
                for c in sorted(values["classes"], key=lambda c: c["class"])
            )
        )
    return values


def _values() -> dict[str, Any]:
    def elem(uid: int, tag: str) -> dict[str, Any]:
        return {
            "uid": uid,
            "cols": 1,
            "rows": 1,
            "exact": _h("e" + tag),
            "rounded": _h("r" + tag),
        }

    return _seal(
        {
            "classes": [
                {"class": "Bus", "elements": [elem(1, "b1"), elem(2, "b2")]},
                {"class": "Generator", "elements": [elem(1, "g1"), elem(-1, "x")]},
            ]
        }
    )


def _write(path: Path, values: dict[str, Any]) -> Path:
    path.write_text(json.dumps({"version": 2, "values": values}), encoding="utf-8")
    return path


def test_load_values_accepts_consistent_tree(tmp_path: Path) -> None:
    values = load_values(_write(tmp_path / "a.json", _values()))
    assert len(values["classes"]) == 2


def test_load_values_rejects_level_one(tmp_path: Path) -> None:
    p = tmp_path / "v1.json"
    p.write_text(json.dumps({"version": 1}), encoding="utf-8")
    with pytest.raises(FingerprintError, match="level < 2"):
        load_values(p)


def test_load_values_rejects_edited_element_and_root(tmp_path: Path) -> None:
    edited = _values()
    edited["classes"][0]["elements"][0]["exact"] = _h("forged")
    with pytest.raises(FingerprintError, match="Bus exact digest"):
        load_values(_write(tmp_path / "e.json", edited))
    forged_root = _values()
    forged_root["rounded"] = _h("forged")
    with pytest.raises(FingerprintError, match="rounded root"):
        load_values(_write(tmp_path / "r.json", forged_root))


def test_diff_values_names_the_element(tmp_path: Path) -> None:
    a = _values()
    b = copy.deepcopy(a)
    b["classes"][1]["elements"][0]["exact"] = _h("g1 cost changed")
    b["classes"][1]["elements"][0]["rows"] = 2
    b["classes"][0]["elements"].pop()  # Bus 2 removed
    b["classes"].append(
        {
            "class": "UserConstraint",
            "elements": [{"uid": 7, "exact": _h("u"), "rounded": _h("u")}],
        }
    )
    pa = _write(tmp_path / "a.json", a)
    pb = _write(tmp_path / "b.json", _seal(b))
    got = {(d.status, d.class_name, d.uid) for d in diff_values(pa, pb)}
    assert got == {
        ("removed", "Bus", 2),
        ("changed", "Generator", 1),
        ("added", "UserConstraint", None),
    }
    changed = [d for d in diff_values(pa, pb) if d.status == "changed"]
    assert changed[0].detail == "cols/rows 1/1 -> 1/2"
    # Rounded digests of g1 did not change.
    assert ("changed", "Generator", 1) not in {
        (d.status, d.class_name, d.uid) for d in diff_values(pa, pb, "rounded")
    }
    assert not diff_values(pa, pa)
    with pytest.raises(FingerprintError, match="unknown digest variant"):
        diff_values(pa, pb, "fuzzy")


def test_cli_values_commands(tmp_path: Path, capsys) -> None:
    pa = _write(tmp_path / "a.json", _values())
    b = _values()
    b["classes"][0]["elements"][1]["exact"] = _h("b2 moved")
    pb = _write(tmp_path / "b.json", _seal(b))
    assert main(["values-check", str(pa)]) == 0
    assert "PASS" in capsys.readouterr().out
    assert main(["values-diff", str(pa), str(pa)]) == 0
    assert "SAME" in capsys.readouterr().out
    assert main(["values-diff", str(pa), str(pb)]) == 1
    assert "Bus uid=2" in capsys.readouterr().out
    assert main(["values-diff", "--rounded", str(pa), str(pb)]) == 0
    bad = tmp_path / "v1.json"
    bad.write_text("{}", encoding="utf-8")
    assert main(["values-check", str(bad)]) == 2


_CASE = """{
  "options": {"output_compression": "uncompressed"},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "values_case",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": GCOST, "capacity": 200.0},
      {"uid": 2, "name": "g2", "bus": 1, "gcost": 30.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
}"""


def _run(binary: str, tmp: Path, name: str, gcost: str) -> Path:
    case = tmp / f"{name}.json"
    case.write_text(_CASE.replace("GCOST", gcost), encoding="utf-8")
    out = tmp / f"out_{name}"
    proc = subprocess.run(
        [
            "bash",
            "-c",
            'ulimit -c unlimited; exec "$@"',
            "gtopt",
            binary,
            str(case),
            "--set",
            f"output_directory={out}",
            "--set",
            "integrity_options.fingerprint_level=3",
        ],
        cwd=tmp,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, (proc.stdout + proc.stderr)[-3000:]
    files = sorted(out.glob("lp_fingerprint_*.json"))
    assert files
    return files[0]


@pytest.mark.skipif(find_gtopt_binary() is None, reason="gtopt binary not available")
def test_gtopt_level3_fingerprint_names_changed_generator(tmp_path: Path) -> None:
    binary = find_gtopt_binary()
    assert binary is not None
    base = _run(binary, tmp_path, "base", "10.0")
    same = _run(binary, tmp_path, "same", "10.0")
    edited = _run(binary, tmp_path, "edited", "10.5")

    data = json.loads(base.read_text(encoding="utf-8"))
    assert data["version"] == 2
    assert data["level"] == 3
    assert len(data["flat"]["sha256"]) == 64
    assert any(i["row_class"] == "Bus" for i in data["incidence"])
    load_values(base)
    load_fingerprint_json(base)  # v1 sections still valid

    assert not diff_values(base, same)
    assert data["flat"] == json.loads(same.read_text(encoding="utf-8"))["flat"]

    got = {(d.status, d.class_name, d.uid) for d in diff_values(base, edited)}
    assert got == {("changed", "Generator", 1)}
    assert (
        data["flat"]["sha256"]
        != json.loads(edited.read_text(encoding="utf-8"))["flat"]["sha256"]
    )
