# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic fixtures in the layouts of IEEE DataPort 8pp1-dq41.

The numbers are made up (two or three small plants); only the file
layouts copy the published ones: the 14-column table in m3/s (SSE2), the
14-column table in hm3/h (SSP4, SUL7, SSE15) and the two-table layout
with a lost decimal point (SSE23).
"""

from __future__ import annotations

from pathlib import Path

import pytest

#: Two plants in cascade, 14-column table, q_max in m3/s (SSE2 layout).
SYSTEM_M3S = """\
%
% TOY2
%
% forebay elevation function e_f=cv0+cv1*v_med
% number of hydro plants
nh=2;

% hydro plants: (1) Upper Dam, (2) São Lower

% hydro plant, vol_min, vol_max, v0, cv0, cv1, cq0, cq1, produt, qmin, qmax , ifrom, ito, gen.capacity
------------------------------------------------------------------------------------------
1  100  1100  1100  500.0  0.02  480.0  0.01  0.009  0  100  1 2  45
2  200   200   200  400.0  0.0   370.0  0.02  0.009  0  150  2 3  50
%----------------------------------------------------------------------------------------
- minimum and maximum reservoir volumes: vol_min (hm^3), vol_max (hm^3)
c_0=0.23; %($/h)
c_1=0.748; %($/puh)
c_2=0.0168; %($/pu^2h)
pd=80; % (MW)
factors=[0.88 0.83 0.82 0.84 0.91 0.90 0.88 0.88 0.92 1 0.96 0.90]';
"""

#: Same plants, q_max in hm3/h, nh too large (SSP4 quirk).
SYSTEM_HM3H = (
    SYSTEM_M3S.replace("nh=2;", "nh=7;")
    .replace("0  100  1 2  45", "0  0.36  1 2  45")
    .replace("0  150  2 3  50", "0  0.54  2 3  50")
)

#: Two-table layout (SSE23) with a lost decimal point and dot-style names.
SYSTEM_TWO_TABLE = """\
% TOY2B
nh=2;
% hydro plants
% 1.Upper Dam. 2. Lower 1.
% hydro plant, vol_min, vol_max, produt, q_max, ifrom, ito, gen. capacity
  1   100  1100 0.009  0.36  1  2  45
  2   200   200 0.009  0.54  2  3  50
- coefficients
% hydro plant, cv0, cv1, cq0, cq1
    1  500.0   2.0e-02   480.0   1 000000e-02
    2  400.0   0.00      370.0   2.0e-02 ];
c_0=0.23;
c_1=0.748;
c_2=0.0168;
pd=80;
factors=[0.88 0.83 0.82 0.84 0.91 0.90 0.88 0.88 0.92 1 0.96 0.90]';
"""

MONTHS_PER_ROW = 1


def inflow_text(years: int = 2, first: str = "May/04", short_tail: bool = True) -> str:
    """Inflow file: ``years`` x 12 rows of 2 columns, natural flows."""
    lines = [
        "% inflows_TOY2.m",
        "% monthly natural inflows in m^3/s,",
        f"% Period: from {first} to April/06",
        "% Hydro plants: Upper Dam (1), Lower (2)",
        "(1)     (2)",
        "------------",
    ]
    for y in range(years):
        for m in range(12):
            up = 40.0 + 10.0 * ((m + y) % 4)
            low = up + (5.0 if m % 3 else -2.0)  # one negative increment in 3
            lines.append(f"{up:.2f}\t{low:.2f}")
    if short_tail:
        lines.append("33.0")
    return "\n".join(lines) + "\n"


@pytest.fixture(name="toy_dir")
def fixture_toy_dir(tmp_path: Path) -> Path:
    """A directory with ``TOY2.txt`` + ``inflows_TOY2.txt`` (Latin-1)."""
    (tmp_path / "TOY2.txt").write_bytes(SYSTEM_M3S.encode("latin-1"))
    (tmp_path / "inflows_TOY2.txt").write_text(inflow_text(), encoding="utf-8")
    return tmp_path
