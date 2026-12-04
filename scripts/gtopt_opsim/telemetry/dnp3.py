# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""DNP3 (IEEE 1815-2012) over TCP: codec and a polling master.

Subset implemented:

* data link layer (IEEE 1815 clause 9): start octets ``05 64``,
  LENGTH (control + addresses + user data, 5..255), CONTROL (DIR, PRM,
  FCB / FCV, function), 16-bit little-endian destination / source
  addresses, CRC-16/DNP after the header and after every 16-octet block
  of user data; a frame with a bad CRC is discarded and the reader
  re-synchronises on the next ``05 64``.  User data travel as
  UNCONFIRMED_USER_DATA (primary function 4); REQUEST_LINK_STATUS and
  RESET_LINK_STATES are answered by the mock outstation;
* transport function (clause 8): one header octet (FIN, FIR, 6-bit
  sequence), 249 application octets per segment, reassembly with
  sequence checks and a 2048-octet fragment limit;
* application layer (clause 4): application control (FIR, FIN, CON,
  UNS, 4-bit sequence), function codes CONFIRM, READ, WRITE, SELECT,
  OPERATE, DIRECT_OPERATE, RESPONSE (and UNSOLICITED_RESPONSE, which is
  confirmed and ignored), the two IIN octets;
* objects (the IEEE 1815 object library): class 0 read (g60v1),
  internal indications write (g80v1, clears DEVICE_RESTART), binary
  input g1v1 / g1v2, analog input g30v1-g30v6, analog output g41v1-g41v4
  with the control status octet; qualifiers 0x00, 0x01 (start-stop),
  0x06 (all), 0x07, 0x08 (count), 0x17, 0x28 (index prefix + count).

Every received length and field is validated; malformed data raises
:class:`~gtopt_opsim.telemetry.base.ProtocolError`.  Not implemented:
event classes 1-3 and unsolicited reporting, multi-fragment responses,
file transfer, time synchronisation, Secure Authentication.
"""

from __future__ import annotations

import math
import socket
import struct
import time
from collections import deque
from collections.abc import Callable, Iterable
from dataclasses import dataclass, field

from gtopt_opsim.telemetry.base import ProtocolError, float32

# ── CRC-16/DNP (IEEE 1815 clause 9.2.2; Annex: polynomial 0x3D65) ───


def _crc_table() -> tuple[int, ...]:
    table = []
    for i in range(256):
        crc = i
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA6BC if crc & 1 else crc >> 1  # reflected 0x3D65
        table.append(crc)
    return tuple(table)


_CRC_TABLE = _crc_table()


def crc16_dnp(data: bytes) -> int:
    """CRC-16/DNP: reflected 0x3D65, init 0, final complement."""
    crc = 0
    for byte in data:
        crc = (crc >> 8) ^ _CRC_TABLE[(crc ^ byte) & 0xFF]
    return ~crc & 0xFFFF


def _with_crc(block: bytes) -> bytes:
    return block + crc16_dnp(block).to_bytes(2, "little")


# ── data link layer (clause 9) ──────────────────────────────────────

LINK_START = b"\x05\x64"
LINK_HEADER = 10  # start (2), length, control, dest (2), src (2), CRC (2)
MAX_LINK_DATA = 250
DIR = 0x80
PRM = 0x40
FCB = 0x20
FCV = 0x10
# Primary functions.
LINK_RESET_LINK_STATES = 0
LINK_TEST_LINK_STATES = 2
LINK_CONFIRMED_USER_DATA = 3
LINK_UNCONFIRMED_USER_DATA = 4
LINK_REQUEST_LINK_STATUS = 9
# Secondary functions.
LINK_ACK = 0
LINK_NACK = 1
LINK_STATUS = 11
LINK_NOT_SUPPORTED = 15


@dataclass(frozen=True, slots=True)
class LinkFrame:
    """A data link frame (user data without the block CRCs)."""

    control: int
    dest: int
    src: int
    data: bytes = b""

    @property
    def function(self) -> int:
        """Function code (low nibble of CONTROL)."""
        return self.control & 0x0F


def link_frame_size(length: int) -> int:
    """Octets on the wire of a frame with LENGTH ``length``."""
    n = length - 5
    return LINK_HEADER + n + 2 * ((n + 15) // 16)


def encode_link(frame: LinkFrame) -> bytes:
    """Header + CRC, then each 16-octet block of user data + CRC."""
    if len(frame.data) > MAX_LINK_DATA:
        raise ProtocolError(f"link user data {len(frame.data)} > {MAX_LINK_DATA}")
    for name, addr in (("destination", frame.dest), ("source", frame.src)):
        if not 0 <= addr <= 0xFFFF:
            raise ProtocolError(f"link {name} address {addr} outside 0..65535")
    header = (
        LINK_START
        + bytes([5 + len(frame.data), frame.control & 0xFF])
        + frame.dest.to_bytes(2, "little")
        + frame.src.to_bytes(2, "little")
    )
    out = bytearray(_with_crc(header))
    for i in range(0, len(frame.data), 16):
        out += _with_crc(frame.data[i : i + 16])
    return bytes(out)


def decode_link(raw: bytes) -> LinkFrame:
    """Decode one complete frame; CRCs and the length are checked."""
    if len(raw) < LINK_HEADER or raw[:2] != LINK_START:
        raise ProtocolError("link frame must start with 05 64 and hold a header")
    if crc16_dnp(raw[:8]) != int.from_bytes(raw[8:10], "little"):
        raise ProtocolError("link header CRC error")
    length = raw[2]
    if length < 5:
        raise ProtocolError(f"link LENGTH {length} < 5")
    if len(raw) != link_frame_size(length):
        raise ProtocolError(f"link frame of {len(raw)} octets, LENGTH says {length}")
    data = bytearray()
    pos = LINK_HEADER
    remaining = length - 5
    while remaining:
        n = min(16, remaining)
        block = raw[pos : pos + n]
        if crc16_dnp(block) != int.from_bytes(raw[pos + n : pos + n + 2], "little"):
            raise ProtocolError("link data block CRC error")
        data += block
        pos += n + 2
        remaining -= n
    return LinkFrame(
        control=raw[3],
        dest=int.from_bytes(raw[4:6], "little"),
        src=int.from_bytes(raw[6:8], "little"),
        data=bytes(data),
    )


class LinkReader:
    """Splits a byte stream into link frames.

    Garbage before ``05 64`` is skipped; a frame with a CRC or length
    error is discarded (IEEE 1815 clause 9: no response to a corrupted
    frame) and counted in :attr:`errors`.
    """

    def __init__(self) -> None:
        """Empty buffer."""
        self._buf = bytearray()
        self.errors = 0
        self.skipped = 0

    def feed(self, data: bytes) -> list[LinkFrame]:
        """Append ``data``; return the valid complete frames."""
        self._buf += data
        out: list[LinkFrame] = []
        while True:
            start = self._buf.find(LINK_START)
            if start < 0:
                keep = 1 if self._buf[-1:] == LINK_START[:1] else 0
                self.skipped += len(self._buf) - keep
                del self._buf[: len(self._buf) - keep]
                return out
            if start:
                self.skipped += start
                del self._buf[:start]
            if len(self._buf) < LINK_HEADER:
                return out
            header_ok = crc16_dnp(bytes(self._buf[:8])) == int.from_bytes(
                self._buf[8:10], "little"
            )
            if not header_ok or self._buf[2] < 5:
                self.errors += 1
                del self._buf[:2]
                continue
            size = link_frame_size(self._buf[2])
            if len(self._buf) < size:
                return out
            raw = bytes(self._buf[:size])
            del self._buf[:size]
            try:
                out.append(decode_link(raw))
            except ProtocolError:
                self.errors += 1


# ── transport function (clause 8) ───────────────────────────────────

TP_FIN = 0x80
TP_FIR = 0x40
MAX_SEGMENT = MAX_LINK_DATA - 1
MAX_FRAGMENT = 2048


def segment(apdu: bytes, seq: int) -> tuple[list[bytes], int]:
    """Transport segments of ``apdu``; returns them and the next sequence."""
    if not apdu:
        raise ProtocolError("empty application fragment")
    out = []
    chunks = [apdu[i : i + MAX_SEGMENT] for i in range(0, len(apdu), MAX_SEGMENT)]
    for i, chunk in enumerate(chunks):
        header = seq & 0x3F
        header |= TP_FIR if i == 0 else 0
        header |= TP_FIN if i == len(chunks) - 1 else 0
        out.append(bytes([header]) + chunk)
        seq = (seq + 1) % 64
    return out, seq


class Reassembler:
    """Transport reassembly: FIR starts, consecutive sequence, FIN ends."""

    def __init__(self) -> None:
        """Nothing in progress."""
        self._buf: bytearray | None = None
        self._seq = 0
        self.errors = 0

    def feed(self, tpdu: bytes) -> bytes | None:
        """Add a segment; the complete fragment once FIN arrives."""
        if not tpdu:
            self.errors += 1
            return None
        head, body = tpdu[0], tpdu[1:]
        seq = head & 0x3F
        if head & TP_FIR:
            self._buf = bytearray(body)
        elif self._buf is None or seq != (self._seq + 1) % 64:
            self._buf = None  # out of sequence: the fragment is lost
            self.errors += 1
            return None
        else:
            self._buf += body
        self._seq = seq
        if len(self._buf) > MAX_FRAGMENT:
            self._buf = None
            self.errors += 1
            return None
        if head & TP_FIN:
            out, self._buf = bytes(self._buf), None
            return out
        return None


# ── application layer (clause 4) ────────────────────────────────────

AC_FIR = 0x80
AC_FIN = 0x40
AC_CON = 0x20
AC_UNS = 0x10
FC_CONFIRM = 0
FC_READ = 1
FC_WRITE = 2
FC_SELECT = 3
FC_OPERATE = 4
FC_DIRECT_OPERATE = 5
FC_RESPONSE = 0x81
FC_UNSOLICITED = 0x82
REQUEST_FCS = (FC_CONFIRM, FC_READ, FC_WRITE, FC_SELECT, FC_OPERATE, FC_DIRECT_OPERATE)
# Internal indications: (octet, bit) as one 16-bit word, IIN1 low.
IIN1_BROADCAST = 0x0001
IIN1_CLASS1 = 0x0002
IIN1_CLASS2 = 0x0004
IIN1_CLASS3 = 0x0008
IIN1_NEED_TIME = 0x0010
IIN1_LOCAL_CONTROL = 0x0020
IIN1_DEVICE_TROUBLE = 0x0040
IIN1_DEVICE_RESTART = 0x0080
IIN2_NO_FUNC_CODE_SUPPORT = 0x0100
IIN2_OBJECT_UNKNOWN = 0x0200
IIN2_PARAMETER_ERROR = 0x0400
IIN2_EVENT_BUFFER_OVERFLOW = 0x0800
IIN2_ALREADY_EXECUTING = 0x1000
IIN2_CONFIG_CORRUPT = 0x2000
IIN2_ERRORS = IIN2_NO_FUNC_CODE_SUPPORT | IIN2_OBJECT_UNKNOWN | IIN2_PARAMETER_ERROR
# Control status (g12 / g41 status octet).
STATUS_SUCCESS = 0
STATUS_TIMEOUT = 1
STATUS_NO_SELECT = 2
STATUS_FORMAT_ERROR = 3
STATUS_NOT_SUPPORTED = 4
STATUS_ALREADY_ACTIVE = 5
STATUS_HARDWARE_ERROR = 6
STATUS_LOCAL = 7
# Point flags (g1v2 / g30).
FLAG_ONLINE = 0x01
FLAG_STATE = 0x80  # g1v2: the binary value


@dataclass(slots=True)
class Fragment:
    """An application fragment (request when ``iin`` is ``None``)."""

    control: int
    function: int
    objects: bytes = b""
    iin: int | None = None

    @property
    def seq(self) -> int:
        """Application sequence number."""
        return self.control & 0x0F


def encode_request(seq: int, function: int, objects: bytes = b"") -> bytes:
    """A single-fragment request (FIR | FIN)."""
    return bytes([AC_FIR | AC_FIN | (seq & 0x0F), function]) + objects


def encode_response(
    seq: int,
    iin: int,
    objects: bytes = b"",
    function: int = FC_RESPONSE,
    con: bool = False,
) -> bytes:
    """A single-fragment response: AC, FC, IIN1, IIN2, objects."""
    control = AC_FIR | AC_FIN | (AC_CON if con else 0) | (seq & 0x0F)
    if function == FC_UNSOLICITED:
        control |= AC_UNS
    return bytes([control, function, iin & 0xFF, (iin >> 8) & 0xFF]) + objects


def decode_fragment(data: bytes, response: bool) -> Fragment:
    """Split an application fragment into header and object octets."""
    need = 4 if response else 2
    if len(data) < need:
        raise ProtocolError(f"application fragment shorter than {need} octets")
    function = data[1]
    if response and function not in (FC_RESPONSE, FC_UNSOLICITED):
        raise ProtocolError(f"function 0x{function:02x} is not a response")
    if response:
        return Fragment(data[0], function, bytes(data[4:]), data[2] | (data[3] << 8))
    return Fragment(data[0], function, bytes(data[2:]))


# ── objects ─────────────────────────────────────────────────────────


class UnknownObjectError(ProtocolError):
    """Object group / variation or qualifier outside the subset (IIN2.1)."""


#: (group, variation) -> octets per point; 0 = packed bits.
OBJECT_SIZE = {
    (1, 1): 0,
    (1, 2): 1,
    (30, 1): 5,
    (30, 2): 3,
    (30, 3): 4,
    (30, 4): 2,
    (30, 5): 5,
    (30, 6): 9,
    (41, 1): 5,
    (41, 2): 3,
    (41, 3): 5,
    (41, 4): 9,
    (80, 1): 0,
}
CLASS_OBJECTS = {(60, 1), (60, 2), (60, 3), (60, 4)}
QUALIFIERS = (0x00, 0x01, 0x06, 0x07, 0x08, 0x17, 0x28)
_ANALOG_FORMATS = {
    1: ("<i", True),
    2: ("<h", True),
    3: ("<i", False),
    4: ("<h", False),
    5: ("<f", True),
    6: ("<d", True),
}
_OUTPUT_FORMATS = {1: "<i", 2: "<h", 3: "<f", 4: "<d"}


@dataclass(slots=True)
class Point:
    """One decoded point: value, flags (g1 / g30) or status (g41)."""

    index: int
    value: float
    flags: int = FLAG_ONLINE
    status: int = STATUS_SUCCESS


@dataclass(slots=True)
class ObjectBlock:
    """An object header and its points."""

    group: int
    variation: int
    qualifier: int
    points: list[Point] = field(default_factory=list)
    raw: bytes = b""  # header + data octets as received


def _decode_point(group: int, variation: int, index: int, data: bytes) -> Point:
    if group == 1:  # g1v2: flags with the state in bit 7
        return Point(index, float(bool(data[0] & FLAG_STATE)), data[0])
    if group == 30:
        fmt, has_flags = _ANALOG_FORMATS[variation]
        flags = data[0] if has_flags else FLAG_ONLINE
        return Point(index, float(struct.unpack(fmt, data[int(has_flags) :])[0]), flags)
    fmt = _OUTPUT_FORMATS[variation]  # g41: value then control status
    value = float(struct.unpack(fmt, data[:-1])[0])
    return Point(index, value, status=data[-1])


class _Cursor:
    """Bounds-checked reader over object octets."""

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.pos = 0

    def take(self, n: int) -> bytes:
        if n < 0 or self.pos + n > len(self.data):
            raise ProtocolError(
                f"object data truncated: need {n} octets at {self.pos}, "
                f"have {len(self.data) - self.pos}"
            )
        out = self.data[self.pos : self.pos + n]
        self.pos += n
        return out

    def uint(self, n: int) -> int:
        return int.from_bytes(self.take(n), "little")

    @property
    def done(self) -> bool:
        return self.pos >= len(self.data)


def _range(cur: _Cursor, qualifier: int) -> tuple[list[int] | None, int]:
    """Indices (``None``: prefixed / all) and the object count."""
    if qualifier in (0x00, 0x01):
        size = 1 if qualifier == 0x00 else 2
        start, stop = cur.uint(size), cur.uint(size)
        if stop < start:
            raise ProtocolError(f"range stop {stop} < start {start}")
        return list(range(start, stop + 1)), stop - start + 1
    if qualifier == 0x06:
        return None, 0
    count = cur.uint(1 if qualifier in (0x07, 0x17) else 2)
    if count == 0:
        raise ProtocolError("object count 0")
    return None, count


def parse_objects(data: bytes, headers_only: bool = False) -> list[ObjectBlock]:
    """Parse object headers and data of the supported subset.

    ``headers_only``: a READ request (headers and ranges, no data).
    """
    cur = _Cursor(data)
    blocks = []
    while not cur.done:
        begin = cur.pos
        group, variation, qualifier = cur.uint(1), cur.uint(1), cur.uint(1)
        key = (group, variation)
        if key not in OBJECT_SIZE and key not in CLASS_OBJECTS:
            raise UnknownObjectError(f"unsupported object g{group}v{variation}")
        if qualifier not in QUALIFIERS:
            raise UnknownObjectError(f"unsupported qualifier 0x{qualifier:02x}")
        block = ObjectBlock(group, variation, qualifier)
        if key in CLASS_OBJECTS:
            if qualifier != 0x06:
                raise ProtocolError(f"g60v{variation} needs qualifier 0x06")
            block.raw = data[begin : cur.pos]
            blocks.append(block)
            continue
        if qualifier == 0x06 and not headers_only:
            raise ProtocolError(f"qualifier 0x06 is a read of g{group}v{variation}")
        indices, count = _range(cur, qualifier)
        if headers_only:
            if qualifier in (0x17, 0x28):
                raise ProtocolError("a READ carries no index prefixes")
            block.raw = data[begin : cur.pos]
            blocks.append(block)
            continue
        size = OBJECT_SIZE[key]
        if size == 0:  # packed bits, start-stop qualifiers only
            if indices is None:
                raise ProtocolError(f"g{group}v{variation} needs a start-stop range")
            bits = cur.take((count + 7) // 8)
            block.points = [
                Point(i, float((bits[k // 8] >> (k % 8)) & 1))
                for k, i in enumerate(indices)
            ]
        else:
            prefix = {0x17: 1, 0x28: 2}.get(qualifier, 0)
            # Count qualifiers without a prefix number the points 0..n-1.
            implicit = indices if indices is not None else list(range(count))
            for k in range(count):
                index = cur.uint(prefix) if prefix else implicit[k]
                point_data = cur.take(size)
                block.points.append(_decode_point(group, variation, index, point_data))
        block.raw = data[begin : cur.pos]
        blocks.append(block)
    return blocks


def _header(group: int, variation: int, qualifier: int) -> bytes:
    return bytes([group, variation, qualifier])


def _runs(indices: Iterable[int]) -> list[list[int]]:
    runs: list[list[int]] = []
    for i in sorted(indices):
        if runs and i == runs[-1][-1] + 1:
            runs[-1].append(i)
        else:
            runs.append([i])
    return runs


def encode_g30v5(points: dict[int, tuple[float, int]]) -> bytes:
    """Analog inputs, float with flags, qualifier 0x01 per contiguous run."""
    out = bytearray()
    for run in _runs(points):
        out += _header(30, 5, 0x01) + struct.pack("<HH", run[0], run[-1])
        for i in run:
            value, flags = points[i]
            out += bytes([flags]) + struct.pack("<f", float32(value))
    return bytes(out)


def encode_g1v2(points: dict[int, tuple[bool, int]]) -> bytes:
    """Binary inputs with flags (state in bit 7), qualifier 0x01 per run."""
    out = bytearray()
    for run in _runs(points):
        out += _header(1, 2, 0x01) + struct.pack("<HH", run[0], run[-1])
        for i in run:
            state, flags = points[i]
            out.append((flags & 0x7F) | (FLAG_STATE if state else 0))
    return bytes(out)


def encode_g41(points: list[Point], variation: int = 3, qualifier: int = 0x28) -> bytes:
    """Analog output blocks with an index prefix (qualifier 0x17 or 0x28)."""
    if qualifier not in (0x17, 0x28) or not 1 <= len(points) <= 0xFFFF:
        raise ProtocolError("g41 needs qualifier 0x17 / 0x28 and 1..65535 points")
    size = 1 if qualifier == 0x17 else 2
    if size == 1 and (len(points) > 255 or any(p.index > 255 for p in points)):
        raise ProtocolError("qualifier 0x17 holds at most 255 points, index <= 255")
    fmt = _OUTPUT_FORMATS[variation]
    out = bytearray(_header(41, variation, qualifier))
    out += len(points).to_bytes(size, "little")
    for p in points:
        value: float | int = p.value
        if variation in (1, 2):
            value = int(round(p.value))
        elif variation == 3:
            value = float32(p.value)
        out += p.index.to_bytes(size, "little") + struct.pack(fmt, value)
        out.append(p.status & 0xFF)
    return bytes(out)


CLASS0_READ = _header(60, 1, 0x06)
#: WRITE g80v1 index 7 = 0: clear IIN1.7 DEVICE_RESTART.
CLEAR_RESTART = _header(80, 1, 0x00) + bytes([7, 7, 0])


# ── master ──────────────────────────────────────────────────────────


class Dnp3Master:
    """A synchronous DNP3 master polling one outstation over TCP.

    :meth:`integrity_poll` reads class 0 (static analog / binary
    inputs); :meth:`operate` sends a g41v3 set point by SELECT / OPERATE
    or DIRECT_OPERATE.  A missing or malformed response raises
    :class:`ProtocolError`; the caller reconnects.
    """

    def __init__(
        self,
        host: str,
        port: int,
        *,
        master_address: int = 1,
        outstation_address: int = 10,
        connect_timeout_s: float = 30.0,
        response_timeout_s: float = 5.0,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        """Not connected yet."""
        self.host, self.port = host, port
        self.master, self.outstation = master_address, outstation_address
        self.connect_timeout_s = connect_timeout_s
        self.response_timeout_s = response_timeout_s
        self.clock = clock
        self.sock: socket.socket | None = None
        self.analog: dict[int, float] = {}
        self.binary: dict[int, float] = {}
        self.iin = 0
        self.ignored = 0  # frames / fragments ignored (address, sequence, ...)
        self.restarts_cleared = 0
        self._reset()

    def _reset(self) -> None:
        self.reader = LinkReader()
        self.reassembler = Reassembler()
        self._pending: deque[LinkFrame] = deque()
        self.app_seq = 0
        self.tp_seq = 0

    @property
    def connected(self) -> bool:
        """A TCP connection is open."""
        return self.sock is not None

    def connect(self) -> None:
        """TCP connect (no link reset: unconfirmed user data)."""
        self.close()
        self._reset()
        sock = socket.create_connection(
            (self.host, self.port), timeout=self.connect_timeout_s
        )
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock = sock

    def close(self) -> None:
        """Close the TCP connection."""
        if self.sock is not None:
            self.sock.close()
            self.sock = None

    def _send_fragment(self, fragment: bytes) -> None:
        if self.sock is None:
            raise ProtocolError("not connected")
        segments, self.tp_seq = segment(fragment, self.tp_seq)
        control = DIR | PRM | LINK_UNCONFIRMED_USER_DATA
        for seg in segments:
            frame = LinkFrame(control, self.outstation, self.master, seg)
            self.sock.sendall(encode_link(frame))

    def _next_fragment(self, deadline: float) -> bytes:
        if self.sock is None:
            raise ProtocolError("not connected")
        while True:
            while self._pending:
                frame = self._pending.popleft()
                if (
                    frame.dest != self.master
                    or frame.src != self.outstation
                    or frame.control & DIR
                    or not frame.control & PRM
                    or frame.function != LINK_UNCONFIRMED_USER_DATA
                ):
                    self.ignored += 1
                    continue
                fragment = self.reassembler.feed(frame.data)
                if fragment is not None:
                    return fragment
            left = deadline - self.clock()
            if left <= 0.0:
                raise ProtocolError("no response from the outstation (timeout)")
            self.sock.settimeout(left)
            try:
                data = self.sock.recv(4096)
            except TimeoutError as exc:
                raise ProtocolError(
                    "no response from the outstation (timeout)"
                ) from exc
            except ConnectionResetError:
                data = b""
            if not data:
                raise ProtocolError("connection closed by the outstation")
            self._pending.extend(self.reader.feed(data))

    def request(self, function: int, objects: bytes = b"") -> Fragment:
        """Send a request; the matching single-fragment response."""
        seq = self.app_seq
        self.app_seq = (seq + 1) % 16
        self._send_fragment(encode_request(seq, function, objects))
        deadline = self.clock() + self.response_timeout_s
        while True:
            resp = decode_fragment(self._next_fragment(deadline), response=True)
            if resp.control & AC_CON:
                self._send_fragment(
                    bytes([AC_FIR | AC_FIN | (resp.control & (AC_UNS | 0x0F))])
                    + bytes([FC_CONFIRM])
                )
            if resp.function == FC_UNSOLICITED or resp.seq != seq:
                self.ignored += 1  # unsolicited / stale or out-of-sequence
                continue
            if (resp.control & (AC_FIR | AC_FIN)) != (AC_FIR | AC_FIN):
                raise ProtocolError("multi-fragment responses are not supported")
            self.iin = resp.iin or 0
            if self.iin & IIN2_ERRORS:
                raise ProtocolError(f"outstation reports IIN 0x{self.iin:04x}")
            return resp

    def _clear_restart(self) -> None:
        if self.iin & IIN1_DEVICE_RESTART:
            self.request(FC_WRITE, CLEAR_RESTART)
            self.restarts_cleared += 1

    def integrity_poll(self) -> tuple[dict[int, float], dict[int, float]]:
        """Class 0 read: ``(analog, binary)`` index -> value (online only)."""
        resp = self.request(FC_READ, CLASS0_READ)
        for block in parse_objects(resp.objects):
            if block.group not in (1, 30):
                raise ProtocolError(f"unexpected g{block.group} in a class 0 response")
            target = self.analog if block.group == 30 else self.binary
            for p in block.points:
                if p.flags & FLAG_ONLINE and math.isfinite(p.value):
                    target[p.index] = p.value
                else:
                    self.ignored += 1
        self._clear_restart()
        return dict(self.analog), dict(self.binary)

    def _command(self, function: int, request: bytes, index: int, value: float) -> bool:
        resp = self.request(function, request)
        echo = [
            p
            for b in parse_objects(resp.objects)
            if b.group == 41
            for p in b.points
            if p.index == index
        ]
        if len(echo) != 1:
            raise ProtocolError(f"g41 index {index}: no single echo in the response")
        if echo[0].status != STATUS_SUCCESS:
            return False
        if echo[0].value != value:
            raise ProtocolError(f"g41 index {index}: echo carries another value")
        return True

    def operate(self, index: int, value: float, select: bool = True) -> float | None:
        """g41v3 set point; the float32 value confirmed, ``None`` if refused."""
        sent = float32(value)
        request = encode_g41([Point(index, sent)])
        if select:
            if not self._command(FC_SELECT, request, index, sent):
                return None
            ok = self._command(FC_OPERATE, request, index, sent)
        else:
            ok = self._command(FC_DIRECT_OPERATE, request, index, sent)
        self._clear_restart()
        return sent if ok else None
