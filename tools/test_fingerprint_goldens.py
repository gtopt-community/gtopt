# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""tools/fingerprint_goldens.py: check / update logic with a fake gtopt."""

from __future__ import annotations

import importlib.util
import json
import sys
from pathlib import Path
from types import ModuleType
from typing import Any

import pytest

ROOT = Path(__file__).resolve().parents[1]

# A stand-in for `gtopt --lp-only`: writes one level-1 fingerprint per
# phase into --output-directory.  FAKE_COLS / FAKE_PHASES / FAKE_VALUE
# (environment) let a test change the "formulation".
FAKE_GTOPT = """#!{python}
import json, os, sys
from pathlib import Path
from gtopt_check_fingerprint._fingerprint import (
    compute_from_names, write_fingerprint_json)
args = sys.argv
if os.environ.get("FAKE_FAIL"):
    print("boom", file=sys.stderr)
    sys.exit(3)
out = Path(args[args.index("--output-directory") + 1])
out.mkdir(parents=True, exist_ok=True)
cols = os.environ.get("FAKE_COLS", "generator_generation_1_1_1").split(",")
for phase in range(1, int(os.environ.get("FAKE_PHASES", "2")) + 1):
    fp = compute_from_names(cols, ["bus_balance_1_1_1"])
    path = out / f"lp_fingerprint_scene_1_phase_{{phase}}.json"
    write_fingerprint_json(fp, path, 1, phase)
    doc = json.loads(path.read_text())
    doc["values"] = {{"exact": os.environ.get("FAKE_VALUE", "v1")}}
    path.write_text(json.dumps(doc))
"""


def _load() -> ModuleType:
    spec = importlib.util.spec_from_file_location(
        "fingerprint_goldens", ROOT / "tools" / "fingerprint_goldens.py"
    )
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(name="fg")
def _fg(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Any:
    mod = _load()
    root = tmp_path / "fingerprints"
    root.mkdir()
    (root / "cases.json").write_text(
        json.dumps(
            {
                "cases": {
                    "a": {"json": str(tmp_path / "a" / "a.json")},
                    "b": {"json": str(tmp_path / "b" / "b.json"), "args": ["-x"]},
                },
                "level2": ["a"],
            }
        ),
        encoding="utf-8",
    )
    for name in ("a", "b"):
        (tmp_path / name).mkdir()
        (tmp_path / name / f"{name}.json").write_text("{}", encoding="utf-8")
    monkeypatch.setattr(mod, "GOLDEN_ROOT", root)
    monkeypatch.setattr(
        mod,
        "load_cases",
        lambda root=root: json.loads((root / "cases.json").read_text(encoding="utf-8")),
    )
    fake = tmp_path / "gtopt"
    fake.write_text(FAKE_GTOPT.format(python=sys.executable), encoding="utf-8")
    fake.chmod(0o755)
    monkeypatch.setenv("PYTHONPATH", str(ROOT / "scripts"))
    for var in ("FAKE_COLS", "FAKE_PHASES", "FAKE_VALUE", "FAKE_FAIL"):
        monkeypatch.delenv(var, raising=False)
    mod.__dict__["FAKE"] = str(fake)
    return mod


def test_update_then_check(fg: Any, capsys: Any, monkeypatch: Any) -> None:
    g = ["--gtopt", fg.FAKE]
    assert fg.main(["check", "a", *g]) == 1  # no goldens yet
    assert "no goldens" in capsys.readouterr().out
    assert fg.main(["update", *g]) == 0
    assert (
        fg.GOLDEN_ROOT / "level1" / "a" / "lp_fingerprint_scene_1_phase_2.json"
    ).is_file()
    assert fg.main(["check", *g]) == 0
    assert "OK a (level 1)" in capsys.readouterr().out

    # A new variable type: structure differs, with the regeneration hint.
    monkeypatch.setenv("FAKE_COLS", "generator_generation_1_1_1,demand_fail_1_1_1")
    assert fg.main(["check", "a", *g]) == 1
    out = capsys.readouterr().out
    assert "structure differs" in out and "fingerprint_goldens.py update a" in out
    monkeypatch.delenv("FAKE_COLS")

    # A phase more / a phase less.
    monkeypatch.setenv("FAKE_PHASES", "3")
    assert fg.main(["check", "a", *g]) == 1
    assert "new cell without a golden" in capsys.readouterr().out
    monkeypatch.setenv("FAKE_PHASES", "1")
    assert fg.main(["check", "a", *g]) == 1
    assert "no longer built" in capsys.readouterr().out


def test_level2_values(fg: Any, capsys: Any, monkeypatch: Any) -> None:
    g = ["--gtopt", fg.FAKE, "--level", "2"]
    assert fg.main(["update", *g]) == 0  # level-2 list: only "a"
    assert not (fg.GOLDEN_ROOT / "level2" / "b").exists()
    assert fg.main(["check", *g]) == 0
    # Level 1 ignores the values; level 2 does not.
    monkeypatch.setenv("FAKE_VALUE", "v2")
    assert fg.main(["check", *g]) == 1
    assert "LP values differ" in capsys.readouterr().out


def test_errors(fg: Any, capsys: Any, monkeypatch: Any, tmp_path: Path) -> None:
    assert fg.main(["check", "nope", "--gtopt", fg.FAKE]) == 2
    assert fg.main(["check", "--gtopt", str(tmp_path / "missing")]) == 2
    monkeypatch.setenv("FAKE_FAIL", "1")
    assert fg.main(["update", "a", "--gtopt", fg.FAKE]) == 2
    assert "gtopt failed (exit 3)" in capsys.readouterr().err
    monkeypatch.delenv("FAKE_FAIL")
    monkeypatch.setenv("GTOPT_BIN", "/x/gtopt")
    assert fg.find_gtopt(None) == "/x/gtopt"
    monkeypatch.delenv("GTOPT_BIN")
    assert fg.find_gtopt(None).endswith("build/standalone/gtopt")
