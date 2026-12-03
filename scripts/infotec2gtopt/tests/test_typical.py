# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Typical values and plausibility ranges."""

from __future__ import annotations

import pytest

from infotec2gtopt import _typical as typ


@pytest.mark.parametrize(
    ("kv", "cls"),
    [(500, 500), (460, 500), (345, 345), (220, 220), (154, 154), (110, 110),
     (66, 66), (44, 33), (13.8, 0), (None, 0)],
)  # fmt: skip
def test_line_class(kv: float | None, cls: float) -> None:
    assert typ.line_class(kv).kv == cls


def test_plausible_ranges() -> None:
    assert typ.plausible("x", 500, 0.3) and not typ.plausible("x", 500, 0.5)
    assert typ.plausible("r", 220, 0.06) and not typ.plausible("r", 220, 0.9)
    assert typ.plausible("b", 66, 3.0) and not typ.plausible("b", None, 50.0)


@pytest.mark.parametrize(
    ("kv", "z", "xr"),
    [(500, 12.0, 40.0), (220, 11.0, 40.0), (154, 10.0, 25.0), (66, 8.0, 12.0),
     (13.8, 7.0, 12.0), (None, 7.0, 12.0)],
)  # fmt: skip
def test_transformer_typicals(kv: float | None, z: float, xr: float) -> None:
    assert typ.transformer_z_pct(kv) == z
    assert typ.transformer_x_over_r(kv) == xr
