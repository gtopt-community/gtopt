# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""TLS certificate verification for operator HTTP clients.

Every operator client verifies server certificates.  The value handed to
``requests`` (``verify=``) comes from :func:`tls_verify`:

* an explicit ``ca_bundle`` (the ``--ca-bundle`` CLI option, see
  :func:`add_ca_bundle_argument`), else ``$GTOPT_CA_BUNDLE`` -> that CA
  bundle file or ``c_rehash`` directory (corporate proxies, private CAs);
  a missing path is an error, never a silent fallback;
* otherwise ``True`` (the certifi / system bundle), or -- when the caller
  names extra intermediate certificates a server fails to send -- a
  bundle made of certifi's roots plus those intermediates.

Verification can not be turned off.  The former ``$GTOPT_INSECURE_TLS``
opt-out is refused with :class:`TlsConfigError` so a stale setting fails
loudly instead of being ignored; point ``$GTOPT_CA_BUNDLE`` at the CA
that signs the server (or its proxy) instead.

Clients built on :mod:`urllib` (no ``verify=``) take an
:class:`ssl.SSLContext` from :func:`ssl_context` with the same trust
(system store plus certifi's roots, or only the configured bundle) and
turn a certificate failure into a :class:`TlsVerificationError` naming
the host and the fix (:func:`raise_if_tls_failure`).

The extra-intermediate case exists for servers with an incomplete chain
(the leaf certificate arrives without its intermediate).  Shipping the
public intermediate keeps verification ON without asking every user to
build a CA bundle by hand.
"""

from __future__ import annotations

import argparse
import hashlib
import logging
import os
import ssl
import tempfile
from collections.abc import Mapping, Sequence
from pathlib import Path
from urllib.parse import urlsplit

from gtopt_operators.auth import redact

_LOG = logging.getLogger("gtopt_operators.tls")

#: Environment variable naming a CA bundle file used instead of certifi's.
ENV_CA_BUNDLE = "GTOPT_CA_BUNDLE"
#: Retired opt-out variable; setting it to a true value is an error.
ENV_INSECURE = "GTOPT_INSECURE_TLS"

_TRUE = frozenset({"1", "true", "yes", "on"})

#: One-line advice appended to TLS errors.
TLS_HINT = (
    f"TLS certificate verification is always on; if the server (or a "
    f"proxy) uses a private CA or an incomplete chain, pass --ca-bundle "
    f"PATH or set ${ENV_CA_BUNDLE}=PATH to a PEM bundle that includes it"
)


class TlsConfigError(ValueError):
    """The TLS configuration is invalid (missing CA bundle, opt-out set)."""


class TlsVerificationError(ConnectionError):
    """A server certificate could not be verified (never retried)."""


def _check_bundle(path: str, origin: str) -> str:
    if not Path(path).exists():
        raise TlsConfigError(f"CA bundle {path!r} (from {origin}) does not exist")
    return path


def _cache_dir(environ: Mapping[str, str]) -> Path:
    base = environ.get("XDG_CACHE_HOME") or str(Path.home() / ".cache")
    return Path(base) / "gtopt" / "tls"


def bundle_with_intermediates(
    extra: Sequence[Path], environ: Mapping[str, str] | None = None
) -> str:
    """Return a CA bundle path holding certifi's roots plus *extra* PEMs.

    The bundle is written once per content (the file name carries its
    sha256) under ``$XDG_CACHE_HOME/gtopt/tls`` with an atomic rename.
    """
    import certifi  # pylint: disable=import-outside-toplevel

    env = os.environ if environ is None else environ
    parts = [Path(certifi.where()).read_bytes()]
    parts += [Path(p).read_bytes() for p in extra]
    blob = b"\n".join(parts)
    digest = hashlib.sha256(blob).hexdigest()[:16]
    out_dir = _cache_dir(env)
    out = out_dir / f"ca-bundle-{digest}.pem"
    if out.is_file() and out.read_bytes() == blob:
        return str(out)
    out_dir.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=".ca-bundle-", dir=out_dir)
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(blob)
        os.replace(tmp, out)
    except BaseException:
        Path(tmp).unlink(missing_ok=True)
        raise
    return str(out)


def tls_verify(
    environ: Mapping[str, str] | None = None,
    *,
    extra_intermediates: Sequence[Path] = (),
    ca_bundle: str | os.PathLike[str] | None = None,
) -> bool | str:
    """Return the ``verify=`` value for ``requests`` (see module doc).

    Raises:
        TlsConfigError: the CA bundle does not exist, or the retired
            ``$GTOPT_INSECURE_TLS`` opt-out is set.
    """
    env = os.environ if environ is None else environ
    if env.get(ENV_INSECURE, "").strip().lower() in _TRUE:
        raise TlsConfigError(f"${ENV_INSECURE} is no longer supported: {TLS_HINT}")
    if ca_bundle is not None and str(ca_bundle).strip():
        return _check_bundle(str(ca_bundle).strip(), "--ca-bundle")
    bundle = env.get(ENV_CA_BUNDLE, "").strip()
    if bundle:
        return _check_bundle(bundle, f"${ENV_CA_BUNDLE}")
    if extra_intermediates:
        return bundle_with_intermediates(extra_intermediates, env)
    return True


def require_verification(verify: bool | str) -> bool | str:
    """Return *verify* unchanged; refuse ``False`` (verification off)."""
    if verify is False:
        raise TlsConfigError(f"refusing verify_tls=False: {TLS_HINT}")
    return verify


def add_ca_bundle_argument(parser: argparse.ArgumentParser) -> None:
    """Add ``--ca-bundle PATH`` to *parser* (see :func:`apply_ca_bundle`)."""
    parser.add_argument(
        "--ca-bundle",
        metavar="PATH",
        default=None,
        help=(
            "PEM CA bundle (or c_rehash directory) used to verify HTTPS "
            f"servers instead of certifi's; overrides ${ENV_CA_BUNDLE}"
        ),
    )


def apply_ca_bundle(path: str | os.PathLike[str] | None) -> None:
    """Export a ``--ca-bundle`` value as ``$GTOPT_CA_BUNDLE`` for this process.

    Every client resolves its ``verify=`` value through :func:`tls_verify`,
    so the option reaches them all.  The path is checked here so a typo
    fails before any request is made.
    """
    if path is None or not str(path).strip():
        return
    os.environ[ENV_CA_BUNDLE] = _check_bundle(str(path).strip(), "--ca-bundle")


def ssl_context(
    environ: Mapping[str, str] | None = None,
    *,
    ca_bundle: str | os.PathLike[str] | None = None,
) -> ssl.SSLContext:
    """Return a verifying :class:`ssl.SSLContext` for :mod:`urllib` clients.

    The trust matches :func:`tls_verify`: a configured CA bundle (file or
    ``c_rehash`` directory) replaces every other root; otherwise the
    system store is used *plus* certifi's roots, so a host whose system
    store lacks a public root still verifies and a CA added to the
    system store keeps working.
    """
    verify = tls_verify(environ, ca_bundle=ca_bundle)
    if isinstance(verify, str):
        if Path(verify).is_dir():
            return ssl.create_default_context(capath=verify)
        return ssl.create_default_context(cafile=verify)
    import certifi  # pylint: disable=import-outside-toplevel

    ctx = ssl.create_default_context()
    ctx.load_verify_locations(cafile=certifi.where())
    return ctx


def _tls_cause(exc: BaseException) -> ssl.SSLError | None:
    """The :class:`ssl.SSLError` behind *exc*, if any.

    Walks the exception chain plus the ``reason`` attribute and exception
    ``args`` that :mod:`urllib` (``URLError.reason``), urllib3
    (``MaxRetryError.reason``) and :mod:`requests` use to wrap it.
    """
    seen: set[int] = set()
    todo: list[BaseException] = [exc]
    while todo:
        cur = todo.pop()
        if id(cur) in seen:
            continue
        seen.add(id(cur))
        if isinstance(cur, ssl.SSLError):
            return cur
        nxt: list[object] = [
            cur.__cause__,
            cur.__context__,
            getattr(cur, "reason", None),
            *cur.args,
        ]
        todo.extend(e for e in nxt if isinstance(e, BaseException))
    return None


def raise_if_tls_failure(exc: BaseException, url: str) -> None:
    """Raise :class:`TlsVerificationError` when *exc* is a TLS failure.

    The message names only the host of *url* (never its query string,
    which may carry an API key) and ends with :data:`TLS_HINT`.  Any
    other exception is left to the caller.
    """
    cause = _tls_cause(exc)
    if cause is None:
        return
    host = urlsplit(url).hostname or "?"
    detail = (
        getattr(cause, "verify_message", None)
        or getattr(cause, "reason", None)
        or str(cause)
    )
    raise TlsVerificationError(
        f"TLS verification failed for {host}: {redact(str(detail))}; {TLS_HINT}"
    ) from None
