# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""E2E smoke cases for the confidential-market and sealed-install tools."""

from __future__ import annotations

import json

from _cli_e2e import CASES_DIR, CliRun, e2e

_RM_CASE = CASES_DIR / "rm_4b_hard" / "rm_4b_hard.json"


@e2e("gtopt-seal")
def case_seal_round_trip(ctx: CliRun) -> None:
    """keygen -> encrypt -> inspect -> decrypt gives back the plaintext."""
    prefix = ctx.tmp_path / "op"
    ctx.run(["keygen", "--out", prefix])
    key, pub = prefix.with_suffix(".key"), prefix.with_suffix(".pub")
    assert key.is_file() and pub.is_file()
    assert "gtseal-pk1:" in ctx.run(["pubkey", "--key", key]).stdout

    book = ctx.tmp_path / "book.csv"
    book.write_text("offer,price\na,10\n", encoding="utf-8")
    sealed = ctx.tmp_path / "book.csv.sealed"
    ctx.run(["encrypt", "--to", pub, "-o", sealed, book])
    assert book.read_bytes() not in sealed.read_bytes()

    header = json.loads(ctx.run(["inspect", "--json", sealed]).stdout)
    assert len(header) == 1 and len(header[0]["key_ids"]) == 1, header

    out = ctx.run(["decrypt", "--key", key, "--stdout", sealed]).stdout
    assert out == book.read_text(encoding="utf-8")


@e2e("gtopt-rm-mapping")
def case_rm_mapping_check_and_template(ctx: CliRun) -> None:
    """The canonical reserve-market case maps cleanly; template lists units."""
    report = json.loads(ctx.run(["check", "--json", _RM_CASE]).stdout)
    assert report["errors"] == [], report
    skeleton = json.loads(ctx.run(["template", _RM_CASE]).stdout)
    assert skeleton["configuration_array"], skeleton


@e2e("gtopt-verify-install")
def case_verify_install_rejects_unsealed_prefix(ctx: CliRun) -> None:
    """A prefix without a sealed manifest is a clean error (rc 2)."""
    res = ctx.run(["--prefix", ctx.tmp_path, "--json"], expect_rc=2)
    assert "no sealed manifest" in res.stderr


@e2e("gtopt-sealed-install")
def case_sealed_install_refuses_non_empty_prefix(ctx: CliRun) -> None:
    """Installing over a non-empty prefix is refused before any work."""
    (ctx.tmp_path / "old").write_text("x", encoding="utf-8")
    res = ctx.run(["--prefix", ctx.tmp_path], expect_rc=1)
    assert "is not empty" in res.stderr
