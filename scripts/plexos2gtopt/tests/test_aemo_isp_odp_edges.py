"""Edge cases of :mod:`plexos2gtopt.aemo_isp_odp`.

``load_outlook`` on incomplete workbooks, and ``resolve_builds`` on a
small in-memory PLEXOS stand-in (fake solution reader and constraint
index) that reaches every unmatched / skipped rule without a full case.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from datetime import date
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import numpy as np
import pytest

from plexos2gtopt import aemo_isp_constraints as isp_c
from plexos2gtopt import aemo_isp_odp as odp

openpyxl = pytest.importorskip("openpyxl")

DAY0 = date(2027, 1, 18)  # FY 2026-27
FY = "2026-27"
AUG_CAT = "Network Augmentation Single REZ"
EXPORT_CAT = "REZ Network Export Constraints"


# ── load_outlook ───────────────────────────────────────────────────────


def _book(path: Path, *, details: bool, timings: bool = True) -> Path:
    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "Timings"
    ws.append(["Scenario", "CDP", "SensitivityName", "Line", "StartFYE", "LineName"])
    if timings:
        ws.append(["Core", "CDP4", "x", "S1 Option 1", 2027, None])
        ws.append(["Core", 4, "x", "S1 Option 2", 2027, "numeric CDP label"])
        ws.append(["Core", "CDP4", "x", "S1 Option 3", None, "no timing"])
    rez = wb.create_sheet("REZ Generation Capacity")
    rez.append(["CDP", "Region", "REZ", "REZ Name", "Technology", FY])
    rez.append(["CDP4", "SA", "S1", "Test", "Wind", "n/a"])  # not a number
    rez.append(["CDP4", "SA", None, "Test", "Wind", 50.0])  # no REZ id
    if details:
        det = wb.create_sheet("Augmentation details")
        det.append(["Project", "EISD", "End", "Fwd", "Rev"])
        det.append([None, None, None, None, None])  # blank row
        det.append([7, "x", "y", 1, 2])  # non-text project
        det.append(["Project", "x", "y", 1, 2])  # repeated header
        det.append([" S1 Exp ", "x", "y", 10, 0])
    out = path / "book.xlsx"
    wb.save(out)
    return out


def test_load_outlook_skips_bad_rows(tmp_path: Path) -> None:
    out = odp.load_outlook(_book(tmp_path, details=True), "CDP4")
    # numeric CDP labels never match; rows without StartFYE are skipped
    assert out.timings == {"S1 Option 1": 2027}
    assert out.projects == {"S1 Option 1": ""}
    # a non-numeric FY cell adds nothing; a row without REZ id is ignored
    assert not out.rez_capacity
    assert out.details == {"S1 Exp": (10, 0)}


def test_load_outlook_without_details_sheet(tmp_path: Path) -> None:
    out = odp.load_outlook(_book(tmp_path, details=False), "CDP4")
    assert out.timings and not out.details


def test_load_outlook_errors(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="no Timings / REZ capacity rows"):
        odp.load_outlook(_book(tmp_path, details=False, timings=False), "CDP4")
    with pytest.raises(ValueError, match="no Timings / REZ capacity rows"):
        odp.load_outlook(_book(tmp_path, details=False), "CDP9")

    wb = openpyxl.Workbook()
    wb.active.title = "Timings"
    wb.active.append(["not the header"])
    wb.create_sheet("REZ Generation Capacity")
    bad = tmp_path / "bad.xlsx"
    wb.save(bad)
    with pytest.raises(ValueError, match="sheet 'Timings': no header row"):
        odp.load_outlook(bad)


# ── resolve_builds on a fake model ─────────────────────────────────────


@dataclass
class _Obj:
    object_id: int
    name: str
    category_id: int


@dataclass
class _Res:
    """Just the reader surface ``resolve_builds`` uses."""

    obj: dict[int, _Obj] = field(default_factory=dict)
    cat: dict[int, str] = field(default_factory=dict)
    scalars: dict[tuple[int, str], float] = field(default_factory=dict)
    rhs: dict[int, np.ndarray | None] = field(default_factory=dict)
    coef: dict[str, float | None] = field(default_factory=dict)

    def add(self, oid: int, name: str, category: str) -> int:
        cid = next((k for k, v in self.cat.items() if v == category), None)
        if cid is None:
            cid = 100 + len(self.cat)
            self.cat[cid] = category
        self.obj[oid] = _Obj(oid, name, cid)
        return oid

    def objects(self, _cls: str) -> list[_Obj]:
        return [o for o in self.obj.values() if o.object_id < 10]  # constraints

    def category(self, o: _Obj) -> str:
        return self.cat[o.category_id]

    def scalar(self, oid: int, prop: str, _day: date, default: Any = None) -> Any:
        return self.scalars.get((oid, prop), default)

    def hourly(self, con: int, _prop: str, _day: date, _days: int) -> Any:
        return self.rhs.get(con)

    def select_row(self, rows: str, _day: date) -> Any:
        v = self.coef.get(rows)
        return None if v is None else SimpleNamespace(value=v)


def _model(
    *,
    rhs: np.ndarray | None = None,
    aug_coef: float | None = -1.0,
    side: str = EXPORT_CAT,
    mub: dict[str, float] | None = None,
) -> tuple[Any, Any, _Res]:
    """ExportLimit_S1 with two augmentations (Option 1, Linear 1)."""
    res = _Res()
    con = res.add(1, "ExportLimit_S1_Test", side)
    off = res.add(2, "Off1", "Group Constraints")
    res.scalars[(off, "Include in LT Plan")] = 0.0
    names = {10: "S1_S1 Option 1 Augmentation", 11: "S1_Linear Augmentation 1"}
    mub = mub or {"S1 Option 1": 10.0, "Linear 1": 200.0}
    coefs: dict[int, list[tuple[int, str, str]]] = {con: [], off: []}
    for oid, name in names.items():
        res.add(oid, name, AUG_CAT)
        key = "S1 Option 1" if "Option" in name else "Linear 1"
        res.scalars[(oid, "Max Units Built")] = mub[key]
        res.scalars[(oid, "Max Capacity")] = 1.0
        res.coef[f"rows{oid}"] = aug_coef
        coefs[con].append((oid, "Installed Capacity Coefficient", f"rows{oid}"))
        coefs[off].append((oid, "Installed Capacity Coefficient", f"rows{oid}"))
    res.add(99, "WF1", "Wind")  # a plain generator on the constraint
    coefs[con].append((99, "Generation Coefficient", "gen"))
    res.rhs[con] = np.array([60.0, np.nan, 60.0]) if rhs is None else rhs
    view = SimpleNamespace(res=res, day0=DAY0, days=1, aug_built={})
    index = SimpleNamespace(coefs=coefs)
    return view, index, res


def _run(
    monkeypatch: pytest.MonkeyPatch,
    view: Any,
    index: Any,
    outlook: odp.OdpOutlook,
    *,
    ev: Any = SimpleNamespace(const=0.0),
) -> dict[str, Any]:
    """``resolve_builds`` with ``classify`` / ``evaluate`` stubbed."""
    monkeypatch.setattr(isp_c, "classify", lambda *_a: "group")
    monkeypatch.setattr(isp_c, "evaluate", lambda *_a: ev)
    stats: dict[str, Any] = {}
    built = odp.resolve_builds(view, index, isp_c.ConstraintOptions(odp=outlook), stats)
    stats["built"] = built
    return stats


def _outlook(**kw: Any) -> odp.OdpOutlook:
    return odp.OdpOutlook(cdp="CDP4", **kw)


def test_resolve_builds_timing_and_rez(monkeypatch: pytest.MonkeyPatch) -> None:
    view, index, _ = _model()
    out = _outlook(
        timings={"S1 Option 1": 2027},
        projects={"S1 Option 1": "S1 Exp"},
        rez_capacity={("S1", FY): 100.0},
    )
    stats = _run(monkeypatch, view, index, out)
    # the fake evaluate() ignores view.aug_built (const 0), so the linear
    # augmentation covers 100 - 60 alone
    assert stats["built"] == {10: 10.0, 11: pytest.approx(40.0)}
    assert view.aug_built == stats["built"]
    rows = {r["object"]: r for r in stats["odp_augmentations"]}
    assert rows["S1_S1 Option 1 Augmentation"]["project"] == "S1 Exp"
    # the NaN RHS hour is filled from its neighbours: limit 60
    assert rows["S1_Linear Augmentation 1"]["limit_before_mw"] == 60.0
    assert stats["odp_unmatched"] == {} and stats["odp_cdp"] == "CDP4"
    assert stats["odp_added_mw"] == pytest.approx(50.0)


def test_resolve_builds_future_timing_and_unbuildable(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    # Option 1 in service only from FY 2030; Linear 1 has no units left
    view, index, _ = _model(mub={"S1 Option 1": 10.0, "Linear 1": 0.0})
    stats = _run(monkeypatch, view, index, _outlook(timings={"S1 Option 1": 2030}))
    assert stats["built"] == {10: 0.0}
    assert stats["odp_augmentations"][0]["start_fye"] == 2030
    assert stats["odp_unmatched"] == {
        "S1_Linear Augmentation 1": f"not buildable on {DAY0} (Max Units Built)"
    }


def test_resolve_builds_timing_without_units(monkeypatch: pytest.MonkeyPatch) -> None:
    view, index, _ = _model(mub={"S1 Option 1": 0.0, "Linear 1": 0.0})
    stats = _run(monkeypatch, view, index, _outlook(timings={"S1 Option 1": 2027}))
    assert stats["built"] == {10: 0.0}
    assert stats["odp_unmatched"]["S1_S1 Option 1 Augmentation"] == (
        "timing 2027 but Max Units Built not live"
    )


def test_resolve_builds_rez_not_in_workbook(monkeypatch: pytest.MonkeyPatch) -> None:
    view, index, _ = _model()
    stats = _run(
        monkeypatch, view, index, _outlook(rez_capacity={("S1", "2030-31"): 9.0})
    )
    assert stats["built"] == {} and stats["odp_added_mw"] == 0.0
    msg = f"REZ S1 / FY {FY} not in the workbook"
    assert stats["odp_unmatched"] == {
        "S1_Linear Augmentation 1": msg,
        "S1_S1 Option 1 Augmentation": msg,
    }


@pytest.mark.parametrize("missing", ["evaluate", "const", "rhs"])
def test_resolve_builds_no_rhs(monkeypatch: pytest.MonkeyPatch, missing: str) -> None:
    view, index, res = _model()
    ev: Any = SimpleNamespace(const=0.0)
    if missing == "rhs":
        res.rhs[1] = None
    elif missing == "const":
        ev = SimpleNamespace(const=None)
    else:
        ev = None
    out = _outlook(rez_capacity={("S1", FY): 99.0})
    stats = _run(monkeypatch, view, index, out, ev=ev)
    assert set(stats["odp_unmatched"].values()) == {
        "ExportLimit_S1_Test: no per-block RHS"
    }
    assert stats["odp_augmentations"] == []


@pytest.mark.parametrize("coef", [0.5, None])
def test_resolve_builds_non_negative_coefficient(
    monkeypatch: pytest.MonkeyPatch, coef: float | None
) -> None:
    view, index, _ = _model(aug_coef=coef)
    stats = _run(monkeypatch, view, index, _outlook(rez_capacity={("S1", FY): 99.0}))
    assert stats["built"] == {}
    assert set(stats["odp_unmatched"].values()) == {
        "ExportLimit_S1_Test: coefficient ≥ 0"
    }


def test_resolve_builds_rez_above_buildable_limit(
    monkeypatch: pytest.MonkeyPatch, caplog: pytest.LogCaptureFixture
) -> None:
    view, index, _ = _model(mub={"S1 Option 1": 5.0, "Linear 1": 5.0})
    with caplog.at_level("INFO"):
        stats = _run(
            monkeypatch, view, index, _outlook(rez_capacity={("S1", FY): 1000.0})
        )
    assert stats["built"] == {10: 5.0, 11: 5.0}
    assert "ODP REZ capacity exceeds the buildable limit" in caplog.text


def test_resolve_builds_group_side_has_no_timing(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    # used only in a non-REZ constraint: never sized from the REZ capacity
    view, index, _ = _model(side="Group Constraints")
    stats = _run(monkeypatch, view, index, _outlook(rez_capacity={("S1", FY): 99.0}))
    assert stats["built"] == {}
    assert set(stats["odp_unmatched"].values()) == {"no workbook timing; used in group"}
