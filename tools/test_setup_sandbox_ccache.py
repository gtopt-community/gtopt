# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``tools/setup_sandbox.sh --check`` warns about a poor ccache configuration."""

from __future__ import annotations

import os
import subprocess
from pathlib import Path

import pytest

SCRIPT = (Path(__file__).parent / "setup_sandbox.sh").read_text(encoding="utf-8")
CHECK = SCRIPT[
    SCRIPT.index("CCACHE_MIN_GB=") : SCRIPT.index("# ── --check: report only")
]
SIZE = "below 20 GB"
REMOTE = "no remote_storage"


def _run(
    tmp_path: Path, size: str, remote: str, *, exported: str = "", **env: str
) -> str:
    """Run the check with a fake ccache and a fake NFS export table."""
    ccache = tmp_path / "ccache"
    ccache.write_text(
        "#!/bin/sh\n"
        "cat <<'EOF'\n"
        "(default) cache_dir = /c\n"
        f"(/c/ccache.conf) max_size = {size}\n"
        f"(default) remote_storage = {remote}\n"
        "EOF\n",
        encoding="utf-8",
    )
    ccache.chmod(0o755)
    etab = tmp_path / "etab"
    etab.write_text(f"{exported}\t10.0.0.1(rw)\n" if exported else "", encoding="utf-8")
    base = {k: v for k, v in os.environ.items() if not k.startswith("CCACHE_")}
    helpers = 'ok(){ echo "OK $*"; }; warn(){ echo "WARN $*"; }'
    return subprocess.run(
        ["bash", "-euo", "pipefail", "-c", f"{helpers}\n{CHECK}\ncheck_ccache_config"],
        env={
            **base,
            "PATH": f"{tmp_path}:{os.environ['PATH']}",
            "HOME": str(tmp_path / "home"),
            "NFS_ETAB": str(etab),
            **env,
        },
        text=True,
        capture_output=True,
        check=True,
    ).stdout


@pytest.mark.parametrize(
    ("size", "small"),
    [
        ("5.0 GB", True),
        ("5.0G", True),
        ("19.9 GiB", True),
        ("500.0 MB", True),
        ("20.0 GB", False),
        ("120.0 GB", False),
        ("1.5 TB", False),
        ("0", False),  # no limit
        ("0 bytes", False),
    ],
)
def test_max_size(tmp_path: Path, size: str, small: bool) -> None:
    """A cache below 20 GB is reported, in every notation of ccache."""
    out = _run(tmp_path, size, "")
    assert (SIZE in out) is small
    assert out.startswith("WARN" if small else "OK")


def test_remote_storage_only_matters_on_a_shared_home(tmp_path: Path) -> None:
    """No second level is a warning only where hosts share the home."""
    home = str(tmp_path / "home")
    assert REMOTE not in _run(tmp_path, "30.0 GB", "")
    assert REMOTE not in _run(tmp_path, "30.0 GB", "", exported=f"{home}_local")
    assert REMOTE in _run(tmp_path, "30.0 GB", "", exported=home)
    assert REMOTE in _run(tmp_path, "30.0 GB", "", exported=str(tmp_path))
    out = _run(tmp_path, "30.0 GB", "file:/shared|update-mtime=true", exported=home)
    assert out.startswith("OK")


def test_remote_storage_on_an_nfs_client(tmp_path: Path) -> None:
    """The client side is recognised by the file system type of the home."""
    stat = tmp_path / "stat"
    stat.write_text("#!/bin/sh\necho nfs\n", encoding="utf-8")
    stat.chmod(0o755)
    assert REMOTE in _run(tmp_path, "30.0 GB", "")


def test_message_names_the_config_that_is_read(tmp_path: Path) -> None:
    """With CCACHE_DIR set the user's own configuration file is not read."""
    out = _run(tmp_path, "5.0 GB", "", CCACHE_DIR="/local/ccache")
    assert "/local/ccache/ccache.conf, not ~/.config/ccache/ccache.conf" in out


def test_check_mode_runs_it() -> None:
    """The --check branch calls the function."""
    branch = SCRIPT[SCRIPT.index("if $CHECK_ONLY; then") :]
    assert "\n  check_ccache_config\n" in branch[: branch.index("RESULT: all required")]
