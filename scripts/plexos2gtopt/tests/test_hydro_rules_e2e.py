# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end on the mini bundle: the hydro-rule options of plexos2gtopt.

``--eco-flow-mode``, ``--hydro-min-gate`` and ``--irrigation-source``
are opt-in: spelled out at their defaults they leave the output
byte-identical; switched on they run through the whole converter.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle
from plexos2gtopt.tests import horizon_fixture as fx

_PLP = Path(__file__).resolve().parents[2] / "cases" / "plp_min_irrigation"


def _convert(tmp_path: Path, tag: str, **opts: Any) -> Path:
    bundle = tmp_path / "bundle"
    if not bundle.exists():
        fx.write_bundle(bundle)
    out = tmp_path / tag
    options: dict[str, Any] = {
        "input_bundle": bundle,
        "output_dir": out,
        "output_file": out / "mini.json",
        "run_check": False,
    }
    options.update(opts)
    P._hydro_min_gate.cache_clear()
    try:
        assert convert_plexos_bundle(options) == 0
    finally:
        P._hydro_min_gate.cache_clear()
    return out


def _texts(out: Path) -> dict[str, str]:
    return {
        f.name: f.read_text(encoding="utf-8")
        for f in sorted(out.iterdir())
        if f.suffix in (".json", ".pampl")
        and "provenance" not in f.name
        and "manifest" not in f.name
        # The case credential is signed with its issue time (seconds):
        # two conversions straddling a second differ there.
        and not f.name.endswith(".cred.json")
    }


def test_defaults_spelled_out_are_identical(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.delenv("GTOPT_HYDRO_MIN_GATE", raising=False)
    a = _convert(tmp_path, "a")
    b = _convert(
        tmp_path,
        "b",
        eco_flow_mode="plexos",
        hydro_min_gate="none",
        irrigation_source=None,
    )
    ta, tb = _texts(a), _texts(b)
    assert ta.keys() == tb.keys()
    for name, text in ta.items():
        assert text == tb[name].replace(str(b), str(a)), name


@pytest.mark.parametrize("mode", ["hard", "cap", "volume", "reach"])
def test_eco_and_gate_on(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    monkeypatch.delenv("GTOPT_HYDRO_MIN_GATE", raising=False)
    out = _convert(tmp_path, mode, eco_flow_mode=mode, hydro_min_gate="commit")
    assert (out / "mini.json").is_file()


def test_irrigation_on_foreign_network_fails_loudly(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The mini bundle has none of the Laja / Maule elements: the
    translation must refuse rather than leave dangling references."""
    monkeypatch.delenv("GTOPT_HYDRO_MIN_GATE", raising=False)
    with pytest.raises(ValueError, match="irrigation"):
        _convert(tmp_path, "irr", irrigation_source=str(_PLP))
