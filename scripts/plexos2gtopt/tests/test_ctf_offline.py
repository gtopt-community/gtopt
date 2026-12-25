# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--ctf-offline``: offline (cold) CTF provisions (synthetic data)."""

from __future__ import annotations

import logging
from pathlib import Path

import pytest

from plexos2gtopt import plexos2gtopt as conv
from plexos2gtopt._ctf_offline import (
    add_offline_ctf_provisions,
    drop_uncommitted_offline,
)
from plexos2gtopt.entities import (
    BundleSpec,
    CommitmentSpec,
    GeneratorSpec,
    PlexosCase,
    ReserveProvisionSpec,
)
from plexos2gtopt.main import make_parser


def _case() -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(),
        reserve_provisions=(
            ReserveProvisionSpec(
                generator_name="T1",
                name="provision_T1__CTF",
                reserve_zones=("CTF_RS", "CTF_UpMinProvision", "CTF_LW"),
            ),
            ReserveProvisionSpec(
                generator_name="T1",
                name="provision_T1__CPF",
                reserve_zones=("CPF_RS",),
            ),
            ReserveProvisionSpec(generator_name="T2", reserve_zones=("CTF_RS",)),
            ReserveProvisionSpec(generator_name="T3", reserve_zones=("CTF_RS",)),
            ReserveProvisionSpec(generator_name="T4", reserve_zones=("CTF_RS",)),
            ReserveProvisionSpec(
                generator_name="T5", reserve_zones=("CTF_DownMinProvision",)
            ),
            ReserveProvisionSpec(
                generator_name="T6", reserve_zones=("CTF_RS",), offline=True
            ),
        ),
        commitments=(
            CommitmentSpec(generator_name="T1"),
            CommitmentSpec(generator_name="T3"),
            CommitmentSpec(generator_name="T5"),
        ),
    )


_MR = {"T1": (0.0, 40.0, 50.0), "T2": (10.0,), "T3": (0.01, 0.01), "T5": (9.0,)}


def test_adds_gated_offline_provisions(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.INFO):
        out = add_offline_ctf_provisions(_case(), lambda g: _MR.get(g, ()))
    added = [
        p for p in out.reserve_provisions if p.offline and p.generator_name != "T6"
    ]
    assert [p.name for p in added] == ["provision_T1__CTFOFF"]
    (t1,) = added
    assert t1.reserve_zones == ("CTF_RS", "CTF_UpMinProvision")
    assert t1.urmax == pytest.approx(50.0)
    assert t1.urmax_profile == (0.0, 40.0, 50.0)
    # T2 has MR but no Commitment (nothing to gate on): skipped, logged;
    # T3 ships only the 0.01 MW placeholder; T5 has no CTF up zone.
    assert "1 unit(s) without a Commitment skipped" in caplog.text
    assert "T2" in caplog.text


def test_off_and_no_lookup_keep_the_case() -> None:
    case = _case()
    assert add_offline_ctf_provisions(case, lambda g: _MR.get(g, ()), "off") is case
    assert add_offline_ctf_provisions(case, None) is case
    assert add_offline_ctf_provisions(case, lambda _g: ()) is case
    with pytest.raises(ValueError, match="ctf-offline"):
        add_offline_ctf_provisions(case, None, "bad")


def test_replacement_lookup_reads_cfdata(tmp_path: Path) -> None:
    assert conv._replacement_lookup(BundleSpec()) is None  # pylint: disable=protected-access
    cf = tmp_path / "CFdata" / "CTF"
    cf.mkdir(parents=True)
    (cf / "CTFOFF_T1_MR.csv").write_text("VALUE\n5\n7\n", encoding="utf-8")

    class _Bundle:  # pylint: disable=too-few-public-methods
        root = tmp_path
        n_days = 1

    lookup = conv._replacement_lookup(_Bundle())  # pylint: disable=protected-access
    assert lookup is not None
    assert lookup("T1") == (5.0, 7.0)
    assert not lookup("T9")


def test_cli_default_native() -> None:
    assert make_parser().parse_args(["-i", "x"]).ctf_offline == "native"
    assert (
        make_parser().parse_args(["-i", "x", "--ctf-offline", "off"]).ctf_offline
        == "off"
    )


def test_zero_pmax_unit_gets_no_offline_provision() -> None:
    """The writer drops the Commitment of a unit at pmax = 0 all horizon, so
    the offline provision would be ungated (gtopt rejects it): skipped."""
    case = PlexosCase(
        bundle=BundleSpec(),
        generators=(
            GeneratorSpec(
                object_id=1, name="T1", bus_name="b", pmax_profile=(0.0,) * 3
            ),
            GeneratorSpec(object_id=2, name="T3", bus_name="b", pmax=40.0),
        ),
        reserve_provisions=(
            ReserveProvisionSpec(generator_name="T1", reserve_zones=("CTF_RS",)),
            ReserveProvisionSpec(generator_name="T3", reserve_zones=("CTF_RS",)),
        ),
        commitments=(
            CommitmentSpec(generator_name="T1"),
            CommitmentSpec(generator_name="T3"),
        ),
    )
    out = add_offline_ctf_provisions(case, lambda _g: (20.0,))
    assert [p.generator_name for p in out.reserve_provisions if p.offline] == ["T3"]


def test_drop_uncommitted_offline_final_guard(caplog: pytest.LogCaptureFixture) -> None:
    planning = {
        "system": {
            "generator_array": [{"uid": 7, "name": "G7"}],
            "commitment_array": [{"generator": "G1"}, {"generator": "G7"}],
            "reserve_provision_array": [
                {"name": "a", "generator": "G1", "offline": True},
                {"name": "b", "generator": "G2", "offline": True},
                {"name": "c", "generator": "G2"},
                {"name": "d", "generator": 7, "offline": True},
            ],
        }
    }
    with caplog.at_level(logging.INFO):
        assert drop_uncommitted_offline(planning) == ["b"]
    names = [p["name"] for p in planning["system"]["reserve_provision_array"]]
    assert names == ["a", "c", "d"]
    assert "1 provision(s) dropped" in caplog.text
    assert not drop_uncommitted_offline(planning)
    assert not drop_uncommitted_offline({"system": {}})


def test_drop_uncommitted_offline_keeps_configuration_members() -> None:
    """The members of a merged fuel-variant commitment are committed."""
    planning = {
        "system": {
            "generator_array": [
                {"uid": 7, "name": "U_GNL"},
                {"uid": 8, "name": "U_DIE"},
                {"uid": 9, "name": "G9"},
            ],
            "commitment_array": [
                {"name": "uc_cfg_U", "members": [{"generator": "U_GNL"}]},
                {"name": "uc_cfg_V", "members": [{"generator": 8}]},
            ],
            "reserve_provision_array": [
                {"name": "a", "generator": "U_GNL", "offline": True},
                {"name": "b", "generator": 8, "offline": True},
                {"name": "c", "generator": "G9", "offline": True},
            ],
        }
    }
    assert drop_uncommitted_offline(planning) == ["c"]
