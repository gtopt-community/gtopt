# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The installed guiservice ships every gtopt_shared module it imports.

``guiservice/CMakeLists.txt`` installs a hand-picked list of
``scripts/gtopt_shared`` modules next to ``gtopt_diagram``.  When a
runtime module starts importing another one (``_security.py`` ->
``gui_security``, ``_zip_helpers.py`` -> ``output_reader``) and the list
is not updated, ``app.py`` dies at import time in the installed layout
and ``gtopt_gui`` waits for a service that never comes up; the source
tree, with all of ``scripts/`` on the path, never notices.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

GUISERVICE = Path(__file__).resolve().parent.parent

# Build-time generators: they run from the source tree, not installed.
_DEV_ONLY = {"catalog_gen.py"}


def _installed_modules() -> set[str]:
    text = (GUISERVICE / "CMakeLists.txt").read_text(encoding="utf-8")
    hit = re.search(r"foreach\(_gtopt_shared_mod IN ITEMS ([^)]*)\)", text)
    assert hit, "gtopt_shared install loop not found in guiservice/CMakeLists.txt"
    return set(hit.group(1).split())


def _imported_modules() -> set[str]:
    mods: set[str] = set()
    for path in GUISERVICE.glob("*.py"):
        if path.name in _DEV_ONLY:
            continue
        for line in path.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            hit = re.match(r"from gtopt_shared\.(\w+) import", line)
            if hit:
                mods.add(hit.group(1))
                continue
            hit = re.match(r"from gtopt_shared import ([\w, ]+)", line)
            if hit:
                mods.update(m.strip() for m in hit.group(1).split(",") if m.strip())
                continue
            hit = re.match(r"import gtopt_shared\.(\w+)", line)
            if hit:
                mods.add(hit.group(1))
    return mods


def test_every_imported_gtopt_shared_module_is_installed() -> None:
    imported = _imported_modules()
    assert {"output_reader", "gui_security"} <= imported
    missing = imported - _installed_modules()
    assert not missing, (
        f"guiservice imports gtopt_shared.{sorted(missing)} but "
        "guiservice/CMakeLists.txt does not install them"
    )


def _have(*mods: str) -> bool:
    import importlib.util  # pylint: disable=import-outside-toplevel

    return all(importlib.util.find_spec(m) is not None for m in mods)


@pytest.mark.skipif(shutil.which("cmake") is None, reason="needs cmake")
@pytest.mark.skipif(not _have("pandas", "pyarrow"), reason="needs pandas + pyarrow")
def test_installed_layout_imports_its_gtopt_shared_modules(tmp_path: Path) -> None:
    """Install the guiservice into a prefix and import from THERE only.

    ``python -E`` with the installed guiservice dir as cwd, and every
    gtopt_shared module must come from the INSTALLED tree: neither the
    source ``scripts/`` tree nor an editable gtopt_scripts install in
    site-packages can hide a module the CMake install forgot (public CI,
    the gtopt_gui launcher timing out on a dead app.py).  Site-packages
    stay on the path: pandas / pyarrow are runtime requirements.
    """
    build, prefix = tmp_path / "b", tmp_path / "p"
    for cmd in (
        ["cmake", "-S", str(GUISERVICE), "-B", str(build)],
        ["cmake", "--install", str(build), "--prefix", str(prefix)],
    ):
        subprocess.run(cmd, check=True, capture_output=True, text=True)
    gui_dir = prefix / "share" / "gtopt" / "guiservice"
    assert (gui_dir / "_security.py").is_file()
    code = (
        "import sys; sys.path.insert(0, '.')\n"
        "import _security, _zip_helpers\n"
        "from gtopt_shared import " + ", ".join(sorted(_installed_modules())) + "\n"
        "import gtopt_shared, os\n"
        "base = os.path.realpath(os.path.join('..', 'scripts'))\n"
        "mods = [getattr(gtopt_shared, n) for n in " + repr(sorted(_installed_modules())) + "]\n"
        "for m in mods + [_security]:\n"
        "    assert os.path.realpath(m.__file__).startswith(base), m.__file__\n"
    )
    out = subprocess.run(
        [sys.executable, "-E", "-c", code],
        cwd=gui_dir,
        capture_output=True,
        text=True,
        check=False,
    )
    assert out.returncode == 0, out.stderr
