"""``--cascade-l0-hydrology``: the fast deterministic cascade L0."""

from __future__ import annotations

import argparse

import pytest

from gtopt_daily.builder import BuildOptions, _lp_levels
from plp2gtopt._parsers import _cascade_l0_hydrology
from plp2gtopt.gtopt_writer import (
    cascade_l0_hydrology_options,
    default_cascade_options,
)


def test_p0_is_the_default_head_one_scene():
    opts = cascade_l0_hydrology_options(None)
    assert opts == {
        "num_apertures": 1,
        "aperture_selection_mode": "head",
        "forward_scenes": 1,
    }
    assert cascade_l0_hydrology_options("p0") == opts
    assert cascade_l0_hydrology_options("P0") == opts


@pytest.mark.parametrize(("spec", "q"), [("p10", 0.10), ("p25", 0.25), ("p100", 1.0)])
def test_pnn_is_a_quantile(spec, q):
    opts = cascade_l0_hydrology_options(spec)
    assert opts["aperture_quantile"] == pytest.approx(q)
    assert opts["num_apertures"] == 1
    assert opts["forward_scenes"] == 1
    assert "aperture_selection_mode" not in opts


def test_legacy_keeps_every_scene():
    opts = cascade_l0_hydrology_options("legacy")
    assert opts == {"num_apertures": 1, "aperture_selection_mode": "head"}


@pytest.mark.parametrize("spec", ["p101", "q10", "p", "p-5", "wet"])
def test_bad_spec_raises(spec):
    with pytest.raises(ValueError):
        cascade_l0_hydrology_options(spec)
    with pytest.raises(argparse.ArgumentTypeError):
        _cascade_l0_hydrology(spec)


def test_parser_type_accepts():
    assert _cascade_l0_hydrology(" P10 ") == "p10"
    assert _cascade_l0_hydrology("legacy") == "legacy"


def test_default_cascade_l0_and_later_levels():
    levels = default_cascade_options({}, {"max_iterations": 10}, "p10")["level_array"]
    l0 = levels[0]["sddp_options"]
    assert l0["aperture_quantile"] == pytest.approx(0.10)
    assert l0["forward_scenes"] == 1
    # Later levels keep every scene.
    for lvl in levels[1:]:
        assert "forward_scenes" not in lvl.get("sddp_options", {})
        assert "aperture_quantile" not in lvl.get("sddp_options", {})


def test_gtopt_daily_follows_the_option():
    levels = _lp_levels(BuildOptions(cascade_l0_hydrology="p10"), {}, {})
    assert levels[0]["sddp_options"]["aperture_quantile"] == pytest.approx(0.10)
    default = _lp_levels(BuildOptions(), {}, {})
    assert default[0]["sddp_options"]["forward_scenes"] == 1
    assert default[0]["sddp_options"]["aperture_selection_mode"] == "head"
