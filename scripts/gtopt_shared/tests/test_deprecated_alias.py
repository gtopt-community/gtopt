"""``gtopt_shared.deprecated_alias``: renamed packages keep their old name."""

from __future__ import annotations

import importlib
import runpy
import sys

import pytest

from gtopt_shared.deprecated_alias import alias_package


def _forget(prefix: str) -> None:
    for name in [m for m in sys.modules if m == prefix or m.startswith(prefix + ".")]:
        del sys.modules[name]


def _make_pkg(root, name: str) -> None:
    pkg = root / name
    (pkg / "tests").mkdir(parents=True)
    (pkg / "__init__.py").write_text("VALUE = 1\n", encoding="utf-8")
    (pkg / "sub.py").write_text("X = 'x'\n", encoding="utf-8")
    (pkg / "__main__.py").write_text(
        "import sys\nprint('main of', __name__)\n", encoding="utf-8"
    )
    (pkg / "tests" / "__init__.py").write_text("", encoding="utf-8")


@pytest.fixture(name="packages")
def _packages(tmp_path, monkeypatch):
    _make_pkg(tmp_path, "newpkg_549")
    old = tmp_path / "oldpkg_549"
    old.mkdir()
    (old / "__init__.py").write_text(
        "from gtopt_shared.deprecated_alias import alias_package\n"
        "alias_package(__name__, 'newpkg_549')\n",
        encoding="utf-8",
    )
    monkeypatch.syspath_prepend(str(tmp_path))
    yield
    _forget("oldpkg_549")
    _forget("newpkg_549")


@pytest.mark.usefixtures("packages")
def test_old_name_is_the_new_package():
    with pytest.warns(DeprecationWarning, match="oldpkg_549 is deprecated"):
        old = importlib.import_module("oldpkg_549")
    new = importlib.import_module("newpkg_549")
    assert old is new
    assert importlib.import_module("oldpkg_549.sub") is importlib.import_module(
        "newpkg_549.sub"
    )
    # tests / __main__ are not imported eagerly
    assert "oldpkg_549.tests" not in sys.modules
    assert "oldpkg_549.__main__" not in sys.modules


@pytest.mark.usefixtures("packages")
def test_python_dash_m_old_name(capsys):
    with pytest.warns(DeprecationWarning):
        runpy.run_module("oldpkg_549", run_name="__main__")
    assert "main of __main__" in capsys.readouterr().out


@pytest.mark.usefixtures("packages")
def test_direct_call_returns_package():
    with pytest.warns(DeprecationWarning, match="import newpkg_549 instead"):
        pkg = alias_package("other_549", "newpkg_549")
    try:
        assert sys.modules["other_549"] is pkg
        assert sys.modules["other_549.sub"].X == "x"
    finally:
        _forget("other_549")


@pytest.mark.parametrize(
    ("old", "new"),
    [("rts_gmlc_to_gtopt", "rtsgmlc2gtopt"), ("nrel118_to_gtopt", "nrel2gtopt")],
)
def test_renamed_converters_alias(old, new):
    _forget(old)
    try:
        with pytest.warns(DeprecationWarning, match=f"import {new} instead"):
            alias = importlib.import_module(old)
        assert alias is importlib.import_module(new)
        assert importlib.import_module(f"{old}._converter") is importlib.import_module(
            f"{new}._converter"
        )
    finally:
        _forget(old)
