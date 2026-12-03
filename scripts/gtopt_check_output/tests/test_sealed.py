# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the sealed-output reader of gtopt_check_output."""

from __future__ import annotations

import io
import json
import os
from pathlib import Path

import pandas as pd
import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.parquet as pq
import pytest

from gtopt_check_output import _sealed
from gtopt_check_output._checks import Finding, OutputReport, _StepRunner
from gtopt_check_output._reader import open_dataset, read_table
from gtopt_check_output.tests import sealed_helpers as sh
from gtopt_shared import sealed_file as sf

FRAME = pd.DataFrame({"block": [1, 2], "uid:1": [1.5, -2.5]})


@pytest.fixture(autouse=True)
def _no_env_key(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(_sealed.KEY_FILE_ENV, raising=False)


def _parquet_bytes() -> bytes:
    buf = io.BytesIO()
    FRAME.to_parquet(buf, index=False)
    return buf.getvalue()


def _csv_bytes() -> bytes:
    return FRAME.to_csv(index=False).encode("utf-8")


def _sealed_file(root: Path, rel: str, data: bytes, pk: bytes) -> Path:
    path = root / (rel + ".gtseal")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(sf.seal(data, f"output:{rel}", [pk]))
    return path


# ── the reader helper ────────────────────────────────────────────────


@pytest.mark.parametrize(
    ("rel", "data"),
    [
        ("Bus/balance_dual.parquet/scene=1/phase=2/part.parquet", _parquet_bytes()),
        ("Bus/balance_dual_s1_p2.csv", _csv_bytes()),
    ],
)
def test_read_output_file_plain_and_sealed(
    tmp_path: Path, rel: str, data: bytes
) -> None:
    plain = tmp_path / "plain" / rel
    plain.parent.mkdir(parents=True)
    plain.write_bytes(data)
    table = _sealed.read_output_file(plain, root=tmp_path / "plain")
    assert table.column("uid:1").to_pylist() == [1.5, -2.5]

    sk = sf.generate_secret_key()
    root = tmp_path / "sealed"
    path = _sealed_file(root, rel, data, sf.public_key_of(sk))
    table = _sealed.read_output_file(path, root=root, key=sk)
    assert table.column("uid:1").to_pylist() == [1.5, -2.5]


def test_read_output_file_compressed_csv(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    sink = pa.BufferOutputStream()
    with pa.CompressedOutputStream(sink, "zstd") as out:
        out.write(_csv_bytes())
    rel = "Line/flow_sol_s0_p0.csv.zst"
    path = _sealed_file(
        tmp_path, rel, sink.getvalue().to_pybytes(), sf.public_key_of(sk)
    )
    table = _sealed.read_output_file(path, root=tmp_path, key=sk)
    assert table.num_rows == 2


def test_read_output_file_wrong_key_no_key_role(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    rel = "Bus/balance_dual.parquet/scene=0/phase=0/part.parquet"
    path = _sealed_file(tmp_path, rel, _parquet_bytes(), sf.public_key_of(sk))
    with pytest.raises(sf.SealError, match="no --decrypt-key-file"):
        _sealed.read_output_file(path, root=tmp_path)
    with pytest.raises(sf.SealError, match="not sealed to this key") as exc:
        _sealed.read_output_file(path, root=tmp_path, key=sf.generate_secret_key())
    assert exc.value.__cause__ is None or isinstance(exc.value.__cause__, sf.SealError)
    # Moved under another name: the role no longer matches.
    moved = tmp_path / "Bus" / "other.parquet.gtseal"
    moved.write_bytes(path.read_bytes())
    with pytest.raises(sf.SealError, match="role mismatch"):
        _sealed.read_output_file(moved, root=tmp_path, key=sk)


def test_read_output_file_bad_plaintext_names_class_only(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    rel = "Bus/x.parquet"
    path = _sealed_file(tmp_path, rel, b"secret-row,1,2\n", sf.public_key_of(sk))
    with pytest.raises(sf.SealError) as exc:
        _sealed.read_output_file(path, root=tmp_path, key=sk)
    assert "secret-row" not in str(exc.value)
    assert "not a valid table" in str(exc.value)


def test_output_role(tmp_path: Path) -> None:
    path = tmp_path / "A" / "b.parquet.gtseal"
    assert _sealed.output_role(path, tmp_path) == "output:A/b.parquet"
    assert _sealed.output_role(path, None).endswith("A/b.parquet")
    assert _sealed.output_role(path, tmp_path / "elsewhere") == "output:b.parquet"


# ── streams through open_dataset / read_table ────────────────────────


def _hive(root: Path, stem: str, sk: bytes | None) -> None:
    for scene, phase in ((0, 0), (0, 1)):
        rel = f"{stem}.parquet/scene={scene}/phase={phase}/part.parquet"
        data = _parquet_bytes()
        if sk is None:
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        else:
            _sealed_file(root, rel, data, sf.public_key_of(sk))


def test_open_dataset_sealed_matches_plaintext(tmp_path: Path) -> None:
    plain, sealed = tmp_path / "p", tmp_path / "s"
    sk = sf.generate_secret_key()
    _hive(plain, "Bus/balance_dual", None)
    _hive(sealed, "Bus/balance_dual", sk)
    ref = open_dataset(plain, "Bus/balance_dual")
    ctx = _sealed.SealedContext(results_dir=sealed, key=sk)
    with _sealed.using(ctx):
        mem = open_dataset(sealed, "Bus/balance_dual")
        frame = read_table(sealed, "Bus/balance_dual")
    assert ref is not None and mem is not None and frame is not None
    assert set(mem.schema.names) == set(ref.schema.names)
    keys_ref = sorted(str(f.partition_expression) for f in ref.get_fragments())
    keys_mem = sorted(str(f.partition_expression) for f in mem.get_fragments())
    assert keys_ref == keys_mem
    assert sorted(mem.to_table().column("uid:1").to_pylist()) == sorted(
        ref.to_table().column("uid:1").to_pylist()
    )
    batches = list(mem.scanner(columns=["uid:1", "phase"]).to_batches())
    assert sum(b.num_rows for b in batches) == 4
    assert mem.scanner().to_table().num_rows == 4
    frag = mem.get_fragments()[0]
    assert frag.to_table().num_rows == 2
    assert frag.path.endswith(".gtseal")
    assert len(frame) == 4
    assert ctx.decrypted == {"": {"Bus/balance_dual"}}


def test_mem_dataset_fills_missing_columns() -> None:
    a = pa.table({"block": [1], "uid:1": [1.0]})
    b = pa.table({"block": [2], "uid:2": [2.0]})
    mem = _sealed.MemDataset([("a", a, {"scene": 0}), ("b", b, {"scene": 1})])
    table = mem.to_table(["uid:1", "uid:2", "scene"])
    assert table.column("uid:1").to_pylist() == [1.0, None]
    assert table.column("scene").to_pylist() == [0, 1]
    assert len(mem.to_batches()) == 2
    unpart = _sealed.MemDataset([("c", a, {})])
    assert str(unpart.get_fragments()[0].partition_expression) == "true"


def test_open_dataset_without_key_records_skip(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    _hive(tmp_path, "ReserveZone/urequirement_dual", sk)
    ctx = _sealed.SealedContext(results_dir=tmp_path)
    with _sealed.using(ctx), ctx.in_step("negative_duals"):
        assert open_dataset(tmp_path, "ReserveZone/urequirement_dual") is None
        assert read_table(tmp_path, "ReserveZone/urequirement_dual") is None
    entry = ctx.unavailable["ReserveZone/urequirement_dual"]
    assert entry.reason == _sealed.REASON_NO_KEY
    assert entry.steps == {"negative_duals"}
    assert entry.files[0].endswith("part.parquet.gtseal")
    assert ctx.step == ""


def test_open_dataset_wrong_key_records_reason(tmp_path: Path) -> None:
    _hive(tmp_path, "Bus/balance_dual", sf.generate_secret_key())
    ctx = _sealed.SealedContext(results_dir=tmp_path, key=sf.generate_secret_key())
    with _sealed.using(ctx):
        assert open_dataset(tmp_path, "Bus/balance_dual") is None
    reason = ctx.unavailable["Bus/balance_dual"].reason
    assert reason.startswith("cannot decrypt: not sealed to this key")


def test_stream_files_layouts(tmp_path: Path) -> None:
    pk = sf.public_key_of(sf.generate_secret_key())
    assert _sealed.stream_files(tmp_path, "A/x") is None
    _sealed_file(tmp_path, "A/x.parquet", _parquet_bytes(), pk)
    _sealed_file(tmp_path, "A/y_s0_p0.csv", _csv_bytes(), pk)
    _sealed_file(tmp_path, "A/z.csv", _csv_bytes(), pk)
    (tmp_path / "A" / "w.parquet").mkdir()
    (tmp_path / "A" / "w.parquet" / "part.parquet").write_bytes(_parquet_bytes())
    (tmp_path / "A" / "e.parquet").mkdir()
    assert _sealed.stream_files(tmp_path, "A/x") == [tmp_path / "A/x.parquet.gtseal"]
    assert _sealed.stream_present(tmp_path, "A/y")
    assert _sealed.stream_present(tmp_path, "A/z")
    assert _sealed.stream_files(tmp_path, "A/w") is None
    assert _sealed.stream_files(tmp_path, "A/e") is None


# ── classification, detection, keys ──────────────────────────────────


@pytest.mark.parametrize(
    ("stem", "publish", "expected"),
    [
        ("Bus/balance_dual", False, False),
        ("Line/thermalp_dual", False, False),
        ("Line/flow_cost", False, True),
        ("Generator/generation_cost", False, True),
        ("ReserveZone/urequirement_dual", False, True),
        ("ReserveZone/urequirement_dual", True, False),
        ("ReserveProvision/up_dual", True, True),
        ("ReserveMarket/payment_sol", False, True),
        ("ReserveMarket/clearing_price_sol", False, True),
        ("ReserveMarket/clearing_price_sol", True, False),
        ("ReserveMarket/award_sol", False, False),
        ("Generator/generation_sol", False, False),
        ("L1_x/Battery/energy_dual", False, True),
        ("solution", False, False),
    ],
)
def test_price_revealing(stem: str, publish: bool, expected: bool) -> None:
    assert _sealed.price_revealing(stem, publish) is expected


def test_detect_confidential(tmp_path: Path) -> None:
    sh.write_run(tmp_path)
    info = _sealed.detect_confidential(tmp_path, sh.planning())
    assert not info.confidential and not info.encrypt_outputs

    sh.write_run(tmp_path, confidential=True)
    info = _sealed.detect_confidential(
        tmp_path,
        {
            "options": {
                "integrity_options": {"confidential_audit": "omit"},
                "reserve_market_options": {"publish_requirement_dual": True},
            }
        },
    )
    assert info.confidential and info.audit_omit and info.publish_requirement_dual
    assert not info.encrypt_outputs
    assert "obj_value" in info.evidence

    pk = sf.public_key_of(sf.generate_secret_key())
    sh.seal_streams(tmp_path, None, [pk])
    info = _sealed.detect_confidential(tmp_path, {})
    assert info.encrypt_outputs
    assert "sealed public streams" in info.evidence


def test_detect_confidential_manifest_and_bad_solution(tmp_path: Path) -> None:
    (tmp_path / "solution.csv").write_bytes(b"\xff\xfe")
    (tmp_path / "gtopt_manifest.json").write_text(
        json.dumps({"inputs": [{"variant": "parquet+gtseal:abcd"}]}), encoding="utf-8"
    )
    info = _sealed.detect_confidential(tmp_path, {"options": None})
    assert info.confidential
    assert info.evidence == "manifest lists sealed inputs"
    (tmp_path / "gtopt_manifest.json").write_bytes(b"\xff")
    (tmp_path / "solution.csv").write_text("scene\n0\n", encoding="utf-8")
    assert not _sealed.detect_confidential(tmp_path, {}).confidential


def test_note_missing_only_when_omitted(tmp_path: Path) -> None:
    ctx = _sealed.SealedContext(
        results_dir=tmp_path,
        info=_sealed.ConfidentialInfo(confidential=True, audit_omit=True),
    )
    with _sealed.using(ctx):
        assert open_dataset(tmp_path, "ReserveZone/urequirement_dual") is None
        assert open_dataset(tmp_path, "Bus/balance_dual") is None
    assert set(ctx.unavailable) == {"ReserveZone/urequirement_dual"}
    assert ctx.unavailable_reason("ReserveZone/urequirement_dual") == (
        _sealed.REASON_OMITTED
    )
    assert ctx.unavailable_reason("Bus/balance_dual") is None


def test_key_file_sources(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(_sealed.KEY_FILE_ENV, raising=False)
    assert _sealed.key_file_from(None) is None
    monkeypatch.setenv(_sealed.KEY_FILE_ENV, " /k ")
    assert _sealed.key_file_from(None) == "/k"
    assert _sealed.key_file_from(tmp_path / "a") == str(tmp_path / "a")


def test_load_key_errors_carry_no_key(tmp_path: Path) -> None:
    sk, path = sh.make_key(tmp_path)
    assert _sealed.load_key(path) == sk
    os.chmod(path, 0o644)
    with pytest.raises(_sealed.KeyFileError, match="chmod 600") as exc:
        _sealed.load_key(path)
    assert sf.format_secret_key(sk).split(":")[1][:20] not in str(exc.value)
    link = tmp_path / "link.key"
    link.symlink_to(path)
    with pytest.raises(_sealed.KeyFileError, match="symlink"):
        _sealed.load_key(link)


def test_check_key_matches(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    assert _sealed.check_key_matches(tmp_path, sk) is None
    _hive(tmp_path, "Bus/balance_dual", sk)
    assert _sealed.first_sealed_output(tmp_path) is not None
    assert _sealed.check_key_matches(tmp_path, sk) is None
    other = sf.generate_secret_key()
    msg = _sealed.check_key_matches(tmp_path, other)
    assert msg is not None and _sealed.key_id_of(other) in msg
    (tmp_path / "bad.json.gtseal").write_bytes(b"GTSEAL\x00\x01junk")
    assert "not a valid sealed file" in (_sealed.check_key_matches(tmp_path, sk) or "")


def test_load_planning_file(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    pk = sf.public_key_of(sk)
    res = tmp_path / "out"
    res.mkdir()
    (res / "planning.json").write_text('{"a": 1}', encoding="utf-8")
    sh.seal_file(res / "planning.json", res, [pk])
    assert _sealed.load_planning_file(res / "planning.json", res, sk) == {"a": 1}
    with pytest.raises(sf.SealError, match="no --decrypt-key-file"):
        _sealed.load_planning_file(res / "planning.json", res, None)
    case = tmp_path / "case.json"
    case.write_bytes(sf.seal(b'{"b": 2}', "planning:case.json", [pk]))
    assert _sealed.load_planning_file(case, res, sk) == {"b": 2}
    assert _sealed.load_planning_file(case, None, sk) == {"b": 2}
    plain = tmp_path / "p.json"
    plain.write_text('{"c": 3}', encoding="utf-8")
    assert _sealed.load_planning_file(plain, None, None) == {"c": 3}


def test_summary_recipients(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    reg_sk = sf.generate_secret_key()
    reg_pk = sf.public_key_of(reg_sk)
    assert _sealed.summary_recipients(tmp_path, sk, {}, [tmp_path]) is None
    rel = "Bus/x.parquet"
    _sealed_file(tmp_path, rel, _parquet_bytes(), sf.public_key_of(sk))
    assert _sealed.summary_recipients(tmp_path, sk, {}, []) == [sf.public_key_of(sk)]

    two = tmp_path / "two"
    (two / "Bus").mkdir(parents=True)
    (two / "Bus" / "x.parquet.gtseal").write_bytes(
        sf.seal(_parquet_bytes(), f"output:{rel}", [sf.public_key_of(sk), reg_pk])
    )
    plan = {"options": {"integrity_options": {"seal_recipients": ["reg.pub"]}}}
    assert _sealed.summary_recipients(two, sk, plan, [tmp_path]) is None
    (tmp_path / "reg.pub").write_text(sf.format_public_key(reg_pk), encoding="utf-8")
    assert _sealed.summary_recipients(two, sk, plan, [tmp_path]) == [
        sf.public_key_of(sk),
        reg_pk,
    ]
    (tmp_path / "bad.pub").write_text("nope", encoding="utf-8")
    bad = {
        "options": {
            "integrity_options": {"seal_recipients": [str(tmp_path / "bad.pub")]}
        }
    }
    assert _sealed.summary_recipients(two, sk, bad, []) is None
    (two / "Bus" / "x.parquet.gtseal").write_bytes(b"GTSEAL\x00\x01junk")
    assert _sealed.summary_recipients(two, sk, plan, [tmp_path]) is None


def test_write_sealed_json_overwrites(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    pk = sf.public_key_of(sk)
    path = tmp_path / "s.json"
    for n in (1, 2):
        target = _sealed.write_sealed_json(
            path, _sealed.to_json_text({"n": n}), "output:s.json", [pk]
        )
    assert target.name == "s.json.gtseal"
    assert oct(target.stat().st_mode & 0o777) == "0o600"
    data = json.loads(sf.open_sealed(target.read_bytes(), sk, "output:s.json"))
    assert data == {"n": 2}


# ── redaction of the checks that read a sealed price ─────────────────


def test_step_runner_redacts_values_from_sealed_prices(tmp_path: Path) -> None:
    sk = sf.generate_secret_key()
    rel = "ReservoirSeepage/seepage_dual.parquet/scene=0/phase=0/part.parquet"
    buf = io.BytesIO()
    pd.DataFrame({"block": [1], "uid:1": [sh.SENTINEL]}).to_parquet(buf, index=False)
    _sealed_file(tmp_path, rel, buf.getvalue(), sf.public_key_of(sk))
    ctx = _sealed.SealedContext(
        results_dir=tmp_path,
        key=sk,
        info=_sealed.ConfidentialInfo(confidential=True),
    )

    def _leaky() -> tuple[list[Finding], dict]:
        ds = open_dataset(tmp_path, "ReservoirSeepage/seepage_dual")
        assert ds is not None
        value = ds.to_table().column("uid:1").to_pylist()[0]
        return (
            [
                Finding("seepage_floor", "INFO", f"dual {value}"),
                Finding("seepage_floor", "WARNING", f"max {value}"),
            ],
            {"max": value},
        )

    report = OutputReport()
    with _sealed.using(ctx):
        run = _StepRunner(report)
        run("seepage_floor", _leaky, indicator="seepage")
        run("plain", lambda: [Finding("plain", "INFO", "ok")])
        run.finish()
    text = " ".join(f.message for f in report.findings) + json.dumps(
        report.indicators, default=str
    )
    assert not sh.leaked(text)
    assert "seepage" not in report.indicators
    (red,) = [f for f in report.findings if f.check == "seepage_floor"]
    assert red.severity == "WARNING"
    assert "values redacted" in red.message
    assert report.indicators["sealed_outputs"]["redacted"] == {
        "seepage_floor": ["ReservoirSeepage/seepage_dual"]
    }
    # Outside confidential mode nothing is redacted.
    ctx.info.confidential = False
    assert not ctx.tainted("seepage_floor")
    # The attribution may read reserve duals: a yes / no signal only.
    ctx.info.confidential = True
    ctx.decrypted["negative_duals"] = {
        "ReserveZone/urequirement_dual",
        "Line/flow_cost",
        "Bus/balance_dual",
        "Generator/x_dual",
    }
    assert ctx.tainted("negative_duals") == ["Generator/x_dual"]


def test_step_runner_lists_many_files(tmp_path: Path) -> None:
    ctx = _sealed.SealedContext(results_dir=tmp_path)
    ctx.note_unavailable("A/x_dual", "r", [f"f{i}" for i in range(8)])
    report = OutputReport()
    with _sealed.using(ctx):
        _StepRunner(report).finish()
    (f,) = report.findings
    assert f.severity == "WARNING"
    assert "SKIPPED -: A/x_dual r [f0, f1, f2, f3, f4, ... (3 more)]" == f.message
    assert report.indicators["sealed_outputs"]["skipped"][0]["n_files"] == 8


def test_csv_reader_is_pyarrow(tmp_path: Path) -> None:
    """The CSV path parses with pyarrow (quoted fields, no hand-rolled split)."""
    sk = sf.generate_secret_key()
    data = b'block,"uid:1"\n1,"2.5"\n'
    path = _sealed_file(tmp_path, "A/q.csv", data, sf.public_key_of(sk))
    table = _sealed.read_output_file(path, root=tmp_path, key=sk)
    assert table.equals(pacsv.read_csv(pa.BufferReader(data)))
    assert pq is not None
