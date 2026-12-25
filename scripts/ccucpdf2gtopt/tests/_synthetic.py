# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic ``pdftotext -layout`` text of the CCUC PDF tables."""

from __future__ import annotations

_HEADER = """              Incorporating Transmission Losses in
     Contingency-Constrained Energy and Reserve Scheduling;
                   {title} System Data

      Nomenclature

   Ci,t   Cost rates.

                                                  1
"""


def synthetic_text(system: str = "ieee118", *, bad_bus: bool = False) -> str:
    """Build synthetic ``pdftotext -layout`` text for *system* (``ieee118`` / ``rts24``)."""
    is_118 = system == "ieee118"
    title = "IEEE 118-Bus" if is_118 else "24-Bus"
    tag = "118-bus system" if is_118 else "24-bus system"
    b2 = 99 if bad_bus else 2
    out = [_HEADER.format(title=title)]
    out.append(
        f"   1 Data for Dispatchable Generating Units\n\n   Table 1: {tag}: Economic data.\n"
    )
    out.append("      Unit Bus   Cf    Cv    Csu   Csd   Cup   Cdn\n")
    out.append("               ($) ($/MWh) ($)   ($)   ($/MW/h) ($/MW/h)\n")
    out.append("       1    1  31.67 26.24   40    20   10.5   2.6\n")
    out.append("       2    2  31.67 25.24   40    20   10.1   2.5\n")
    out.append("                              Continued on next page\n\n   3\n")
    out.append("   Table 1 continued.\n")
    out.append("       3    3  10.15 17.82   50    25    7.1   1.8\n\n")
    out.append(f"   Table 2: {tag}: Technical data for generating units.\n")
    out.append("      Unit Bus  Pmin Pmax   RU   RD   SU   SD   Rup   Rdn\n")
    out.append("                 (MW) (MW) (MW/h) (MW/h) (MW) (MW) (MW) (MW)\n")
    out.append("       1    1     5   30    15   15   15   15    5     5\n")
    out.append(f"       2    {b2}     5   30    15   15   15   15    5     5\n")
    out.append("       3    3    25  100    50   50   50   50   47.5  47.5\n")
    out.append(
        f"   Table 3: {tag}: Initial statuses and minimum up and down times of generating units.\n"
    )
    out.append("      Unit Bus   P0  N0off N0on  UT   DT\n")
    out.append("                 (MW)  (h)   (h)  (h)  (h)\n")
    out.append("       1    1      5     0    1    2    1\n")
    out.append("       2    2      0     3    0    1    4\n")
    out.append("       3    3      0     1    0    5    5\n\n")
    out.append("    2 Transmission Line Data\n\n")
    out.append(f"   Table 4: {tag}: Transmission line data.\n")
    out.append("      Line Origin bus Destination bus   Rl      Xl      Fl\n")
    out.append("                                      (p.u.)  (p.u.)  (MW)\n")
    out.append("       1      1        2              0.0303 0.0999   175\n")
    out.append("       2      2        3              0.0129 0.0424   175\n")
    out.append("       3      3        1              0.0187 0.0616   175\n\n")
    out.append("    3 Demand data\n\n")
    if is_118:
        out.append(f"   Table 5: {tag}: Nodal peak demands.\n")
        out.append("      Load Bus  Peak demand    Load Bus  Peak demand\n")
        out.append("                    (MW)                   (MW)\n")
        out.append("       1    1     100.0        2    2      50.0\n")
        out.append("       3    3      20.0        –    –       –\n")
        out.append(f"   Table 6: {tag}: Hourly scaling factors for nodal demands.\n")
        out.append("      Hour Factor (%)   Hour Factor (%)\n")
        for h in range(1, 13):
            out.append(
                f"       {h:2d}     {50 + h:3d}          {h + 12:2d}    {50 + h + 12:3d}\n"
            )
    else:
        out.append(f"   Table 5: {tag}: System demands.\n")
        out.append("      Period System demand (MW)   Period System demand (MW)\n")
        for h in range(1, 13):
            m1, m2 = 2000 + 10 * h, 2000 + 10 * (h + 12)
            out.append(
                f"        {h:2d}      {m1:.3f}          {h + 12:2d}    {m2:.3f}\n"
            )
        out.append(f"   Table 6: {tag}: Nodal consumptions.\n")
        out.append("      Demand Bus Consumption (%)\n")
        out.append("       1     1        50.0\n")
        out.append("       2     2        30.0\n")
        out.append("       3     3        20.0\n")
    return "".join(out)
