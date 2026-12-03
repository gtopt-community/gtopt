# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``python -m gtopt_sealed``: same as ``gtopt-verify-install``."""

import sys

from gtopt_sealed._cli import verify_main

sys.exit(verify_main())
