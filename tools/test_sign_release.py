# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/sign_release.sh and tools/verify_release.sh.

Each test makes a throw-away minisign key pair (``minisign -G -W``) in its
own temporary directory; no real key is ever used or stored.
"""

from __future__ import annotations

import os
import shutil
import subprocess
from pathlib import Path

import pytest

_TOOLS = Path(__file__).resolve().parent
_SIGN = _TOOLS / "sign_release.sh"
_VERIFY = _TOOLS / "verify_release.sh"
_CHECKOUT_PUB = _TOOLS.parent / ".github" / "release-signing" / "minisign.pub"

pytestmark = pytest.mark.skipif(
    shutil.which("minisign") is None or shutil.which("sha256sum") is None,
    reason="minisign / sha256sum not installed",
)


def _env(**extra: str) -> dict[str, str]:
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("GTOPT_RELEASE_MINISIGN")
    }
    env.update(extra)
    return env


def _run(cmd: list[str | Path], **extra: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(c) for c in cmd],
        capture_output=True,
        text=True,
        check=False,
        env=_env(**extra),
    )


def _keypair(tmp: Path, password: str | None = None) -> tuple[Path, Path]:
    pub, sec = tmp / "k.pub", tmp / "k.key"
    if password is None:
        cmd = ["minisign", "-G", "-W", "-p", str(pub), "-s", str(sec)]
        subprocess.run(cmd, check=True, capture_output=True)
    else:
        cmd = ["minisign", "-G", "-p", str(pub), "-s", str(sec)]
        subprocess.run(
            cmd,
            check=True,
            capture_output=True,
            input=f"{password}\n{password}\n",
            text=True,
        )
    return pub, sec


def _verify_without_default_key(tmp: Path) -> Path:
    """verify_release.sh copied out of the checkout.

    The script defaults to ``.github/release-signing/minisign.pub`` next
    to its own directory; the copy has none, so it runs hash-only.
    """
    tools = tmp / "nokey" / "tools"
    tools.mkdir(parents=True)
    copy = tools / _VERIFY.name
    shutil.copy2(_VERIFY, copy)
    return copy


def _assets(tmp: Path) -> Path:
    rel = tmp / "release"
    rel.mkdir()
    (rel / "gtopt-v9.9.9-linux-x86_64.tar.gz").write_bytes(b"\x1f\x8bbinary")
    (rel / "gtopt.cdx.json").write_text('{"bomFormat": "CycloneDX"}\n')
    return rel


def test_no_key_writes_sums_only_and_exits_zero(tmp_path: Path) -> None:
    rel = _assets(tmp_path)
    res = _run([_SIGN, rel])
    assert res.returncode == 0, res.stderr
    assert "NOT signed" in res.stdout
    assert (rel / "SHA256SUMS").is_file()
    assert not list(rel.glob("*.minisig"))
    # Hash-only verification (a copy of the script outside a checkout
    # that ships a key) passes, with a notice that origin is unchecked.
    ver = _run([_verify_without_default_key(tmp_path), rel])
    assert ver.returncode == 0, ver.stderr
    assert "only the hashes" in ver.stdout


def test_checkout_key_refuses_unsigned_release(tmp_path: Path) -> None:
    """With the checkout's minisign.pub (the default key) an unsigned
    release fails: stripping the .minisig files must not downgrade the
    check to hashes only (docs/security.md, "Release signing")."""
    if not _CHECKOUT_PUB.is_file():
        pytest.skip("this checkout ships no release-signing key")
    rel = _assets(tmp_path)
    assert _run([_SIGN, rel]).returncode == 0
    ver = _run([_VERIFY, rel])
    assert ver.returncode == 1
    assert "SHA256SUMS.minisig missing" in ver.stderr


def test_require_key_fails_without_key(tmp_path: Path) -> None:
    rel = _assets(tmp_path)
    res = _run([_SIGN, "--require-key", rel])
    assert res.returncode == 1
    assert "GTOPT_RELEASE_MINISIGN_KEY" in res.stderr


def test_sign_with_secret_env_and_verify(tmp_path: Path) -> None:
    pub, sec = _keypair(tmp_path)
    rel = _assets(tmp_path)
    key_tmp = tmp_path / "keytmp"
    key_tmp.mkdir()
    res = _run(
        [_SIGN, "--comment", "gtopt v9.9.9 commit abc", rel],
        GTOPT_RELEASE_MINISIGN_KEY=sec.read_text(),
        TMPDIR=str(key_tmp),
    )
    assert res.returncode == 0, res.stderr
    for name in ("SHA256SUMS", "gtopt.cdx.json", "gtopt-v9.9.9-linux-x86_64.tar.gz"):
        assert (rel / f"{name}.minisig").is_file()
    sig = (rel / "gtopt.cdx.json.minisig").read_text()
    assert "gtopt v9.9.9 commit abc file:gtopt.cdx.json sha256:" in sig
    # The temporary key file is removed.
    assert not list(key_tmp.iterdir())

    ver = _run([_VERIFY, "-p", pub, rel])
    assert ver.returncode == 0, ver.stderr
    assert "signatures OK" in ver.stdout
    key_line = pub.read_text().splitlines()[-1]
    assert _run([_VERIFY, "-P", key_line, rel]).returncode == 0


def test_password_protected_key(tmp_path: Path) -> None:
    pub, sec = _keypair(tmp_path, password="s3cret")
    rel = _assets(tmp_path)
    res = _run(
        [_SIGN, "--key", sec, rel],
        GTOPT_RELEASE_MINISIGN_PASSWORD="s3cret",
    )
    assert res.returncode == 0, res.stderr
    assert _run([_VERIFY, "-p", pub, rel]).returncode == 0
    (tmp_path / "x").mkdir()
    bad = _assets(tmp_path / "x")
    wrong = _run([_SIGN, "--key", sec, bad], GTOPT_RELEASE_MINISIGN_PASSWORD="no")
    assert wrong.returncode != 0


def test_tampered_asset_fails(tmp_path: Path) -> None:
    pub, sec = _keypair(tmp_path)
    rel = _assets(tmp_path)
    assert _run([_SIGN, "--key", sec, rel]).returncode == 0
    with (rel / "gtopt.cdx.json").open("a", encoding="utf-8") as f:
        f.write("tampered\n")
    ver = _run([_VERIFY, "-p", pub, rel])
    assert ver.returncode == 1
    assert "does not match" in ver.stderr


def test_resigned_sums_with_other_key_fail(tmp_path: Path) -> None:
    pub, sec = _keypair(tmp_path)
    rel = _assets(tmp_path)
    assert _run([_SIGN, "--key", sec, rel]).returncode == 0
    other = tmp_path / "other"
    other.mkdir()
    _, sec2 = _keypair(other)
    # An attacker replaces an asset and re-signs everything with their key.
    (rel / "gtopt.cdx.json").write_text("{}\n")
    assert _run([_SIGN, "--key", sec2, rel]).returncode == 0
    ver = _run([_VERIFY, "-p", pub, rel])
    assert ver.returncode == 1
    assert "bad minisign signature" in ver.stderr


def test_missing_signature_and_unlisted_file_fail(tmp_path: Path) -> None:
    pub, sec = _keypair(tmp_path)
    rel = _assets(tmp_path)
    assert _run([_SIGN, "--key", sec, rel]).returncode == 0
    (rel / "gtopt.cdx.json.minisig").unlink()
    ver = _run([_VERIFY, "-p", pub, rel])
    assert ver.returncode == 1
    assert "minisig missing" in ver.stderr

    assert _run([_SIGN, "--key", sec, rel]).returncode == 0
    (rel / "extra.so").write_bytes(b"x")
    ver = _run([_VERIFY, "-p", pub, rel])
    assert ver.returncode == 1
    assert "not listed" in ver.stderr


def test_usage_errors(tmp_path: Path) -> None:
    assert _run([_SIGN]).returncode == 2
    assert _run([_SIGN, tmp_path / "nope"]).returncode == 2
    assert _run([_SIGN, tmp_path]).returncode == 1  # empty directory
    assert _run([_VERIFY, tmp_path]).returncode == 1  # no SHA256SUMS
    assert _run([_VERIFY, "--bogus", tmp_path]).returncode == 2


def _release_job_steps() -> str:
    text = (
        Path(__file__).resolve().parent.parent / ".github" / "workflows" / "release.yml"
    ).read_text(encoding="utf-8")
    start = text.index("\n  release:\n")
    end = text.index("\n  bump-dev:\n")
    return text[start:end]


def test_release_workflow_requires_the_key_on_tag_pushes() -> None:
    """#1214 H13: a tag push must never publish unsigned assets -- the
    sign step passes --require-key there (fail closed)."""
    job = _release_job_steps()
    sign = job[job.index("tools/sign_release.sh") - 600 :]
    assert 'GITHUB_REF_TYPE" = tag' in sign
    assert "require=(--require-key)" in sign
    assert 'bash tools/sign_release.sh "${require[@]}"' in job


def test_release_workflow_attests_build_provenance() -> None:
    """#1214 H13: the assets get a build-provenance attestation (what
    verify_release.sh --attestation checks), from an action pinned by
    commit SHA, with the permissions it needs."""
    import re

    job = _release_job_steps()
    assert re.search(
        r"uses: actions/attest-build-provenance@[0-9a-f]{40} # v\d", job
    ), "attest-build-provenance missing or not pinned by SHA"
    assert "subject-path: dist/*" in job
    assert "id-token: write" in job and "attestations: write" in job


def test_release_workflow_pins_python_build_tools() -> None:
    """#1214 H13: no unpinned `pip install` in the release workflow; the
    Python job installs build/twine from the hash-pinned lock, which
    covers every package of its .in file with sha256 hashes."""
    import re

    root = Path(__file__).resolve().parent.parent
    wf = (root / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
    for m in re.finditer(r"pip install([^\n]*(?:\\\n[^\n]*)*)", wf):
        cmd = m.group(1)
        local = re.search(r"dist/|\.whl", cmd)
        assert local or "--require-hashes" in cmd, f"unpinned pip install:{cmd}"
    assert "requirements-build-lock.txt" in wf
    lock = (root / "tools" / "release" / "requirements-build-lock.txt").read_text()
    pins = dict(re.findall(r"^([a-z0-9][a-z0-9._-]*)==(\S+)", lock, re.MULTILINE))
    for name in ("build", "setuptools", "wheel", "twine"):
        assert name in pins, name
    blocks = re.split(r"\n(?=[a-z0-9])", lock)
    for block in blocks:
        if "==" in block:
            assert "--hash=sha256:" in block, block.splitlines()[0]


def test_release_workflow_containers_pinned_by_digest() -> None:
    """#1214 H13: every container image of the release workflow is pinned
    by sha256 digest."""
    import re

    root = Path(__file__).resolve().parent.parent
    wf = (root / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
    images = re.findall(r"^\s*image:\s*'?([^'\s]+)'?\s*$", wf, re.MULTILINE)
    literal = [i for i in images if "${{" not in i]
    assert literal, "no container images found"
    for image in literal:
        assert re.search(r"@sha256:[0-9a-f]{64}$", image), image


def test_release_tag_builds_restore_no_cache() -> None:
    """#1214 H13: a tag build (the signed release) restores no ccache,
    CPM-source or HiGHS cache -- a restored cache is not re-verified
    byte for byte -- while dry runs may."""
    import re

    root = Path(__file__).resolve().parent.parent
    wf = (root / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
    steps = re.split(r"\n      - ", wf)
    cache_steps = [
        st for st in steps if re.search(r"uses: (actions/cache|hendrikmuhs/ccache)", st)
    ]
    assert len(cache_steps) >= 4, len(cache_steps)
    for st in cache_steps:
        head = st.splitlines()[0]
        if "hendrikmuhs/ccache" in st:
            assert "restore: ${{ github.ref_type != 'tag' }}" in st, head
        else:
            assert re.search(r"if: github\.ref_type != 'tag'", st), head
