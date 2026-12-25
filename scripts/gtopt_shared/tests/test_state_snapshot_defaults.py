# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``apply_state_to_args``: argparse defaults < state snapshot < explicit CLI.

The headline case is forward compatibility: a snapshot written before an
option existed (its dest is absent from ``state["args"]``) must still give a
Namespace carrying that option at its current default, instead of one that
raises ``AttributeError`` on the first ``args.<new_option>`` read (what broke
``plexos2gtopt --from-state`` after ``--drop-batteries`` was added).
"""

from __future__ import annotations

import argparse
from pathlib import Path

from gtopt_shared.state_snapshot import apply_state_to_args


def _make_parser() -> argparse.ArgumentParser:
    """A parser with a few options, one of them a late arrival."""
    parser = argparse.ArgumentParser()
    parser.add_argument("bundle", nargs="?", default=None)
    parser.add_argument("--output-dir", dest="output_dir", type=Path, default=None)
    parser.add_argument("--nseg", dest="nseg", type=int, default=4)
    # The "newly added" option: the snapshot on disk predates it.
    parser.add_argument(
        "--drop-batteries",
        dest="drop_batteries",
        action="store_true",
        default=False,
    )
    return parser


def test_missing_new_option_falls_back_to_default() -> None:
    """A snapshot predating an option keeps that option's dest."""
    state_args = {"bundle": "case1", "output_dir": "prev", "nseg": 7}
    ns = apply_state_to_args(_make_parser(), state_args, cli_argv=[])
    assert ns.bundle == "case1"
    assert ns.output_dir == Path("prev")
    assert ns.nseg == 7
    assert hasattr(ns, "drop_batteries")
    assert getattr(ns, "drop_batteries") is False  # noqa: B009


def test_state_value_overrides_default() -> None:
    """A value stored in the snapshot wins over the argparse default."""
    state_args = {"nseg": 9, "drop_batteries": True}
    ns = apply_state_to_args(_make_parser(), state_args, cli_argv=[])
    assert ns.nseg == 9
    assert getattr(ns, "drop_batteries") is True  # noqa: B009


def test_explicit_cli_overrides_state() -> None:
    """An option passed on this command line wins over the snapshot."""
    state_args = {"nseg": 9, "output_dir": "prev"}
    ns = apply_state_to_args(
        _make_parser(),
        state_args,
        cli_argv=["--from-state", "s.json", "--nseg=3"],
    )
    assert ns.nseg == 3
    assert ns.output_dir == Path("prev")


def test_empty_state_gives_all_defaults() -> None:
    """With an empty snapshot every dest is present at its default."""
    ns = apply_state_to_args(_make_parser(), {}, cli_argv=[])
    assert ns.bundle is None
    assert ns.output_dir is None
    assert ns.nseg == 4
    assert getattr(ns, "drop_batteries") is False  # noqa: B009


def test_unknown_state_key_is_dropped() -> None:
    """A key the current parser does not know is reported and dropped: it
    must not become an unvalidated attribute (options fuzz finding)."""
    ns = apply_state_to_args(_make_parser(), {"retired_opt": 1}, cli_argv=[])
    assert not hasattr(ns, "retired_opt")
