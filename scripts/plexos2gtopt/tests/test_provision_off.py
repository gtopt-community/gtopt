# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Provision-off rows (``r <= 0``) as native zero provision caps."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from plexos2gtopt._provision_off import (
    PROVISION_OFF_MODES,
    apply_provision_off_caps,
    zero_cap_targets,
)
from plexos2gtopt.entities import (
    BundleSpec,
    ConstraintDirective,
    PlexosCase,
    ReserveProvisionSpec,
    UserConstraintSpec,
)
from plexos2gtopt.gtopt_writer import build_reserve_provision_array
from plexos2gtopt.main import main, make_parser

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"


def _uc(expr: str, **kw: object) -> UserConstraintSpec:
    return UserConstraintSpec(name=str(kw.pop("name", "R1")), expression=expr, **kw)  # type: ignore[arg-type]


def _ref(name: str, attr: str = "up") -> str:
    return f'reserve_provision("{name}").{attr}'


# ── zero_cap_targets ──────────────────────────────────────────────────────


@pytest.mark.parametrize(
    ("expr", "expected"),
    [
        (f"-1 * {_ref('P')} >= 0", (("P", "up"),)),
        (f"{_ref('P')} <= 0", (("P", "up"),)),
        (f"2.5 * {_ref('P', 'dn')} <= 0", (("P", "dn"),)),
        (f"{_ref('P')} = 0", (("P", "up"),)),
        (f"-1 * {_ref('P')} = 0", (("P", "up"),)),
        # Family sum after the provision split: each column <= 0.
        (
            f"- 1 * {_ref('P__CPF')} - 1 * {_ref('P__CTF')} >= 0",
            (("P__CPF", "up"), ("P__CTF", "up")),
        ),
        # Zero-coefficient terms of other elements are ignored.
        (
            f'-1 * {_ref("P")} + 0 * generator("G2").units_generating >= 0',
            (("P", "up"),),
        ),
        # Repeated reference: one target.
        (f"{_ref('P')} + {_ref('P')} <= 0", (("P", "up"),)),
    ],
)
def test_zero_cap_targets_accepts(expr: str, expected: tuple) -> None:
    assert zero_cap_targets(_uc(expr)) == expected


@pytest.mark.parametrize(
    "expr",
    [
        f"-1 * {_ref('P')} >= -5",  # non-zero RHS: a positive cap
        f"{_ref('P')} >= 0",  # a lower bound, not a cap
        f"-1 * {_ref('P')} <= 0",  # idem
        f"{_ref('P')} - {_ref('Q')} <= 0",  # mixed signs
        f"{_ref('P')} + {_ref('Q', 'dn')} <= 0",  # mixed sides
        f'{_ref("P")} + generator("G").generation <= 0',  # dispatch term
        f'{_ref("P")} + decision_variable("D").value <= 0',  # DV term
        f"0 * {_ref('P')} <= 0",  # nothing live
        f"{_ref('P')}.x <= 0",  # unparseable
        'reserve_provision("P").ramp <= 0',  # not up / dn
        "sum(g in G) generator(g).generation <= 0",
    ],
)
def test_zero_cap_targets_rejects(expr: str) -> None:
    assert not zero_cap_targets(_uc(expr))


@pytest.mark.parametrize(
    "kw",
    [
        {"active": False},
        {"penalty": 1000.0},
        {"directive": ConstraintDirective(kind="reserve_prov_sum")},
        {"daily_sum": True},
        {"scope": "stage"},
        {"constraint_type": "energy"},
        {"rhs_profile": (0.0, 5.0)},
    ],
)
def test_zero_cap_targets_skips_non_exact_rows(kw: dict) -> None:
    assert not zero_cap_targets(_uc(f"{_ref('P')} <= 0", **kw))


def test_zero_cap_targets_all_zero_rhs_profile() -> None:
    uc = _uc(f"{_ref('P')} <= 0", rhs_profile=(0.0, 0.0))
    assert zero_cap_targets(uc) == (("P", "up"),)


# ── apply_provision_off_caps ──────────────────────────────────────────────


def _case(*ucs: UserConstraintSpec, n_days: int = 1) -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(bundle_name="t", n_days=n_days),
        reserve_provisions=(
            ReserveProvisionSpec(
                generator_name="G1",
                reserve_zones=("Z_UP",),
                urmax=50.0,
                name="P1",
            ),
            ReserveProvisionSpec(
                generator_name="G2",
                reserve_zones=("Z_UP",),
                urmax=40.0,
                urmax_profile=(30.0,) * 48,
                drmax=20.0,
                name="P2",
            ),
            ReserveProvisionSpec(generator_name="G3", reserve_zones=("Z_UP",)),
        ),
        user_constraints=ucs,
    )


def test_apply_native_sets_zero_caps_and_stubs() -> None:
    case = _case(
        _uc(f"-1 * {_ref('P1')} >= 0", name="OFF_1", description="d"),
        _uc(f"{_ref('P2', 'dn')} <= 0", name="OFF_2"),
        _uc(f"{_ref('provision_G3')} <= 0", name="OFF_3"),
        _uc(f"{_ref('P2')} >= 10", name="MIN_2"),
        _uc(f"{_ref('NOT_THERE')} <= 0", name="DANGLING"),
        n_days=2,
    )
    out = apply_provision_off_caps(case)
    provs = {p.name or p.generator_name: p for p in out.reserve_provisions}
    assert provs["P1"].urmax_profile == (0.0,) * 48  # n_days x 24
    assert provs["P1"].drmax_profile == ()
    assert provs["P2"].drmax_profile == (0.0,) * 48
    assert provs["P2"].urmax_profile == (30.0,) * 48  # up untouched
    assert provs["G3"].urmax_profile == (0.0,) * 48
    ucs = {u.name: u for u in out.user_constraints}
    for name in ("OFF_1", "OFF_2", "OFF_3"):
        assert ucs[name].active is False
        assert "--plexos-provision-off native" in ucs[name].description
    assert ucs["OFF_1"].description.startswith("d [")
    assert "urmax = 0 on 'P1'" in ucs["OFF_1"].description
    assert "drmax = 0 on 'P2'" in ucs["OFF_2"].description
    assert ucs["MIN_2"].active is None
    assert ucs["DANGLING"].active is None


def test_apply_keeps_existing_profile_length() -> None:
    out = apply_provision_off_caps(_case(_uc(f"{_ref('P2')} <= 0")))
    p2 = next(p for p in out.reserve_provisions if p.name == "P2")
    assert p2.urmax_profile == (0.0,) * 48


def test_apply_uc_mode_and_no_rows_are_identity() -> None:
    case = _case(_uc(f"{_ref('P1')} <= 0"))
    assert apply_provision_off_caps(case, "uc") is case
    plain = _case(_uc(f"{_ref('P1')} >= 3"))
    assert apply_provision_off_caps(plain) is plain


def test_apply_rejects_unknown_mode() -> None:
    with pytest.raises(ValueError, match="plexos-provision-off"):
        apply_provision_off_caps(_case(), "bogus")


def test_writer_emits_explicit_zero_cap() -> None:
    out = apply_provision_off_caps(_case(_uc(f"{_ref('P1')} <= 0")))
    rows = {r["name"]: r for r in build_reserve_provision_array(out.reserve_provisions)}
    assert rows["P1"]["urmax"] == [[0.0] * 24]
    # Without the pass the scalar cap is written.
    base = {
        r["name"]: r for r in build_reserve_provision_array(_case().reserve_provisions)
    }
    assert base["P1"]["urmax"] == 50.0


# ── CLI ───────────────────────────────────────────────────────────────────


def test_cli_default_and_choices() -> None:
    args = make_parser().parse_args(["bundle"])
    assert args.plexos_provision_off == PROVISION_OFF_MODES[0] == "native"
    args = make_parser().parse_args(["bundle", "--plexos-provision-off", "uc"])
    assert args.plexos_provision_off == "uc"
    with pytest.raises(SystemExit):
        make_parser().parse_args(["bundle", "--plexos-provision-off", "x"])


def _run_cli(out_dir: Path, *extra: str) -> tuple[dict, str]:
    main(
        [
            str(_BUNDLE),
            "-o",
            str(out_dir),
            "--horizon-mode",
            "hourly",
            "--horizon-days",
            "1",
            "--lp-relax",
            "--no-check",
            "--source-profile",
            "none",
            *extra,
        ]
    )
    # The output dir also holds the case credential (*.cred.json) and the
    # provenance / manifest JSON: pick the planning by its content.
    plannings = [
        doc
        for path in sorted(out_dir.glob("*.json"))
        if not path.name.endswith(".cred.json")
        and isinstance(doc := json.loads(path.read_text()), dict)
        and "system" in doc
        and "simulation" in doc
    ]
    assert len(plannings) == 1, sorted(p.name for p in out_dir.glob("*.json"))
    text = "\n".join(p.read_text() for p in sorted(out_dir.glob("uc_*.pampl")))
    return plannings[0], text


@pytest.mark.integration
def test_cli_end_to_end_native_vs_uc(tmp_path: Path) -> None:
    """Full CLI on the synthetic fixture: both modes, same other output."""
    keep = ("--plexos-reserve-ucs", "keep")  # show the reserve rows
    native, native_text = _run_cli(tmp_path / "native", *keep)
    legacy, legacy_text = _run_cli(
        tmp_path / "uc", "--plexos-provision-off", "uc", *keep
    )
    assert "inactive constraint CTFOFF_GAS" in native_text
    assert "inactive constraint CTFOFF_GAS" not in legacy_text
    assert "constraint CTFOFF_GAS" in legacy_text

    def _gas(planning: dict) -> dict:
        return {
            p["name"]: p.get("urmax")
            for p in planning["system"]["reserve_provision_array"]
            if p["generator"] == "GAS"
        }

    changed = {
        name for name, cap in _gas(native).items() if cap != _gas(legacy).get(name)
    }
    assert len(changed) == 1
    assert _gas(native)[changed.pop()] == [[0.0] * 24]
    # Everything but the GAS cap and the stub is identical.
    for key in ("generator_array", "battery_array", "reserve_zone_array"):
        assert native["system"].get(key) == legacy["system"].get(key)
