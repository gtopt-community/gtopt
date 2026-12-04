# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""IEC 60870-5-104: APCI / ASDU codec and a controlling-station client.

Subset implemented (field names and clauses of IEC 60870-5-104:2006
and of the ASDU definitions it takes from IEC 60870-5-101:2003):

* APCI (104 clause 5): start octet ``0x68``, APDU length 4..253, the
  four control octets of the I-format (send / receive sequence numbers
  N(S), N(R), modulo 32768), S-format (N(R) only) and U-format
  (STARTDT, STOPDT, TESTFR act / con);
* procedures (104 clauses 5.1-5.5): N(S) / N(R) checks (an
  out-of-sequence frame closes the connection), k / w windows,
  STARTDT before data, TESTFR keep-alive, the t0 / t1 / t3 timers;
* ASDU (101 clause 7): type identification, variable structure
  qualifier (SQ = 0 and SQ = 1 decoded, SQ = 0 encoded), cause of
  transmission on two octets (cause, P/N, T, originator address),
  common address on two octets, information object address on three;
* types: ``M_SP_NA_1`` (1) and ``M_SP_TB_1`` (30) single point,
  ``M_ME_NC_1`` (13) and ``M_ME_TF_1`` (36) short-float measured value,
  ``C_SE_NC_1`` (50) set point short float (QOS select / execute),
  ``C_IC_NA_1`` (100) interrogation (QOI 20 = station);
* elements: SIQ, QDS, IEEE 754 short float, QOS, QOI, CP56Time2a
  (101 clauses 7.2.6.1, 7.2.6.3, 7.2.6.8, 7.2.6.39, 7.2.6.22, 7.2.6.18).

Every received length and field is validated; anything malformed
raises :class:`~gtopt_opsim.telemetry.base.ProtocolError`.
"""

from __future__ import annotations

import math
import socket
import struct
import time
from collections import deque
from collections.abc import Callable, Iterable
from dataclasses import dataclass, field
from datetime import datetime, timedelta

from gtopt_opsim.telemetry.base import ProtocolError, float32

START = 0x68
#: Largest APDU length field (253 = 255 octets - start - length).
MAX_APDU_LEN = 253
#: Largest ASDU (APDU length - 4 control octets).
MAX_ASDU_LEN = MAX_APDU_LEN - 4
SEQ_MOD = 32768

# U-format functions (control octet 1), clause 5.3.
STARTDT_ACT = 0x07
STARTDT_CON = 0x0B
STOPDT_ACT = 0x13
STOPDT_CON = 0x23
TESTFR_ACT = 0x43
TESTFR_CON = 0x83
U_FUNCTIONS = (STARTDT_ACT, STARTDT_CON, STOPDT_ACT, STOPDT_CON, TESTFR_ACT, TESTFR_CON)

# Type identification (101 table 8 / 104 table 1 subset).
M_SP_NA_1 = 1
M_ME_NC_1 = 13
M_SP_TB_1 = 30
M_ME_TF_1 = 36
C_SE_NC_1 = 50
C_IC_NA_1 = 100

# Causes of transmission (101 clause 7.2.3).
COT_PERIODIC = 1
COT_BACKGROUND = 2
COT_SPONT = 3
COT_INIT = 4
COT_REQ = 5
COT_ACT = 6
COT_ACTCON = 7
COT_DEACT = 8
COT_DEACTCON = 9
COT_ACTTERM = 10
COT_INROGEN = 20
COT_UNKNOWN_TYPE = 44
COT_UNKNOWN_COT = 45
COT_UNKNOWN_CA = 46
COT_UNKNOWN_IOA = 47
#: Causes that carry monitored values.
MONITOR_COTS = (COT_PERIODIC, COT_BACKGROUND, COT_SPONT, COT_REQ, COT_INROGEN)

QOI_STATION = 20
QOS_SELECT = 0x80
#: Quality bits of SIQ / QDS: invalid, not topical, substituted, blocked.
Q_INVALID = 0x80
Q_NOT_TOPICAL = 0x40
Q_SUBSTITUTED = 0x20
Q_BLOCKED = 0x10
Q_OVERFLOW = 0x01

#: Octets of one information element set (without the 3-octet IOA).
ELEMENT_SIZE = {
    M_SP_NA_1: 1,  # SIQ
    M_SP_TB_1: 1 + 7,  # SIQ + CP56Time2a
    M_ME_NC_1: 4 + 1,  # float + QDS
    M_ME_TF_1: 4 + 1 + 7,  # float + QDS + CP56Time2a
    C_SE_NC_1: 4 + 1,  # float + QOS
    C_IC_NA_1: 1,  # QOI
}
TIME_TAGGED = (M_SP_TB_1, M_ME_TF_1)
FLOAT_TYPES = (M_ME_NC_1, M_ME_TF_1, C_SE_NC_1)
ASDU_HEADER = 6  # type, VSQ, COT (2), CA (2)
IOA_SIZE = 3


# ── CP56Time2a (101 clause 7.2.6.18) ────────────────────────────────


def encode_cp56(when: datetime, invalid: bool = False) -> bytes:
    """Seven octets: ms (LE16), min | IV, hour, day | day-of-week, month, year."""
    if not 2000 <= when.year <= 2099:
        raise ProtocolError(f"CP56Time2a covers 2000-2099, not {when.year}")
    ms = when.second * 1000 + when.microsecond // 1000
    return bytes(
        [
            ms & 0xFF,
            ms >> 8,
            when.minute | (0x80 if invalid else 0),
            when.hour,
            when.day | (when.isoweekday() << 5),
            when.month,
            when.year - 2000,
        ]
    )


def decode_cp56(data: bytes) -> tuple[datetime, bool]:
    """``(time, invalid)``; every field range is checked."""
    if len(data) != 7:
        raise ProtocolError(f"CP56Time2a needs 7 octets, got {len(data)}")
    ms = data[0] | (data[1] << 8)
    minute, invalid = data[2] & 0x3F, bool(data[2] & 0x80)
    hour = data[3] & 0x1F
    day = data[4] & 0x1F
    month = data[5] & 0x0F
    year = 2000 + (data[6] & 0x7F)
    if ms > 59999 or minute > 59 or hour > 23 or not 1 <= month <= 12 or day < 1:
        raise ProtocolError(f"CP56Time2a out of range: {data.hex(' ')}")
    try:
        base = datetime(year, month, day, hour, minute)
    except ValueError as exc:  # day 31 of a 30-day month, ...
        raise ProtocolError(f"CP56Time2a invalid date: {exc}") from exc
    return base + timedelta(milliseconds=ms), invalid


# ── APCI (104 clause 5) ─────────────────────────────────────────────


@dataclass(frozen=True, slots=True)
class Apdu:
    """A decoded APDU: ``kind`` is ``"I"``, ``"S"`` or ``"U"``."""

    kind: str
    send_seq: int = 0
    recv_seq: int = 0
    function: int = 0  # U-format function
    asdu: bytes = b""


def encode_i(send_seq: int, recv_seq: int, asdu: bytes) -> bytes:
    """I-format: N(S) and N(R) shifted left by one (bit 0 of octet 1 = 0)."""
    if not 1 <= len(asdu) <= MAX_ASDU_LEN:
        raise ProtocolError(f"ASDU length {len(asdu)} outside 1..{MAX_ASDU_LEN}")
    ns, nr = (send_seq % SEQ_MOD) << 1, (recv_seq % SEQ_MOD) << 1
    ctrl = bytes([ns & 0xFF, ns >> 8, nr & 0xFF, nr >> 8])
    return bytes([START, 4 + len(asdu)]) + ctrl + asdu


def encode_s(recv_seq: int) -> bytes:
    """S-format: octet 1 = 0x01, N(R) in octets 3-4."""
    nr = (recv_seq % SEQ_MOD) << 1
    return bytes([START, 4, 0x01, 0x00, nr & 0xFF, nr >> 8])


def encode_u(function: int) -> bytes:
    """U-format: one function bit set in octet 1 (0x03 | function)."""
    if function not in U_FUNCTIONS:
        raise ProtocolError(f"unknown U-format function 0x{function:02x}")
    return bytes([START, 4, function, 0x00, 0x00, 0x00])


def decode_apdu(frame: bytes) -> Apdu:
    """Decode one complete APDU (start octet and length included)."""
    if len(frame) < 6 or frame[0] != START:
        raise ProtocolError("APDU must start with 0x68 and hold 4 control octets")
    length = frame[1]
    if not 4 <= length <= MAX_APDU_LEN or len(frame) != length + 2:
        raise ProtocolError(f"APDU length {length} does not match {len(frame) - 2}")
    c = frame[2:6]
    if c[0] & 0x01 == 0:  # I-format
        if length == 4:
            raise ProtocolError("I-format APDU without ASDU")
        ns = (c[0] >> 1) | (c[1] << 7)
        nr = (c[2] >> 1) | (c[3] << 7)
        if c[2] & 0x01:
            raise ProtocolError("I-format: bit 0 of control octet 3 must be 0")
        return Apdu("I", send_seq=ns, recv_seq=nr, asdu=bytes(frame[6:]))
    if length != 4:
        raise ProtocolError("S- and U-format APDUs carry no ASDU")
    if c[0] == 0x01:  # S-format
        if c[1] != 0 or c[2] & 0x01:
            raise ProtocolError("S-format: reserved bits set")
        return Apdu("S", recv_seq=(c[2] >> 1) | (c[3] << 7))
    if c[0] not in U_FUNCTIONS or c[1] or c[2] or c[3]:
        raise ProtocolError(f"invalid U-format control field {c.hex(' ')}")
    return Apdu("U", function=c[0])


class ApduReader:
    """Splits a TCP byte stream into APDUs; rejects a bad start or length."""

    def __init__(self) -> None:
        """Empty buffer."""
        self._buf = bytearray()

    def feed(self, data: bytes) -> list[bytes]:
        """Append ``data``; return the complete APDUs."""
        self._buf += data
        out = []
        while len(self._buf) >= 2:
            if self._buf[0] != START:
                raise ProtocolError(
                    f"expected start octet 0x68, got 0x{self._buf[0]:02x}"
                )
            length = self._buf[1]
            if not 4 <= length <= MAX_APDU_LEN:
                raise ProtocolError(f"APDU length {length} outside 4..253")
            if len(self._buf) < length + 2:
                break
            out.append(bytes(self._buf[: length + 2]))
            del self._buf[: length + 2]
        return out


# ── ASDU (101 clause 7) ─────────────────────────────────────────────


@dataclass(slots=True)
class InfoObject:
    """One information object.

    ``value``: the float of 13 / 36 / 50, the SPI (0 / 1) of 1 / 30,
    the QOI of 100.  ``quality``: QDS / SIQ quality bits (or QOS for
    50).  ``time``: CP56Time2a of 30 / 36.
    """

    ioa: int
    value: float = 0.0
    quality: int = 0
    time: datetime | None = None
    time_invalid: bool = False


@dataclass(slots=True)
class Asdu:
    """An application service data unit."""

    type_id: int
    cot: int
    common_address: int
    objects: list[InfoObject] = field(default_factory=list)
    negative: bool = False
    test: bool = False
    originator: int = 0
    sequence: bool = False  # SQ = 1: consecutive IOAs from the first


def max_objects(type_id: int) -> int:
    """Objects that fit one ASDU with SQ = 0."""
    return min(127, (MAX_ASDU_LEN - ASDU_HEADER) // (IOA_SIZE + ELEMENT_SIZE[type_id]))


def _encode_element(type_id: int, obj: InfoObject) -> bytes:
    if type_id in (M_SP_NA_1, M_SP_TB_1):
        out = bytes([(1 if obj.value else 0) | (obj.quality & 0xF0)])
    elif type_id == C_IC_NA_1:
        out = bytes([int(obj.value) & 0xFF])
    else:  # 13, 36, 50: IEEE 754 short float, little endian, then QDS / QOS
        out = struct.pack("<f", float32(obj.value)) + bytes([obj.quality & 0xFF])
    if type_id in TIME_TAGGED:
        if obj.time is None:
            raise ProtocolError(f"type {type_id} needs a time tag")
        out += encode_cp56(obj.time, obj.time_invalid)
    return out


def encode_asdu(asdu: Asdu) -> bytes:
    """Encode with SQ = 0 (one IOA per object)."""
    if asdu.type_id not in ELEMENT_SIZE:
        raise ProtocolError(f"type {asdu.type_id} is not supported")
    if not 1 <= len(asdu.objects) <= max_objects(asdu.type_id):
        raise ProtocolError(f"{len(asdu.objects)} objects do not fit one ASDU")
    if not 0 <= asdu.cot <= 63:
        raise ProtocolError(f"cause of transmission {asdu.cot} outside 0..63")
    cot = asdu.cot | (0x40 if asdu.negative else 0) | (0x80 if asdu.test else 0)
    out = bytearray(
        [
            asdu.type_id,
            len(asdu.objects),
            cot,
            asdu.originator & 0xFF,
            asdu.common_address & 0xFF,
            (asdu.common_address >> 8) & 0xFF,
        ]
    )
    for obj in asdu.objects:
        if not 0 <= obj.ioa <= 0xFFFFFF:
            raise ProtocolError(f"IOA {obj.ioa} outside 0..16777215")
        out += obj.ioa.to_bytes(3, "little")
        out += _encode_element(asdu.type_id, obj)
    return bytes(out)


def _decode_element(type_id: int, ioa: int, data: bytes) -> InfoObject:
    if type_id in (M_SP_NA_1, M_SP_TB_1):
        obj = InfoObject(ioa, float(data[0] & 0x01), data[0] & 0xF0)
    elif type_id == C_IC_NA_1:
        obj = InfoObject(ioa, float(data[0]))
    else:
        obj = InfoObject(ioa, struct.unpack("<f", data[:4])[0], data[4])
    if type_id in TIME_TAGGED:
        obj.time, obj.time_invalid = decode_cp56(data[-7:])
    return obj


def decode_asdu(data: bytes) -> Asdu:
    """Decode an ASDU of a supported type; the length must match exactly."""
    if len(data) < ASDU_HEADER:
        raise ProtocolError(f"ASDU shorter than its {ASDU_HEADER}-octet header")
    type_id, vsq = data[0], data[1]
    if type_id not in ELEMENT_SIZE:
        raise ProtocolError(f"unsupported type identification {type_id}")
    n, sq = vsq & 0x7F, bool(vsq & 0x80)
    if n == 0:
        raise ProtocolError("ASDU with zero information objects")
    size = ELEMENT_SIZE[type_id]
    body = len(data) - ASDU_HEADER
    expect = IOA_SIZE + n * size if sq else n * (IOA_SIZE + size)
    if body != expect:
        raise ProtocolError(
            f"type {type_id}: {n} objects need {expect} octets, got {body}"
        )
    asdu = Asdu(
        type_id=type_id,
        cot=data[2] & 0x3F,
        negative=bool(data[2] & 0x40),
        test=bool(data[2] & 0x80),
        originator=data[3],
        common_address=data[4] | (data[5] << 8),
        sequence=sq,
    )
    pos = ASDU_HEADER
    first = int.from_bytes(data[pos : pos + 3], "little")
    for k in range(n):
        if sq:
            ioa = first + k
            start = pos + IOA_SIZE + k * size
        else:
            ioa = int.from_bytes(data[pos : pos + 3], "little")
            start = pos + IOA_SIZE
            pos += IOA_SIZE + size
        asdu.objects.append(_decode_element(type_id, ioa, data[start : start + size]))
    return asdu


def pack_objects(
    type_id: int, objects: Iterable[InfoObject], cot: int, common_address: int
) -> list[Asdu]:
    """Split ``objects`` into as few SQ = 0 ASDUs as fit."""
    objs = list(objects)
    step = max_objects(type_id)
    return [
        Asdu(type_id, cot, common_address, objs[i : i + step])
        for i in range(0, len(objs), step)
    ]


# ── client (controlling station) ────────────────────────────────────


class Iec104Client:
    """A synchronous IEC 104 controlling station (one connection).

    Received monitored values update :attr:`values` (IOA -> value);
    values flagged invalid (IV) are not taken.  Every call blocks until
    the confirmation arrives or a timer expires; a timer expiry or any
    protocol violation raises :class:`ProtocolError` and leaves the
    connection to be closed by the caller (104 clause 5.1: the
    connection is closed on a sequence error).
    """

    def __init__(
        self,
        host: str,
        port: int,
        *,
        common_address: int = 1,
        originator: int = 0,
        k: int = 12,
        w: int = 8,
        t0_s: float = 30.0,
        t1_s: float = 15.0,
        t3_s: float = 20.0,
        command_termination: bool = True,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        """Not connected yet."""
        self.host, self.port = host, port
        self.ca, self.originator = common_address, originator
        self.k, self.w = k, w
        self.t0_s, self.t1_s, self.t3_s = t0_s, t1_s, t3_s
        self.command_termination = command_termination
        self.clock = clock
        self.sock: socket.socket | None = None
        self.values: dict[int, float] = {}
        self.times: dict[int, datetime] = {}
        self.ignored = 0  # ASDUs ignored (unknown type, other CA, invalid)
        self._reset()

    def _reset(self) -> None:
        self.reader = ApduReader()
        self.vs = self.vr = self.ack = 0
        self.recv_unacked = 0
        self.last_rx = self.clock()
        self._asdus: deque[Asdu] = deque()
        self._u: deque[int] = deque()

    @property
    def connected(self) -> bool:
        """A TCP connection is open (and started)."""
        return self.sock is not None

    def connect(self) -> None:
        """TCP connect (t0), then STARTDT act / con (t1)."""
        self.close()
        self._reset()
        sock = socket.create_connection((self.host, self.port), timeout=self.t0_s)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock = sock
        self._send(encode_u(STARTDT_ACT))
        self._wait_u(STARTDT_CON)

    def close(self, graceful: bool = False) -> None:
        """Close; ``graceful`` sends STOPDT act first (best effort)."""
        if self.sock is None:
            return
        if graceful:
            try:
                self._ack_now()
                self._send(encode_u(STOPDT_ACT))
                self._wait_u(STOPDT_CON)
            except (ProtocolError, OSError):
                pass
        self.sock.close()
        self.sock = None

    # ── frame I/O ────────────────────────────────────────────────

    def _send(self, frame: bytes) -> None:
        if self.sock is None:
            raise ProtocolError("not connected")
        self.sock.sendall(frame)

    def _receive(self, deadline: float) -> None:
        """Read and process at least one APDU before ``deadline`` (t1)."""
        if self.sock is None:
            raise ProtocolError("not connected")
        while True:
            left = deadline - self.clock()
            if left <= 0.0:
                raise ProtocolError("t1 expired waiting for the station")
            self.sock.settimeout(left)
            try:
                data = self.sock.recv(4096)
            except TimeoutError as exc:
                raise ProtocolError("t1 expired waiting for the station") from exc
            except ConnectionResetError:
                data = b""
            if not data:
                raise ProtocolError("connection closed by the station")
            frames = self.reader.feed(data)
            for frame in frames:
                self._process(decode_apdu(frame))
            if frames:
                return

    def _check_ack(self, nr: int) -> None:
        """N(R) must acknowledge frames we sent and not yet saw acknowledged."""
        outstanding = (self.vs - self.ack) % SEQ_MOD
        if (nr - self.ack) % SEQ_MOD > outstanding:
            raise ProtocolError(f"N(R) {nr} acknowledges frames never sent")
        self.ack = nr

    def _process(self, apdu: Apdu) -> None:
        self.last_rx = self.clock()
        if apdu.kind == "U":
            if apdu.function == TESTFR_ACT:
                self._send(encode_u(TESTFR_CON))
            else:
                self._u.append(apdu.function)
            return
        self._check_ack(apdu.recv_seq)
        if apdu.kind == "S":
            return
        if apdu.send_seq != self.vr:
            raise ProtocolError(
                f"N(S) {apdu.send_seq} out of sequence (expected {self.vr})"
            )
        self.vr = (self.vr + 1) % SEQ_MOD
        self.recv_unacked += 1
        if self.recv_unacked >= self.w:
            self._ack_now()
        asdu = decode_asdu(apdu.asdu)
        if asdu.common_address != self.ca:
            self.ignored += 1
            return
        if asdu.type_id in (M_SP_NA_1, M_SP_TB_1, M_ME_NC_1, M_ME_TF_1):
            if asdu.cot not in MONITOR_COTS:
                self.ignored += 1
                return
            for obj in asdu.objects:
                if obj.quality & Q_INVALID or not math.isfinite(obj.value):
                    self.ignored += 1
                    continue
                self.values[obj.ioa] = obj.value
                if obj.time is not None:
                    self.times[obj.ioa] = obj.time
            return
        self._asdus.append(asdu)

    def _ack_now(self) -> None:
        if self.recv_unacked:
            self._send(encode_s(self.vr))
            self.recv_unacked = 0

    def _wait_u(self, function: int) -> None:
        deadline = self.clock() + self.t1_s
        while function not in self._u:
            self._receive(deadline)
        self._u.remove(function)

    def _wait_asdu(self, match: Callable[[Asdu], bool]) -> Asdu:
        deadline = self.clock() + self.t1_s
        while True:
            for asdu in self._asdus:
                if match(asdu):
                    self._asdus.remove(asdu)
                    return asdu
            self._receive(deadline)

    def _send_asdu(self, asdu: Asdu) -> None:
        deadline = self.clock() + self.t1_s
        while (self.vs - self.ack) % SEQ_MOD >= self.k:
            self._receive(deadline)  # wait for the station to acknowledge
        self._send(encode_i(self.vs, self.vr, encode_asdu(asdu)))
        self.vs = (self.vs + 1) % SEQ_MOD
        self.recv_unacked = 0  # N(R) piggy-backed

    def keep_alive(self) -> None:
        """TESTFR act / con when the link was idle longer than t3."""
        if self.clock() - self.last_rx > self.t3_s:
            self._send(encode_u(TESTFR_ACT))
            self._wait_u(TESTFR_CON)

    # ── services ─────────────────────────────────────────────────

    def interrogate(self) -> dict[int, float]:
        """Station interrogation (QOI 20): ACTCON, the values, ACTTERM."""
        self.keep_alive()
        self._asdus.clear()
        self._send_asdu(Asdu(C_IC_NA_1, COT_ACT, self.ca, [InfoObject(0, QOI_STATION)]))

        def is_gi(cot: int) -> Callable[[Asdu], bool]:
            return lambda a: a.type_id == C_IC_NA_1 and a.cot == cot

        con = self._wait_asdu(is_gi(COT_ACTCON))
        if con.negative:
            raise ProtocolError("interrogation confirmed negatively")
        self._wait_asdu(is_gi(COT_ACTTERM))
        self._ack_now()
        return dict(self.values)

    def _command(self, ioa: int, value: float, qos: int) -> bool:
        self._send_asdu(
            Asdu(C_SE_NC_1, COT_ACT, self.ca, [InfoObject(ioa, value, qos)])
        )
        con = self._wait_asdu(
            lambda a: (
                a.type_id == C_SE_NC_1
                and a.objects[0].ioa == ioa
                and a.cot not in (COT_ACTTERM,)
            )
        )
        if con.cot != COT_ACTCON or con.negative:
            return False
        if con.objects[0].value != value:
            raise ProtocolError(f"IOA {ioa}: confirmation mirrors another value")
        return True

    def set_point(self, ioa: int, value: float, select: bool = False) -> float | None:
        """``C_SE_NC_1``: the float32 value confirmed, ``None`` if rejected."""
        self.keep_alive()
        self._asdus.clear()
        sent = float32(value)
        if select and not self._command(ioa, sent, QOS_SELECT):
            self._ack_now()
            return None
        if not self._command(ioa, sent, 0):
            self._ack_now()
            return None
        if self.command_termination:
            self._wait_asdu(
                lambda a: (
                    a.type_id == C_SE_NC_1
                    and a.cot == COT_ACTTERM
                    and a.objects[0].ioa == ioa
                )
            )
        self._ack_now()
        return sent
