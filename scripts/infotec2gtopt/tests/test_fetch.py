# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bulk fetch plan."""

from __future__ import annotations

from typing import Any

from infotec2gtopt._fetch import FICHAS, LISTS, RawData, fetch


class FakeClient:
    """In-memory client."""

    def __init__(self) -> None:
        self.forgotten: list[str] = []
        self.sheets: list[tuple[str, int, str]] = []

    def list_all(self, path: str, page_size: int = 1000) -> list[dict[str, Any]]:
        del page_size
        if path == LISTS["reactores"]:
            return [{"id": 1}, {"id": 2}, {"nombre": "no id"}]
        return [{"id": 7}]

    def ficha(self, element: str, ident: int, slug: str = "general") -> Any:
        self.sheets.append((element, ident, slug))
        if ident == 2:
            raise OSError("boom")
        return {"x": {"nombre_concepto": slug}}

    def forget(self, path: str) -> bool:
        self.forgotten.append(path)
        return True


def test_fetch_lists_and_sheets() -> None:
    cl = FakeClient()
    seen: list[tuple[str, int, int]] = []
    raw = fetch(cl, progress=lambda n, d, t: seen.append((n, d, t)))
    assert set(raw.lists) == set(LISTS)
    n_sheets = sum(len(s) for _, s in FICHAS.values()) + 1  # reactor 2 fails
    assert len(cl.sheets) == n_sheets
    assert raw.errors == ["reactores/2/general: boom"]
    assert raw.ficha("unidades-generadoras", 7, "generadores") == {
        "x": {"nombre_concepto": "generadores"}
    }
    assert raw.ficha("reactores", "bad") == {}
    assert raw.ficha("reactores", 99) == {}
    assert ("reactores", 2, 2) in seen
    assert not cl.forgotten


def test_fetch_refresh_and_subset() -> None:
    cl = FakeClient()
    raw = fetch(cl, lists=("barras", "reactores"), refresh="lists", max_fichas=1)
    assert cl.forgotten == [LISTS["barras"], LISTS["reactores"]]
    assert cl.sheets == [("reactores", 1, "general")]
    assert raw.items("panos") == []
    cl = FakeClient()
    fetch(cl, lists=("cer",), refresh="all")
    assert (
        "/compensadores-estaticos-reactivos/7/fichas-tecnicas/general/" in cl.forgotten
    )
    raw = fetch(FakeClient(), lists=("cer",), with_fichas=False)
    assert not raw.fichas
    assert isinstance(RawData().items("x"), list)
