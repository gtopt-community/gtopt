# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``sienna2gtopt --spill-om-cost`` reaches the cascading_hydro variant."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

import sienna2gtopt.__main__ as cli


@pytest.mark.parametrize(
    ("variant", "flags", "expected"),
    [
        ("cascading_hydro", [], {"spill_om_cost": 0.1}),
        ("cascading_hydro", ["--spill-om-cost", "0"], {"spill_om_cost": 0.0}),
        ("hvdc", ["--spill-om-cost", "0"], {}),
    ],
)
def test_flag_reaches_reservoir_variant_only(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    variant: str,
    flags: list[str],
    expected: dict[str, float],
) -> None:
    seen: list[dict[str, Any]] = []

    def builder(_case: object, **kw: Any) -> dict[str, Any]:
        seen.append(kw)
        return {"options": {}, "system": {}}

    monkeypatch.setattr(cli, "extract_bundle", lambda _name: tmp_path)
    monkeypatch.setattr(cli, "load_case", lambda _d: object())
    monkeypatch.setattr(cli, "apply_source_version", lambda *a, **k: None)
    monkeypatch.setattr(cli, "VARIANTS", {variant: builder})
    monkeypatch.setattr(cli, "_write", lambda *a: 0)
    assert cli.main([variant, *flags]) == 0
    assert seen == [expected]
