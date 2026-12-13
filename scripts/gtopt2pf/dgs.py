# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write a :class:`gtopt2pf.network.PfNetwork` as a DGS document.

Object layout (the one PowerFactory's own DGS export uses, and the one
the ``pf2gtopt`` reader expects):

* one ``ElmNet`` grid; every element has ``fold_id`` = the grid, every
  type (``TypLne``, ``TypTr2``, ``TypSym``) an empty ``fold_id`` (the
  importer places it in the project's equipment library);
* one ``ElmTerm`` per gtopt bus;
* one ``StaCubic`` per element end: ``fold_id`` = the terminal,
  ``obj_id`` = the element, ``obj_bus`` = the side (0 = ``bus1`` / HV,
  1 = ``bus2`` / LV);
* ``for_name`` (foreign name) = ``gtopt:<Class>:<uid>`` on every element,
  so results can be mapped back to the gtopt case.

IDs are consecutive integers in a fixed order (deterministic output).
"""

from __future__ import annotations

from collections.abc import Iterator
from itertools import count

from gtopt2pf.dgs_writer import Column, DgsDocument
from gtopt2pf.network import PfGen, PfNetwork

A40, A80, A100 = 40, 80, 100


def _cols(*spec: tuple[str, str] | tuple[str, str, int]) -> list[Column]:
    return [Column(*s) for s in spec]


#: Columns written per class (PowerFactory attribute names and units).
COLUMNS: dict[str, list[Column]] = {
    "ElmNet": _cols(("loc_name", "a", A80), ("fold_id", "p"), ("frnom", "r")),
    "ElmTerm": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("systype", "i"),  # 0 = AC
        ("iUsage", "i"),  # 0 = busbar
        ("uknom", "r"),  # kV
        ("outserv", "i"),
        ("vmin", "r"),  # p.u.
        ("vmax", "r"),  # p.u.
        ("GPSlat", "r"),
        ("GPSlon", "r"),
        ("for_name", "a", A100),
    ),
    "StaCubic": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("obj_bus", "i"),
        ("obj_id", "p"),
    ),
    "TypLne": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("uline", "r"),  # rated voltage kV
        ("sline", "r"),  # rated current kA
        ("rline", "r"),  # ohm/km
        ("xline", "r"),  # ohm/km
        ("bline", "r"),  # uS/km
        ("systp", "i"),  # 0 = AC
        ("nlnph", "i"),  # phases
        ("frnom", "r"),  # Hz
        ("aohl_", "a", 6),  # ohl / cable
    ),
    "ElmLne": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("typ_id", "p"),
        ("dline", "r"),  # km
        ("nlnum", "i"),  # parallel systems
        ("fline", "r"),  # derating factor
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
    "TypTr2": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("nt2ph", "i"),
        ("strn", "r"),  # MVA
        ("frnom", "r"),
        ("utrn_h", "r"),  # kV
        ("utrn_l", "r"),  # kV
        ("uktr", "r"),  # %
        ("pcutr", "r"),  # kW
        ("uk0tr", "r"),  # %
        ("ur0tr", "r"),  # %
        ("tr2cn_h", "a", 4),
        ("tr2cn_l", "a", 4),
        ("nt2ag", "r"),  # vector group x 30 deg
        ("curmg", "r"),  # no-load current %
        ("pfe", "r"),  # no-load losses kW
        ("itapch", "i"),  # tap changer present
        ("tap_side", "i"),  # 0 = HV
        ("dutap", "r"),  # % per step
        ("phitr", "r"),  # deg per step
        ("nntap0", "i"),  # neutral position
        ("ntpmn", "i"),
        ("ntpmx", "i"),
    ),
    "ElmTr2": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("typ_id", "p"),
        ("ntnum", "i"),
        ("nntap", "i"),
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
    "ElmCoup": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("aUsage", "a", 4),
        ("on_off", "i"),
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
    "TypSym": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("sgn", "r"),  # MVA
        ("ugn", "r"),  # kV
        ("cosn", "r"),
    ),
    "ElmSym": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("typ_id", "p"),
        ("cCategory", "a", A40),
        ("ngnum", "i"),
        ("i_mot", "i"),
        ("pgini", "r"),  # MW
        ("qgini", "r"),  # MVAr
        ("usetp", "r"),  # p.u.
        ("av_mode", "a", 10),
        ("ip_ctrl", "i"),  # reference machine
        ("Pmin_uc", "r"),  # MW
        ("Pmax_uc", "r"),  # MW
        ("q_min", "r"),  # p.u. of sgn
        ("q_max", "r"),
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
    "ElmGenstat": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("cCategory", "a", A40),
        ("sgn", "r"),  # MVA
        ("cosn", "r"),
        ("ngnum", "i"),
        ("pgini", "r"),
        ("qgini", "r"),
        ("usetp", "r"),
        ("av_mode", "a", 10),
        ("ip_ctrl", "i"),
        ("Pmin_uc", "r"),
        ("Pmax_uc", "r"),
        ("q_min", "r"),
        ("q_max", "r"),
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
    "ElmLod": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("mode_inp", "a", 6),
        ("plini", "r"),  # MW
        ("qlini", "r"),  # MVAr
        ("scale0", "r"),
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
    "ElmShnt": _cols(
        ("loc_name", "a", A80),
        ("fold_id", "p"),
        ("shtype", "i"),  # 1 = L, 2 = C
        ("ushnm", "r"),  # kV
        ("qcapn", "r"),  # MVAr per step
        ("qrean", "r"),  # MVAr per step
        ("ncapx", "i"),
        ("ncapa", "i"),
        ("outserv", "i"),
        ("for_name", "a", A100),
    ),
}


def _gen_attrs(gen: PfGen, net_id: int) -> dict[str, object]:
    q_lo, q_hi = gen.q_limits_pu
    return {
        "loc_name": gen.name,
        "fold_id": net_id,
        "cCategory": gen.category,
        "ngnum": 1,
        "pgini": gen.p0,
        "qgini": 0.0,
        "usetp": gen.vset if gen.vset is not None else 1.0,
        "av_mode": "constv" if gen.vset is not None else "constq",
        "ip_ctrl": 1 if gen.reference else 0,
        "Pmin_uc": gen.pmin,
        "Pmax_uc": gen.pmax,
        "q_min": q_lo,
        "q_max": q_hi,
        "outserv": int(gen.outserv),
        "for_name": f"gtopt:{gen.gtopt_class}:{gen.uid}",
    }


class _Emitter:
    """Assign IDs and fill the document."""

    def __init__(self, net: PfNetwork, version: str, banner: list[str]) -> None:
        self.net = net
        self.doc = DgsDocument(version=version, banner=banner)
        for cls, cols in COLUMNS.items():
            self.doc.table(cls, cols)
        self.ids: Iterator[int] = count(1)
        self.term: dict[int, int] = {}
        self.cubicles: dict[int, int] = {}
        self.net_id = 0

    def cubicle(self, bus_uid: int, elem_id: int, side: int) -> None:
        """Connect side ``side`` of element ``elem_id`` to a terminal."""
        term = self.term[bus_uid]
        self.cubicles[term] = self.cubicles.get(term, 0) + 1
        self.doc.add(
            "StaCubic",
            next(self.ids),
            loc_name=f"Cub_{self.cubicles[term]}",
            fold_id=term,
            obj_bus=side,
            obj_id=elem_id,
        )

    def grid_and_buses(self) -> None:
        """``ElmNet``, ``ElmTerm`` and bus shunts."""
        self.net_id = next(self.ids)
        self.doc.add(
            "ElmNet",
            self.net_id,
            loc_name=self.net.name,
            fold_id=None,
            frnom=self.net.frequency_hz,
        )
        for bus in self.net.buses:
            tid = next(self.ids)
            self.term[bus.uid] = tid
            self.doc.add(
                "ElmTerm",
                tid,
                loc_name=bus.name,
                fold_id=self.net_id,
                systype=0,
                iUsage=0,
                uknom=bus.kv,
                outserv=0,
                vmin=bus.vmin_pu,
                vmax=bus.vmax_pu,
                GPSlat=bus.lat,
                GPSlon=bus.lon,
                for_name=f"gtopt:Bus:{bus.uid}",
            )
        for bus in self.net.buses:
            if abs(bus.shunt_q) <= 1e-12:
                continue
            sid = next(self.ids)
            capacitive = bus.shunt_q > 0.0
            self.doc.add(
                "ElmShnt",
                sid,
                loc_name=f"{bus.name}_shunt",
                fold_id=self.net_id,
                shtype=2 if capacitive else 1,
                ushnm=bus.kv,
                qcapn=bus.shunt_q if capacitive else 0.0,
                qrean=0.0 if capacitive else -bus.shunt_q,
                ncapx=1,
                ncapa=1,
                outserv=0,
                for_name=f"gtopt:Bus:{bus.uid}",
            )
            self.cubicle(bus.uid, sid, 0)

    def lines(self) -> None:
        """``ElmLne`` with one ``TypLne`` each (1 km, per-km = totals)."""
        for line in self.net.lines:
            tid, lid = next(self.ids), next(self.ids)
            self.doc.add(
                "TypLne",
                tid,
                loc_name=f"{line.name}_typ",
                fold_id=None,
                uline=line.kv,
                sline=line.rate_ka,
                rline=line.r_ohm,
                xline=line.x_ohm,
                bline=line.b_us,
                systp=0,
                nlnph=3,
                frnom=self.net.frequency_hz,
                aohl_="ohl",
            )
            self.doc.add(
                "ElmLne",
                lid,
                loc_name=line.name,
                fold_id=self.net_id,
                typ_id=tid,
                dline=1.0,
                nlnum=1,
                fline=1.0,
                outserv=int(line.outserv),
                for_name=f"gtopt:Line:{line.uid}",
            )
            self.cubicle(line.bus_a, lid, 0)
            self.cubicle(line.bus_b, lid, 1)

    def trafos(self) -> None:
        """``ElmTr2`` with one ``TypTr2`` each; tap at the HV winding."""
        for tr in self.net.trafos:
            tid, eid = next(self.ids), next(self.ids)
            tap = tr.has_tap
            self.doc.add(
                "TypTr2",
                tid,
                loc_name=f"{tr.name}_typ",
                fold_id=None,
                nt2ph=3,
                strn=tr.strn_mva,
                frnom=self.net.frequency_hz,
                utrn_h=tr.kv_hv,
                utrn_l=tr.kv_lv,
                uktr=tr.uk_pct,
                pcutr=tr.pcu_kw,
                uk0tr=tr.uk_pct,
                ur0tr=tr.ur_pct,
                tr2cn_h="YN",
                tr2cn_l="YN",
                nt2ag=0.0,
                curmg=0.0,
                pfe=0.0,
                itapch=int(tap),
                tap_side=0,
                dutap=tr.tap_du_pct,
                phitr=tr.tap_phi_deg,
                nntap0=0,
                ntpmn=-1 if tap else 0,
                ntpmx=1 if tap else 0,
            )
            self.doc.add(
                "ElmTr2",
                eid,
                loc_name=tr.name,
                fold_id=self.net_id,
                typ_id=tid,
                ntnum=1,
                nntap=1 if tap else 0,
                outserv=int(tr.outserv),
                for_name=f"gtopt:Line:{tr.uid}",
            )
            self.cubicle(tr.bus_hv, eid, 0)
            self.cubicle(tr.bus_lv, eid, 1)

    def couplers(self) -> None:
        """Closed ``ElmCoup`` breakers for zero-impedance ties."""
        for cp in self.net.couplers:
            cid = next(self.ids)
            self.doc.add(
                "ElmCoup",
                cid,
                loc_name=cp.name,
                fold_id=self.net_id,
                aUsage="cbk",
                on_off=1,
                outserv=int(cp.outserv),
                for_name=f"gtopt:Line:{cp.uid}",
            )
            self.cubicle(cp.bus_a, cid, 0)
            self.cubicle(cp.bus_b, cid, 1)

    def gens(self) -> None:
        """``ElmSym`` (+ ``TypSym``) and ``ElmGenstat``."""
        for gen in self.net.gens:
            attrs = _gen_attrs(gen, self.net_id)
            if gen.kind == "sync":
                tid = next(self.ids)
                self.doc.add(
                    "TypSym",
                    tid,
                    loc_name=f"{gen.name}_typ",
                    fold_id=None,
                    sgn=gen.sgn_mva,
                    ugn=gen.kv,
                    cosn=gen.cosn,
                )
                gid = next(self.ids)
                self.doc.add("ElmSym", gid, typ_id=tid, i_mot=0, **attrs)
            else:
                gid = next(self.ids)
                self.doc.add("ElmGenstat", gid, sgn=gen.sgn_mva, cosn=gen.cosn, **attrs)
            self.cubicle(gen.bus, gid, 0)

    def loads(self) -> None:
        """``ElmLod`` in P / Q input mode."""
        for ld in self.net.loads:
            lid = next(self.ids)
            self.doc.add(
                "ElmLod",
                lid,
                loc_name=ld.name,
                fold_id=self.net_id,
                mode_inp="PQ",
                plini=ld.p,
                qlini=ld.q,
                scale0=1.0,
                outserv=int(ld.outserv),
                for_name=f"gtopt:Demand:{ld.uid}",
            )
            self.cubicle(ld.bus, lid, 0)

    def emit(self) -> DgsDocument:
        """Fill and return the document."""
        self.grid_and_buses()
        self.lines()
        self.trafos()
        self.couplers()
        self.gens()
        self.loads()
        return self.doc


def to_dgs(
    net: PfNetwork, version: str = "7.0", banner: list[str] | None = None
) -> DgsDocument:
    """DGS document of ``net`` (DGS ``version`` 5.0, 6.0 or 7.0)."""
    lines = banner if banner is not None else []
    head = [
        "gtopt2pf DGS export (gtopt network for DIgSILENT PowerFactory)",
        f"Project: {net.name}",
        f"Operating point: {net.point}",
    ]
    return _Emitter(net, version, head + lines).emit()
