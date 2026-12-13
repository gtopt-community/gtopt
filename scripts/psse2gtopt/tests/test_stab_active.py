# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Explicit in-service status of the synchronous units (``active``)."""

from __future__ import annotations

from psse2gtopt.stab_outputs import mark_synchronous_in_service


def test_mark_synchronous_in_service() -> None:
    case = {
        "generator_array": [
            {"uid": 1, "name": "g1_1", "bus": 1, "pgen": 0.0, "v_set": 1.0},
            {"uid": 2, "name": "g2_1", "bus": 2, "pgen": 50.0, "qgen": 0.0},
            {"uid": 3, "name": "g3_1", "bus": 3, "pgen": 20.0, "qgen": 0.0},
            {"uid": 4, "name": "g4_1", "bus": 4, "pgen": 0.0, "qgen": 0.0},
            {"uid": 5, "name": "g5_1", "bus": 5, "pgen": 10.0, "qgen": 0.0},
            {"uid": 6, "name": "inj6_1", "bus": 6, "pgen": 5.0, "qgen": 0.0},
        ]
    }
    sidecar = {
        "genrou_array": [{"generator": 1}],  # a condenser at 0 MW
        "gensal_array": [{"generator": 2}],
        "regca_array": [{"generator": 3}],  # a converter: no status
        "gencls_array": [
            {"generator": 4, "h": 0.0},  # ideal source: no status
            {"generator": 5, "h": 0.0, "infinite_inertia": True},
        ],
    }
    assert mark_synchronous_in_service(case, sidecar) == 3
    gens = {g["uid"]: g for g in case["generator_array"]}
    for uid in (1, 2, 5):
        assert gens[uid]["active"] is True
        assert list(gens[uid])[:3] == ["uid", "name", "active"]
    for uid in (3, 4, 6):
        assert "active" not in gens[uid]
    # idempotent: one field, same place
    assert mark_synchronous_in_service(case, sidecar) == 3
    assert list(case["generator_array"][0]) == [
        "uid",
        "name",
        "active",
        "bus",
        "pgen",
        "v_set",
    ]
