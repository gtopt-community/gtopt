# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""NERC-style balancing metrics on synthetic series."""

from __future__ import annotations

import math

import numpy as np
import pytest

from gtopt_opsim.metrics import balancing

B = -20.0  # MW / 0.1 Hz  -> -10 B = 200 MW/Hz
EPS1 = 0.02


def test_cps1_closed_form() -> None:
    t = np.arange(0.0, 3600.0, 4.0)
    df = np.full_like(t, 0.01)  # constant +10 mHz
    ace = -10.0 * B * df  # 2 MW
    out = balancing(t, df, ace, B, EPS1, 0.0063)
    # CF = (ACE / -10B) dF / eps1^2 = 0.01^2 / 0.02^2 = 0.25.
    assert out["cps1_pct"] == pytest.approx(175.0)
    assert out["minutes"] == 60
    assert out["cps2_pct"] == pytest.approx(100.0)  # 2 MW < L10 = 2.08 MW
    assert out["l10_mw"] == pytest.approx(1.65 * 0.0063 * 200.0)
    assert out["baal_exceed_minutes"] == 0 and not out["baal_violation"]


def test_cps1_fails_with_large_deviation() -> None:
    t = np.arange(0.0, 3600.0, 4.0)
    df = np.full_like(t, -0.04)
    ace = -10.0 * B * df
    out = balancing(t, df, ace, B, EPS1, 0.0063)
    assert out["cps1_pct"] == pytest.approx((2.0 - 4.0) * 100.0)
    assert out["cps2_pct"] == 0.0


def test_baal_exceedance_and_violation() -> None:
    t = np.arange(0.0, 40 * 60.0, 60.0)
    df = np.full_like(t, -0.05)
    # BAAL_low = -10B FTL^2 / (FA - FS) = 200 * 0.0036 / -0.05 = -14.4 MW.
    ace = np.full_like(t, -20.0)
    out = balancing(t, df, ace, B, EPS1, 0.0063)
    assert out["baal_exceed_minutes"] == 40
    assert out["baal_longest_minutes"] == 40 and out["baal_violation"]
    ace[:] = -10.0
    assert balancing(t, df, ace, B, EPS1, 0.0063)["baal_exceed_minutes"] == 0
    df[:] = 0.05
    ace[:] = 20.0  # BAAL_high = +14.4 MW
    out = balancing(t, df, ace, B, EPS1, 0.0063)
    assert out["baal_exceed_minutes"] == 40
    df[::2] = 0.0  # no limit when FA = FS
    out = balancing(t, df, ace, B, EPS1, 0.0063)
    assert out["baal_exceed_minutes"] == 20 and out["baal_longest_minutes"] == 1
    assert math.isfinite(out["cps1_pct"])
