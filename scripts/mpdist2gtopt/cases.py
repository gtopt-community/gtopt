# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Benchmark registry: MATPOWER case, extra ties, published optimum.

The published numbers are the minimum-loss radial configurations
reported in the reconfiguration literature.  Each is checked here by
recomputing the reported configuration with the exact AC power flow of
:mod:`mpdist2gtopt.acflow` (``tests/test_cases_online.py``): the losses
and minimum voltage agree to the digits the papers print, so the data
read from MATPOWER is the data the papers used.

Branch numbers are MATPOWER's 1-based branch rows (the papers' switch
numbers); the ties of the 69-bus feeder are rows 69-73, appended to
MATPOWER's radial ``case69``.
"""

from __future__ import annotations

from dataclasses import dataclass, field

from .matpower import MpBranch, MpCase


@dataclass(frozen=True)
class Published:
    """A published minimum-loss configuration and where it comes from."""

    base_loss_kw: float
    opt_loss_kw: float
    opt_open: tuple[int, ...]
    opt_vmin: float
    source: str
    #: Branches whose opening is equivalent to one in ``opt_open``
    #: (zero-load buses in series), as ``{published: (alternatives)}``.
    equivalent: dict[int, tuple[int, ...]] = field(default_factory=dict)


@dataclass(frozen=True)
class Benchmark:
    """One reconfiguration benchmark."""

    name: str
    matpower: str
    description: str
    published: Published
    #: Extra normally open ties ``(from, to, r_ohm, x_ohm)``.
    extra_ties: tuple[tuple[int, int, float, float], ...] = ()
    data_note: str = ""


#: Ties of the reconfiguration version of the 69-bus feeder (MATPOWER's
#: ``case69`` is the radial feeder of Baran & Wu's capacitor paper).
#: These impedances reproduce the widely reported 99.62 kW / 0.9428 p.u.
#: optimum exactly; a second set in circulation (15-46 and 27-65 at
#: 1.0 + j0.5, 50-59 at 2.0 + j1.0 ohm, e.g. DNRlib) gives 98.60 kW.
TIES_69 = (
    (11, 43, 0.5, 0.5),
    (13, 21, 0.5, 0.5),
    (15, 46, 1.0, 1.0),
    (50, 59, 2.0, 2.0),
    (27, 65, 1.0, 1.0),
)

BENCHMARKS: dict[str, Benchmark] = {
    "case33bw": Benchmark(
        name="case33bw",
        matpower="case33bw",
        description="Baran & Wu 33-bus, 12.66 kV, 37 branches (5 ties)",
        published=Published(
            base_loss_kw=202.68,
            opt_loss_kw=139.55,
            opt_open=(7, 9, 14, 32, 37),
            opt_vmin=0.9378,
            source=(
                "Baran & Wu, IEEE TPWRD 4(2) 1989 (base case); optimum "
                "139.55 kW, global optimum of Jabr, Singh & Pal, IEEE TPWRS 27(2) "
                "2012, doi:10.1109/TPWRS.2011.2180406"
            ),
        ),
    ),
    "case69": Benchmark(
        name="case69",
        matpower="case69",
        description="Baran & Wu 69-bus, 12.66 kV, 73 branches (5 ties)",
        published=Published(
            base_loss_kw=224.98,
            opt_loss_kw=99.62,
            opt_open=(14, 57, 61, 69, 70),
            opt_vmin=0.9428,
            source=(
                "Baran & Wu, IEEE TPWRD 4(1) 1989 (feeder); optimum 99.62 kW "
                "with switches 14, 57 (or 55/56/58), 61, 69, 70 open, as "
                "reported by the reconfiguration literature"
            ),
            equivalent={57: (55, 56, 58)},
        ),
        extra_ties=TIES_69,
        data_note=(
            "ties 69-73 appended (not in MATPOWER case69); impedances "
            "checked by the exact AC loss of the published optimum"
        ),
    ),
    "case136ma": Benchmark(
        name="case136ma",
        matpower="case136ma",
        description="Mantovani et al. 136-bus, 13.8 kV, 156 branches (21 ties)",
        published=Published(
            base_loss_kw=320.36,
            opt_loss_kw=280.19,
            opt_open=(
                7,
                35,
                51,
                90,
                96,
                106,
                118,
                126,
                135,
                137,
                138,
                141,
                142,
                144,
                145,
                146,
                147,
                148,
                150,
                151,
                155,
            ),
            opt_vmin=0.9589,
            source=(
                "Mantovani, Casari & Romero, SBA 11 2000 (data); optimum "
                "280.19 kW, Lavorato, Franco, Rider & Romero, IEEE TPWRS "
                "27(1) 2012, doi:10.1109/TPWRS.2011.2161349"
            ),
        ),
    ),
}


def add_ties(case: MpCase, ties: tuple[tuple[int, int, float, float], ...]) -> MpCase:
    """Append normally open ties (numbered after the last branch)."""
    first = len(case.branches) + 1
    for k, (f, t, r, x) in enumerate(ties):
        case.branches.append(MpBranch(first + k, f, t, r, x, in_service=False))
    return case


def same_configuration(bench: Benchmark, opened: set[int]) -> bool:
    """Whether ``opened`` is the published optimum up to equivalent switches."""
    pub = bench.published
    if len(opened) != len(pub.opt_open):
        return False
    remaining = set(opened)
    for sw in pub.opt_open:
        choices = (sw, *pub.equivalent.get(sw, ()))
        hit = next((c for c in choices if c in remaining), None)
        if hit is None:
            return False
        remaining.discard(hit)
    return not remaining
