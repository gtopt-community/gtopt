# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""One date-window rule: a midnight ``date_to`` covers that whole day.

PLEXOS (and :meth:`PlexosDb.row_in_window`) read ``date_to = D 00:00`` as
"through day D".  The per-block overlay used to treat it as an exclusive
instant, so a one-day override dated ``[D-2, D]`` missed day D (the
scalar path then applied it to the WHOLE horizon), and a commitment
requirement ``[D 06:00, D+3 00:00]`` lost its last day.  Synthetic rows.
"""

from __future__ import annotations

from datetime import datetime

from plexos2gtopt.parsers import (
    _block_in_date_window,
    _build_rhs_date_overlay_profile,
    _has_active_rhs_row,
    _horizon_value,
)
from plexos2gtopt.plexos_xml import PlexosDataRow, PlexosDb

START = datetime(2026, 3, 9)


def _row(
    data_id: int,
    value: float,
    frm: datetime | None = None,
    to: datetime | None = None,
) -> PlexosDataRow:
    return PlexosDataRow(
        data_id=data_id,
        membership_id=1,
        property_id=1,
        value=value,
        date_from=frm,
        date_to=to,
    )


def test_window_end() -> None:
    assert PlexosDb.window_end(None) is None
    assert PlexosDb.window_end(datetime(2026, 3, 9)) == datetime(2026, 3, 10)
    assert PlexosDb.window_end(datetime(2026, 3, 9, 10)) == datetime(2026, 3, 9, 10)


def test_block_window_midnight_date_to_is_whole_day() -> None:
    day = datetime(2026, 3, 9)
    assert _block_in_date_window(0, START, None, day)
    assert _block_in_date_window(23, START, None, day)
    assert not _block_in_date_window(24, START, None, day)
    # A date_to with a time of day ends at that instant.
    assert _block_in_date_window(9, START, None, datetime(2026, 3, 9, 10))
    assert not _block_in_date_window(10, START, None, datetime(2026, 3, 9, 10))
    # Agrees with the row rule at every block start.
    row = _row(1, 0.0, None, day)
    for i in range(48):
        hour = datetime(2026, 3, 9 + i // 24, i % 24)
        assert _block_in_date_window(i, START, None, day) == PlexosDb.row_in_window(
            row, hour
        )


def test_overlay_one_day_override_ending_at_horizon_start() -> None:
    """Elena-type: base 1000, override 400 dated [D-2, D] -> hours 1-24."""
    rows = [
        _row(1, 1000.0),
        _row(2, 400.0, datetime(2026, 3, 7), datetime(2026, 3, 9)),
    ]
    prof = _build_rhs_date_overlay_profile(rows, 400.0, START, 168)
    assert prof == tuple([400.0] * 24 + [1000.0] * 144)


def test_overlay_commitment_window_keeps_last_day() -> None:
    """Commit-type: 0 base, 1 on [D 06:00, D+3 00:00] -> hours 7-96."""
    rows = [
        _row(1, 0.0),
        _row(2, 1.0, datetime(2026, 3, 9, 6), datetime(2026, 3, 12)),
    ]
    prof = _build_rhs_date_overlay_profile(rows, 0.0, START, 168)
    on = [i + 1 for i, v in enumerate(prof) if v == 1.0]
    assert on[0] == 7
    assert on[-1] == 96
    assert len(on) == 90


def test_scalar_rules_use_the_same_window() -> None:
    late = datetime(2026, 3, 9, 15)
    row = _row(2, 5.0, datetime(2026, 3, 8), datetime(2026, 3, 9))
    assert _has_active_rhs_row([row], late)
    assert not _has_active_rhs_row([row], datetime(2026, 3, 10))
    # legacy (db-less) _horizon_value: the dated row is live all of day D.
    assert _horizon_value([_row(1, 9.0), row], late, prefer_min=True) == 5.0
