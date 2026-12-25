# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for the synthetic área-típica VAD study (atd_data / atd_params /
atd_feeders / atd_study).  Synthetic fixtures only (atd_fixture.py)."""

from __future__ import annotations

import dataclasses
import io
import json
import zipfile
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import atd_data, atd_feeders, atd_params, atd_study, atd_vad
from opendss2gtopt.tests import atd_fixture as fx


@pytest.fixture(autouse=True)
def _explicit_gtopt_bin(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    """The runner is faked; an explicit GTOPT_BIN satisfies the closed lookup."""
    exe = tmp_path / "fake-gtopt"
    exe.write_text("#!/bin/sh\n", encoding="utf-8")
    exe.chmod(0o755)
    monkeypatch.setenv("GTOPT_BIN", str(exe))


@pytest.fixture(name="paths")
def _paths(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> dict[str, Path]:
    monkeypatch.setattr(atd_data, "pdf_text", fx.fake_pdf_text)
    return fx.make_data_dir(tmp_path / "data")


@pytest.fixture(name="p1")
def _p1(paths: dict[str, Path]) -> atd_params.ATDParams:
    return atd_params.derive_params(1, paths)


# --------------------------------------------------------------------------
# atd_data
# --------------------------------------------------------------------------
def test_numbers() -> None:
    assert atd_data.csv_number("58663,2") == pytest.approx(58663.2)
    assert atd_data.csv_number("1311.155") == pytest.approx(1311.155)
    assert atd_data.csv_number(" - ") == 0.0
    assert atd_data.cl_number("1.234.567,8") == pytest.approx(1234567.8)
    assert atd_data.cl_number("63,14%") == pytest.approx(63.14)
    assert atd_data.cl_number("-") == 0.0


def test_report_parsers() -> None:
    text = fx.report_text(1)
    tab = atd_data.parse_installations_table(text)
    assert len(tab) == len(atd_data.CUADRO_3_9_ROWS)
    assert tab[("AT", "A", "km")]["qty"] == pytest.approx(100.0)
    assert tab[("AT", "A", "km")]["vnr_clp"] == pytest.approx(1.0e8)
    lf = atd_data.parse_load_factor_params(text)
    assert lf["b0"] == pytest.approx(0.41)
    assert lf["mt_coinc_gx"] == pytest.approx(0.7594)
    bal = atd_data.parse_energy_balance(text)
    assert bal["at_input"]["energy_mwh"] == pytest.approx(14.0e6)
    assert bal["at_input"]["load_factor"] == pytest.approx(0.6314)
    assert "bt_line_losses" not in bal
    with pytest.raises(ValueError, match="Cuadro 3-9"):
        atd_data.parse_installations_table("nothing")
    short = "Cuadro 3-9: Costo de las Instalaciones para el año\n 11 Postes c/u 1 2\n"
    with pytest.raises(ValueError, match="rows"):
        atd_data.parse_installations_table(short)
    with pytest.raises(ValueError, match="3-1"):
        atd_data.parse_load_factor_params("x")
    with pytest.raises(ValueError, match="b1"):
        atd_data.parse_load_factor_params("Parámetros de factor de carga b0 0,4")
    no_coin = "Parámetros de factor de carga " + " ".join(
        f"{k} 0,1" for k in atd_data._LF_KEYS
    )
    with pytest.raises(ValueError, match="coincident"):
        atd_data.parse_load_factor_params(no_coin)
    with pytest.raises(ValueError, match="3-13"):
        atd_data.parse_energy_balance("x")
    with pytest.raises(ValueError, match="input rows"):
        atd_data.parse_energy_balance("Balance de Energía y Potencia año 2019\n")


def test_re908_parsers() -> None:
    text = fx.re908_text()
    vnr = atd_data.parse_re908_vnr(text)
    assert sorted(vnr) == list(range(1, 13))
    assert vnr[9]["AT-A"] == pytest.approx(9.0e6)  # misprinted label "8"
    assert vnr[1]["total"] == pytest.approx(1.9e6)
    vad = atd_data.parse_re908_vad(text)
    assert vad[12]["VADAT"] == pytest.approx(20813.0)
    with pytest.raises(ValueError, match="not found"):
        atd_data.parse_re908_vnr(text, 2021)
    with pytest.raises(ValueError, match="ATD rows"):
        atd_data.parse_re908_vnr(
            text.split("Tabla Resumen", maxsplit=1)[0].rsplit("\n", 8)[0]
        )
    with pytest.raises(ValueError, match="summary"):
        atd_data.parse_re908_vad(text, 2021)


def test_spreadsheet_readers(paths: dict[str, Path]) -> None:
    a5 = atd_data.read_anexo5(paths["anexo5_dir"] / "Anexo 5-VAD ATD1.xlsx")
    assert a5["network"]["AT-A"]["vnr_base"] == pytest.approx(2.0e9)
    assert a5["kw"]["AT"] == pytest.approx(2500.0)
    assert a5["vad"]["VADAT"] == pytest.approx(20000.0)
    lens = atd_data.read_network_lengths(paths["lengths_xlsx"])
    assert lens[10][("MT", "S", "3ph")] == pytest.approx(100.0)
    kmkw = atd_data.read_km_kw(paths["atd_model_xlsm"])
    assert kmkw[34]["kw_at"] == pytest.approx(1000.0)
    cust = atd_data.read_customers(paths["eyp_csv"])
    assert cust[10]["customers_bt"] == pytest.approx(30002.0)
    assert cust[10]["customers_at"] == pytest.approx(20.0)
    assert cust[10]["primary_substations"] == 2.0
    inv = atd_data.read_inventory(paths["inventory"], [10])
    assert inv and all(r["empresa_id"] == 10 and r["estado"] == "A" for r in inv)


def test_inventory_xlsx(tmp_path: Path) -> None:
    paths = fx.make_data_dir(tmp_path / "d", parquet=False)
    assert paths["inventory"].suffix == ".xlsx"
    inv = atd_data.read_inventory(paths["inventory"], [34])
    assert inv and {r["empresa_id"] for r in inv} == {34}
    assert len(atd_data.read_inventory(paths["inventory"])) == 2 * len(inv)


def test_layouts(tmp_path: Path) -> None:
    flat = atd_data.default_paths(tmp_path)
    assert flat["inventory"] == tmp_path / "inventory.parquet"
    vad = tmp_path / "f" / "cne" / "vad"
    (vad / "x_it908").mkdir(parents=True)
    (vad / "x_it908" / "RE CNE N 908 Aprueba.pdf").write_bytes(b"")
    inv = tmp_path / "f" / "sec" / "inventario_vnr"
    inv.mkdir(parents=True)
    f = atd_data.default_paths(tmp_path / "f")
    assert f["re908_pdf"].name == "RE CNE N 908 Aprueba.pdf"
    assert f["inventory"].name == "inst_v2.xlsx"
    (inv / "inst_v2.parquet").write_bytes(b"")
    (vad / "x_it908" / "RE CNE N 908 Aprueba.pdf").unlink()
    f = atd_data.fuentes_paths(tmp_path / "f")
    assert f["inventory"].name == "inst_v2.parquet"
    assert f["re908_pdf"].name == "re908.pdf"
    assert f["eyp_csv"].name == "EyP2020.csv"


def _zip_bytes(members: dict[str, bytes]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for name, data in members.items():
            zf.writestr(name, data)
    return buf.getvalue()


def test_fetch_offline(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    inner = _zip_bytes({"Anexo 5-VAD ATD1.xlsx": b"x", "other.txt": b"y"})
    re908 = _zip_bytes(
        {
            "dir/": b"",
            "__MACOSX/._a": b"",
            "Anexo cálculo VAD.zip": inner,
            "RE CNE N 908 Aprueba.pdf": b"%PDF",
        }
    )
    reports = _zip_bytes({"Informe VAD-ATD1.pdf": b"%PDF"})
    calls: list[str] = []

    def download(url: str, dest: Path) -> None:
        calls.append(url)
        dest.parent.mkdir(parents=True, exist_ok=True)
        data = re908 if "908" in url and url.endswith(".zip") else reports
        dest.write_bytes(data if url.endswith(".zip") else b"%PDF")

    def extract(url: str, member: str, dest: Path) -> None:
        calls.append(member)
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(b"x")

    monkeypatch.setattr(atd_data, "_download", download)
    monkeypatch.setattr(atd_data, "_extract_member", extract)
    paths = atd_data.fetch(tmp_path)
    assert paths["re908_pdf"].is_file()
    assert (paths["anexo5_dir"] / "Anexo 5-VAD ATD1.xlsx").is_file()
    assert not (paths["anexo5_dir"] / "other.txt").exists()
    assert paths["inventory"].suffix == ".xlsx"
    n = len(calls)
    atd_data.fetch(tmp_path)  # idempotent
    assert len(calls) == n


class _Resp(io.BytesIO):
    headers = {"Content-Length": "10"}


def test_http_helpers(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    blob = _zip_bytes({"a/b.txt": b"hello"})

    def urlopen(req: Any, timeout: float = 0) -> _Resp:
        del timeout
        rng = req.headers.get("Range")
        if req.get_method() == "HEAD":
            r = _Resp(b"")
            r.headers = {"Content-Length": str(len(blob))}
            return r
        if rng:
            a, b = rng.split("=")[1].split("-")
            return _Resp(blob[int(a) : int(b) + 1])
        return _Resp(blob)

    monkeypatch.setattr(atd_data.urllib.request, "urlopen", urlopen)
    atd_data._download("http://x/f.zip", tmp_path / "f.zip")
    assert (tmp_path / "f.zip").read_bytes() == blob
    atd_data._extract_member("http://x/f.zip", "a/b.txt", tmp_path / "o" / "b.txt")
    assert (tmp_path / "o" / "b.txt").read_text() == "hello"
    rng = atd_data._HttpRange("http://x/f.zip")
    assert rng.seekable() and rng.readable()
    rng.seek(0, 2)
    assert rng.tell() == len(blob)
    assert rng.readinto(bytearray(4)) == 0
    with pytest.raises(ValueError, match="non-HTTP"):
        atd_data._download("file:///etc/passwd", tmp_path / "x")


def test_pdf_text(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    class _Proc:
        stdout = "texto".encode()

    seen: list[list[str]] = []

    def run(cmd: list[str], **_: Any) -> _Proc:
        seen.append(cmd)
        return _Proc()

    monkeypatch.setattr(atd_data.subprocess, "run", run)
    monkeypatch.setattr(atd_data.shutil, "which", lambda _: "/bin/pdftotext")
    assert atd_data.pdf_text(tmp_path / "a.pdf") == "texto"
    assert seen[0][0] == "/bin/pdftotext"
    monkeypatch.setattr(atd_data.shutil, "which", lambda _: None)
    with pytest.raises(RuntimeError, match="pdftotext"):
        atd_data.pdf_text(tmp_path / "a.pdf")


# --------------------------------------------------------------------------
# atd_params
# --------------------------------------------------------------------------
def test_codes() -> None:
    assert atd_params.code_class("CDACAL3A033000") == "conductor"
    c = atd_params.conductor_code("CDACAL3A070000")
    assert c is not None and c["section"] == 70 and c["material"] == "AL"
    assert atd_params.conductor_code("CX") is None
    t = atd_params.transformer_code("SA3AS0620150")
    assert t is not None and t["kva"] == 150 and t["phases"] == 3
    assert atd_params.transformer_code("SA1AN1920010") == {"phases": 1, "kva": 10}
    assert atd_params.transformer_code("Q") is None


def test_helpers() -> None:
    fc = {"b0": 0.41, "b1": 0.341, "b2": 0.015, "bt_coinc_dx": 0.5}
    assert atd_params.fc_max_bt(fc, 1.0) > atd_params.fc_max_bt(fc, 100.0)
    assert atd_params.mv_kv(5.0, 100.0) == 23.0
    assert atd_params.mv_kv(100.0, 10.0) == 12.0
    assert atd_params.mv_kv(20.0, 10.0) == 13.2
    r_cu, x = atd_params.conductor_r_x("MT-S", 120)
    r_al, _ = atd_params.conductor_r_x("MT-A", 120)
    assert r_al > r_cu > 0 and x > 0
    assert atd_params.conductor_amps("MT-A", 125) > atd_params.conductor_amps(
        "MT-A", 33
    )


def test_derive_params(paths: dict[str, Path], p1: atd_params.ATDParams) -> None:
    assert p1.company_id == 10
    assert p1.km_mt == pytest.approx(410.0)
    assert p1.customers == pytest.approx(30022.0)
    assert p1.mt_underground_share == pytest.approx(100.0 / 410.0)
    assert p1.avg_tx_kva > 0
    uc = p1.unit_costs
    assert set(uc["conductor"]) == {"MT-A", "MT-S", "BT-A", "BT-S"}
    assert 3 in uc["transformer"]
    assert atd_params.conductor_cost_km(uc, "MT-A", 125) > atd_params.conductor_cost_km(
        uc, "MT-A", 33
    )
    assert atd_params.transformer_cost(uc, 300) > atd_params.transformer_cost(uc, 150)
    assert atd_params.transformer_cost(uc, 25, phases=1) > 0
    d = p1.to_dict()
    assert d["customers_per_km"] == pytest.approx(p1.customers_per_km)
    json.dumps(d)
    modelo = atd_params.derive_params(12, paths, calibration="modelo", cache={})
    assert modelo.calibration == "modelo"
    with pytest.raises(ValueError, match="calibration"):
        atd_params.derive_params(1, paths, calibration="x")
    with pytest.raises(FileNotFoundError):
        atd_params.derive_params(5, paths)


def test_reference_results(paths: dict[str, Path]) -> None:
    ref = atd_params.reference_results(1, paths)
    assert ref["re908_vnr"]["total"] == pytest.approx(1.9e6)
    assert "AT-A-km" in ref["modelo"]
    assert ref["balance"]["at_input"]["energy_mwh"] > 0
    ref2 = atd_params.reference_results(12, paths, re908_text=fx.re908_text())
    assert ref2["re908_vad"]["VADBT"] == pytest.approx(48940.0)


# --------------------------------------------------------------------------
# atd_feeders
# --------------------------------------------------------------------------
def test_profile_and_pickers() -> None:
    prof = atd_feeders.daily_profile(0.7)
    assert len(prof) == 24 and max(prof) == pytest.approx(1.0)
    assert sum(prof) / 24 == pytest.approx(0.7, abs=1e-3)
    assert atd_feeders.pick_conductor("MT-A", 1e9) == max(
        atd_params.CATALOGUE["MT-A"]["sections"]
    )
    assert atd_feeders.pick_conductor("MT-A", 1.0) == min(
        atd_params.CATALOGUE["MT-A"]["sections"]
    )
    assert atd_feeders.pick_transformer(1e9) == atd_feeders.TX_SIZES_KVA[-1]
    assert atd_feeders.pick_transformer(12.0) == 15
    assert atd_feeders.next_section("MT-A", 33) == 70
    assert atd_feeders.next_section("MT-A", 33, 2) == 125
    assert atd_feeders.next_section("MT-A", 236) is None


def test_lv_design() -> None:
    sec, n = atd_feeders.lv_design("BT-A", 20.0, 0.2, 2)
    assert n == 2 and sec == min(atd_params.CATALOGUE["BT-A"]["sections"])
    sec2, n2 = atd_feeders.lv_design("BT-A", 300.0, 2.0, 2)
    assert (sec2, n2) > (sec, n)
    assert n2 > 2 or sec2 > sec
    tight = atd_feeders.lv_design("BT-A", 300.0, 2.0, 2, max_drop=0.01)
    assert tight[1] >= n2
    assert atd_feeders.lv_design("BT-A", 1e6, 1e3, 1)[1] == 65


@pytest.mark.parametrize("atd", [1, 12])
def test_feeders(paths: dict[str, Path], atd: int) -> None:
    p = atd_params.derive_params(atd, paths)
    specs = atd_feeders.feeder_specs(p, k=3)
    assert len(specs) == 3
    assert sum(s.km_mt * s.weight for s in specs) == pytest.approx(p.km_mt, rel=1e-6)
    assert specs[0].km_mt < specs[-1].km_mt
    script, man = atd_feeders.build_feeder(specs[1], p.unit_costs)
    assert "New Circuit." in script and "Loadshape" in script
    assert man["groups"] and man["sections"] and man["lv_buses"]
    vnr = atd_feeders.base_vnr(man)
    assert vnr["total"] == pytest.approx(sum(v for k, v in vnr.items() if k != "total"))
    assert man["base_vnr_clp"]["total"] == pytest.approx(vnr["total"])
    grid = dataclasses.replace(specs[1], layout="grid", lv_circuits_per_tx=4)
    gscript, gman = atd_feeders.build_feeder(grid, p.unit_costs, seed=3)
    assert gscript != script and gman["sections"]
    one = atd_feeders.feeder_specs(p, k=1)
    assert len(one) == 1 and one[0].km_mt == pytest.approx(p.km_mt / one[0].weight)


# --------------------------------------------------------------------------
# atd_study
# --------------------------------------------------------------------------
def _case(
    p: atd_params.ATDParams, **kw: Any
) -> tuple[dict[str, Any], dict[str, Any], str]:
    opts = atd_study.StudyOptions(**kw)
    spec = atd_study.specs_for(p, opts)[0]
    return atd_study.build_case(spec, p.unit_costs, opts)


def test_set_time_blocks() -> None:
    pl: dict[str, Any] = {
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(24)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24}],
        },
        "system": {
            "demand_array": [{"lmax": [[float(h) for h in range(24)]]}, {"lmax": 2.0}]
        },
    }
    atd_study.set_time_blocks(pl, peak_blocks=4, typical_blocks=2, typical_ratio=0.5)
    blocks = pl["simulation"]["block_array"]
    assert len(blocks) == 6
    assert sum(b["duration"] for b in blocks) == pytest.approx(24 + 24 * 364)
    lmax = pl["system"]["demand_array"][0]["lmax"][0]
    assert lmax[:4] == [5.0, 11.0, 17.0, 23.0]
    assert lmax[4] == pytest.approx(0.5 * 5.5)
    assert pl["simulation"]["stage_array"][0]["count_block"] == 6
    assert atd_study._groups(3, 5) == [[0], [1], [2]]


def test_build_case(p1: atd_params.ATDParams) -> None:
    pl, man, script = _case(p1, k=2, regulators=2, capacitors=2)
    s = pl["system"]
    assert "battery_array" not in s
    assert all(d.get("type") != "export" for d in s["demand_array"])
    assert "_coym" not in pl
    assert pl["options"]["model_options"]["loss_segments"] == 8
    cands = [ln for ln in s["line_array"] if ln.get("replaces")]
    assert cands and all("section" not in ln for ln in s["line_array"])
    assert all(ln["overnight_capcost"] >= 0 for ln in cands)
    names = {ln["name"] for ln in s["line_array"]}
    assert not any(n.endswith("_rc") for n in names)
    assert any(n.endswith("_reg") for n in names)
    mv = {b.lower() for b in man["mv_buses"]}
    assert len(s["capacitor_array"]) == 2
    assert all(c["bus"].lower() in mv for c in s["capacitor_array"])
    tx = [ln for ln in s["line_array"] if ln["name"] in man["groups"]]
    assert tx and all(ln.get("expmod", 1) == 1 for ln in tx)
    lv = {b.lower() for b in man["lv_buses"]}
    lvb = [b for b in s["bus_array"] if b["name"].lower() in lv]
    band = atd_study.BANDS["dense" if p1.customers_per_km > 40 else "rural"][1]
    assert lvb and all(b["vmin_pu"] == pytest.approx(1 - band) for b in lvb)
    assert len(pl["simulation"]["block_array"]) == 14
    assert "New Circuit." in script
    peak, *_ = _case(p1, k=2, typical_day=False, regulators=0, capacitors=0)
    assert len(peak["simulation"]["block_array"]) == 8
    assert not peak["system"].get("capacitor_array")


def test_specs_for_caps_feeder_length(p1: atd_params.ATDParams) -> None:
    opts = atd_study.StudyOptions(k=3, max_km_feeder=1.0)
    specs = atd_study.specs_for(p1, opts)
    assert (
        all(s.km_mt <= 1.0 + 1e-9 for s in specs) or max(s.km_mt for s in specs) < 2.0
    )
    assert sum(s.weight * s.km_mt for s in specs) == pytest.approx(p1.km_mt, rel=1e-6)


def _write_long(path: Path, rows: list[tuple[int, int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    lines = ['"scenario","stage","block","uid","value"']
    lines += [f"1,{st},{b},{u},{v}" for st, b, u, v in rows]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _fake_outputs(
    pl: dict[str, Any], out: Path, *, build: float = 1.0, status: int = 0
) -> None:
    """gtopt-like CSV output: every expansion element installed at
    *build* of its module, generation = 1.02 x load."""
    out.mkdir(parents=True, exist_ok=True)
    (out / "solution.csv").write_text(
        "scene,phase,status,status_name,obj_value\n"
        f"0,0,{status},{'optimal' if status == 0 else 'x'},123.5\n",
        encoding="utf-8",
    )
    s = pl["system"]
    nb = len(pl["simulation"]["block_array"])
    for cls, arr in (("Line", "line_array"), ("Capacitor", "capacitor_array")):
        rows = []
        for e in s.get(arr, []):
            if "expcap" in e:
                full = float(e["expcap"]) * float(e.get("expmod", 1) or 1)
                rows.append(
                    (1, 0, int(e["uid"]), float(e.get("capacity", 0.0)) + build * full)
                )
        if rows:
            _write_long(out / cls / "capainst_sol_s0_p0.csv", rows)
    load = [
        (1, b + 1, int(d["uid"]), 0.01) for d in s["demand_array"] for b in range(nb)
    ]
    _write_long(out / "Demand" / "load_sol_s0_p0.csv", load)
    tot = 0.01 * len(s["demand_array"]) * 1.02
    gen = [
        (1, b + 1, int(g["uid"]), tot) for g in s["generator_array"] for b in range(nb)
    ]
    _write_long(out / "Generator" / "generation_sol_s0_p0.csv", gen)
    loss = [
        (1, b + 1, int(ln["uid"]), 0.001) for ln in s["line_array"] for b in range(nb)
    ]
    _write_long(out / "Line" / "loss_sol_s0_p0.csv", loss)


def test_read_objective(tmp_path: Path) -> None:
    assert atd_study.read_objective(tmp_path) is None
    (tmp_path / "solution.csv").write_text("status,obj_value\n", encoding="utf-8")
    assert atd_study.read_objective(tmp_path) is None
    (tmp_path / "solution.csv").write_text(
        "status,obj_value\n0,5.5\n", encoding="utf-8"
    )
    assert atd_study.read_objective(tmp_path) == pytest.approx(5.5)
    (tmp_path / "solution.csv").write_text(
        "status,obj_value\n2,5.5\n", encoding="utf-8"
    )
    assert atd_study.read_objective(tmp_path) is None
    (tmp_path / "solution.csv").write_text("status,other\n0,5.5\n", encoding="utf-8")
    assert atd_study.read_objective(tmp_path) is None


def test_results_readers(p1: atd_params.ATDParams, tmp_path: Path) -> None:
    pl, man, _ = _case(p1, k=2)
    _fake_outputs(pl, tmp_path, build=1.0)
    fr = atd_study.built_fractions(pl, tmp_path)
    assert fr and all(v == pytest.approx(1.0) for v in fr.values())
    e = atd_study.energy_losses(pl, tmp_path)
    assert e["losses_mwh"] == pytest.approx(e["injected_mwh"] * (1 - 1 / 1.02))
    res = atd_study.feeder_result(pl, man, p1.unit_costs, fr, usd_per_mvar=1000.0)
    v = res["vnr_clp"]
    assert v["total"] > man["base_vnr_clp"]["total"]
    assert v["MT-devices"] > 0
    none = atd_study.feeder_result(pl, man, p1.unit_costs, {}, usd_per_mvar=1000.0)
    assert none["vnr_clp"]["total"] == pytest.approx(man["base_vnr_clp"]["total"])
    dflt = atd_study.feeder_result(pl, man, p1.unit_costs, fr)
    assert dflt["vnr_clp"]["MT-devices"] > 0


class _FakeRunner:
    """Writes gtopt-like outputs instead of running gtopt."""

    def __init__(self, fail: str = "") -> None:
        self.fail = fail
        self.calls: list[tuple[str, bool]] = []

    def __call__(
        self,
        planning: dict[str, Any],
        work: Path,
        *,
        lp: bool = False,
        gap: float = 0.01,
    ) -> atd_study.RunResult:
        del gap
        self.calls.append((work.name, lp))
        ok = work.name != self.fail
        out = work / "out"
        _fake_outputs(planning, out, build=0.6 if lp else 1.0, status=0 if ok else 1)
        return atd_study.RunResult(ok, 0.1, 1.0 if ok else None, out)


def test_run_feeder_and_compare(
    p1: atd_params.ATDParams, paths: dict[str, Path], tmp_path: Path
) -> None:
    opts = atd_study.StudyOptions(k=2)
    specs = atd_study.specs_for(p1, opts)
    runner = _FakeRunner()
    res = [
        atd_study.run_feeder(
            s, p1.unit_costs, opts, runner, tmp_path / s.name, ac=False
        )
        for s in specs
    ]
    assert ("lp", True) in runner.calls and ("mip", False) in runner.calls
    assert all("vnr_clp" in r and r["mip"]["ok"] for r in res)
    assert (tmp_path / specs[0].name / "result.json").is_file()
    agg = atd_study.aggregate(p1, res + [{"weight": 1.0}])
    assert agg["solved"] == "2/3"
    assert agg["loss_pct"] == pytest.approx(100 * (1 - 1 / 1.02))
    assert agg["annuity_clp"] > 0
    ref = atd_params.reference_results(1, paths)
    row = atd_study.compare(p1, agg, ref)
    assert row["ratio_total"] > 0
    table = atd_study.comparison_table([row])
    assert table.count("\n") == 2
    assert atd_study.aggregate(p1, [{"weight": 1.0}])["loss_pct"] is None
    assert "| 1 |" in atd_study.params_table([p1])
    bad = atd_study.run_feeder(
        specs[0], p1.unit_costs, opts, _FakeRunner("lp"), tmp_path / "bad", ac=False
    )
    assert "mip" not in bad and bad["lp"]["ok"] is False
    bad = atd_study.run_feeder(
        specs[0], p1.unit_costs, opts, _FakeRunner("mip"), tmp_path / "bad2", ac=False
    )
    assert bad["mip"]["ok"] is False and "vnr_clp" not in bad


def test_runner(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    seen: list[list[str]] = []

    class _Proc:
        returncode = 0

    def run(cmd: list[str], **_: Any) -> _Proc:
        seen.append(cmd)
        out = Path(cmd[cmd.index("-d") + 1])
        out.mkdir(parents=True, exist_ok=True)
        (out / "solution.csv").write_text("status,obj_value\n0,7\n", encoding="utf-8")
        return _Proc()

    monkeypatch.setattr(atd_study.subprocess, "run", run)
    r = atd_study.GtoptRunner("gtopt", "highs", 2)
    res = r({"options": {}}, tmp_path / "w", lp=True)
    assert res.ok and res.objective == pytest.approx(7.0)
    assert "--no-mip" in seen[0] and "highs" in seen[0]
    r({"options": {}}, tmp_path / "w2", gap=0.02)
    atd_study.GtoptRunner("gtopt", prefix=["runq", "--"])(
        {"options": {}}, tmp_path / "w3"
    )
    assert seen[2][:3] == ["runq", "--", "gtopt"]
    assert "solver_options.mip_gap=0.02" in seen[1]
    case = json.loads((tmp_path / "w" / "case.json").read_text(encoding="utf-8"))
    assert case["options"]["output_format"] == "csv"
    # LP stage: dual simplex; the cplex.prm (dual presolve) only for CPLEX.
    assert case["options"]["solver_options"] == {"algorithm": "dual"}
    mip = json.loads((tmp_path / "w2" / "case.json").read_text(encoding="utf-8"))
    assert "solver_options" not in mip["options"]
    atd_study.GtoptRunner("gtopt", "cplex", 2)(
        {"options": {}}, tmp_path / "w4", lp=True
    )
    so = json.loads((tmp_path / "w4" / "case.json").read_text(encoding="utf-8"))[
        "options"
    ]["solver_options"]
    assert so["algorithm"] == "dual"
    prm = Path(so["param_file"])
    assert prm.is_absolute() and prm.parent.name == "solvers"
    assert "CPXPARAM_Preprocessing_Dual" in prm.read_text(encoding="utf-8")
    # A caller's own settings win.
    atd_study.GtoptRunner("gtopt", "cplex", 2)(
        {"options": {"solver_options": {"algorithm": "barrier", "param_file": "x"}}},
        tmp_path / "w5",
        lp=True,
    )
    so5 = json.loads((tmp_path / "w5" / "case.json").read_text(encoding="utf-8"))[
        "options"
    ]["solver_options"]
    assert so5 == {"algorithm": "barrier", "param_file": "x"}


def test_cli(
    paths: dict[str, Path], tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: Any
) -> None:
    data = paths["inventory"].parent
    work = tmp_path / "w"
    atd_study.main(
        ["params", "--data-dir", str(data), "--work-dir", str(work), "--atd", "1", "12"]
    )
    assert "| 12 |" in capsys.readouterr().out
    assert (work / "params.json").is_file()
    atd_study.main(
        [
            "build",
            "--data-dir",
            str(data),
            "--work-dir",
            str(work),
            "--atd",
            "12",
            "--k",
            "1",
        ]
    )
    assert (work / "atd12" / "atd12_f1" / "case.json").is_file()
    monkeypatch.setattr(atd_study, "GtoptRunner", lambda *a: _FakeRunner())
    atd_study.main(
        [
            "run",
            "--data-dir",
            str(data),
            "--work-dir",
            str(work),
            "--atd",
            "12",
            "--k",
            "2",
            "--no-ac",
            "--feeder",
            "1",
        ]
    )
    out = capsys.readouterr().out
    assert "| 12 |" in out and (work / "comparison.json").is_file()
    atd_study.main(
        [
            "compare",
            "--data-dir",
            str(data),
            "--work-dir",
            str(work),
            "--atd",
            "12",
            "--k",
            "2",
        ]
    )
    assert "| 12 |" in capsys.readouterr().out
    monkeypatch.setattr(atd_data, "fetch", lambda d: {"x": Path(d)})
    atd_study.main(["fetch", "--data-dir", str(data)])
    assert '"x"' in capsys.readouterr().out


def test_cli_build_and_compare_need_no_gtopt(
    paths: dict[str, Path], tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: Any
) -> None:
    """``build`` / ``compare`` never solve: no gtopt binary is looked up
    (they failed with "gtopt binary not found" on a host without a build);
    ``run`` still requires one."""

    def _no_binary(*_args: Any, **_kwargs: Any) -> str:
        raise SystemExit("error: gtopt binary not found")

    monkeypatch.delenv("GTOPT_BIN", raising=False)
    monkeypatch.setattr(atd_study, "require_gtopt_binary", _no_binary)
    data = paths["inventory"].parent
    work = tmp_path / "w"
    common = ["--data-dir", str(data), "--work-dir", str(work), "--atd", "12"]
    atd_study.main(["build", *common, "--k", "1"])
    assert (work / "atd12" / "atd12_f1" / "case.json").is_file()
    atd_study.main(["compare", *common, "--k", "1"])
    assert "| 12 |" in capsys.readouterr().out
    with pytest.raises(SystemExit, match="gtopt binary not found"):
        atd_study.main(["run", *common, "--k", "1", "--no-ac"])


# --------------------------------------------------------------------------
# atd_bench
# --------------------------------------------------------------------------
_SMARTDS_COLS = {
    "Medium Voltage Length (miles)": "10",
    "Low Voltage Length (miles)": "5",
    "Number of Transformers": "100",
    "Number of Medium Voltage Loads": "2",
    "Total Number of Customers": "402",
    "Total Transformer Capacity (MVA)": "4",
    "Overhead Percentage of Medium Voltage Line Miles": "40",
    "Overhead Percentage of Low Voltage Line Miles": "x",
    "Total Peak Planning Load (MW)": "3",
}

_GLM = """
// comment
object transformer_configuration:7 { power_rating 50.0; powerA_rating 50.0; }
object transformer_configuration { name sub_cfg; power_rating 10000; }
object overhead_line:1 { length 3280.84; }
object underground_line:2 { length 1640.42 ft; }
object transformer:3 { configuration transformer_configuration:7; }
object transformer:4 { configuration sub_cfg; }
object load:5 { phases ABCN; }
"""


def test_bench_smartds(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    from opendss2gtopt import atd_bench  # pylint: disable=import-outside-toplevel

    f = atd_bench.smartds_feeder(_SMARTDS_COLS)
    assert f["lv_cust_per_tx"] == pytest.approx(4.0)
    assert f["tx_kva_per_lv_cust"] == pytest.approx(10.0)
    assert f["mv_km_per_supply_point"] == pytest.approx(10 * atd_bench.MILE_KM / 102)
    assert f["mv_ug_pct"] == pytest.approx(60.0)
    empty = atd_bench.smartds_feeder({})
    assert empty["lv_km_per_lv_cust"] != empty["lv_km_per_lv_cust"]  # nan
    head = list(_SMARTDS_COLS) + ["Percentage of Rural Customers"]
    csv_text = ",".join(head) + "\n"
    csv_text += ",".join([*_SMARTDS_COLS.values(), "0"]) + "\n"
    csv_text += ",".join([*_SMARTDS_COLS.values(), "90"]) + "\n"
    xml = (
        "<Prefix>SMART-DS/v1.0/2018/SFO/</Prefix>"
        "<Prefix>SMART-DS/v1.0/2018/SFO/P1U/</Prefix>"
        "<Prefix>SMART-DS/v1.0/2018/SFO/full_dataset_analysis/</Prefix>"
    )

    def get(url: str) -> bytes:
        return xml.encode() if "list-type" in url else csv_text.encode()

    monkeypatch.setattr(atd_bench, "_get", get)
    regs = atd_bench.smartds_regions(["SFO"])
    assert regs == ["SMART-DS/v1.0/2018/SFO/P1U/"]
    paths = atd_bench.fetch_smartds(tmp_path / "s", regs)
    assert paths[0].name == "SFO_P1U.csv"
    st = atd_bench.smartds_stats(paths)
    assert st["urban"]["n"] == 1 and st["rural"]["n"] == 1
    assert st["rural"]["lv_cust_per_tx"] == pytest.approx(4.0)
    monkeypatch.undo()
    with pytest.raises(ValueError, match="HTTPS"):
        atd_bench._get("http://x")


def test_bench_taxonomy(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    from opendss2gtopt import atd_bench  # pylint: disable=import-outside-toplevel

    monkeypatch.setattr(atd_bench, "_get", lambda url: _GLM.encode())
    paths = atd_bench.fetch_taxonomy(tmp_path / "t")
    assert len(paths) == len(atd_bench.PNNL_TABLE10_KVA)
    f = atd_bench.taxonomy_feeder(tmp_path / "t" / "R1-12.47-1.glm")
    assert f["mv_km_per_feeder"] == pytest.approx(1.5, rel=1e-4)
    assert f["mv_ug_pct"] == pytest.approx(100 / 3, rel=1e-4)
    assert f["mv_km_per_supply_point"] == pytest.approx(0.75, rel=1e-4)
    assert f["tx_kva_per_peak_kw"] == pytest.approx(50 / 7152)
    other = tmp_path / "t" / "X-1.glm"
    other.write_text("object node { name n; }", encoding="utf-8")
    g = atd_bench.taxonomy_feeder(other)
    assert g["mv_ug_pct"] != g["mv_ug_pct"]
    st = atd_bench.taxonomy_stats(paths)
    assert st["n"] == 23
    assert st["peak_mw_per_feeder"] > 0


def test_bench_synthetic(p1: atd_params.ATDParams, tmp_path: Path) -> None:
    from opendss2gtopt import atd_bench  # pylint: disable=import-outside-toplevel

    opts = atd_study.StudyOptions(k=2)
    mans = []
    specs = atd_study.specs_for(p1, opts)
    for s in specs:
        _, man = atd_feeders.build_feeder(s, p1.unit_costs, growth=opts.growth)
        mans.append(man)
    one = atd_bench.synthetic_feeder(mans[0])
    data = atd_bench.atd_input_stats(p1)
    assert one["lv_km_per_lv_cust"] == pytest.approx(
        data["lv_km_per_lv_cust"], rel=1e-6
    )
    assert one["lv_cust_per_tx"] == pytest.approx(data["lv_cust_per_tx"], rel=1e-6)
    st = atd_bench.synthetic_stats(mans, [s.weight for s in specs])
    assert st["tx_kva_per_peak_kw"] > 1.0
    rows = [("syn", st), ("data", data), *atd_bench.published_rows()]
    table = atd_bench.bench_table(rows)
    assert table.count("\n") == len(rows) + 1
    assert "| RNM rural |" in table
    assert atd_bench._cell(float("nan"), "x") == "-"
    assert atd_bench._cell(None, "x") == "-"
    data_specs = atd_feeders.feeder_specs(p1, k=2, tx_sizing="data")
    assert data_specs[0].tx_kva_min == pytest.approx(p1.avg_tx_kva)
    _, man_d = atd_feeders.build_feeder(
        data_specs[0], p1.unit_costs, growth=opts.growth
    )
    kva_d = min(g["kva"] for g in man_d["groups"].values())
    assert kva_d >= p1.avg_tx_kva


def test_specs_caps(p1: atd_params.ATDParams) -> None:
    opts = atd_study.StudyOptions(k=2, max_mw_feeder=0.001)
    specs = atd_study.specs_for(p1, opts)
    for s in specs:
        assert opts.growth * (s.kw_bt + s.kw_mv) / 1000 <= 0.001 + 1e-9
    assert sum(s.weight * s.km_mt for s in specs) == pytest.approx(p1.km_mt, rel=1e-6)


def test_bench_report(
    paths: dict[str, Path], tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: Any
) -> None:
    from opendss2gtopt import atd_bench  # pylint: disable=import-outside-toplevel

    data = paths["inventory"].parent
    work = tmp_path / "w"
    atd_study.main(
        [
            "build",
            "--data-dir",
            str(data),
            "--work-dir",
            str(work),
            "--atd",
            "1",
            "--k",
            "1",
        ]
    )
    monkeypatch.setattr(atd_bench, "fetch_smartds", lambda d: [])
    monkeypatch.setattr(atd_bench, "fetch_taxonomy", lambda d: [])
    atd_study.main(
        ["bench", "--data-dir", str(data), "--work-dir", str(work), "--atd", "1", "12"]
    )
    out = capsys.readouterr().out
    assert (
        "ATD 1 synthetic" in out
        and "ATD 12 data" in out
        and "SMART-DS urban (n=0)" in out
    )
    assert (work / "bench.md").is_file()


def test_unzip_matching_caps_zip_bombs(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Downloaded archives are size-checked before anything is written."""
    from gtopt_shared import safe_archive  # pylint: disable=import-outside-toplevel

    archive = tmp_path / "bomb.zip"
    with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("data/load.csv", b"\0" * (4 * 1024 * 1024))
    monkeypatch.setenv(safe_archive.ENV_MAX_BYTES, str(1024 * 1024))
    out = tmp_path / "out"
    out.mkdir()
    with pytest.raises(safe_archive.ArchiveLimitError):
        atd_data._unzip_matching(archive, out, r"\.csv$")
    assert not any(out.iterdir())


def test_run_feeder_ac_tighten(
    p1: atd_params.ATDParams, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    opts = atd_study.StudyOptions(k=2, ac_iters=2)
    spec = atd_study.specs_for(p1, opts)[0]
    calls: list[int] = []

    def fake_ac(planning: dict[str, Any], out_dir: Path) -> dict[str, Any]:
        del out_dir
        calls.append(1)
        names = [
            str(b["name"]) for b in planning["system"]["bus_array"] if "vmin_pu" in b
        ]
        low = 0.5 if len(calls) == 1 else 1.0
        return {
            "converged": True,
            "block": 1,
            "vmin_ac": low,
            "max_dv": 0.1,
            "losses_kw_ac": 1.0,
            "_vpu_ldf": dict.fromkeys(names, 1.0),
            "_vpu_ac": dict.fromkeys(names, low),
        }

    monkeypatch.setattr(atd_study, "ac_check", fake_ac)
    runner = _FakeRunner()
    res = atd_study.run_feeder(spec, p1.unit_costs, opts, runner, tmp_path / "f")
    assert len(calls) == 2
    assert res["ac"]["iterations"] == 1 and res["ac"]["violations"] == 0
    assert ("mip1", False) in runner.calls
    assert "_vpu_ac" not in res["ac"]
    pl = {"system": {"bus_array": [{"name": "A", "vmin_pu": 0.9}, {"name": "b"}]}}
    assert atd_study.ac_violations(pl, {"a": 0.8}, {"A": 0.9}, 0.01) == ["A"]
    assert not atd_study.ac_violations(pl, {"a": 0.895}, {"A": 0.9}, 0.01)


# --------------------------------------------------------------------------
# P4: cost stack, modelo unit costs, loss split, ITP v2
# --------------------------------------------------------------------------
def test_parse_atd_rows() -> None:
    text = "Tabla X\n  1  1.000  -\n junk\n" + "".join(
        f"  ATD{a}  {a},5  2\n" for a in range(2, 13)
    )
    rows = atd_data.parse_atd_rows(text, r"Tabla X", 2)
    assert rows[1] == [1000.0, 0.0] and rows[12] == [12.5, 2.0]
    with pytest.raises(ValueError, match="not found"):
        atd_data.parse_atd_rows(text, r"Tabla Y", 2)
    with pytest.raises(ValueError, match="ATD rows"):
        atd_data.parse_atd_rows("Tabla X\n 1 2 3\n", r"Tabla X", 2)


def test_re908_stack_parser() -> None:
    st = atd_data.parse_re908_stack(fx.re908_text())
    assert set(st) == set(atd_data.RE908_STACK_TABLES)
    assert st["vnr_quality"][3]["AT-A"] == pytest.approx(300.0e3)
    assert st["avi_em"][2]["total"] == pytest.approx(3.0e6)
    assert st["cf"][1]["total"] == pytest.approx(6.0e5)
    assert st["fep"][7]["PMEB"] == pytest.approx(1.0658)
    with pytest.raises(ValueError, match="not found"):
        atd_data.parse_re908_stack(fx.re908_text(), 2021)


def test_itp58_parser() -> None:
    it = atd_data.parse_itp58_totals(fx.itp58_text())
    assert it["vnr_base"][3] == pytest.approx(6.0e9)
    assert it["coym"][12] == pytest.approx(12.0e9)
    assert it["VADSD"][4] == pytest.approx(75403.0)
    assert it["PMEA"][9] == pytest.approx(1.0124)
    with pytest.raises(ValueError, match="row 2023"):
        atd_data.parse_itp58_totals(fx.itp58_text(), 2023)
    with pytest.raises(ValueError, match="vnr_base table"):
        atd_data.parse_itp58_totals("nothing")
    head = fx.itp58_text().split("  Tabla 8-1", maxsplit=1)[0]
    with pytest.raises(ValueError, match="vad table"):
        atd_data.parse_itp58_totals(head)
    short = fx.itp58_text().replace("   2022   12   30.688", "   2021   12   30.688")
    with pytest.raises(ValueError, match="11 ATD rows"):
        atd_data.parse_itp58_totals(short)
    assert atd_data.ATD_REFERENCE_2428[6][0] is None


def test_modelo_unit_costs(paths: dict[str, Path], p1: atd_params.ATDParams) -> None:
    table = atd_data.parse_installations_table(fx.report_text(1))
    mod = atd_params.modelo_unit_costs(p1.unit_costs, table)
    # civil = poles + structures + grounding + other of AT-A (rows 1, 2, 4, 5)
    civ = sum(
        table[("AT", "A", k)]["vnr_clp"]
        for k in ("poles", "structures", "grounding", "other")
    )
    assert mod["MT-A_civil_per_km"] == pytest.approx(
        civ / table[("AT", "A", "km")]["qty"]
    )
    assert mod["conductor"] == p1.unit_costs["conductor"]
    assert mod["sd_structures_per_tx"] > 0 and "modelo" in mod["source"]
    p_mod = atd_params.derive_params(
        1, paths, unit_cost_source="modelo", mt_3ph_share=1.0
    )
    assert p_mod.mt_3ph_share == 1.0
    assert p_mod.unit_costs["MT-A_civil_per_km"] == pytest.approx(
        mod["MT-A_civil_per_km"]
    )
    assert "Cuadro 3-9" in p_mod.sources["unit_costs"]
    assert "ASSUMPTION" in p_mod.sources["phases"]
    with pytest.raises(ValueError, match="unit-cost"):
        atd_params.derive_params(1, paths, unit_cost_source="x")
    with pytest.raises(ValueError, match="mt_3ph_share"):
        atd_params.derive_params(1, paths, mt_3ph_share=1.5)
    # no km of a class / no transformers: the SEC values stay
    empty = atd_params.modelo_unit_costs(p1.unit_costs, {})
    assert empty["MT-A_civil_per_km"] == p1.unit_costs["MT-A_civil_per_km"]
    assert empty["sd_structures_per_tx"] == p1.unit_costs["sd_structures_per_tx"]


def test_line_class_and_loss_split(p1: atd_params.ATDParams, tmp_path: Path) -> None:
    pl, man, _ = _case(p1, k=2)
    sec = next(n for n, v in man["sections"].items() if v["cls"].startswith("MT"))
    lv = next(n for n, v in man["sections"].items() if v["cls"].startswith("BT"))
    assert atd_study.line_class(sec, man) == "MT"
    assert atd_study.line_class(sec + "_c70", man) == "MT"
    assert atd_study.line_class(lv, man) == "BT"
    assert atd_study.line_class(next(iter(man["groups"])), man) == "SD"
    assert atd_study.line_class("reg1", man) == "other"
    _fake_outputs(pl, tmp_path)
    split = atd_study.losses_by_class(pl, man, tmp_path)
    assert split["losses_mt_mwh"] > 0 and split["losses_bt_mwh"] > 0
    assert atd_study.losses_by_class(pl, man, tmp_path / "none")["losses_sd_mwh"] == 0.0


def _ref_stack() -> dict[str, Any]:
    text = fx.re908_text()
    st = atd_data.parse_re908_stack(text)
    vnr = atd_data.parse_re908_vnr(text)
    kw = {"AT": 100.0, "BT": 50.0, "SD": 120.0}
    return atd_vad.re908_stack(st, vnr[2], kw, 2)


def test_vad_stack() -> None:
    ref = _ref_stack()
    at = ref["levels"]["AT"]
    # cost = aVI EM + AEIR EM + COyM of the level
    assert at["total"] == pytest.approx(2.4e6 + 2.4e5 + 4.0e6)
    assert ref["vad"]["VADAT"] == pytest.approx(at["total"] / 100.0)
    bt = ref["levels"]["BT"]["total"]
    assert ref["vad"]["VADSD"] == pytest.approx((at["total"] + bt) / 120.0)
    # base share of the AT investment: 2000 / (2000 + 200) (thousand CLP)
    assert at["items"]["network_avi"] == pytest.approx(2.0e6 * 2000.0 / 2200.0)
    same = atd_vad.synthetic_stack(
        ref, {"AT": at["vnr_base"], "BT": ref["levels"]["BT"]["vnr_base"]}
    )
    assert same["vad"]["VADSD"] == pytest.approx(ref["vad"]["VADSD"])
    half = atd_vad.synthetic_stack(ref, {"AT": 0.5 * at["vnr_base"], "BT": 0.0})
    assert half["vad"]["VADAT"] < ref["vad"]["VADAT"]
    assert 0 < atd_vad.network_share(half) < atd_vad.network_share(ref) < 1
    zero = {
        "levels": {
            k: {"total": 0.0, "items": {"network_avi": 0, "network_aeir": 0}}
            for k in ("AT", "BT")
        }
    }
    assert atd_vad.network_share(zero) == 0.0
    comp = atd_vad.composition_table([ref])
    assert comp.count("\n") == 2 and "| 2 |" in comp
    tab = atd_vad.vad_table([(ref, half, {"VADAT": 1.0})])
    assert "| 2 |" in tab
    row = {"synthetic": {"vnr_at": 1.0, "vnr_sd": 2.0, "vnr_bt": 3.0}}
    assert atd_vad.comparison_level_vnr(row) == {"AT": 1.0, "BT": 5.0}


def test_vad_stack_no_base_vnr() -> None:
    text = fx.re908_text()
    st = atd_data.parse_re908_stack(text)
    vnr = dict.fromkeys(
        ("AT-A", "AT-S", "SD-A", "SD-S", "SD-O", "BT-A", "BT-S", "total"), 0.0
    )
    st["vnr_quality"][1] = dict.fromkeys(("AT-A", "AT-S", "BT-A", "BT-S"), 0.0)
    ref = atd_vad.re908_stack(st, vnr, {"AT": 1.0, "BT": 1.0, "SD": 1.0}, 1)
    assert ref["levels"]["AT"]["avi_per_vnr"] == 0.0


def test_loss_and_cross_tables() -> None:
    comp = {
        "atd": 12,
        "synthetic": {
            "loss_pct": 4.0,
            "loss_split_pct": {"mt": 2.0, "sd": 1.0, "bt": 1.0},
            "vnr_total": 2.0e10,
        },
        "re908": {"vnr_total": 4.0e10, "vad": {"VADSD": 900.0}},
    }
    bal = {
        "at_input": {"energy_mwh": 100.0},
        "at_losses": {"energy_mwh": 3.0},
        "bt_losses": {"energy_mwh": 2.0},
    }
    r = atd_vad.loss_rows(comp, bal, {"PMEA": 1.04, "PMEB": 1.1})
    assert r["balance"]["MT"] == pytest.approx(3.0) and r["balance"]["SD"] is None
    tab = atd_vad.loss_table([r])
    assert "| 12 | 2.00 / 3.00 | 1.00 / - |" in tab
    no_split = dict(comp, synthetic={"loss_pct": None})
    assert atd_vad.loss_rows(no_split, bal, {})["synthetic"]["MT"] is None
    itp = atd_data.parse_itp58_totals(fx.itp58_text())
    cross = atd_vad.cross_process_table(
        [comp], itp, atd_data.ATD_REFERENCE_2428, atd_data.ATD_REFERENCE
    )
    assert "| Coelcha | 12 / 12 | 20.0 | 40.0 |" in cross
    assert "| Edelaysén | - / 6 |" in cross
    bare = atd_vad.cross_process_table(
        [comp], None, atd_data.ATD_REFERENCE_2428, atd_data.ATD_REFERENCE
    )
    assert "| Coelcha | 12 / 12 | 20.0 | 40.0 | - | 0.50 | - | 900 / - |" in bare
    assert "| CGE | - / 2 | - | - | - |" in bare


def test_design_row(p1: atd_params.ATDParams, paths: dict[str, Path]) -> None:
    opts = atd_study.StudyOptions(k=2)
    mans = []
    for spec in atd_study.specs_for(p1, opts):
        _s, man = atd_feeders.build_feeder(spec, p1.unit_costs)
        mans.append((man, spec.weight))
    ref = atd_params.reference_results(1, paths)
    row = atd_vad.design_row(1, mans, ref["re908_vnr"], ref["modelo"])
    assert row["vnr_total"] > 0 and row["km_mt"] > 0 and row["ratio_at"] > 0
    assert row["modelo_conductor_per_km"] > 0
    assert "| 1 |" in atd_vad.design_table([row])


def test_cli_design_and_stack(
    paths: dict[str, Path], tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: Any
) -> None:
    data = paths["inventory"].parent
    work = tmp_path / "w"
    common = [
        "--data-dir",
        str(data),
        "--work-dir",
        str(work),
        "--atd",
        "1",
        "12",
        "--k",
        "2",
    ]
    atd_study.main(["design", *common, "--unit-costs", "modelo", "--mt-3ph-share", "1"])
    assert "| 12 |" in capsys.readouterr().out
    assert len(json.loads((work / "design.json").read_text(encoding="utf-8"))) == 2
    monkeypatch.setattr(atd_study, "GtoptRunner", lambda *a: _FakeRunner())
    atd_study.main(["run", *common, "--no-ac"])
    capsys.readouterr()
    rows = json.loads((work / "comparison.json").read_text(encoding="utf-8"))
    assert rows[0]["synthetic"]["loss_split_pct"]["mt"] > 0
    atd_study.main(["stack", *common])
    out = capsys.readouterr().out
    assert "VAD per kW" in out and "| Coelcha | 12 / 12 |" in out and "| - |" in out
    paths["itp58_pdf"].write_bytes(b"%PDF")
    atd_study.main(["stack", *common])
    out = capsys.readouterr().out
    assert "| CGE | - / 2 | - | - | 3.2 |" in out  # ITP v2 VNR, Dec-2019 CLP
    stack = json.loads((work / "stack.json").read_text(encoding="utf-8"))
    assert stack["itp58"] is not None and len(stack["pairs"]) == 2
