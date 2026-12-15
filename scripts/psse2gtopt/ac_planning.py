# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The planning entities (:class:`PsseCase`) of an AC RAW case.

Lets the DC planning writer take every RAW revision :mod:`ac_raw` reads
(32-35, ``@!`` headers, system switching devices, rev-35 ``NREG``):
generators keep ``PT`` / ``PB`` as ``pmax`` / ``pmin``, branches and
windings their A / B / C ratings, and transformer reactances go to the
system base with the ``CZ`` code (as :mod:`raw_parser` does for 32/33).
In-service system switching devices (rev 34+) become branches with
their (tiny) reactance (the planning writer floors it), named
``l<i>_<j>_sw<ckt>`` so they never collide with a branch circuit.
"""

from __future__ import annotations

from .ac_raw import AcCase
from .entities import (
    BranchSpec,
    BusSpec,
    CaseSpec,
    GenSpec,
    LoadSpec,
    PsseCase,
    TransformerSpec,
)
from .stab_case import z_sys


def to_psse_case(ac: AcCase) -> PsseCase:
    """The :class:`PsseCase` of ``ac`` (fields the planning reads)."""
    s_sys = ac.sbase
    transformers: list[TransformerSpec] = []
    for tr in ac.transformers:
        w = tr.windings
        spec = TransformerSpec(
            bus_i=tr.i,
            bus_j=tr.j,
            bus_k=tr.k,
            ckt=tr.ckt,
            name=tr.name,
            status=tr.status,
            windings=3 if tr.k else 2,
            x12=z_sys(tr.r12, tr.x12, tr.cz, tr.sb12, s_sys).imag,
            rate1=w[0].rate_a,
            rate1_b=w[0].rate_b,
            rate1_c=w[0].rate_c,
        )
        if tr.k:
            spec.x23 = z_sys(tr.r23, tr.x23, tr.cz, tr.sb23, s_sys).imag
            spec.x31 = z_sys(tr.r31, tr.x31, tr.cz, tr.sb31, s_sys).imag
            spec.rate2, spec.rate2_b, spec.rate2_c = (
                w[1].rate_a,
                w[1].rate_b,
                w[1].rate_c,
            )
            spec.rate3, spec.rate3_b, spec.rate3_c = (
                w[2].rate_a,
                w[2].rate_b,
                w[2].rate_c,
            )
        transformers.append(spec)
    return PsseCase(
        case=CaseSpec(
            sbase=ac.sbase,
            rev=ac.rev,
            base_freq=ac.base_freq,
            title1=ac.title[0],
            title2=ac.title[1],
        ),
        buses=[
            BusSpec(
                number=b.number,
                name=b.name,
                base_kv=b.base_kv,
                ide=b.ide,
                area=b.area,
                zone=b.zone,
                vm=b.vm,
            )
            for b in ac.buses
        ],
        loads=[
            LoadSpec(
                bus=ld.bus,
                ident=ld.ident,
                status=ld.status,
                pl=ld.pl,
                ql=ld.ql,
                ip=ld.ip,
                yp=ld.yp,
            )
            for ld in ac.loads
        ],
        gens=[
            GenSpec(
                bus=g.bus,
                ident=g.ident,
                pg=g.pg,
                status=g.status,
                pmax=g.pt,
                pmin=g.pb,
                mbase=g.mbase,
            )
            for g in ac.gens
        ],
        branches=[
            BranchSpec(
                from_bus=br.i,
                to_bus=br.j,
                ckt=f"sw{br.ckt}" if br.switch else br.ckt,
                r=br.r,
                x=br.x,
                b=br.b,
                rate_a=br.rate_a,
                rate_b=br.rate_b,
                rate_c=br.rate_c,
                status=br.status,
            )
            for br in ac.branches
        ],
        transformers=transformers,
    )
