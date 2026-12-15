"""Zip-slip: nombres traversal en miembros ZIP no escapan del destino.

La cadena bajo prueba: ``_parse_uploaded_zip`` reduce los miembros a
claves de ``data_files`` (``_data_file_key``) y ``_build_zip`` vuelve a
escribir esas claves como nombres de miembro; un miembro ``../../x`` o
absoluto del ZIP subido reaparecería como entrada traversal en el ZIP
reconstruido que el webservice extrae.
"""

# pylint: disable=protected-access

import io
import json
import logging
import zipfile

import pytest

from guiservice import _zip_helpers as zh


def _zip(members: dict) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for name, payload in members.items():
            zf.writestr(name, payload)
    return buf.getvalue()


def _assert_confined(names: list[str]) -> None:
    for name in names:
        parts = name.split("/")
        assert not name.startswith(("/", "\\")), f"absolute member {name!r}"
        assert "" not in parts and "." not in parts and ".." not in parts, (
            f"member {name!r} is not confined"
        )


_PLANNING = {"options": {"input_directory": "in"}, "system": {}}


def test_upload_with_traversal_members_is_confined(tmp_path, caplog):
    """../../evil.csv y /abs/evil.csv no llegan a data_files ni al ZIP."""
    payload = _zip(
        {
            "in/case.json": json.dumps(_PLANNING),
            "in/demand.csv": "uid:1\n1\n",
            "../../evil.csv": "a\n1\n",
            "/abs/evil.csv": "a\n1\n",
            "in/../../evil2.csv": "a\n1\n",
            "..\\evil3.csv": "a\n1\n",
        }
    )
    with caplog.at_level(logging.WARNING):
        case = zh._parse_uploaded_zip(payload)
    assert set(case["data_files"]) == {"demand"}
    assert "unsafe name" in caplog.text

    dest = tmp_path / "dest"
    dest.mkdir()
    with zipfile.ZipFile(zh._build_zip(case)) as zf:
        _assert_confined(zf.namelist())
        zf.extractall(dest)

    assert (dest / "in" / "demand.csv").is_file()
    for escaped in ("evil.csv", "evil2.csv", "evil3.csv"):
        assert not (tmp_path / escaped).exists()
        assert not (dest / escaped).exists()


def test_round_trip_zip_extracts_inside_dest(tmp_path):
    """La extracción del ZIP construido por la GUI queda bajo el destino."""
    case = {
        "case_name": "c",
        "options": {"input_directory": "in", "input_format": "csv"},
        "system": {"bus": [{"uid": 1, "name": "b1"}]},
        "data_files": {"Gen/pmax": {"columns": ["uid:1"], "data": [["2.0"]]}},
    }
    payload = zh._build_zip(case)
    dest = tmp_path / "dest"
    dest.mkdir()
    payload.seek(0)
    with zipfile.ZipFile(payload) as zf:
        _assert_confined(zf.namelist())
        zf.extractall(dest)
    assert (dest / "in" / "Gen" / "pmax.csv").is_file()
    assert not (tmp_path / "pmax.csv").exists()


@pytest.mark.parametrize(
    "case_data",
    [
        {"case_name": "../../evil", "data_files": {}},
        {
            "case_name": "c",
            "options": {"input_directory": "../out"},
            "data_files": {},
        },
        {
            "case_name": "c",
            "options": {"input_directory": "in"},
            "data_files": {
                "../../evil": {"columns": ["a"], "data": [["1"]]},
            },
        },
        {
            "case_name": "c",
            "options": {"input_directory": "in"},
            "data_files": {
                "a\\b": {"columns": ["a"], "data": [["1"]]},
            },
        },
    ],
)
def test_build_zip_rejects_traversal(case_data):
    """_build_zip falla claro en vez de escribir miembros traversal."""
    with pytest.raises(ValueError):
        zh._build_zip(case_data)
