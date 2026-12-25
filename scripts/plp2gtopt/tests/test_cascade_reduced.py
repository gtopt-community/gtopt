"""Unit tests for the cascade-reduced builder in GTOptWriter."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from plp2gtopt.gtopt_writer import GTOptWriter
from plp2gtopt.tests._falla_case import falla_case_parser


def _writer_with_phases(n_apertures_per_phase: int = 16) -> GTOptWriter:
    """Build a GTOptWriter with a synthetic phase_array carrying apertures
    so the L2 aperture computation has something to inspect."""
    w = GTOptWriter(falla_case_parser())
    w.planning["simulation"]["phase_array"] = [
        {
            "uid": 1,
            "first_stage": 0,
            "count_stage": 1,
            "apertures": list(range(n_apertures_per_phase)),
        },
    ]
    return w


# ─── Method normalisation + dispatch ─────────────────────────────────────


def test_normalize_method_accepts_cascade_reduced() -> None:
    assert GTOptWriter._normalize_method("cascade-reduced") == "cascade-reduced"
    assert GTOptWriter._normalize_method("cascade_reduced") == "cascade-reduced"


def test_process_options_cascade_reduced_emits_4_levels() -> None:
    w = _writer_with_phases()
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    opts = w.planning["options"]
    # JSON-facing method is "cascade" so gtopt's MethodType enum accepts
    # it; the cascade-reduced flavour is signalled by system_file on
    # individual levels and is otherwise indistinguishable on the C++ side.
    assert opts["method"] == "cascade"
    cascade = opts["cascade_options"]
    levels = cascade["level_array"]
    names = [lvl["name"] for lvl in levels]
    assert names == ["uninodal", "reduced_transport", "reduced_dcopf", "full_network"]


# ─── Level structure ──────────────────────────────────────────────────────


def test_l0_is_single_bus_with_1_head_aperture() -> None:
    w = _writer_with_phases()
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    l0 = w.planning["options"]["cascade_options"]["level_array"][0]
    assert l0["name"] == "uninodal"
    assert l0["model_options"]["use_single_bus"] is True
    so = l0["sddp_options"]
    assert so["num_apertures"] == 1
    assert so["aperture_selection_mode"] == "head"


def test_l1_is_reduced_transport_no_kvl_no_losses_stride() -> None:
    w = _writer_with_phases(n_apertures_per_phase=16)
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    l1 = w.planning["options"]["cascade_options"]["level_array"][1]
    assert l1["name"] == "reduced_transport"
    mo = l1["model_options"]
    assert mo["use_single_bus"] is False
    assert mo["use_kirchhoff"] is False
    assert mo["use_line_losses"] is False
    # beats the per-line ``use_line_losses = true`` of the line writer
    assert mo["line_losses_override"] is True
    so = l1["sddp_options"]
    # ONA = 16, default ratio = 4 → num_apertures = 4.
    assert so["num_apertures"] == 4
    assert so["aperture_selection_mode"] == "strata"
    assert l1["system_file"] == "case.L1.json"


def test_l2_is_reduced_dcopf_kvl_on_no_explicit_losses_stride() -> None:
    w = _writer_with_phases(n_apertures_per_phase=16)
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    l2 = w.planning["options"]["cascade_options"]["level_array"][2]
    assert l2["name"] == "reduced_dcopf"
    mo = l2["model_options"]
    assert mo["use_single_bus"] is False
    assert mo["use_kirchhoff"] is True
    assert mo["use_line_losses"] is False
    # beats the per-line ``use_line_losses = true`` of the line writer
    assert mo["line_losses_override"] is True
    so = l2["sddp_options"]
    # ONA = 16, default ratio = 2 → num_apertures = 8.
    assert so["num_apertures"] == 8
    assert so["aperture_selection_mode"] == "strata"
    assert l2["system_file"] == "case.L2.json"


def test_l3_is_full_network_no_aperture_overrides() -> None:
    w = _writer_with_phases()
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    l3 = w.planning["options"]["cascade_options"]["level_array"][3]
    assert l3["name"] == "full_network"
    so = l3["sddp_options"]
    assert "num_apertures" not in so
    assert "aperture_selection_mode" not in so
    # re-enables the losses the reduced levels turned off
    assert l3["model_options"]["use_line_losses"] is True
    assert l3["model_options"]["line_losses_override"] is False


@pytest.mark.parametrize(
    "extra",
    [
        {},
        {"disable_l1": True},
        {"disable_l2": True},
    ],
)
def test_every_reduced_level_states_lossless(extra) -> None:
    """``lossless`` explicit on every level: relaxations true, final false.

    Levels inherit ``model_options`` cumulatively, so the final level must
    state ``lossless = false`` or the uninodal level's ``true`` carries in.
    """
    w = _writer_with_phases()
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "cascade_reduced_opts": extra,
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    assert len(levels) == 4 - len(extra)
    flags = [lvl["model_options"]["lossless"] for lvl in levels]
    assert flags == [True] * (len(levels) - 1) + [False]
    assert levels[0]["model_options"] == {"use_single_bus": True, "lossless": True}


def test_full_network_keeps_a_lossless_model_lossless() -> None:
    """No explicit ``use_line_losses = true`` when the model has no losses."""
    from plp2gtopt.gtopt_writer import _with_losses

    on = {"use_line_losses": True, "line_losses_override": False}
    assert _with_losses({}, {}) == on
    assert _with_losses({}, {"line_losses_mode": "tangent_signed_flow"}) == on
    # the case's own precedence survives the lossless levels
    assert _with_losses({}, {"line_losses_override": True}) == {
        "use_line_losses": True,
        "line_losses_override": True,
    }
    assert not _with_losses({}, {"use_line_losses": False})
    assert not _with_losses({}, {"line_losses_mode": "none"})


# ─── Aperture-ratio knob ──────────────────────────────────────────────────


def test_aperture_ratios_floor_at_1() -> None:
    """Small ONA + large ratio → still ≥ 1 aperture on both reduced levels."""
    w = _writer_with_phases(n_apertures_per_phase=2)
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "cascade_reduced_opts": {
                "l1_aperture_ratio": 16,
                "l2_aperture_ratio": 16,
            },
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    assert levels[1]["sddp_options"]["num_apertures"] == 1
    assert levels[2]["sddp_options"]["num_apertures"] == 1


def test_aperture_ratios_override_defaults() -> None:
    w = _writer_with_phases(n_apertures_per_phase=24)
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "cascade_reduced_opts": {
                "l1_aperture_ratio": 6,
                "l2_aperture_ratio": 3,
            },
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    # 24 / 6 = 4 at L1; 24 / 3 = 8 at L2.
    assert levels[1]["sddp_options"]["num_apertures"] == 4
    assert levels[2]["sddp_options"]["num_apertures"] == 8


def test_default_aperture_ratios_l1_4_l2_2() -> None:
    """L1 = ONA/4 stride, L2 = ONA/2 stride (canonical defaults)."""
    w = _writer_with_phases(n_apertures_per_phase=16)
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    # L1: 16 / 4 = 4 apertures.
    assert levels[1]["sddp_options"]["num_apertures"] == 4
    assert levels[1]["sddp_options"]["aperture_selection_mode"] == "strata"
    # L2: 16 / 2 = 8 apertures.
    assert levels[2]["sddp_options"]["num_apertures"] == 8
    assert levels[2]["sddp_options"]["aperture_selection_mode"] == "strata"


# ─── Disable flags ────────────────────────────────────────────────────────


def test_disable_l1_skips_level() -> None:
    w = _writer_with_phases()
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "cascade_reduced_opts": {"disable_l1": True},
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    names = [lvl["name"] for lvl in levels]
    assert names == ["uninodal", "reduced_dcopf", "full_network"]
    # All non-name fields still well-formed.
    assert levels[1]["system_file"] == "case.L2.json"


def test_disable_l2_skips_level() -> None:
    w = _writer_with_phases()
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "cascade_reduced_opts": {"disable_l2": True},
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    names = [lvl["name"] for lvl in levels]
    assert names == ["uninodal", "reduced_transport", "full_network"]
    assert levels[1]["system_file"] == "case.L1.json"


def test_disable_both_falls_back_to_uninodal_full_only() -> None:
    w = _writer_with_phases()
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "cascade_reduced_opts": {"disable_l1": True, "disable_l2": True},
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    names = [lvl["name"] for lvl in levels]
    assert names == ["uninodal", "full_network"]


# ─── Transitions + cuts ───────────────────────────────────────────────────


def test_l1_and_l2_carry_transition_with_inherit_cuts() -> None:
    w = _writer_with_phases()
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "cascade-reduced"}
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    # L1, L2, L3 all have transition with -1 inheritance.
    for lvl in levels[1:]:
        tr = lvl["transition"]
        assert tr["inherit_optimality_cuts"] == -1
        assert "inherit_targets" not in tr


# ─── Path stem comes from output_file ─────────────────────────────────────


def test_system_file_paths_derive_from_output_file_stem() -> None:
    w = _writer_with_phases()
    w.process_options(
        {
            "output_dir": "/tmp/work",
            "output_file": "/tmp/work/plp_case.json",
            "method": "cascade-reduced",
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    l1 = next(lvl for lvl in levels if lvl["name"] == "reduced_transport")
    l2 = next(lvl for lvl in levels if lvl["name"] == "reduced_dcopf")
    # Relative basenames (cascade resolves them next to the parent JSON).
    assert l1["system_file"] == "plp_case.L1.json"
    assert l2["system_file"] == "plp_case.L2.json"


# ─── Iteration budget ─────────────────────────────────────────────────────


def test_iteration_budget_split() -> None:
    """L0=N, L1=N/2, L2=N/2, L3=N/4 (cheap LPs at L1/L2 → more budget)."""
    w = _writer_with_phases()
    w.process_options(
        {
            "output_dir": "out",
            "output_file": "case.json",
            "method": "cascade-reduced",
            "max_iterations": 120,
        }
    )
    levels = w.planning["options"]["cascade_options"]["level_array"]
    assert levels[0]["sddp_options"]["max_iterations"] == 120
    assert levels[1]["sddp_options"]["max_iterations"] == 60
    assert levels[2]["sddp_options"]["max_iterations"] == 60
    assert levels[3]["sddp_options"]["max_iterations"] == 30
    # Cascade-global = N + N/2 + N/2 + N/4 = 270.
    assert (
        w.planning["options"]["cascade_options"]["sddp_options"]["max_iterations"]
        == 270
    )


def test_method_sddp_does_not_emit_cascade_options() -> None:
    """Sanity: only cascade* methods emit cascade_options."""
    w = _writer_with_phases()
    w.process_options(
        {"output_dir": "out", "output_file": "case.json", "method": "sddp"}
    )
    assert "cascade_options" not in w.planning["options"]


@pytest.mark.parametrize(
    ("method_in", "expected"),
    [
        ("cascade-reduced", "cascade-reduced"),
        ("cascade_reduced", "cascade-reduced"),
        ("cascade", "cascade"),
        ("sddp", "sddp"),
        ("mono", "monolithic"),
        ("monolithic", "monolithic"),
        ("bogus", "sddp"),  # unknown → default
    ],
)
def test_normalize_method_table(method_in: str, expected: str) -> None:
    assert GTOptWriter._normalize_method(method_in) == expected


# ─── Reduced-level JSONs must be strict-parseable ────────────────────────


def test_reduced_level_jsons_drop_internal_metadata_keys(tmp_path: Path) -> None:
    """L1/L2 JSONs must not carry ``_``-prefixed writer metadata.

    ``self.planning`` holds Python-side metadata under ``_``-prefixed
    top-level keys (``_boundary_cuts_count`` whenever PLP boundary cuts
    exist, ``_skipped_isolated``, ...).  gtopt loads the L1/L2 files via
    the cascade ``system_file`` with StrictParsePolicy, which rejects
    unknown members — so the reducer must see the stripped planning.
    Regression: the keys used to be copied verbatim into L1/L2.
    """
    w = GTOptWriter(falla_case_parser())
    w.planning["system"] = {
        "bus_array": [{"uid": i, "name": f"b{i}"} for i in range(1, 5)],
        "line_array": [
            {
                "uid": 10 + i,
                "name": f"l{i}",
                "bus_a": f"b{i}",
                "bus_b": f"b{i + 1}",
                "reactance": 0.1,
                "tmax_ab": 100,
                "tmax_ba": 100,
            }
            for i in range(1, 4)
        ],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": "b1", "pmax": 200, "gcost": 10},
        ],
        "demand_array": [{"uid": 1, "name": "d4", "bus": "b4", "lmax": 80}],
    }
    w.planning["_boundary_cuts_count"] = 3
    w.planning["_boundary_state_variables"] = 2
    w.planning["_skipped_isolated"] = ["iso_central"]

    w._emit_reduced_artefacts(tmp_path / "case.json", {})

    level_files = sorted(tmp_path.glob("case.L[12].json"))
    assert [p.name for p in level_files] == ["case.L1.json", "case.L2.json"]
    for path in level_files:
        raw = json.loads(path.read_text(encoding="utf-8"))
        assert not [k for k in raw if k.startswith("_")], path.name
        assert raw["system"]["bus_array"]
    # The writer's own metadata is untouched (the summary still reads it).
    assert w.planning["_boundary_cuts_count"] == 3


# ─── Reduced levels are relaxations: no load uplift by default (#1107) ───


def _four_bus_writer() -> GTOptWriter:
    w = GTOptWriter(falla_case_parser())
    w.planning["system"] = {
        "bus_array": [{"uid": i, "name": f"b{i}"} for i in range(1, 5)],
        "line_array": [
            {
                "uid": 10 + i,
                "name": f"l{i}",
                "bus_a": f"b{i}",
                "bus_b": f"b{i + 1}",
                "reactance": 0.1,
                "tmax_ab": 100,
                "tmax_ba": 100,
            }
            for i in range(1, 4)
        ],
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": "b1", "pmax": 200, "gcost": 10},
        ],
        "demand_array": [
            {"uid": 1, "name": "d3", "bus": "b3", "lmax": 40},
            {"uid": 2, "name": "d4", "bus": "b4", "lmax": 80},
        ],
    }
    return w


def _level_demands(tmp_path: Path, tag: str) -> list[dict]:
    raw = json.loads((tmp_path / f"case.{tag}.json").read_text(encoding="utf-8"))
    return raw["system"]["demand_array"]


def test_reduced_levels_default_have_no_demand_lossfactor(tmp_path: Path) -> None:
    """Default: L1 and L2 lossless with loads unchanged (no ``lossfactor``).

    An uplifted reduced level costs more than the full network, so it is
    no relaxation of it and the optimality cuts it hands on over-tighten
    the next cascade level (internal #1107).
    """
    w = _four_bus_writer()
    w._emit_reduced_artefacts(tmp_path / "case.json", {})
    for tag in ("L1", "L2"):
        demands = _level_demands(tmp_path, tag)
        assert demands, tag
        assert all("lossfactor" not in d for d in demands), tag
        cfg = json.loads(
            (tmp_path / f"case.{tag}.reducer_config.json").read_text(encoding="utf-8")
        )
        assert cfg["loss_mode"] == "off", tag


@pytest.mark.parametrize(
    ("opts", "expected"),
    [
        ({"l1_uplift_pct": 2.0}, {"L1": 0.02, "L2": None}),
        ({"l2_uplift_pct": 3.0}, {"L1": None, "L2": 0.03}),
        ({"l1_uplift_pct": 1.0, "l2_uplift_pct": 1.0}, {"L1": 0.01, "L2": 0.01}),
        ({"l1_uplift_pct": 0.0, "l2_uplift_pct": 0.0}, {"L1": None, "L2": None}),
    ],
)
def test_reduced_levels_explicit_uplift_still_available(
    tmp_path: Path, opts: dict, expected: dict
) -> None:
    """A positive ``l?_uplift_pct`` still writes the per-demand uplift."""
    w = _four_bus_writer()
    w._emit_reduced_artefacts(
        tmp_path / "case.json", {"cascade_reduced_opts": dict(opts)}
    )
    for tag, lf in expected.items():
        demands = _level_demands(tmp_path, tag)
        if lf is None:
            assert all("lossfactor" not in d for d in demands), tag
        else:
            assert [d.get("lossfactor") for d in demands] == pytest.approx(
                [lf] * len(demands)
            ), tag


def test_reduced_loss_mode_helper() -> None:
    from plp2gtopt.gtopt_writer import _reduced_loss_mode

    assert _reduced_loss_mode(0.0) == "off"
    assert _reduced_loss_mode(0.5) == "uplift"
    for bad in (-1.0, float("nan")):
        with pytest.raises(ValueError, match="uplift pct"):
            _reduced_loss_mode(bad)


@pytest.mark.parametrize("flag", ["--cascade-l1-uplift-pct", "--cascade-l2-uplift-pct"])
def test_cli_rejects_negative_uplift(flag: str, capsys) -> None:
    from plp2gtopt.main import make_parser

    with pytest.raises(SystemExit) as exc:
        make_parser().parse_args(["plp_case", flag, "-1"])
    assert exc.value.code == 2
    assert ">= 0" in capsys.readouterr().err


def test_cli_uplift_defaults_are_zero() -> None:
    from plp2gtopt.main import make_parser

    args = make_parser().parse_args(["plp_case"])
    assert args.cascade_l1_uplift_pct == 0.0
    assert args.cascade_l2_uplift_pct == 0.0
