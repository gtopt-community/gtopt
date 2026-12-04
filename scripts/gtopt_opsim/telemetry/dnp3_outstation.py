# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""In-process DNP3 outstation (mock RTU) over TCP on localhost.

Fed by the simulator's measured values (:meth:`Dnp3Outstation.update`):

* data link: frames for another address, from another master or with
  DIR = 0 are ignored; CRC errors discarded; REQUEST_LINK_STATUS,
  RESET_LINK_STATES and TEST_LINK_STATES answered;
* READ of class 0 (g60v1): every analog input as g30v5 and binary
  input as g1v2 (points never updated are reported without ONLINE);
  classes 1-3 (g60v2-4): empty (no events);
* WRITE g80v1 index 7 = 0 clears IIN1.7 DEVICE_RESTART (set at start);
* SELECT / OPERATE (same objects, sequence + 1, within
  ``select_timeout_s``, else NO_SELECT) and DIRECT_OPERATE of g41
  analog outputs, echoed with the control status;
* unknown function -> IIN2.0, unknown object -> IIN2.1, malformed
  object data -> IIN2.2.

:class:`Dnp3Faults` injects drops, delays, bad CRCs, wrong application
sequence numbers, garbage, silence and refused commands.
"""

from __future__ import annotations

import socket
import threading
import time
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field

from gtopt_opsim.telemetry.base import LoopbackServer, ProtocolError, recv_some
from gtopt_opsim.telemetry.dnp3 import (
    AC_FIN,
    AC_FIR,
    CLASS_OBJECTS,
    DIR,
    FC_CONFIRM,
    FC_DIRECT_OPERATE,
    FC_OPERATE,
    FC_READ,
    FC_SELECT,
    FC_WRITE,
    FLAG_ONLINE,
    IIN1_DEVICE_RESTART,
    IIN2_NO_FUNC_CODE_SUPPORT,
    IIN2_OBJECT_UNKNOWN,
    IIN2_PARAMETER_ERROR,
    LINK_ACK,
    LINK_CONFIRMED_USER_DATA,
    LINK_NOT_SUPPORTED,
    LINK_REQUEST_LINK_STATUS,
    LINK_RESET_LINK_STATES,
    LINK_STATUS,
    LINK_TEST_LINK_STATES,
    LINK_UNCONFIRMED_USER_DATA,
    MAX_FRAGMENT,
    PRM,
    STATUS_NO_SELECT,
    STATUS_NOT_SUPPORTED,
    STATUS_SUCCESS,
    LinkFrame,
    LinkReader,
    ObjectBlock,
    Point,
    Reassembler,
    UnknownObjectError,
    decode_fragment,
    encode_g1v2,
    encode_g30v5,
    encode_g41,
    encode_link,
    encode_response,
    parse_objects,
    segment,
)


@dataclass(slots=True)
class Dnp3Faults:
    """Faults injected by the mock outstation (all off by default)."""

    drop_after_responses: int | None = None  # close after n more responses
    delay_s: float = 0.0  # delay before answering each request
    bad_crc_responses: int = 0  # corrupt a CRC of the next n responses
    wrong_sequence_responses: int = 0  # answer the next n with seq + 1
    command_status: dict[int, int] = field(default_factory=dict)  # index -> status
    garbage: bytes = b""  # sent once before the next response
    silent: bool = False  # never answer


@dataclass(slots=True)
class _Select:
    seq: int
    objects: bytes
    at: float


class _Drop(Exception):
    """Close the connection (fault injection)."""


class Dnp3Outstation(LoopbackServer):
    """Mock outstation: one master connection at a time on localhost."""

    def __init__(
        self,
        host: str = "127.0.0.1",
        port: int = 0,
        *,
        address: int = 10,
        master_address: int = 1,
        analog: Iterable[int] = (),
        binary: Iterable[int] = (),
        outputs: Iterable[int] = (),
        select_timeout_s: float = 5.0,
        faults: Dnp3Faults | None = None,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        """Bind on localhost; :meth:`start` serves.

        Raises :class:`ValueError` when the class 0 response would not
        fit one 2048-octet fragment (multi-fragment responses are not
        implemented).
        """
        self.analog = sorted(set(analog))
        self.binary = sorted(set(binary))
        size = 4 + 7 * (len(self.analog) + len(self.binary)) + 5 * len(self.analog)
        size += len(self.binary)
        if size > MAX_FRAGMENT:
            raise ValueError(
                f"class 0 response of ~{size} octets exceeds one {MAX_FRAGMENT}-"
                "octet fragment (multi-fragment responses are not implemented)"
            )
        super().__init__(host, port, "dnp3-outstation")
        self.address, self.master_address = address, master_address
        self.outputs = set(outputs)
        self.select_timeout_s = select_timeout_s
        self.faults = faults or Dnp3Faults()
        self.clock = clock
        self.iin = IIN1_DEVICE_RESTART
        self._lock = threading.Lock()
        self.analog_values: dict[int, float] = {}
        self.binary_values: dict[int, float] = {}
        self.commands: dict[int, float] = {}
        self.command_log: list[tuple[int, float, str]] = []
        self.link_requests: list[int] = []
        self._select: _Select | None = None
        self._tp_seq = 0

    # ── field side ───────────────────────────────────────────────

    def update(self, analog: Mapping[int, float], binary: Mapping[int, float]) -> None:
        """New measured values (index -> value)."""
        with self._lock:
            for i, v in analog.items():
                if i in self.analog:
                    self.analog_values[i] = v
            for i, v in binary.items():
                if i in self.binary:
                    self.binary_values[i] = v

    # ── link ─────────────────────────────────────────────────────

    def serve_connection(self, conn: socket.socket) -> None:
        """Link + transport + application until the master closes."""
        reader, reassembler = LinkReader(), Reassembler()
        self._tp_seq = 0
        try:
            while not self.stopping.is_set():
                data = recv_some(conn)
                if data == b"":
                    return
                if not data:
                    continue
                for frame in reader.feed(data):
                    fragment = self._on_frame(conn, frame, reassembler)
                    if fragment is not None:
                        self._on_request(conn, fragment)
        except _Drop:
            return

    def _send_link(self, conn: socket.socket, function: int) -> None:
        frame = LinkFrame(function, self.master_address, self.address)
        conn.sendall(encode_link(frame))

    def _on_frame(
        self, conn: socket.socket, frame: LinkFrame, reassembler: Reassembler
    ) -> bytes | None:
        if (
            frame.dest != self.address
            or frame.src != self.master_address
            or not frame.control & DIR
            or not frame.control & PRM
        ):
            return None
        fn = frame.function
        self.link_requests.append(fn)
        if fn == LINK_REQUEST_LINK_STATUS:
            self._send_link(conn, LINK_STATUS)
        elif fn in (LINK_RESET_LINK_STATES, LINK_TEST_LINK_STATES):
            self._send_link(conn, LINK_ACK)
        elif fn in (LINK_UNCONFIRMED_USER_DATA, LINK_CONFIRMED_USER_DATA):
            if fn == LINK_CONFIRMED_USER_DATA:
                self._send_link(conn, LINK_ACK)
            return reassembler.feed(frame.data)
        else:
            self._send_link(conn, LINK_NOT_SUPPORTED)
        return None

    def _send_fragment(self, conn: socket.socket, fragment: bytes) -> None:
        # Every fault of this response is decided (and its counter
        # consumed) BEFORE the first octet goes out.  Once the master has
        # the response, the test thread may arm the next fault; touching
        # a counter after sendall() would consume that new fault on this,
        # already delivered response (a flaky "DID NOT RAISE").
        faults = self.faults
        garbage, faults.garbage = faults.garbage, b""
        corrupt = faults.bad_crc_responses > 0
        if corrupt:
            faults.bad_crc_responses -= 1
        drop = False
        if faults.drop_after_responses is not None:
            faults.drop_after_responses -= 1
            if faults.drop_after_responses <= 0:
                faults.drop_after_responses = None
                drop = True
        if garbage:
            conn.sendall(garbage)
        segments, self._tp_seq = segment(fragment, self._tp_seq)
        for k, seg in enumerate(segments):
            frame = LinkFrame(
                PRM | LINK_UNCONFIRMED_USER_DATA, self.master_address, self.address, seg
            )
            raw = bytearray(encode_link(frame))
            if k == 0 and corrupt:
                raw[-1] ^= 0xFF  # corrupt the last block CRC
            conn.sendall(bytes(raw))
        if drop:
            raise _Drop

    # ── application ──────────────────────────────────────────────

    def _respond(
        self, conn: socket.socket, seq: int, objects: bytes = b"", iin: int = 0
    ) -> None:
        if self.faults.wrong_sequence_responses > 0:
            self.faults.wrong_sequence_responses -= 1
            seq = (seq + 1) % 16
        self._send_fragment(conn, encode_response(seq, self.iin | iin, objects))

    def _on_request(self, conn: socket.socket, raw: bytes) -> None:
        if self.faults.silent:
            return
        if self.faults.delay_s > 0.0 and self.wait(self.faults.delay_s):
            raise _Drop
        try:
            req = decode_fragment(raw, response=False)
        except ProtocolError:
            return  # shorter than a request header: nothing to answer
        if req.function == FC_CONFIRM:
            return
        if (req.control & (AC_FIR | AC_FIN)) != (AC_FIR | AC_FIN):
            self._respond(conn, req.seq, iin=IIN2_PARAMETER_ERROR)
            return
        handlers = {
            FC_READ: self._read,
            FC_WRITE: self._write,
            FC_SELECT: self._control,
            FC_OPERATE: self._control,
            FC_DIRECT_OPERATE: self._control,
        }
        handler = handlers.get(req.function)
        if handler is None:
            self._respond(conn, req.seq, iin=IIN2_NO_FUNC_CODE_SUPPORT)
            return
        try:
            blocks = parse_objects(req.objects, headers_only=req.function == FC_READ)
            objects, iin = handler(req.function, req.seq, blocks, req.objects)
        except UnknownObjectError:
            objects, iin = b"", IIN2_OBJECT_UNKNOWN
        except ProtocolError:
            objects, iin = b"", IIN2_PARAMETER_ERROR
        self._respond(conn, req.seq, objects, iin)

    def _read(
        self, function: int, seq: int, blocks: list[ObjectBlock], raw: bytes
    ) -> tuple[bytes, int]:
        del function, seq, raw
        if not blocks or any(
            (b.group, b.variation) not in CLASS_OBJECTS for b in blocks
        ):
            raise UnknownObjectError("only class reads (g60) are supported")
        if not any(b.variation == 1 for b in blocks):
            return b"", 0  # event classes: no events
        with self._lock:
            analog = {
                i: (self.analog_values[i], FLAG_ONLINE)
                if i in self.analog_values
                else (0.0, 0)
                for i in self.analog
            }
            binary = {
                i: (bool(self.binary_values[i]), FLAG_ONLINE)
                if i in self.binary_values
                else (False, 0)
                for i in self.binary
            }
        return encode_g1v2(binary) + encode_g30v5(analog), 0

    def _write(
        self, function: int, seq: int, blocks: list[ObjectBlock], raw: bytes
    ) -> tuple[bytes, int]:
        del function, seq, raw
        for b in blocks:
            if (b.group, b.variation) != (80, 1):
                raise UnknownObjectError(f"WRITE of g{b.group}v{b.variation}")
            for p in b.points:
                if p.index != 7 or p.value:
                    raise ProtocolError("only IIN1.7 can be written (to 0)")
                self.iin &= ~IIN1_DEVICE_RESTART
        return b"", 0

    def _control(
        self, function: int, seq: int, blocks: list[ObjectBlock], raw: bytes
    ) -> tuple[bytes, int]:
        if not blocks or any(
            b.group != 41 or b.qualifier not in (0x17, 0x28) for b in blocks
        ):
            raise UnknownObjectError("controls carry g41 with qualifier 0x17 / 0x28")
        now = self.clock()
        no_select = False
        if function == FC_OPERATE:
            sel, self._select = self._select, None
            no_select = (
                sel is None
                or seq != (sel.seq + 1) % 16
                or raw != sel.objects
                or now - sel.at > self.select_timeout_s
            )
        out = bytearray()
        ok = True
        for b in blocks:
            echo = []
            for p in b.points:
                if no_select:
                    status = STATUS_NO_SELECT
                elif p.index not in self.outputs:
                    status = STATUS_NOT_SUPPORTED
                else:
                    status = self.faults.command_status.get(p.index, STATUS_SUCCESS)
                ok = ok and status == STATUS_SUCCESS
                echo.append(Point(p.index, p.value, status=status))
            out += encode_g41(echo, b.variation, b.qualifier)
        kind = {FC_SELECT: "select", FC_OPERATE: "operate"}.get(
            function, "direct_operate"
        )
        for b in blocks:
            for p in b.points:
                self.command_log.append(
                    (p.index, p.value, kind if ok else f"{kind} refused")
                )
        if ok and function == FC_SELECT:
            self._select = _Select(seq, raw, now)
        elif ok:
            with self._lock:
                for b in blocks:
                    for p in b.points:
                        self.commands[p.index] = p.value
        return bytes(out), 0
