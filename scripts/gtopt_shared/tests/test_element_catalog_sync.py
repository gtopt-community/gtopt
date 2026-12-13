# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Drift gate of the element catalogue and the element reference.

``docs/modelling-catalog.md`` lists every element of the ``System``
JSON object, and ``docs/elements/<domain>.md`` documents each one in its
own section (description, JSON example, field table, formulation).
This module fails when:

* a ``*_array`` of the ``System`` contract (``json_contracts.json``) has
  no domain in :data:`element_catalog.DOMAINS`, no row in the catalogue
  or no section in its domain guide;
* a generated field table is stale
  (refresh: ``python -m gtopt_shared.element_catalog --update``);
* a JSON example does not parse, is not a ``system`` fragment, or uses
  a key the C++ contract does not accept;
* an input-reference link points at a heading that does not exist.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

import pytest

from gtopt_shared import element_catalog as ec
from gtopt_shared import json_contracts as jc

REPO_ROOT = jc.find_repo_root(Path(__file__))

pytestmark = pytest.mark.skipif(
    REPO_ROOT is None, reason="gtopt docs not available (wheel install)"
)

_JSON_BLOCK_RE = re.compile(r"^```json\n(.*?)^```", re.DOTALL | re.MULTILINE)
_SECTION_RE = re.compile(r"^## .*\(`(\w+_array)`\)\s*$", re.MULTILINE)


def _root() -> Path:
    assert REPO_ROOT is not None
    return REPO_ROOT


def _guide(domain: ec.Domain) -> str:
    return ec.guide_path(_root(), domain).read_text(encoding="utf-8")


def test_every_array_has_a_domain() -> None:
    """Each System array belongs to exactly one domain guide."""
    arrays = ec.all_arrays()
    listed = [a for d in ec.DOMAINS for a in d.arrays]
    assert sorted(set(arrays) - set(listed)) == [], "add them to DOMAINS"
    assert sorted(set(listed) - set(arrays)) == [], "not System arrays"
    assert len(listed) == len(set(listed)), "array listed twice"
    assert sorted(ec.INPUT_SECTIONS) == sorted(arrays)


def test_catalog_lists_every_array() -> None:
    """``docs/modelling-catalog.md`` names every element array."""
    text = (_root() / "docs" / "modelling-catalog.md").read_text(encoding="utf-8")
    missing = [a for a in ec.all_arrays() if f"`{a}`" not in text]
    assert missing == []


@pytest.mark.parametrize("domain", ec.DOMAINS, ids=lambda d: d.slug)
def test_guide_sections_match_domain(domain: ec.Domain) -> None:
    """One section and one generated table per array, in domain order."""
    text = _guide(domain)
    assert _SECTION_RE.findall(text) == list(domain.arrays)
    for array in domain.arrays:
        assert f"<!-- BEGIN generated-fields {array} -->" in text
        assert f"<!-- END generated-fields {array} -->" in text


def test_field_tables_are_current() -> None:
    """Generated field tables match the JSON contract and field_meta."""
    stale = ec.stale_guides(_root(), update=False)
    assert not stale, "run `python -m gtopt_shared.element_catalog --update`"


@pytest.mark.parametrize("domain", ec.DOMAINS, ids=lambda d: d.slug)
def test_json_examples_are_valid(domain: ec.Domain) -> None:
    """Every JSON example is a valid ``system`` fragment of the contract."""
    text = _guide(domain)
    blocks = _JSON_BLOCK_RE.findall(text)
    covered: set[str] = set()
    for block in blocks:
        fragment = json.loads(block)
        assert isinstance(fragment, dict)
        assert set(fragment) <= set(ec.all_arrays()), sorted(fragment)
        covered |= set(fragment)
        issues = jc.find_schema_problems(fragment, root_type="System")
        assert [i.message for i in issues] == []
        for array, rows in fragment.items():
            keys = {"uid", "name"} & set(jc.contract_fields(ec.element_type(array)))
            for row in rows:
                assert keys <= set(row), (array, row)
    assert set(domain.arrays) <= covered, "every element needs an example"


def test_input_links_resolve() -> None:
    """Input-reference headings exist in their guides."""
    docs = _root() / "docs"
    for array, (doc, heading) in ec.INPUT_SECTIONS.items():
        text = (docs / doc).read_text(encoding="utf-8")
        if heading:
            assert re.search(rf"^#+ {re.escape(heading)}\s*$", text, re.MULTILINE), (
                array
            )


_LINK_RE = re.compile(r"\]\(([^()\s#]+\.md)?#([^()\s]+)\)")
_FENCE_RE = re.compile(r"^```.*?^```", re.DOTALL | re.MULTILINE)


def _anchors(path: Path) -> set[str]:
    """GitHub heading anchors of ``path`` (``-1``, ``-2`` for repeats)."""
    text = _FENCE_RE.sub("", path.read_text(encoding="utf-8"))
    seen: dict[str, int] = {}
    out: set[str] = set()
    for line in text.splitlines():
        m = re.match(r"^#{1,6}\s+(.*?)\s*#*\s*$", line)
        if not m:
            continue
        base = ec.github_anchor(m.group(1))
        n = seen.get(base, 0)
        seen[base] = n + 1
        out.add(base if n == 0 else f"{base}-{n}")
    out |= set(re.findall(r'<a (?:name|id)="([^"]+)"', text))
    return out


def test_section_links_resolve() -> None:
    """Every ``file.md#anchor`` link of the catalogue and the element
    guides points at a heading of the target (input data, formulation,
    guides), so a renamed section there fails here."""
    docs = _root() / "docs"
    sources = [docs / "modelling-catalog.md", *sorted((docs / "elements").glob("*.md"))]
    cache: dict[Path, set[str]] = {}
    broken = []
    for src in sources:
        text = _FENCE_RE.sub("", src.read_text(encoding="utf-8"))
        for target, anchor in _LINK_RE.findall(text):
            path = (src.parent / target).resolve() if target else src
            if not path.is_file():
                broken.append(f"{src.name}: missing file {target}")
                continue
            if path not in cache:
                cache[path] = _anchors(path)
            if anchor not in cache[path]:
                broken.append(f"{src.name}: {target}#{anchor}")
    assert not broken, broken


def test_github_anchor() -> None:
    """Anchors follow GitHub's slug rules."""
    assert ec.github_anchor("3.1 Bus") == "31-bus"
    assert (
        ec.github_anchor("Capacitor banks (`capacitor_array`, LinDistFlow)")
        == "capacitor-banks-capacitor_array-lindistflow"
    )


def test_main_check_and_update(tmp_path: Path) -> None:
    """``--check`` flags a stale table and ``--update`` rewrites it."""
    elements = tmp_path / "docs" / "elements"
    elements.mkdir(parents=True)
    (tmp_path / "docs" / "input-data.md").write_text(
        (_root() / "docs" / "input-data.md").read_text(encoding="utf-8"),
        encoding="utf-8",
    )
    guide = elements / "network.md"
    guide.write_text(
        "# x\n\n<!-- BEGIN generated-fields bus_array -->\n"
        "<!-- END generated-fields bus_array -->\n",
        encoding="utf-8",
    )
    assert ec.main(["--check", "--repo-root", str(tmp_path)]) == 1
    assert ec.main(["--update", "--repo-root", str(tmp_path)]) == 0
    assert "| `reference_theta` |" in guide.read_text(encoding="utf-8")
    assert ec.main(["--repo-root", str(tmp_path)]) == 0


def test_domain_of() -> None:
    """Domain lookup."""
    domain = ec.domain_of("bus_array")
    assert domain is not None and domain.slug == "network"
    assert ec.domain_of("no_such_array") is None


@pytest.mark.parametrize(
    ("description", "unit"),
    [
        ("Rating [MW]", "MW"),
        ("Cost [$/MWh]; see [loss accuracy](methods/x.md)", "$/MWh"),
        ("See [loss accuracy](methods/x.md) for details", None),
        ("See [Candidate lines][cand] for details", None),
        ("Segments (see [line-loss accuracy](a.md)) [count]", "count"),
    ],
)
def test_unit_tag_skips_markdown_link_labels(description: str, unit: str | None):
    """A short Markdown link label inside a description is not a unit."""
    m = ec._UNIT_TAG_RE.search(description)  # pylint: disable=protected-access
    assert (m.group(1) if m else None) == unit
