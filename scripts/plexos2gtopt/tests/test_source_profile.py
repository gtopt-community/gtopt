# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--source-profile {auto,cen,none}``: CEN detection, the cen defaults,
their precedence (explicit flags, ``--legacy-profile``) and the proof that a
non-CEN bundle converts byte-identically with ``auto`` and ``none``."""

from __future__ import annotations

import argparse
import json
import re
import logging
import lzma
import zipfile
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.cli_flags import DEFAULT_LIFT_LINE_CAPS_PLEXOS
from plexos2gtopt import _source_profile as sp
from plexos2gtopt import plexos2gtopt as p2g_module
from plexos2gtopt.main import main, make_parser
from plexos2gtopt.tests import horizon_fixture as fx

_MODEL_XML = (
    '<?xml version="1.0"?>\n<MasterDataSet>\n'
    "  <t_object><object_id>1</object_id><name>{name}</name></t_object>\n"
    "</MasterDataSet>\n"
)


def _args(argv: list[str]) -> argparse.Namespace:
    return make_parser().parse_args(argv)


# ---------------------------------------------------------------------------
# detection
# ---------------------------------------------------------------------------


def test_detect_cen_xml_in_directory(tmp_path: Path) -> None:
    (tmp_path / "DBSEN_PRGDIARIO.xml").write_text("<x/>")
    assert sp.detect_cen(tmp_path) == f"DBSEN_PRGDIARIO.xml in {tmp_path.name}"


def test_detect_cen_archive_in_directory(tmp_path: Path) -> None:
    (tmp_path / "notes.txt").write_text("")
    (tmp_path / "DATOS20260107.zip.xz").write_bytes(b"")
    assert (
        sp.detect_cen(tmp_path) == f"CEN bundle DATOS20260107.zip.xz in {tmp_path.name}"
    )


def test_detect_plain_directory_is_not_cen(tmp_path: Path) -> None:
    (tmp_path / "model.xml").write_text("<x/>")
    assert sp.detect_cen(tmp_path) is None


@pytest.mark.parametrize("name", ["DATOS20260107.zip", "PLEXOS20260107_02.zip"])
def test_detect_cen_archive_name(tmp_path: Path, name: str) -> None:
    path = tmp_path / name
    path.write_bytes(b"")
    assert sp.detect_cen(path) == f"CEN bundle {name} (holds DBSEN_PRGDIARIO.xml)"


def test_detect_zip_by_member(tmp_path: Path) -> None:
    path = tmp_path / "bundle.zip"
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("inner/DBSEN_PRGDIARIO.xml", "<x/>")
    assert sp.detect_cen(path) == "DBSEN_PRGDIARIO.xml inside bundle.zip"
    other = tmp_path / "other.zip"
    with zipfile.ZipFile(other, "w") as zf:
        zf.writestr("model.xml", "<x/>")
    assert sp.detect_cen(other) is None
    bad = tmp_path / "bad.zip"
    bad.write_bytes(b"not a zip")
    assert sp.detect_cen(bad) is None


@pytest.mark.parametrize("name", ["DBSEN_PRGDIARIO.xml", "DBSEN_PRGDIARIO.xml.xz"])
def test_detect_bare_cen_xml(tmp_path: Path, name: str) -> None:
    path = tmp_path / name
    path.write_bytes(b"")
    assert sp.detect_cen(path) == "XML database DBSEN_PRGDIARIO.xml"


def test_detect_model_in_bare_xml(tmp_path: Path) -> None:
    path = tmp_path / "synthetic.xml"
    path.write_text(_MODEL_XML.format(name="PRGdia_Synthetic_Model"))
    assert sp.detect_cen(path) == "Model PRGdia_Synthetic_Model in synthetic.xml"


def test_detect_model_in_xz_xml(tmp_path: Path) -> None:
    path = tmp_path / "synthetic.xml.xz"
    path.write_bytes(lzma.compress(_MODEL_XML.format(name="PRGdia_X").encode()))
    assert sp.detect_cen(path) == "Model PRGdia_X in synthetic.xml.xz"


def test_detect_model_across_chunk_boundary(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setattr(sp, "_SCAN_CHUNK", 7)
    path = tmp_path / "synthetic.xml"
    path.write_text(_MODEL_XML.format(name="PRGdia_Split"))
    assert sp.detect_cen(path) == "Model PRGdia_Split in synthetic.xml"


def test_detect_generic_xml_and_unreadable(tmp_path: Path) -> None:
    path = tmp_path / "synthetic.xml"
    path.write_text(_MODEL_XML.format(name="Base_Model"))
    assert sp.detect_cen(path) is None
    broken = tmp_path / "broken.xml.xz"
    broken.write_bytes(b"not xz")
    assert sp.detect_cen(broken) is None
    other = tmp_path / "data.csv"
    other.write_text("")
    assert sp.detect_cen(other) is None


def test_detect_missing_and_model_flag(tmp_path: Path) -> None:
    assert sp.detect_cen(None) is None
    assert sp.detect_cen(tmp_path / "missing") is None
    assert sp.detect_cen(None, "PRGdia_Any") == "--plexos-model PRGdia_Any"
    assert sp.detect_cen(None, "Other_Model") is None


def test_bundle_date(tmp_path: Path) -> None:
    assert sp.bundle_date(None) is None
    assert sp.bundle_date(tmp_path / "DATOS20260107.zip") == "2026-01-07"
    (tmp_path / "PLEXOS20251231.zip").write_bytes(b"")
    assert sp.bundle_date(tmp_path) == "2025-12-31"
    assert sp.bundle_date(tmp_path / "model.xml") is None


# ---------------------------------------------------------------------------
# line-lift tables
# ---------------------------------------------------------------------------


def test_shipped_cen_table() -> None:
    """The shipped table cites its source and its common list is the
    converter's curated default lift list."""
    table = sp.load_line_lifts()
    assert "public" in table["source"]
    assert table["source_url"].startswith("https://programa.coordinador.cl/")
    assert len(table["source_files"]) == len(table["per_case"])
    assert "solution" in table["derivation"]
    assert (
        table["date_range"] == sorted(table["per_case"])[:: len(table["per_case"]) - 1]
    )
    assert set(table["common"]) == set(DEFAULT_LIFT_LINE_CAPS_PLEXOS.split(","))
    assert set(table["common"]) <= set(table["union"])
    for names in table["per_case"].values():
        assert set(table["common"]) <= set(names) <= set(table["union"])


def test_line_lifts_for() -> None:
    table = {
        "common": ["a"],
        "union": ["a", "b", "c"],
        "per_case": {"2026-01-07": ["a", "b"]},
    }
    assert sp.line_lifts_for(table, "2026-01-07") == (
        ["a", "b"],
        "per_case[2026-01-07]",
    )
    assert sp.line_lifts_for(table, "2026-01-08") == (["a"], "common")
    assert sp.line_lifts_for(table, None, "case") == (["a"], "common")
    assert sp.line_lifts_for(table, "2026-01-07", "union") == (["a", "b", "c"], "union")
    assert sp.line_lifts_for({}, None, "common") == ([], "common")


@pytest.mark.parametrize(
    "payload",
    ["[]", '{"common": "a"}', '{"union": 3}', '{"per_case": []}'],
)
def test_load_line_lifts_rejects_bad_tables(tmp_path: Path, payload: str) -> None:
    path = tmp_path / "lifts.json"
    path.write_text(payload)
    with pytest.raises(ValueError, match="lifts.json"):
        sp.load_line_lifts(path)


# ---------------------------------------------------------------------------
# resolution
# ---------------------------------------------------------------------------


def _cen_dir(tmp_path: Path) -> Path:
    bundle = tmp_path / "bundle"
    bundle.mkdir()
    (bundle / "DBSEN_PRGDIARIO.xml").write_text("<x/>")
    return bundle


def _generic_xml(tmp_path: Path) -> Path:
    path = tmp_path / "synthetic.xml"
    path.write_text(_MODEL_XML.format(name="Base"))
    return path


def test_auto_detects_cen_and_applies_defaults(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    bundle = _cen_dir(tmp_path)
    args = _args([str(bundle)])
    with caplog.at_level(logging.INFO, logger=sp.__name__):
        res = sp.resolve_source_profile(args, bundle, argv=[str(bundle)])
    assert res.profile == "cen"
    assert res.reason == "detected: DBSEN_PRGDIARIO.xml in bundle"
    assert (
        "source profile: cen (detected: DBSEN_PRGDIARIO.xml in bundle)" in caplog.text
    )
    assert args.el0_lines == "extended"
    assert args.line_losses_mode == "tangent_signed_flow"
    assert args.line_losses_pwl == "mean_value"
    assert args.plexos_reserve_ucs == "drop"
    assert not args.pampl_uc_off
    assert args.reserve_model == "native"
    assert args.bess_reserve == "native"
    # no bundle date: the common list (== the generic default list)
    assert set(args.lift_line_caps.split(",")) == set(
        DEFAULT_LIFT_LINE_CAPS_PLEXOS.split(",")
    )
    assert res.line_lifts is not None
    assert res.line_lifts["list"] == "common"
    rec = res.as_dict()
    assert rec["profile"] == "cen"
    assert "el0_lines=extended" in rec["applied"]
    assert rec["line_lifts"]["file"].endswith("cen_line_lifts.json")
    # idempotent
    assert sp.resolve_source_profile(args, bundle, argv=[]) is res


def test_cen_profile_uses_the_day_list(tmp_path: Path) -> None:
    lifts = tmp_path / "lifts.json"
    lifts.write_text(
        json.dumps({"common": ["L1"], "per_case": {"2026-01-07": ["L1", "L2"]}})
    )
    bundle = tmp_path / "DATOS20260107.zip"
    bundle.write_bytes(b"")
    argv = [str(bundle), "--plexos-line-lifts", str(lifts)]
    args = _args(argv)
    res = sp.resolve_source_profile(args, bundle, argv=argv)
    assert res.profile == "cen"
    assert args.lift_line_caps == "L1,L2"
    assert res.line_lifts == {
        "file": str(lifts),
        "list": "per_case[2026-01-07]",
        "date": "2026-01-07",
        "lines": 2,
    }


def test_explicit_flags_win(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    argv = [
        str(bundle),
        "--el0-lines=enforced",
        "--line-losses-mode",
        "tangent_signed_flow",
        "--lift-line-caps",
        "L9",
    ]
    args = _args(argv)
    res = sp.resolve_source_profile(args, bundle, argv=argv)
    assert args.el0_lines == "enforced"
    assert args.line_losses_mode == "tangent_signed_flow"
    assert args.lift_line_caps == "L9"
    assert {"el0_lines", "line_losses_mode", "lift_line_caps"} <= set(res.kept)
    assert "plexos_reserve_ucs=drop" in res.applied


def test_line_lifts_none_disables_the_table(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    argv = [str(bundle), "--plexos-line-lifts", "none"]
    args = _args(argv)
    default = args.lift_line_caps
    res = sp.resolve_source_profile(args, bundle, argv=argv)
    assert res.profile == "cen"
    assert args.lift_line_caps == default
    assert res.line_lifts is None


def test_empty_table_list_changes_nothing(tmp_path: Path) -> None:
    lifts = tmp_path / "lifts.json"
    lifts.write_text("{}")
    bundle = _cen_dir(tmp_path)
    argv = [str(bundle), "--plexos-line-lifts", str(lifts)]
    args = _args(argv)
    default = args.lift_line_caps
    res = sp.resolve_source_profile(args, bundle, argv=argv)
    assert args.lift_line_caps == default
    assert res.line_lifts is None


def test_explicit_table_applies_without_profile(tmp_path: Path) -> None:
    lifts = tmp_path / "lifts.json"
    lifts.write_text(json.dumps({"common": ["L1"]}))
    path = _generic_xml(tmp_path)
    argv = [str(path), "--plexos-line-lifts", str(lifts)]
    args = _args(argv)
    res = sp.resolve_source_profile(args, path, argv=argv)
    assert res.profile == "none"
    assert args.lift_line_caps == "L1"
    assert args.el0_lines == "enforced"


@pytest.mark.parametrize(
    ("extra", "profile", "reason"),
    [
        ([], "none", "no CEN signal in the input"),
        (["--source-profile", "none"], "none", "--source-profile none"),
        (["--source-profile", "cen"], "cen", "--source-profile cen"),
        (["--operator", "none"], "none", "--operator none"),
        (["--operator", "cen"], "cen", "--operator cen"),
    ],
)
def test_profile_choice(
    tmp_path: Path, extra: list[str], profile: str, reason: str
) -> None:
    path = _generic_xml(tmp_path)
    argv = [str(path), *extra]
    args = _args(argv)
    before = vars(_args(argv))
    res = sp.resolve_source_profile(args, path, argv=argv)
    assert (res.profile, res.reason) == (profile, reason)
    if profile == "none":
        after = dict(vars(args))
        after.pop("source_profile_resolution")
        assert after == before


def test_gtopt2plexos_export_is_not_cen(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    (bundle / sp.GTOPT_EXPORT_MARKER).write_text("{}")
    res = sp.resolve_source_profile(_args([str(bundle)]), bundle, argv=[])
    assert (res.profile, res.reason) == (
        "none",
        "gtopt2plexos export (gtopt2plexos.json)",
    )


def test_operator_none_beats_detection(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    argv = [str(bundle), "--operator", "none"]
    res = sp.resolve_source_profile(_args(argv), bundle, argv=argv)
    assert res.profile == "none"


def test_legacy_profile_wins_over_auto(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    bundle = _cen_dir(tmp_path)
    args = _args([str(bundle)])
    args.legacy_profile = "cen"
    with caplog.at_level(logging.INFO, logger=sp.__name__):
        res = sp.resolve_source_profile(args, bundle, argv=[])
    assert res.profile == "none"
    assert "source profile: none (overridden by --legacy-profile cen)" in caplog.text
    assert res.applied == []


def test_legacy_profile_with_explicit_cen_is_an_error(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    args = _args([str(bundle), "--source-profile", "cen"])
    args.legacy_profile = "cen"
    with pytest.raises(ValueError, match="contradict"):
        sp.resolve_source_profile(args, bundle, argv=[])


def test_argv_defaults_to_sys_argv(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    bundle = _cen_dir(tmp_path)
    monkeypatch.setattr("sys.argv", ["plexos2gtopt", "--el0-lines", "strict"])
    args = _args([str(bundle), "--el0-lines", "strict"])
    res = sp.resolve_source_profile(args, bundle)
    assert args.el0_lines == "strict"
    assert "el0_lines" in res.kept


def test_help_lists_the_profile() -> None:
    text = " ".join(make_parser().format_help().split())
    assert "--source-profile {auto,cen,none}" in text
    assert "el0_lines=extended" in text or "--el0-lines extended" in text
    assert "--plexos-line-lifts FILE|none" in text


# ---------------------------------------------------------------------------
# end to end (main)
# ---------------------------------------------------------------------------

_BASE = ["--no-check", "--horizon-mode", "hourly", "--horizon-days", "1", "--lp-relax"]
#: Files that record the CLI itself (args, provenance) and differ by design.
_RUN_RECORDS = {"plexos2gtopt_state.json", "README.md"}


def _convert(
    monkeypatch: pytest.MonkeyPatch, bundle: Path, out: Path, extra: list[str]
) -> dict[str, bytes]:
    """Run main(); return ``{relative path: bytes}`` of the output."""
    # keep the run registry out of the real home
    monkeypatch.setattr(
        p2g_module, "PLEXOS_RUN_REGISTRY", out.parent / f"{out.name}.runs.jsonl"
    )
    for var in ("GTOPT_EL0_LINES", "GTOPT_LIFT_LINE_CAPS"):
        monkeypatch.setenv(var, "")
        monkeypatch.delenv(var)
    try:
        main([str(bundle), "-o", str(out), *_BASE, *extra])
    except SystemExit as exc:
        assert not exc.code
    files: dict[str, bytes] = {}
    for path in sorted(out.rglob("*")):
        if path.is_file() and path.name not in _RUN_RECORDS:
            files[str(path.relative_to(out))] = path.read_bytes()
    return files


def _provenance(files: dict[str, bytes]) -> dict[str, Any]:
    (key,) = [k for k in files if k.endswith(".provenance.json")]
    return dict(json.loads(files[key]))


def _scrub_records(node: Any) -> Any:
    """Drop the run-record entries, the digest over them and the clock."""
    if isinstance(node, dict):
        return {
            k: _scrub_records(v)
            for k, v in node.items()
            if k not in ("inputs_digest", "created_at")
        }
    if isinstance(node, list):
        records = (".provenance.json", *_RUN_RECORDS)
        return [
            _scrub_records(v)
            for v in node
            if not (
                isinstance(v, dict)
                and str(v.get("name", v.get("path", ""))).endswith(records)
            )
        ]
    return node


def _same_output(a: dict[str, bytes], b: dict[str, bytes]) -> None:
    """Byte-identical outputs, except the source_profile provenance record."""
    assert sorted(a) == sorted(b)
    for key, data in a.items():
        if key == "SHA256SUMS":
            # the checksums of the run records (and of the credential, which
            # carries a creation time) differ with them
            skip = tuple(
                n.encode() for n in (".provenance.json", ".cred.json", *_RUN_RECORDS)
            )
            la = [ln for ln in data.splitlines() if not ln.endswith(skip)]
            lb = [ln for ln in b[key].splitlines() if not ln.endswith(skip)]
            assert la == lb, key
        elif key.endswith(".cred.json"):
            assert _scrub_records(json.loads(data)) == _scrub_records(
                json.loads(b[key])
            ), key
        elif key.endswith(".provenance.json"):
            pa, pb = json.loads(data), json.loads(b[key])
            pa.pop("source_profile", None)
            pb.pop("source_profile", None)
            assert pa == pb, key
        else:
            assert data == b[key], key


def test_non_cen_bundle_is_identical_with_auto_and_none(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A non-CEN bundle (bare XML of another name, no PRGdia_ Model)."""
    src = fx.write_bundle(tmp_path / "src")
    (src / "DBSEN_PRGDIARIO.xml").rename(src / "synthetic_system.xml")
    xml = src / "synthetic_system.xml"
    assert sp.detect_cen(xml) is None
    auto = _convert(monkeypatch, xml, tmp_path / "a" / "out", [])
    none = _convert(
        monkeypatch, xml, tmp_path / "b" / "out", ["--source-profile", "none"]
    )
    _same_output(auto, none)
    prov = _provenance(auto)
    assert prov["source_profile"]["profile"] == "none"
    assert prov["source_profile"]["applied"] == []


def test_cen_bundle_gets_the_fixes(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    bundle = fx.write_bundle(tmp_path / "bundle")
    auto = _convert(monkeypatch, bundle, tmp_path / "a" / "out", [])
    none = _convert(
        monkeypatch, bundle, tmp_path / "b" / "out", ["--source-profile", "none"]
    )
    p_auto, p_none = _provenance(auto), _provenance(none)
    assert p_auto["source_profile"]["profile"] == "cen"
    assert p_auto["source_profile"]["reason"].startswith("detected: ")
    assert p_auto["el0_lines"] == "extended"
    assert p_none["el0_lines"] == "strict"
    assert p_none["source_profile"]["profile"] == "none"
    case_key = f"{bundle.name}.json"
    model = json.loads(auto[case_key])["options"]["model_options"]
    assert model["line_losses_mode"] == "tangent_signed_flow"
    assert model["line_losses_pwl"] == "mean_value"
    assert model["line_losses_secant_nodes"] == "quadratic"
    none_model = json.loads(none[case_key])["options"]["model_options"]
    assert none_model["line_losses_mode"] == "tangent_signed_flow"
    assert none_model["line_losses_pwl"] == "mean_value"
    assert "line_losses_pwl=mean_value" in p_auto["source_profile"]["applied"]
    assert p_auto["plexos_loss_model"]["gtopt_line_losses_pwl"] == "mean_value"
    assert p_none["plexos_loss_model"]["gtopt_line_losses_pwl"] == "mean_value"


def test_legacy_profile_output_is_unchanged(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """``--legacy-profile cen`` on a CEN bundle: the source-profile layer is
    a no-op (same output as with the layer forced off)."""
    bundle = fx.write_bundle(tmp_path / "bundle")
    legacy = ["--legacy-profile", "cen"]
    with_layer = _convert(monkeypatch, bundle, tmp_path / "a" / "out", legacy)
    forced_off = _convert(
        monkeypatch,
        bundle,
        tmp_path / "b" / "out",
        [*legacy, "--source-profile", "none"],
    )
    _same_output(with_layer, forced_off)
    prov = _provenance(with_layer)["source_profile"]
    assert prov["reason"] == "overridden by --legacy-profile cen"


def test_main_rejects_cen_with_legacy(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    bundle = _cen_dir(tmp_path)
    with pytest.raises(SystemExit) as exc:
        main([str(bundle), "--source-profile", "cen", "--plexos-legacy"])
    assert exc.value.code == 2
    assert "contradict" in capsys.readouterr().err


# ---------------------------------------------------------------------------
# reserves under cen: PLEXOS reserve rows out, gtopt native reserves in
# ---------------------------------------------------------------------------

_NATIVE_RESERVE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"


def test_reserves_toggle_needs_the_option(tmp_path: Path) -> None:
    """``--reserves`` is set only by a converter that has the option."""
    bundle = _cen_dir(tmp_path)
    args = _args([str(bundle)])
    # Model a converter without --reserves (this one has it).
    if hasattr(args, "reserves"):
        delattr(args, "reserves")
    res = sp.resolve_source_profile(args, bundle, argv=[])
    assert not hasattr(args, "reserves")
    assert not any(a.startswith("reserves=") for a in res.applied)


def test_reserves_forced_to_keep(tmp_path: Path) -> None:
    bundle = _cen_dir(tmp_path)
    args = _args([str(bundle)])
    args.reserves = "off"  # an inherited value, not typed: the profile wins
    res = sp.resolve_source_profile(args, bundle, argv=[])
    assert args.reserves == "keep"
    assert "reserves=keep" in res.applied
    assert res.warnings == []


@pytest.mark.parametrize(
    ("argv", "dest", "value", "text"),
    [
        (["--reserves", "off"], "reserves", "off", "--reserves off"),
        (["--reserve-model", "uc"], "reserve_model", "uc", "--reserve-model uc"),
        (
            ["--plexos-reserve-ucs", "keep"],
            "plexos_reserve_ucs",
            "keep",
            "--plexos-reserve-ucs keep",
        ),
    ],
)
def test_explicit_reserve_undo_is_warned(
    tmp_path: Path,
    caplog: pytest.LogCaptureFixture,
    argv: list[str],
    dest: str,
    value: str,
    text: str,
) -> None:
    bundle = _cen_dir(tmp_path)
    args = _args([str(bundle)])
    setattr(args, dest, value)
    with caplog.at_level(logging.WARNING, logger=sp.__name__):
        res = sp.resolve_source_profile(args, bundle, argv=argv)
    assert getattr(args, dest) == value
    assert dest in res.kept
    assert any(
        r.levelno == logging.WARNING and text in r.message for r in caplog.records
    )
    assert res.as_dict()["warnings"] == res.warnings


@pytest.mark.parametrize("off", ["operational", "reserve,security"])
def test_explicit_uc_off_composes_with_reserve_drop(tmp_path: Path, off: str) -> None:
    """--pampl-uc-off no longer disables --plexos-reserve-ucs drop, so a
    list without 'reserve' is not warned about."""
    bundle = _cen_dir(tmp_path)
    argv = [str(bundle), "--pampl-uc-off", off]
    args = _args(argv)
    res = sp.resolve_source_profile(args, bundle, argv=argv)
    assert args.pampl_uc_off == off
    assert args.plexos_reserve_ucs == "drop"
    assert not res.warnings


def test_cen_reserves_are_native_only(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """A CEN-looking bundle with CPF regressions and CSF/CTF rows: under the
    detected cen profile there are native ReserveZones with requirements and
    no PLEXOS reserve-family user constraint left (PAMPL or JSON); the
    generic conversion keeps those rows."""
    from plexos2gtopt.uc_families import uc_family  # noqa: PLC0415

    def _run(tag: str, extra: list[str]) -> tuple[dict[str, Any], Path]:
        out = tmp_path / tag
        _convert(monkeypatch, _NATIVE_RESERVE, out, extra)
        return json.loads((out / "native_reserve.json").read_text())["system"], out

    cen, cen_out = _run("cen", [])
    zones = cen.get("reserve_zone_array", [])
    with_req = [
        z["name"]
        for z in zones
        if any(k in z for k in ("urreq", "drreq", "urreq_planes", "drreq_planes"))
    ]
    assert with_req, "no native ReserveZone with a requirement"
    # No PLEXOS reserve-family row is left (--plexos-reserve-ucs drop), and
    # the native model writes none of its own without a requirement cost.
    pampl = cen_out / "uc_reserve.pampl"
    left = set(
        re.findall(r"(?m)^(?:inactive )?constraint (\w+)", pampl.read_text())
        if pampl.exists()
        else ()
    ) | {
        u["name"]
        for u in cen.get("user_constraint_array", [])
        if uc_family(u["name"]) == "reserve"
    }
    assert not left, sorted(left)

    generic, generic_out = _run("none", ["--source-profile", "none"])
    assert {z["name"] for z in generic["reserve_zone_array"]} == {
        z["name"] for z in zones
    }
    assert not (generic_out / "uc_reserve.pampl").exists()

    # --reserve-requirement-cost plexos: only the native cost links.
    _, priced_out = _run("priced", ["--reserve-requirement-cost", "plexos"])
    names = re.findall(
        r"(?m)^(?:inactive )?constraint (\w+)",
        (priced_out / "uc_reserve.pampl").read_text(),
    )
    assert names
    assert set(names) <= {f"{z['name']}_RequirementCost" for z in zones}
