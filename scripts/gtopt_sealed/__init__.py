# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Sealed (tamper-evident, read-only) install of the gtopt Python tools.

A sealed install is a root-owned, read-only prefix::

    <prefix>/lib/                      packages (hash-pinned wheels only)
    <prefix>/bin/<tool>                isolated launchers (python -I -B -S)
    <prefix>/share/gtopt-python/
        sealed.json                    interpreter + gtopt binary pins
        sealed-manifest.json(.minisig) in-toto Statement: every file's SHA-256
        SEALED-SHA256SUMS(.minisig)    the same, ``sha256sum -c`` format

Every launcher verifies the whole tree against the signed manifest before
it imports the tool, and refuses to run on any difference.  Design, threat
model and standards mapping: docs/security/sealed-install.md.

Modules (the runtime path imports the standard library only):

* :mod:`gtopt_sealed._manifest` -- build / verify the tree manifest;
* :mod:`gtopt_sealed._runtime` -- the launcher's start-up check;
* :mod:`gtopt_sealed._install` -- the installer (``gtopt-sealed-install``);
* :mod:`gtopt_sealed._lock` -- the runtime hash lock;
* :mod:`gtopt_sealed._cli` -- ``gtopt-verify-install``.
"""
