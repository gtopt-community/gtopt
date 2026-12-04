# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""DNP3 (IEEE 1815-2012) codec, master and mock outstation.

Vectors: the CRC-16/DNP check value of the CRC catalogue (``123456789``
-> 0xEA82), the textbook RESET_LINK_STATES frame, and frames derived by
hand from IEEE 1815 clauses 4 (application), 8 (transport) and 9 (data
link) and the object library.
"""

from __future__ import annotations

import random
import socket
import time
from collections.abc import Iterator

import pytest

from gtopt_opsim.telemetry.base import LoopbackServer, ProtocolError
from gtopt_opsim.telemetry.dnp3 import (
    CLASS0_READ,
    CLEAR_RESTART,
    DIR,
    FC_CONFIRM,
    FC_OPERATE,
    FC_READ,
    FC_RESPONSE,
    FC_SELECT,
    FC_UNSOLICITED,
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
    LINK_UNCONFIRMED_USER_DATA,
    PRM,
    STATUS_HARDWARE_ERROR,
    STATUS_NO_SELECT,
    TP_FIN,
    TP_FIR,
    Dnp3Master,
    LinkFrame,
    LinkReader,
    ObjectBlock,
    Point,
    Reassembler,
    UnknownObjectError,
    crc16_dnp,
    decode_fragment,
    decode_link,
    encode_g1v2,
    encode_g30v5,
    encode_g41,
    encode_link,
    encode_request,
    encode_response,
    link_frame_size,
    parse_objects,
    segment,
)
from gtopt_opsim.telemetry.dnp3_outstation import Dnp3Outstation

H = bytes.fromhex
MASTER, OUTSTATION = 1, 10


def _one(data: bytes) -> ObjectBlock:
    blocks = parse_objects(data)
    assert len(blocks) == 1
    return blocks[0]


# ── CRC and data link (clause 9) ────────────────────────────────────


def test_crc16_dnp_check_value() -> None:
    # CRC catalogue, CRC-16/DNP: poly 0x3D65 reflected, init 0, xorout 0xFFFF.
    assert crc16_dnp(b"123456789") == 0xEA82
    assert crc16_dnp(b"") == 0xFFFF


def test_reset_link_states_vector() -> None:
    # DIR | PRM | RESET_LINK_STATES from 1024 to 1; CRC sent LSB first.
    frame = LinkFrame(DIR | PRM | LINK_RESET_LINK_STATES, 1, 1024)
    assert encode_link(frame) == H("05 64 05 c0 01 00 00 04 e9 21")
    back = decode_link(H("05 64 05 c0 01 00 00 04 e9 21"))
    assert (back.control, back.dest, back.src, back.data) == (0xC0, 1, 1024, b"")
    assert back.function == LINK_RESET_LINK_STATES


def test_user_data_blocks_and_crcs() -> None:
    data = bytes(range(20))  # one full 16-octet block + 4
    raw = encode_link(LinkFrame(0xC4, OUTSTATION, MASTER, data))
    assert raw[:8] == H("05 64 19 c4 0a 00 01 00")  # LENGTH = 5 + 20
    assert len(raw) == link_frame_size(0x19) == 10 + 20 + 2 * 2
    assert raw[10:26] == data[:16]
    assert raw[26:28] == crc16_dnp(data[:16]).to_bytes(2, "little")
    assert raw[28:32] == data[16:]
    assert decode_link(raw).data == data


@pytest.mark.parametrize(
    ("raw", "match"),
    [
        ("05 64 05 c0 01 00", "header"),
        ("05 65 05 c0 01 00 00 04 e9 21", "05 64"),
        ("05 64 05 c0 01 00 00 04 e9 22", "header CRC"),
        ("05 64 06 c0 01 00 00 04 e9 21", "header CRC"),
    ],
)
def test_link_rejects(raw: str, match: str) -> None:
    with pytest.raises(ProtocolError, match=match):
        decode_link(H(raw))


def test_link_rejects_length_and_block_crc() -> None:
    hdr = b"\x05\x64\x04\xc4\x0a\x00\x01\x00"
    with pytest.raises(ProtocolError, match="LENGTH 4"):
        decode_link(hdr + crc16_dnp(hdr).to_bytes(2, "little"))
    raw = bytearray(encode_link(LinkFrame(0xC4, 10, 1, b"abc")))
    with pytest.raises(ProtocolError, match="LENGTH says"):
        decode_link(bytes(raw[:-1]))
    raw[-1] ^= 0x01
    with pytest.raises(ProtocolError, match="block CRC"):
        decode_link(bytes(raw))
    with pytest.raises(ProtocolError, match="user data"):
        encode_link(LinkFrame(0xC4, 10, 1, bytes(251)))
    with pytest.raises(ProtocolError, match="address"):
        encode_link(LinkFrame(0xC4, 70000, 1))


def test_link_reader_resynchronises() -> None:
    good = encode_link(LinkFrame(0xC4, 10, 1, b"hello"))
    bad = bytearray(good)
    bad[-1] ^= 0xFF
    bad_header = bytearray(good)
    bad_header[9] ^= 0xFF
    reader = LinkReader()
    stream = b"\x00\x01garbage" + bytes(bad) + bytes(bad_header) + good
    frames = reader.feed(stream[:20]) + reader.feed(stream[20:])
    assert [f.data for f in frames] == [b"hello"]
    assert reader.errors == 2 and reader.skipped >= 9
    # A trailing 0x05 may start the next frame: kept.
    assert not reader.feed(b"xx\x05")
    assert reader.feed(good[1:])
    # LENGTH < 5 with a valid header CRC: discarded.
    hdr = b"\x05\x64\x02\xc4\x0a\x00\x01\x00"
    assert not reader.feed(hdr + crc16_dnp(hdr).to_bytes(2, "little"))


# ── transport function (clause 8) ───────────────────────────────────


def test_segmentation_and_reassembly() -> None:
    fragment = bytes(range(256)) * 3  # 768 octets -> 4 segments of <= 249
    segs, nxt = segment(fragment, 62)
    assert [len(s) - 1 for s in segs] == [249, 249, 249, 21]
    assert [s[0] for s in segs] == [TP_FIR | 62, 63, 0, TP_FIN | 1]  # wraps at 64
    assert nxt == 2
    r = Reassembler()
    assert [r.feed(s) for s in segs[:-1]] == [None, None, None]
    assert r.feed(segs[-1]) == fragment
    single, _ = segment(b"\xc0\x01", 0)
    assert single == [bytes([TP_FIR | TP_FIN]) + b"\xc0\x01"]
    with pytest.raises(ProtocolError, match="empty"):
        segment(b"", 0)


def test_reassembly_drops_bad_sequences() -> None:
    r = Reassembler()
    assert r.feed(b"") is None  # empty segment
    assert r.feed(bytes([5]) + b"x") is None  # no FIR in progress
    assert r.feed(bytes([TP_FIR | 1]) + b"a") is None
    assert r.feed(bytes([TP_FIN | 3]) + b"b") is None  # skipped sequence 2
    assert r.feed(bytes([TP_FIR | TP_FIN | 4]) + b"ok") == b"ok"
    assert r.feed(bytes([TP_FIR | 0]) + bytes(2000)) is None
    assert r.feed(bytes([1]) + bytes(100)) is None  # > 2048 octets: dropped
    assert r.errors == 4


# ── application layer and objects (clause 4, object library) ───────


def test_application_vectors() -> None:
    # Class 0 integrity poll: AC FIR | FIN seq 0, READ, g60v1 qualifier 06.
    assert encode_request(0, FC_READ, CLASS0_READ) == H("c0 01 3c 01 06")
    # WRITE g80v1 index 7 = 0 (clear DEVICE_RESTART), sequence 3.
    assert encode_request(3, FC_WRITE, CLEAR_RESTART) == H("c3 02 50 01 00 07 07 00")
    # g41v3 set point 12.5 at index 5, qualifier 0x28 (2-octet count + index).
    assert encode_g41([Point(5, 12.5)]) == H("29 03 28 01 00 05 00 00 00 48 41 00")
    # Response with IIN1.7 (DEVICE_RESTART) set.
    resp = decode_fragment(encode_response(2, IIN1_DEVICE_RESTART), response=True)
    assert (resp.seq, resp.function, resp.iin) == (2, FC_RESPONSE, 0x0080)
    assert encode_response(2, 0, con=True)[0] == 0xE2
    assert encode_response(4, 0, function=FC_UNSOLICITED)[0] & 0x10
    req = decode_fragment(H("c5 03 29 03 28"), response=False)
    assert (req.seq, req.function, req.iin) == (5, FC_SELECT, None)
    with pytest.raises(ProtocolError, match="shorter"):
        decode_fragment(H("c0 81 00"), response=True)
    with pytest.raises(ProtocolError, match="not a response"):
        decode_fragment(H("c0 01 00 00"), response=True)


def test_static_object_vectors() -> None:
    # g30v5 indices 0..1: qualifier 0x01, start / stop on two octets.
    raw = encode_g30v5({0: (50.0, FLAG_ONLINE), 1: (-2.0, 0)})
    assert raw == H("1e 05 01 00 00 01 00 01 00 00 48 42 00 00 00 00 c0")
    # g1v2 index 4 on with ONLINE, index 6 off: two runs.
    assert encode_g1v2({4: (True, FLAG_ONLINE), 6: (False, FLAG_ONLINE)}) == H(
        "01 02 01 04 00 04 00 81 01 02 01 06 00 06 00 01"
    )
    blocks = parse_objects(raw + encode_g1v2({4: (True, FLAG_ONLINE)}))
    assert [(b.group, b.variation) for b in blocks] == [(30, 5), (1, 2)]
    assert [(p.index, p.value, p.flags) for p in blocks[0].points] == [
        (0, 50.0, FLAG_ONLINE),
        (1, -2.0, 0),
    ]
    assert blocks[1].points[0].value == 1.0


@pytest.mark.parametrize(
    ("raw", "values"),
    [
        ("1e 01 00 02 02 01 2a 00 00 00", [42.0]),  # g30v1 int32 + flags, q 0x00
        ("1e 02 07 01 01 f6 ff", [-10.0]),  # g30v2 int16 + flags, q 0x07
        ("1e 03 08 01 00 07 00 00 00", [7.0]),  # g30v3 int32, q 0x08
        ("1e 04 00 00 01 01 00 02 00", [1.0, 2.0]),  # g30v4 int16
        ("1e 06 00 03 03 01 00 00 00 00 00 00 f8 3f", [1.5]),  # g30v6 double
        ("01 01 00 00 09 05 02", [1, 0, 1, 0, 0, 0, 0, 0, 0, 1]),  # g1v1 packed
        ("50 01 00 07 07 00", [0.0]),  # g80v1
        ("29 01 17 01 03 0a 00 00 00 00", [10.0]),  # g41v1, q 0x17
        ("29 02 28 01 00 03 00 f6 ff 04", [-10.0]),  # g41v2
        ("29 04 17 01 00 00 00 00 00 00 00 04 40 00", [2.5]),  # g41v4 double
    ],
)
def test_object_variations(raw: str, values: list[float]) -> None:
    block = _one(H(raw))
    assert [p.value for p in block.points] == values


def test_g41_status_and_encoders() -> None:
    block = _one(H("29 02 28 01 00 03 00 f6 ff 04"))
    assert block.points[0].index == 3 and block.points[0].status == 4
    for variation in (1, 2, 4):
        raw = encode_g41([Point(2, 7.0, status=6)], variation, 0x17)
        b = _one(raw)
        assert (b.points[0].index, b.points[0].value, b.points[0].status) == (2, 7.0, 6)
    with pytest.raises(ProtocolError, match="qualifier"):
        encode_g41([Point(1, 1.0)], 3, 0x01)
    with pytest.raises(ProtocolError, match="255"):
        encode_g41([Point(300, 1.0)], 3, 0x17)


@pytest.mark.parametrize(
    ("raw", "error", "match"),
    [
        ("14 01 06", UnknownObjectError, "g20v1"),  # counters: not in the subset
        ("1e 05 5b 00", UnknownObjectError, "qualifier 0x5b"),
        ("3c 01 01 00 00", ProtocolError, "needs qualifier 0x06"),
        ("1e 05 06", ProtocolError, "read of"),
        ("1e 05 00 05 02", ProtocolError, "stop 2 < start 5"),
        ("1e 05 07 00", ProtocolError, "count 0"),
        ("1e 05 01 00 00 03 00 01 00", ProtocolError, "truncated"),
        ("01 01 07 02 ff", ProtocolError, "start-stop"),
        ("1e", ProtocolError, "truncated"),
    ],
)
def test_object_rejects(raw: str, error: type[Exception], match: str) -> None:
    with pytest.raises(error, match=match):
        parse_objects(H(raw))


def test_fuzz_link_transport_application() -> None:
    """Random bytes and bit flips: ProtocolError only, never a crash."""
    rng = random.Random(1815)
    frag = encode_response(
        1, 0, encode_g30v5({0: (1.0, 1)}) + encode_g1v2({0: (True, 1)})
    )
    valid = [
        encode_link(LinkFrame(PRM | LINK_UNCONFIRMED_USER_DATA, 1, 10, s))
        for s in segment(frag, 0)[0]
    ]
    valid.append(encode_g41([Point(1, 2.0)]))
    reader, reassembler = LinkReader(), Reassembler()
    for _ in range(3000):
        if rng.random() < 0.4:
            data = bytes(rng.randrange(256) for _ in range(rng.randrange(1, 80)))
        else:
            mutated = bytearray(rng.choice(valid))
            for _ in range(rng.randrange(1, 4)):
                mutated[rng.randrange(len(mutated))] ^= 1 << rng.randrange(8)
            data = bytes(mutated)
        for frame in reader.feed(data):
            out = reassembler.feed(frame.data)
            if out is not None:
                try:
                    parse_objects(decode_fragment(out, response=True).objects)
                except ProtocolError:
                    pass
        for objs in (data, data[4:]):
            try:
                parse_objects(objs)
            except ProtocolError:
                pass


# ── master <-> mock outstation over a socket ────────────────────────


@pytest.fixture(name="outstation")
def fixture_outstation() -> Iterator[Dnp3Outstation]:
    o = Dnp3Outstation(
        address=OUTSTATION,
        master_address=MASTER,
        analog=[0, 1, 5],
        binary=[0, 2],
        outputs=[0, 1],
        select_timeout_s=5.0,
    )
    o.start()
    yield o
    o.stop()


def _master(o: Dnp3Outstation, timeout: float = 1.0) -> Dnp3Master:
    m = Dnp3Master(
        o.host,
        o.port,
        master_address=MASTER,
        outstation_address=OUTSTATION,
        response_timeout_s=timeout,
    )
    m.connect()
    return m


def test_integrity_poll_and_restart(outstation: Dnp3Outstation) -> None:
    m = _master(outstation)
    analog, binary = m.integrity_poll()
    assert (analog, binary) == ({}, {})  # never updated: not ONLINE
    assert m.ignored == 5 and m.restarts_cleared == 1
    assert not outstation.iin & IIN1_DEVICE_RESTART
    outstation.update({0: 50.02, 1: 2.5, 9: 1.0}, {0: 1.0, 2: 0.0})
    analog, binary = m.integrity_poll()
    assert analog == {0: pytest.approx(50.02), 1: 2.5}
    assert binary == {0: 1.0, 2: 0.0}
    assert m.restarts_cleared == 1
    m.close()
    assert outstation.errors == []


def test_select_operate_direct_operate_and_refusals(outstation: Dnp3Outstation) -> None:
    m = _master(outstation)
    assert m.operate(0, 12.5) == 12.5
    assert m.operate(1, 3.0, select=False) == 3.0
    assert m.operate(7, 1.0) is None  # no such output: NOT_SUPPORTED
    outstation.faults.command_status[1] = STATUS_HARDWARE_ERROR
    assert m.operate(1, 4.0, select=False) is None
    assert outstation.commands == {0: 12.5, 1: 3.0}
    kinds = [k for _, _, k in outstation.command_log]
    assert kinds == [
        "select",
        "operate",
        "direct_operate",
        "select refused",
        "direct_operate refused",
    ]
    m.close()


def test_operate_without_or_after_stale_select(outstation: Dnp3Outstation) -> None:
    m = _master(outstation)
    request = encode_g41([Point(0, 1.0)])
    echo = _one(m.request(FC_OPERATE, request).objects)
    assert echo.points[0].status == STATUS_NO_SELECT
    m.request(FC_SELECT, request)
    other = encode_g41([Point(0, 2.0)])
    echo = _one(m.request(FC_OPERATE, other).objects)
    assert echo.points[0].status == STATUS_NO_SELECT  # objects differ
    outstation.select_timeout_s = 0.0
    m.request(FC_SELECT, request)
    time.sleep(0.01)
    echo = _one(m.request(FC_OPERATE, request).objects)
    assert echo.points[0].status == STATUS_NO_SELECT  # select expired
    assert outstation.commands == {}
    m.close()


@pytest.mark.parametrize(
    ("function", "objects", "iin"),
    [
        (0x0D, b"", IIN2_NO_FUNC_CODE_SUPPORT),  # COLD_RESTART
        (FC_READ, H("1e 00 06"), IIN2_OBJECT_UNKNOWN),  # g30v0
        (FC_READ, H("1e 05 01 00 00 00 00"), IIN2_OBJECT_UNKNOWN),
        (FC_READ, H("3c 01 06 1e"), IIN2_PARAMETER_ERROR),  # truncated header
        (FC_WRITE, H("50 01 00 07 07 01"), IIN2_PARAMETER_ERROR),  # IIN1.7 = 1
        (FC_WRITE, H("1e 05 01 00 00 00 00 01 00 00 00 00"), IIN2_OBJECT_UNKNOWN),
        (FC_SELECT, H("1e 05 01 00 00 00 00 01 00 00 00 00"), IIN2_OBJECT_UNKNOWN),
    ],
)
def test_outstation_internal_indications(
    outstation: Dnp3Outstation, function: int, objects: bytes, iin: int
) -> None:
    m = _master(outstation)
    with pytest.raises(ProtocolError, match="IIN"):
        m.request(function, objects)
    assert m.iin & iin
    m.close()
    assert outstation.errors == []


def test_event_class_read_and_confirm(outstation: Dnp3Outstation) -> None:
    m = _master(outstation)
    resp = m.request(FC_READ, H("3c 02 06 3c 03 06 3c 04 06"))
    assert resp.objects == b""  # no events
    m._send_fragment(encode_request(9, FC_CONFIRM))  # ignored by the outstation
    m._send_fragment(H("c0"))  # shorter than a request header: ignored
    m._send_fragment(H("80 01 3c 01 06"))  # FIR without FIN
    assert m.request(FC_READ, CLASS0_READ).iin is not None
    m.close()


def _raw_link(
    o: Dnp3Outstation, control: int, dest: int = OUTSTATION
) -> LinkFrame | None:
    with socket.create_connection((o.host, o.port), timeout=1.0) as s:
        s.sendall(encode_link(LinkFrame(control, dest, MASTER)))
        reader = LinkReader()
        try:
            while True:
                frames = reader.feed(s.recv(4096))
                if frames:
                    return frames[0]
        except TimeoutError:
            return None


@pytest.mark.parametrize(
    ("control", "answer"),
    [
        (DIR | PRM | LINK_REQUEST_LINK_STATUS, LINK_STATUS),
        (DIR | PRM | LINK_RESET_LINK_STATES, LINK_ACK),
        (DIR | PRM | 0x0E, LINK_NOT_SUPPORTED),
        (DIR | PRM | LINK_CONFIRMED_USER_DATA, LINK_ACK),
    ],
)
def test_outstation_link_services(
    outstation: Dnp3Outstation, control: int, answer: int
) -> None:
    frame = _raw_link(outstation, control)
    assert frame is not None
    assert frame.function == answer and not frame.control & (DIR | PRM)
    assert (frame.dest, frame.src) == (MASTER, OUTSTATION)


@pytest.mark.parametrize(
    ("control", "dest"),
    [
        (DIR | PRM | LINK_REQUEST_LINK_STATUS, 99),  # another outstation
        (PRM | LINK_REQUEST_LINK_STATUS, OUTSTATION),  # DIR = 0: not from a master
        (DIR | LINK_ACK, OUTSTATION),  # a secondary frame
    ],
)
def test_outstation_ignores_foreign_frames(
    outstation: Dnp3Outstation, control: int, dest: int
) -> None:
    assert _raw_link(outstation, control, dest) is None


def test_faults_and_master_recovery(outstation: Dnp3Outstation) -> None:
    # The faults are decided when the outstation builds a response, so
    # every step below is deterministic.  Only the steps that EXPECT a
    # timeout use the short response timeout; the ones that expect an
    # answer keep a generous one so a slow (loaded CI) runner cannot
    # turn a late valid answer into a spurious timeout.
    short, long_ = 0.3, 5.0
    outstation.update({0: 1.0}, {})
    m = _master(outstation, timeout=long_)
    m.integrity_poll()
    outstation.faults.bad_crc_responses = 1
    m.response_timeout_s = short
    with pytest.raises(ProtocolError, match="timeout"):
        m.integrity_poll()  # the corrupted response is discarded
    assert m.reader.errors == 1
    assert outstation.faults.bad_crc_responses == 0  # consumed by that poll
    m.connect()
    outstation.faults.wrong_sequence_responses = 1
    with pytest.raises(ProtocolError, match="timeout"):
        m.integrity_poll()  # a response with another sequence is not ours
    assert m.ignored >= 1
    assert outstation.faults.wrong_sequence_responses == 0
    m.connect()
    m.response_timeout_s = long_
    outstation.faults.garbage = b"\xff\x00garbage"
    assert m.integrity_poll()[0] == {0: 1.0}  # resynchronised on 05 64
    assert outstation.faults.garbage == b""
    outstation.faults.drop_after_responses = 1
    with pytest.raises(ProtocolError, match="closed"):
        m.operate(0, 1.0)  # SELECT answered, connection dropped
    assert outstation.command_log[-1] == (0, 1.0, "select")  # not OPERATE
    m.connect()
    outstation.faults.silent = True
    m.response_timeout_s = short
    with pytest.raises(ProtocolError, match="timeout"):
        m.integrity_poll()
    outstation.faults.silent = False
    m.connect()
    outstation.faults.delay_s = 1.0  # longer than the short timeout
    with pytest.raises(ProtocolError, match="timeout"):
        m.integrity_poll()
    outstation.faults.delay_s = 0.0
    # The late answer goes to the closed connection; the new one queues
    # in the listen backlog until the outstation has finished with it.
    m.connect()
    m.response_timeout_s = long_
    assert m.integrity_poll()[0] == {0: 1.0}
    m.close()
    with pytest.raises(ProtocolError, match="not connected"):
        m.integrity_poll()


class _Scripted(LoopbackServer):
    """Answers every request with fixed response fragments."""

    def __init__(self, replies: list[bytes], raw: list[bytes] | None = None) -> None:
        super().__init__("127.0.0.1", 0, "scripted")
        self.replies = replies
        self.raw = raw or []
        self.seen: list[bytes] = []

    def serve_connection(self, conn: socket.socket) -> None:
        reader, reassembler = LinkReader(), Reassembler()
        conn.settimeout(2.0)
        while True:
            data = conn.recv(4096)
            if not data:
                return
            for frame in reader.feed(data):
                fragment = reassembler.feed(frame.data)
                if fragment is None:
                    continue
                self.seen.append(fragment)
                if fragment[1] == FC_CONFIRM:
                    continue
                for raw in self.raw:
                    conn.sendall(raw)
                for reply in self.replies:
                    for seg in segment(reply, 0)[0]:
                        conn.sendall(
                            encode_link(
                                LinkFrame(
                                    PRM | LINK_UNCONFIRMED_USER_DATA,
                                    MASTER,
                                    OUTSTATION,
                                    seg,
                                )
                            )
                        )


def _scripted(
    replies: list[bytes], raw: list[bytes] | None = None
) -> tuple[_Scripted, Dnp3Master]:
    srv = _Scripted(replies, raw)
    srv.start()
    m = Dnp3Master(
        srv.host,
        srv.port,
        master_address=MASTER,
        outstation_address=OUTSTATION,
        response_timeout_s=0.5,
    )
    m.connect()
    return srv, m


def test_master_confirms_and_skips_unsolicited() -> None:
    unsolicited = encode_response(5, 0, function=FC_UNSOLICITED, con=True)
    answer = encode_response(0, 0, encode_g30v5({3: (7.0, FLAG_ONLINE)}), con=True)
    srv, m = _scripted([unsolicited, answer])
    try:
        assert m.integrity_poll()[0] == {3: 7.0}
        assert m.ignored == 1
        time.sleep(0.05)
        confirms = [f for f in srv.seen if f[1] == FC_CONFIRM]
        assert [f[0] for f in confirms] == [0xD5, 0xC0]  # UNS kept, sequences echoed
        m.close()
    finally:
        srv.stop()


@pytest.mark.parametrize(
    ("reply", "match"),
    [
        (H("80 81 00 00"), "multi-fragment"),  # FIR without FIN
        (encode_response(0, 0, encode_g41([Point(0, 1.0)])), "g41 in a class 0"),
        (encode_response(0, 0, H("1e 05 01 00 00 00")), "truncated"),
    ],
)
def test_master_rejects_bad_responses(reply: bytes, match: str) -> None:
    srv, m = _scripted([reply])
    try:
        with pytest.raises(ProtocolError, match=match):
            m.integrity_poll()
        m.close()
    finally:
        srv.stop()


@pytest.mark.parametrize(
    ("objects", "match"),
    [
        (b"", "no single echo"),
        (encode_g41([Point(0, 2.0)]), "another value"),
    ],
)
def test_master_checks_command_echo(objects: bytes, match: str) -> None:
    srv, m = _scripted([encode_response(0, 0, objects)])
    try:
        with pytest.raises(ProtocolError, match=match):
            m.operate(0, 1.0, select=False)
        m.close()
    finally:
        srv.stop()


def test_master_ignores_frames_for_others() -> None:
    answer = encode_response(0, 0, encode_g30v5({1: (3.0, FLAG_ONLINE)}))
    seg = segment(answer, 0)[0][0]
    foreign = [
        LinkFrame(PRM | LINK_UNCONFIRMED_USER_DATA, 77, OUTSTATION, seg),  # dest
        LinkFrame(PRM | LINK_UNCONFIRMED_USER_DATA, MASTER, 99, seg),  # source
        LinkFrame(DIR | PRM | LINK_UNCONFIRMED_USER_DATA, MASTER, OUTSTATION, seg),
        LinkFrame(LINK_ACK, MASTER, OUTSTATION),  # secondary frame
        LinkFrame(PRM | LINK_CONFIRMED_USER_DATA, MASTER, OUTSTATION, seg),
    ]
    srv, m = _scripted([answer], [encode_link(f) for f in foreign])
    try:
        assert m.integrity_poll()[0] == {1: 3.0}
        assert m.ignored == 5
        m.close()
    finally:
        srv.stop()


def test_outstation_rejects_oversized_database() -> None:
    with pytest.raises(ValueError, match="fragment"):
        Dnp3Outstation(analog=range(400))
    with pytest.raises(ValueError, match="localhost"):
        Dnp3Outstation("10.0.0.1")
