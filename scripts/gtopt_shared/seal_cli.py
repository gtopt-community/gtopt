# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-seal``: keys and sealed (encrypted) files for confidential inputs.

Subcommands::

    gtopt-seal keygen --out operator          # operator.key (0600) + .pub
    gtopt-seal encrypt --to operator.pub ReserveMarket/offers.parquet
    gtopt-seal decrypt --key operator.key ReserveMarket/offers.parquet.gtseal
    gtopt-seal inspect ReserveMarket/offers.parquet.gtseal
    gtopt-seal signkey --out bidder        # bidder.minisign.key + .pub
    gtopt-seal encrypt --to operator.pub --sign bidder.minisign.key FILE
    gtopt-seal sign --key bidder.minisign.key FILE.gtseal

Signatures (``<file>.gtseal.minisig``, minisign format, over the
ciphertext) authenticate the bidder; gtopt checks them against the
operator's allow-list (``--bidder-keys-dir``).  ``minisign -S`` on the
sealed file works as well.

``decrypt`` is for the operator's own audits: it writes the plaintext 0600
and never overwrites.  ``inspect`` shows the header and the key ids, never
the content.  See ``docs/security/encrypted-inputs.md``.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

from gtopt_shared import sealed_file as sf
from gtopt_shared.check_options import parse_args_checked


def _cmd_keygen(args: argparse.Namespace) -> int:
    out = Path(args.out)
    key_path = out.with_name(out.name + ".key")
    pub_path = out.with_name(out.name + ".pub")
    for p in (key_path, pub_path):
        if p.exists() or p.is_symlink():
            print(f"gtopt-seal: {p} exists; refusing to overwrite", file=sys.stderr)
            return 1
    sk = sf.generate_secret_key()
    pk = sf.public_key_of(sk)
    sf.write_private_file(key_path, sf.format_secret_key(sk).encode("ascii"))
    pub_path.write_text(sf.format_public_key(pk), encoding="ascii")
    print(f"secret key: {key_path} (0600, keep it private)")
    print(f"public key: {pub_path} (key id {sf.key_id(pk)})")
    return 0


def _cmd_pubkey(args: argparse.Namespace) -> int:
    sk = sf.load_secret_key_file(args.key)
    sys.stdout.write(sf.format_public_key(sf.public_key_of(sk)))
    return 0


def _load_signer(path: str | None):
    if path is None:
        return None
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts import signing

    return signing.parse_secret_key(Path(path).read_text(encoding="ascii"))


def _sign_file(path: Path, signer) -> Path:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts import signing

    sig = Path(str(path) + ".minisig")
    sig.write_text(
        signing.sign(path.read_bytes(), signer, file_name=path.name), encoding="ascii"
    )
    return sig


def _cmd_signkey(args: argparse.Namespace) -> int:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts import signing

    out = Path(args.out)
    key_path = out.with_name(out.name + ".minisign.key")
    pub_path = out.with_name(out.name + ".minisign.pub")
    for p in (key_path, pub_path):
        if p.exists() or p.is_symlink():
            print(f"gtopt-seal: {p} exists; refusing to overwrite", file=sys.stderr)
            return 1
    key = signing.generate_keypair()
    signing.write_keypair(key, key_path, pub_path)
    print(f"signing key: {key_path} (0600, keep it private)")
    print(f"public key: {pub_path} (key id {key.key_id_hex}; give it to the operator)")
    return 0


def _cmd_sign(args: argparse.Namespace) -> int:
    signer = _load_signer(args.key)
    for name in args.files:
        sig = _sign_file(Path(name), signer)
        print(f"{sig}: signed by key id {signer.key_id_hex}")
    return 0


def _cmd_encrypt(args: argparse.Namespace) -> int:
    recipients = [sf.load_public_key_file(p) for p in args.to]
    signer = _load_signer(args.sign)
    if args.output and len(args.files) != 1:
        print("gtopt-seal: --output needs exactly one file", file=sys.stderr)
        return 2
    for name in args.files:
        src = Path(name)
        role = args.role or sf.default_role(src)
        dst = Path(args.output) if args.output else Path(str(src) + sf.FILE_SUFFIX)
        if dst.exists() and not args.force:
            print(f"gtopt-seal: {dst} exists (use --force)", file=sys.stderr)
            return 1
        sealed = sf.seal(src.read_bytes(), role, recipients)
        dst.write_bytes(sealed)
        signed = ""
        if signer is not None:
            _sign_file(dst, signer)
            signed = f", signed by {signer.key_id_hex}"
        print(f"{dst}: role {role}, {len(recipients)} recipient(s){signed}")
    return 0


def _cmd_decrypt(args: argparse.Namespace) -> int:
    sk = sf.load_secret_key_file(args.key)
    if args.output and len(args.files) != 1:
        print("gtopt-seal: --output needs exactly one file", file=sys.stderr)
        return 2
    for name in args.files:
        src = Path(name)
        plain = sf.open_sealed(src.read_bytes(), sk, args.role)
        if args.stdout:
            sys.stdout.buffer.write(plain)
            continue
        if args.output:
            dst = Path(args.output)
        elif src.suffix == sf.FILE_SUFFIX:
            dst = src.with_suffix("")
        else:
            dst = Path(str(src) + ".plain")
        if dst.exists() or dst.is_symlink():
            print(f"gtopt-seal: {dst} exists; refusing to overwrite", file=sys.stderr)
            return 1
        sf.write_private_file(dst, plain)
        print(f"{dst}: decrypted (0600)", file=sys.stderr)
    return 0


def _cmd_inspect(args: argparse.Namespace) -> int:
    rows = []
    for name in args.files:
        info = sf.inspect(Path(name).read_bytes())
        rows.append(
            {
                "file": name,
                "version": info.version,
                "role": info.role,
                "key_ids": info.key_ids,
                "chunk_size": info.chunk_size,
                "header_size": info.header_size,
                "payload_size": info.payload_size,
            }
        )
    if args.json:
        print(json.dumps(rows, indent=1))
    else:
        for r in rows:
            print(
                f"{r['file']}: gtseal v{r['version']}, role {r['role']}, "
                f"recipients {', '.join(r['key_ids'])}, "
                f"payload {r['payload_size']} bytes"
            )
    return 0


def make_parser() -> argparse.ArgumentParser:
    """Argument parser of ``gtopt-seal``."""
    p = argparse.ArgumentParser(
        prog="gtopt-seal",
        description="Keys and sealed (encrypted) files for gtopt confidential "
        "market inputs (docs/security/encrypted-inputs.md).",
    )
    sub = p.add_subparsers(dest="command", required=True)

    k = sub.add_parser("keygen", help="write an operator keypair")
    k.add_argument("--out", required=True, help="path prefix: PREFIX.key/.pub")
    k.set_defaults(func=_cmd_keygen)

    pk = sub.add_parser("pubkey", help="print the public key of a secret key")
    pk.add_argument("--key", required=True)
    pk.set_defaults(func=_cmd_pubkey)

    e = sub.add_parser("encrypt", help="seal files to public keys")
    e.add_argument("--to", action="append", required=True, help="public key file")
    e.add_argument("--role", help="role (default: from the file path)")
    e.add_argument("-o", "--output")
    e.add_argument("--force", action="store_true")
    e.add_argument("--sign", help="bidder minisign secret key: also write FILE.minisig")
    e.add_argument("files", nargs="+")
    e.set_defaults(func=_cmd_encrypt)

    d = sub.add_parser("decrypt", help="open sealed files (operator audits)")
    d.add_argument("--key", required=True, help="secret key file (0600)")
    d.add_argument("--role", help="refuse a file sealed with another role")
    d.add_argument("-o", "--output")
    d.add_argument("--stdout", action="store_true")
    d.add_argument("files", nargs="+")
    d.set_defaults(func=_cmd_decrypt)

    sk_ = sub.add_parser("signkey", help="write a bidder minisign keypair")
    sk_.add_argument("--out", required=True, help="PREFIX.minisign.key/.pub")
    sk_.set_defaults(func=_cmd_signkey)

    s = sub.add_parser("sign", help="sign sealed files (FILE.minisig)")
    s.add_argument("--key", required=True, help="minisign secret key")
    s.add_argument("files", nargs="+")
    s.set_defaults(func=_cmd_sign)

    i = sub.add_parser("inspect", help="show the header, never the content")
    i.add_argument("--json", action="store_true")
    i.add_argument("files", nargs="+")
    i.set_defaults(func=_cmd_inspect)
    return p


def main(argv: list[str] | None = None) -> int:
    """Entry point of ``gtopt-seal``."""
    args = parse_args_checked(make_parser(), argv)
    try:
        return int(args.func(args))
    except (sf.SealError, OSError, ValueError) as exc:
        print(f"gtopt-seal: {exc}", file=sys.stderr)
        return 1
