# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared wettest → driest aperture ordering (plp2gtopt, sddp2gtopt)."""

from gtopt_shared.aperture_order import order_wettest_first, wetness_sort_key


def test_shared_helper_wettest_first_and_ties() -> None:
    wet = {1: 5.0, 2: 9.0, 3: 5.0, 4: 0.0}
    assert order_wettest_first([4, 3, 2, 1], wet) == [2, 1, 3, 4]
    # Missing uids count as zero; zero ties break on uid.
    assert order_wettest_first([6, 4, 5], wet) == [4, 5, 6]
    # Stable: repeated uids stay adjacent.
    assert order_wettest_first([1, 2, 1], wet) == [2, 1, 1]
    assert order_wettest_first([3, 1, 2], {}) == [1, 2, 3]
    assert sorted([3, 1, 2], key=wetness_sort_key(wet)) == [2, 1, 3]
