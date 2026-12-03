#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# Sealed install of the gtopt Python tools (docs/security/sealed-install.md).
#
#   sudo tools/sealed_python_install.sh --prefix /opt/gtopt-python \
#        --python /usr/bin/python3.12 --gtopt-bin /opt/gtopt/bin/gtopt \
#        --sign-key /secure/site-release.key --require-signature
#
# Every option is passed to gtopt-sealed-install (``--help`` lists them).
# The installer itself runs isolated (-I) from this checkout's scripts/;
# it never touches an existing development install.
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
scripts=$(cd -- "${here}/../scripts" && pwd)
python=${GTOPT_SEALED_INSTALLER_PYTHON:-python3}
exec "${python}" -I -c '
import sys
sys.path.insert(0, sys.argv.pop(1))
from gtopt_sealed._install import main
sys.exit(main(sys.argv[1:]))
' "${scripts}" "$@"
