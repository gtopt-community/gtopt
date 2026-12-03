# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures: a small synthetic feeder in both MATPOWER unit conventions.

``RING`` is a 5-bus, 11 kV feeder with one loop: the substation (bus 1)
feeds 2-3 and 4-5, and the normally open tie 3-5 closes the loop, so one
of the five branches of the loop 1-2-3-5-4-1 must open.
"""

from __future__ import annotations

import pytest

# bus_i type Pd Qd Gs Bs area Vm Va baseKV zone Vmax Vmin  (kW, kVAr)
_BUS = """\
\t1\t3\t0\t0\t0\t0\t1\t1\t0\t11\t1\t1\t1;
\t2\t1\t400\t200\t0\t0\t1\t1\t0\t11\t1\t1.1\t0.9;
\t3\t1\t900\t400\t0\t0\t1\t1\t0\t11\t1\t1.1\t0.9;
\t4\t1\t300\t100\t0\t0\t1\t1\t0\t11\t1\t1.1\t0.9;
\t5\t1\t700\t300\t0\t0\t1\t1\t0\t11\t1\t1.1\t0.9;
"""
# fbus tbus r x b rateA rateB rateC ratio angle status angmin angmax (ohm)
_BRANCH = """\
\t1\t2\t0.40\t0.30\t0\t0\t0\t0\t0\t0\t1\t-360\t360;
\t2\t3\t0.90\t0.60\t0\t0\t0\t0\t0\t0\t1\t-360\t360;
\t1\t4\t0.50\t0.40\t0\t0\t0\t0\t0\t0\t1\t-360\t360;
\t4\t5\t0.60\t0.50\t0\t0\t0\t0\t0\t0\t1\t-360\t360;
\t3\t5\t0.70\t0.70\t0\t0\t0\t0\t0\t0\t0\t-360\t360;
"""


def ring_text(per_unit: bool = False) -> str:
    """The ring feeder as a MATPOWER file (v2 ohm/kW, or p.u./MW)."""
    bus, branch = _BUS, _BRANCH
    tail = (
        "Vbase = mpc.bus(1, BASE_KV) * 1e3;\n"
        "Sbase = mpc.baseMVA * 1e6;\n"
        "mpc.branch(:, [BR_R BR_X]) = mpc.branch(:, [BR_R BR_X]) "
        "/ (Vbase^2 / Sbase);\n"
    )
    if per_unit:
        zb = 11.0 * 11.0 / 10.0

        def conv(row: str, cols: tuple[int, ...], f: float) -> str:
            toks = row.strip().rstrip(";").split("\t")
            for c in cols:
                toks[c] = repr(float(toks[c]) * f)
            return "\t" + "\t".join(toks) + ";\n"

        bus = "".join(conv(r, (2, 3), 1e-3) for r in _BUS.splitlines())
        branch = "".join(conv(r, (2, 3), 1.0 / zb) for r in _BRANCH.splitlines())
        tail = ""
    return (
        "function mpc = ring\n"
        "%% ring test feeder\n"
        "mpc.version = '2';\n"
        "mpc.baseMVA = 10;\n"
        "%% bus data\n"
        "mpc.bus = [ %% comment\n" + bus + "];\n"
        "mpc.gen = [\n\t1\t0\t0\t10\t-10\t1\t100\t1\t10\t0;\n];\n"
        "mpc.branch = [\n" + branch + "];\n" + tail
    )


@pytest.fixture(name="ring_m")
def fixture_ring_m() -> str:
    """MATPOWER text of the ring feeder (ohms, kW)."""
    return ring_text()
