# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""In-process IEC 60870-5-104 controlled station (mock RTU / gateway).

Fed by the simulator's measured values (:meth:`Iec104Station.update`),
it answers a controlling station on ``127.0.0.1`` (ephemeral port):

* STARTDT / STOPDT / TESTFR, k / w windows, t1 / t2 / t3 timers;
* station interrogation: ACTCON, every point with COT 20 (analog as
  ``M_ME_NC_1``, binary as ``M_SP_NA_1``; points never updated are
  flagged invalid), ACTTERM;
* spontaneous changes (COT 3) as ``M_ME_TF_1`` / ``M_SP_TB_1`` with
  CP56Time2a, or ``M_ME_NC_1`` / ``M_SP_NA_1`` without;
* ``C_SE_NC_1`` set points: select / execute, ACTCON (P/N), ACTTERM;
  unknown type / cause / common address / IOA are mirrored negatively
  with COT 44 / 45 / 46 / 47.

:class:`Iec104Faults` injects connection drops, delays, out-of-sequence
N(S), garbage, silence and negative confirmations.
"""

from __future__ import annotations

import socket
import threading
import time
from collections import deque
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field
from datetime import datetime

from gtopt_opsim.config import Iec104Options
from gtopt_opsim.telemetry.base import (
    LoopbackServer,
    ProtocolError,
    recv_some,
)
from gtopt_opsim.telemetry.iec104 import (
    ASDU_HEADER,
    C_IC_NA_1,
    C_SE_NC_1,
    COT_ACT,
    COT_ACTCON,
    COT_ACTTERM,
    COT_DEACT,
    COT_DEACTCON,
    COT_INROGEN,
    COT_SPONT,
    COT_UNKNOWN_CA,
    COT_UNKNOWN_COT,
    COT_UNKNOWN_IOA,
    COT_UNKNOWN_TYPE,
    ELEMENT_SIZE,
    M_ME_NC_1,
    M_ME_TF_1,
    M_SP_NA_1,
    M_SP_TB_1,
    Q_INVALID,
    QOI_STATION,
    QOS_SELECT,
    SEQ_MOD,
    STARTDT_ACT,
    STARTDT_CON,
    STOPDT_ACT,
    STOPDT_CON,
    TESTFR_ACT,
    TESTFR_CON,
    Apdu,
    ApduReader,
    Asdu,
    InfoObject,
    decode_apdu,
    decode_asdu,
    encode_asdu,
    encode_i,
    encode_s,
    encode_u,
    pack_objects,
)

#: Spontaneous objects kept while no connection is started.
SPONT_BUFFER = 4096


@dataclass(slots=True)
class Iec104Faults:
    """Faults injected by the mock station (all off by default)."""

    drop_after_frames: int | None = None  # close after sending n more I-frames
    delay_s: float = 0.0  # delay before handling each received I-frame
    out_of_sequence: int = 0  # next n I-frames sent with N(S) skipped by one
    negative_ioas: set[int] = field(default_factory=set)  # set points refused
    negative_interrogation: bool = False
    garbage: bytes = b""  # sent once, before the next I-frame
    silent: bool = False  # ignore received I-frames (no answer, no ack)


@dataclass(slots=True)
class _Link:
    conn: socket.socket
    now: float
    reader: ApduReader = field(default_factory=ApduReader)
    vs: int = 0
    vr: int = 0
    ack: int = 0
    started: bool = False
    recv_unacked: int = 0
    first_unacked_rx: float = 0.0
    oldest_unacked_tx: float | None = None
    test_sent: float | None = None
    last_rx: float = 0.0
    out: deque[bytes] = field(default_factory=deque)

    def __post_init__(self) -> None:
        self.last_rx = self.now


class _Drop(Exception):
    """Close the connection (fault injection / timer expiry)."""


class Iec104Station(LoopbackServer):
    """Mock controlled station: one connection at a time on localhost."""

    def __init__(
        self,
        opts: Iec104Options | None = None,
        *,
        analog: Iterable[int] = (),
        binary: Iterable[int] = (),
        setpoints: Iterable[int] = (),
        select_timeout_s: float = 10.0,
        faults: Iec104Faults | None = None,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        """Bind on ``opts.host`` (localhost only); :meth:`start` serves.

        ``opts`` gives the address, common address, k / w, t1 / t2 / t3
        and the select / termination / spontaneous behaviour.
        """
        o = opts or Iec104Options()
        super().__init__(o.host, o.port, "iec104-station")
        self.ca = o.common_address
        self.analog = sorted(set(analog))
        self.binary = sorted(set(binary))
        self.setpoint_ioas = set(setpoints)
        self.k, self.w = o.k, o.w
        self.t1_s, self.t2_s, self.t3_s = o.t1_s, o.t2_s, o.t3_s
        self.sbo = o.select_before_operate
        self.select_timeout_s = select_timeout_s
        self.command_termination = o.command_termination
        self.spontaneous = o.spontaneous
        self.time_tagged = o.time_tagged
        self.faults = faults or Iec104Faults()
        self.clock = clock
        self._lock = threading.Lock()
        self.values: dict[int, float] = {}
        self.commands: dict[int, float] = {}  # executed set points
        self.command_log: list[tuple[int, float, str]] = []
        self._selected: dict[int, tuple[float, float]] = {}
        self._spont: deque[tuple[int, float, datetime]] = deque(maxlen=SPONT_BUFFER)

    # ── field side ───────────────────────────────────────────────

    def update(self, values: Mapping[int, float], when: datetime) -> None:
        """New measured values (IOA -> value) time-stamped ``when``."""
        known = set(self.analog) | set(self.binary)
        with self._lock:
            for ioa, value in values.items():
                if ioa not in known:
                    continue
                if self.values.get(ioa) != value and self.spontaneous:
                    self._spont.append((ioa, value, when))
                self.values[ioa] = value

    # ── connection ───────────────────────────────────────────────

    def serve_connection(self, conn: socket.socket) -> None:
        """APCI procedures until the peer closes, a fault or a protocol error."""
        link = _Link(conn, self.clock())
        try:
            while not self.stopping.is_set():
                data = recv_some(conn)
                if data == b"":
                    return
                if data:
                    if link.started:  # values published before this request
                        self._spontaneous(link)
                    for frame in link.reader.feed(data):
                        self._on_apdu(link, decode_apdu(frame))
                self._drain(link)  # responses piggy-back N(R)
                if link.recv_unacked >= self.w:
                    self._ack(link)
                self._timers(link)
        except _Drop:
            return

    def _send_raw(self, link: _Link, frame: bytes) -> None:
        link.conn.sendall(frame)

    def _ack(self, link: _Link) -> None:
        if link.recv_unacked:
            self._send_raw(link, encode_s(link.vr))
            link.recv_unacked = 0

    def _check_ack(self, link: _Link, nr: int) -> None:
        outstanding = (link.vs - link.ack) % SEQ_MOD
        if (nr - link.ack) % SEQ_MOD > outstanding:
            raise ProtocolError(f"N(R) {nr} acknowledges frames never sent")
        if nr != link.ack:
            link.ack = nr
            link.oldest_unacked_tx = None if nr == link.vs else self.clock()

    def _on_apdu(self, link: _Link, apdu: Apdu) -> None:
        link.last_rx = self.clock()
        link.test_sent = None
        if apdu.kind == "U":
            replies = {
                STARTDT_ACT: STARTDT_CON,
                STOPDT_ACT: STOPDT_CON,
                TESTFR_ACT: TESTFR_CON,
            }
            if apdu.function in replies:
                if apdu.function == STARTDT_ACT:
                    link.started = True
                elif apdu.function == STOPDT_ACT:
                    self._ack(link)
                    link.started = False
                self._send_raw(link, encode_u(replies[apdu.function]))
            elif apdu.function != TESTFR_CON:
                raise ProtocolError(f"unexpected U-format 0x{apdu.function:02x}")
            return
        self._check_ack(link, apdu.recv_seq)
        if apdu.kind == "S":
            return
        if not link.started:
            raise ProtocolError("I-format APDU before STARTDT")
        if apdu.send_seq != link.vr:
            raise ProtocolError(f"N(S) {apdu.send_seq} out of sequence")
        link.vr = (link.vr + 1) % SEQ_MOD
        if self.faults.silent:
            return
        if not link.recv_unacked:
            link.first_unacked_rx = self.clock()
        link.recv_unacked += 1
        if self.faults.delay_s > 0.0 and self.wait(self.faults.delay_s):
            raise _Drop
        self._handle(link, apdu.asdu)

    # ── application ──────────────────────────────────────────────

    def _queue(self, link: _Link, asdu: Asdu) -> None:
        link.out.append(encode_asdu(asdu))

    def _mirror_raw(self, link: _Link, raw: bytes, cot: int) -> None:
        """Mirror an ASDU we cannot decode further with a negative cause."""
        link.out.append(raw[:2] + bytes([cot | 0x40]) + raw[3:])

    def _handle(self, link: _Link, raw: bytes) -> None:
        if len(raw) >= ASDU_HEADER and raw[0] not in ELEMENT_SIZE:
            self._mirror_raw(link, raw, COT_UNKNOWN_TYPE)
            return
        asdu = decode_asdu(raw)  # malformed: ProtocolError closes the link

        def mirror(cot: int, negative: bool = False) -> Asdu:
            return Asdu(
                asdu.type_id,
                cot,
                asdu.common_address,
                asdu.objects,
                negative=negative,
                originator=asdu.originator,
            )

        if asdu.type_id not in (C_IC_NA_1, C_SE_NC_1):
            self._queue(link, mirror(COT_UNKNOWN_TYPE, True))
        elif asdu.common_address not in (self.ca, 0xFFFF):
            self._queue(link, mirror(COT_UNKNOWN_CA, True))
        elif asdu.type_id == C_IC_NA_1:
            self._interrogation(link, asdu, mirror)
        else:
            self._set_point(link, asdu, mirror)

    def _interrogation(
        self, link: _Link, asdu: Asdu, mirror: Callable[..., Asdu]
    ) -> None:
        if asdu.cot != COT_ACT:
            self._queue(link, mirror(COT_UNKNOWN_COT, True))
            return
        qoi = int(asdu.objects[0].value)
        if qoi != QOI_STATION or self.faults.negative_interrogation:
            self._queue(link, mirror(COT_ACTCON, True))
            return
        self._queue(link, mirror(COT_ACTCON))
        with self._lock:
            values = dict(self.values)

        def obj(ioa: int) -> InfoObject:
            if ioa in values:
                return InfoObject(ioa, values[ioa])
            return InfoObject(ioa, 0.0, Q_INVALID)

        for type_id, ioas in ((M_ME_NC_1, self.analog), (M_SP_NA_1, self.binary)):
            for part in pack_objects(
                type_id, (obj(i) for i in ioas), COT_INROGEN, self.ca
            ):
                self._queue(link, part)
        self._queue(link, mirror(COT_ACTTERM))

    def _set_point(self, link: _Link, asdu: Asdu, mirror: Callable[..., Asdu]) -> None:
        obj = asdu.objects[0]
        if len(asdu.objects) != 1:
            self._queue(link, mirror(COT_ACTCON, True))
            return
        if asdu.cot == COT_DEACT:
            self._selected.pop(obj.ioa, None)
            self._queue(link, mirror(COT_DEACTCON))
            return
        if asdu.cot != COT_ACT:
            self._queue(link, mirror(COT_UNKNOWN_COT, True))
            return
        if obj.ioa not in self.setpoint_ioas:
            self._queue(link, mirror(COT_UNKNOWN_IOA, True))
            return
        if obj.ioa in self.faults.negative_ioas:
            self._queue(link, mirror(COT_ACTCON, True))
            return
        now = self.clock()
        if obj.quality & QOS_SELECT:
            self._selected[obj.ioa] = (obj.value, now)
            self.command_log.append((obj.ioa, obj.value, "select"))
            self._queue(link, mirror(COT_ACTCON))
            return
        sel = self._selected.pop(obj.ioa, None)
        if self.sbo and (
            sel is None or sel[0] != obj.value or now - sel[1] > self.select_timeout_s
        ):
            self.command_log.append((obj.ioa, obj.value, "execute without select"))
            self._queue(link, mirror(COT_ACTCON, True))
            return
        with self._lock:
            self.commands[obj.ioa] = obj.value
        self.command_log.append((obj.ioa, obj.value, "execute"))
        self._queue(link, mirror(COT_ACTCON))
        if self.command_termination:
            self._queue(link, mirror(COT_ACTTERM))

    # ── sending ──────────────────────────────────────────────────

    def _spontaneous(self, link: _Link) -> None:
        with self._lock:
            items = list(self._spont)
            self._spont.clear()
        binary = set(self.binary)
        ana = [InfoObject(i, v, time=w) for i, v, w in items if i not in binary]
        bins = [InfoObject(i, v, time=w) for i, v, w in items if i in binary]
        ta, tb = (M_ME_TF_1, M_SP_TB_1) if self.time_tagged else (M_ME_NC_1, M_SP_NA_1)
        for type_id, objs in ((ta, ana), (tb, bins)):
            for part in pack_objects(type_id, objs, COT_SPONT, self.ca):
                self._queue(link, part)

    def _drain(self, link: _Link) -> None:
        if not link.started:
            return
        self._spontaneous(link)
        while link.out and (link.vs - link.ack) % SEQ_MOD < self.k:
            # Decide (and consume) every fault of this I-frame before it
            # is sent: once the client has the frame the test thread may
            # arm the next fault, which must not be consumed here.
            faults = self.faults
            garbage, faults.garbage = faults.garbage, b""
            ns = link.vs
            if faults.out_of_sequence > 0:
                faults.out_of_sequence -= 1
                ns = (ns + 1) % SEQ_MOD
            drop = False
            if faults.drop_after_frames is not None:
                faults.drop_after_frames -= 1
                if faults.drop_after_frames <= 0:
                    faults.drop_after_frames = None
                    drop = True
            if garbage:
                self._send_raw(link, garbage)
            self._send_raw(link, encode_i(ns, link.vr, link.out.popleft()))
            link.vs = (link.vs + 1) % SEQ_MOD
            link.recv_unacked = 0
            if link.oldest_unacked_tx is None:
                link.oldest_unacked_tx = self.clock()
            if drop:
                raise _Drop

    def _timers(self, link: _Link) -> None:
        now = self.clock()
        if link.recv_unacked and now - link.first_unacked_rx >= self.t2_s:
            self._ack(link)
        if link.oldest_unacked_tx is not None and now - link.oldest_unacked_tx > (
            self.t1_s
        ):
            raise _Drop  # t1: our I-frames were never acknowledged
        if link.test_sent is not None:
            if now - link.test_sent > self.t1_s:
                raise _Drop  # t1: TESTFR never confirmed
        elif now - link.last_rx > self.t3_s:
            self._send_raw(link, encode_u(TESTFR_ACT))
            link.test_sent = now
