# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""IEC 60870-5-104 codec, client and mock station.

Byte vectors are derived by hand from IEC 60870-5-104:2006 clause 5
(APCI) and the ASDU definitions of IEC 60870-5-101:2003 clause 7; the
clause is cited next to each vector.
"""

from __future__ import annotations

import random
import socket
import struct
import time
from collections.abc import Iterator
from datetime import datetime

import pytest

from gtopt_opsim.config import Iec104Options
from gtopt_opsim.telemetry.base import LoopbackServer, ProtocolError, float32
from gtopt_opsim.telemetry.iec104 import (
    C_IC_NA_1,
    C_SE_NC_1,
    COT_ACT,
    COT_ACTCON,
    COT_DEACT,
    COT_DEACTCON,
    COT_INROGEN,
    COT_SPONT,
    COT_UNKNOWN_CA,
    COT_UNKNOWN_COT,
    COT_UNKNOWN_TYPE,
    M_ME_NC_1,
    M_ME_TF_1,
    M_SP_NA_1,
    M_SP_TB_1,
    Q_INVALID,
    QOS_SELECT,
    STARTDT_ACT,
    STARTDT_CON,
    STOPDT_ACT,
    STOPDT_CON,
    TESTFR_ACT,
    TESTFR_CON,
    ApduReader,
    Asdu,
    Iec104Client,
    InfoObject,
    decode_apdu,
    decode_asdu,
    decode_cp56,
    encode_asdu,
    encode_cp56,
    encode_i,
    encode_s,
    encode_u,
    max_objects,
    pack_objects,
)
from gtopt_opsim.telemetry.iec104_station import Iec104Station

H = bytes.fromhex
T0 = datetime(2026, 1, 1, 6, 30, 15, 250000)

# ── APCI byte vectors (104 clause 5) ────────────────────────────────


@pytest.mark.parametrize(
    ("function", "frame"),
    [
        (STARTDT_ACT, "68 04 07 00 00 00"),  # 5.3: STARTDT act, bit 2
        (STARTDT_CON, "68 04 0b 00 00 00"),  # STARTDT con, bit 3
        (STOPDT_ACT, "68 04 13 00 00 00"),  # STOPDT act, bit 4
        (STOPDT_CON, "68 04 23 00 00 00"),  # STOPDT con, bit 5
        (TESTFR_ACT, "68 04 43 00 00 00"),  # 5.2: TESTFR act, bit 6
        (TESTFR_CON, "68 04 83 00 00 00"),  # TESTFR con, bit 7
    ],
)
def test_u_format_vectors(function: int, frame: str) -> None:
    assert encode_u(function) == H(frame)
    apdu = decode_apdu(H(frame))
    assert apdu.kind == "U" and apdu.function == function


def test_s_and_i_format_sequence_numbers() -> None:
    # S-format: octet 1 = 01, N(R) << 1 in octets 3-4 (LSB first).
    assert encode_s(1) == H("68 04 01 00 02 00")
    assert decode_apdu(encode_s(300)).recv_seq == 300
    # I-format: N(S) = 1, N(R) = 2 -> 02 00 04 00.
    frame = encode_i(1, 2, b"\x01\x01\x03\x00\x01\x00\x01\x00\x00\x01")
    assert frame[:6] == H("68 0e 02 00 04 00")
    # The largest sequence number 32767 -> FE FF; 32768 wraps to 0 (5.1).
    assert encode_i(32767, 32768, b"\x00")[2:6] == H("fe ff 00 00")
    apdu = decode_apdu(encode_i(32767, 5, b"\x00"))
    assert (apdu.kind, apdu.send_seq, apdu.recv_seq) == ("I", 32767, 5)


def test_station_interrogation_vector() -> None:
    # C_IC_NA_1 act, CA 1, IOA 0, QOI 20: the textbook first I-frame.
    asdu = Asdu(C_IC_NA_1, COT_ACT, 1, [InfoObject(0, 20)])
    frame = encode_i(0, 0, encode_asdu(asdu))
    assert frame == H("68 0e 00 00 00 00 64 01 06 00 01 00 00 00 00 14")


def test_measured_value_vectors() -> None:
    # M_ME_NC_1 (101 7.3.1.13): IOA 1001 = E9 03 00, 50.0 = 00 00 48 42, QDS 0.
    asdu = Asdu(M_ME_NC_1, COT_SPONT, 1, [InfoObject(1001, 50.0)])
    raw = encode_asdu(asdu)
    assert raw == H("0d 01 03 00 01 00 e9 03 00 00 00 48 42 00")
    back = decode_asdu(raw)
    assert back.type_id == M_ME_NC_1 and back.objects[0].value == 50.0
    # M_SP_NA_1 (7.3.1.1): SIQ with SPI = 1 and IV.
    raw = encode_asdu(Asdu(M_SP_NA_1, COT_INROGEN, 7, [InfoObject(5, 1.0, Q_INVALID)]))
    assert raw == H("01 01 14 00 07 00 05 00 00 81")
    # C_SE_NC_1 select (7.3.2.6, QOS S/E = 1), originator 3, CA 0x0102.
    raw = encode_asdu(
        Asdu(
            C_SE_NC_1, COT_ACT, 0x0102, [InfoObject(7, -1.5, QOS_SELECT)], originator=3
        )
    )
    assert raw == H("32 01 06 03 02 01 07 00 00 00 00 c0 bf 80")
    # Negative ACTCON: P/N = bit 6 of the cause octet; T = bit 7.
    raw = encode_asdu(
        Asdu(C_SE_NC_1, COT_ACTCON, 1, [InfoObject(7, 0.0)], negative=True, test=True)
    )
    assert raw[2] == 0xC7
    back = decode_asdu(raw)
    assert back.negative and back.test and back.cot == COT_ACTCON


def test_cp56time2a_vector_and_round_trip() -> None:
    # 101 7.2.6.18: ms 15250 = 92 3B, min 30, hour 6, day 1 | Thursday (4 << 5),
    # month 1, year 26.
    assert encode_cp56(T0) == H("92 3b 1e 06 81 01 1a")
    assert encode_cp56(T0, invalid=True)[2] == 0x9E
    when, invalid = decode_cp56(H("92 3b 1e 06 81 01 1a"))
    assert when == T0 and not invalid
    obj = InfoObject(3, 1.0, time=T0)
    back = decode_asdu(encode_asdu(Asdu(M_SP_TB_1, COT_SPONT, 1, [obj])))
    assert back.objects[0].time == T0
    tf = decode_asdu(
        encode_asdu(Asdu(M_ME_TF_1, COT_SPONT, 1, [InfoObject(4, 2.5, time=T0)]))
    )
    assert tf.objects[0].value == 2.5 and tf.objects[0].time == T0


@pytest.mark.parametrize(
    "raw",
    [
        "92 3b 1e 06 81 01",  # 6 octets
        "60 ea 1e 06 81 01 1a",  # 60000 ms
        "00 00 3c 06 81 01 1a",  # minute 60
        "00 00 00 18 81 01 1a",  # hour 24
        "00 00 00 00 80 01 1a",  # day 0
        "00 00 00 00 81 0d 1a",  # month 13
        "00 00 00 00 1f 02 1a",  # 31 February
    ],
)
def test_cp56time2a_rejects(raw: str) -> None:
    with pytest.raises(ProtocolError):
        decode_cp56(H(raw))


def test_cp56_year_range() -> None:
    with pytest.raises(ProtocolError, match="2000-2099"):
        encode_cp56(datetime(1999, 12, 31))


def test_sequence_asdu_and_packing() -> None:
    # SQ = 1 (101 7.2.2): one IOA, then consecutive elements.
    raw = H("0d 82 14 00 01 00 0a 00 00") + struct.pack("<fB", 1.0, 0)
    raw += struct.pack("<fB", 2.0, 0)
    asdu = decode_asdu(raw)
    assert asdu.sequence and [o.ioa for o in asdu.objects] == [10, 11]
    assert [o.value for o in asdu.objects] == [1.0, 2.0]
    assert max_objects(M_ME_NC_1) == 30 and max_objects(M_ME_TF_1) == 16
    objs = [InfoObject(i, float(i)) for i in range(1, 71)]
    parts = pack_objects(M_ME_NC_1, objs, COT_INROGEN, 1)
    assert [len(p.objects) for p in parts] == [30, 30, 10]
    assert all(len(encode_asdu(p)) <= 249 for p in parts)


@pytest.mark.parametrize(
    ("frame", "match"),
    [
        ("68 04 07 00 00", "4 control"),
        ("67 04 07 00 00 00", "0x68"),
        ("68 05 07 00 00 00", "does not match"),
        ("68 04 00 00 00 00", "without ASDU"),
        ("68 05 00 00 01 00 01", "octet 3"),
        ("68 05 01 00 00 00 01", "carry no ASDU"),
        ("68 04 01 01 00 00", "reserved"),
        ("68 04 0f 00 00 00", "U-format"),
        ("68 04 07 00 01 00", "U-format"),
    ],
)
def test_apdu_rejects(frame: str, match: str) -> None:
    with pytest.raises(ProtocolError, match=match):
        decode_apdu(H(frame))


@pytest.mark.parametrize(
    ("raw", "match"),
    [
        ("0d 01 03", "header"),
        ("63 01 03 00 01 00 00 00 00 00", "unsupported type"),
        ("0d 00 03 00 01 00", "zero"),
        ("0d 02 03 00 01 00 01 00 00 00 00 00 00 00", "need"),
        ("0d 81 03 00 01 00 01 00 00 00 00 00 00", "need"),
    ],
)
def test_asdu_rejects(raw: str, match: str) -> None:
    with pytest.raises(ProtocolError, match=match):
        decode_asdu(H(raw))


def test_encoder_guards() -> None:
    with pytest.raises(ProtocolError, match="ASDU length"):
        encode_i(0, 0, b"")
    with pytest.raises(ProtocolError, match="U-format"):
        encode_u(0x99)
    with pytest.raises(ProtocolError, match="not supported"):
        encode_asdu(Asdu(99, COT_ACT, 1, [InfoObject(1)]))
    with pytest.raises(ProtocolError, match="fit"):
        encode_asdu(Asdu(M_ME_NC_1, COT_ACT, 1, []))
    with pytest.raises(ProtocolError, match="cause"):
        encode_asdu(Asdu(M_ME_NC_1, 64, 1, [InfoObject(1)]))
    with pytest.raises(ProtocolError, match="IOA"):
        encode_asdu(Asdu(M_ME_NC_1, COT_ACT, 1, [InfoObject(1 << 24)]))
    with pytest.raises(ProtocolError, match="time tag"):
        encode_asdu(Asdu(M_ME_TF_1, COT_SPONT, 1, [InfoObject(1)]))
    with pytest.raises(ProtocolError, match="float32"):
        float32(1e60)


def test_apdu_reader_stream() -> None:
    reader = ApduReader()
    stream = encode_u(STARTDT_ACT) + encode_s(3) + encode_u(TESTFR_ACT)
    assert not reader.feed(stream[:3])
    assert reader.feed(stream[3:8]) == [encode_u(STARTDT_ACT)]
    assert reader.feed(stream[8:]) == [encode_s(3), encode_u(TESTFR_ACT)]
    with pytest.raises(ProtocolError, match="start octet"):
        ApduReader().feed(b"\x00\x04")
    with pytest.raises(ProtocolError, match="outside 4..253"):
        ApduReader().feed(b"\x68\x02")
    with pytest.raises(ProtocolError, match="outside 4..253"):
        ApduReader().feed(b"\x68\xff")


def _decode_all(data: bytes) -> None:
    for frame in ApduReader().feed(data):
        apdu = decode_apdu(frame)
        if apdu.kind == "I":
            decode_asdu(apdu.asdu)


def test_fuzz_random_and_mutated_frames() -> None:
    """Hostile input: random bytes and bit flips raise ProtocolError only."""
    rng = random.Random(104)
    valid = [
        encode_i(0, 0, encode_asdu(Asdu(C_IC_NA_1, COT_ACT, 1, [InfoObject(0, 20)]))),
        encode_i(
            5,
            3,
            encode_asdu(
                Asdu(M_ME_TF_1, COT_SPONT, 1, [InfoObject(9, 1.25, time=T0)] * 3)
            ),
        ),
        encode_i(
            1,
            1,
            encode_asdu(Asdu(M_SP_TB_1, COT_SPONT, 1, [InfoObject(2, 1.0, time=T0)])),
        ),
        encode_u(TESTFR_CON),
    ]
    for _ in range(3000):
        if rng.random() < 0.5:
            data = bytes(rng.randrange(256) for _ in range(rng.randrange(1, 64)))
            data = b"\x68" + data if rng.random() < 0.7 else data
        else:
            data = bytearray(rng.choice(valid))
            for _ in range(rng.randrange(1, 4)):
                data[rng.randrange(len(data))] ^= 1 << rng.randrange(8)
            data = bytes(data)
        try:
            _decode_all(data)
        except ProtocolError:
            pass


# ── client <-> mock station over a socket ───────────────────────────


def _opts(**kw: object) -> Iec104Options:
    base: dict[str, object] = {"t1_s": 1.0, "t2_s": 0.5, "t3_s": 20.0}
    base.update(kw)
    return Iec104Options(**base)  # type: ignore[arg-type]


@pytest.fixture(name="station")
def fixture_station() -> Iterator[Iec104Station]:
    st = Iec104Station(
        _opts(), analog=[1, 2], binary=[3], setpoints=[100, 101], select_timeout_s=5.0
    )
    st.start()
    yield st
    st.stop()


def _client(st: Iec104Station, **kw: object) -> Iec104Client:
    args: dict[str, object] = {"t1_s": 1.0}
    args.update(kw)
    c = Iec104Client(st.host, st.port, **args)  # type: ignore[arg-type]
    c.connect()
    return c


def test_interrogation_spontaneous_and_set_points(station: Iec104Station) -> None:
    c = _client(station)
    # Nothing published yet: every point flagged invalid, none taken.
    assert not c.interrogate()
    assert c.ignored == 3
    station.update({1: 50.01, 2: 3.5, 3: 1.0, 99: 7.0}, T0)
    vals = c.interrogate()
    assert vals == {1: float32(50.01), 2: 3.5, 3: 1.0}
    assert c.times[1] == T0  # spontaneous M_ME_TF_1 carried the time tag
    assert c.set_point(100, 123.4567) == float32(123.4567)
    assert station.commands == {100: float32(123.4567)}
    assert c.set_point(555, 1.0) is None  # unknown IOA: COT 47 negative
    station.faults.negative_ioas.add(101)
    assert c.set_point(101, 2.0) is None  # negative ACTCON
    c.close(graceful=True)
    assert station.errors == []


def test_select_before_operate() -> None:
    st = Iec104Station(_opts(select_before_operate=True), analog=[1], setpoints=[100])
    st.start()
    try:
        c = _client(st)
        assert c.set_point(100, 5.0) is None  # execute without select refused
        assert c.set_point(100, 5.0, select=True) == 5.0
        assert [k for _, _, k in st.command_log] == [
            "execute without select",
            "select",
            "execute",
        ]
        c.close()
    finally:
        st.stop()


def test_station_mirrors_unknown_type_cause_and_address(station: Iec104Station) -> None:
    """Raw I-frames: negative mirrors with COT 44 / 45 / 46 (101 7.2.3)."""
    with socket.create_connection((station.host, station.port), timeout=2) as s:
        s.sendall(encode_u(STARTDT_ACT))
        reader = ApduReader()

        def frames() -> list[bytes]:
            out: list[bytes] = []
            while not out:
                out = reader.feed(s.recv(4096))
            return out

        assert frames() == [encode_u(STARTDT_CON)]
        sends = [
            # A monitor type in control direction: unknown type.
            Asdu(M_ME_NC_1, COT_ACT, 1, [InfoObject(1, 1.0)]),
            # Interrogation with cause 5: unknown cause.
            Asdu(C_IC_NA_1, 5, 1, [InfoObject(0, 20)]),
            # Wrong common address.
            Asdu(C_IC_NA_1, COT_ACT, 9, [InfoObject(0, 20)]),
            # Group interrogation (QOI 21) not supported: negative ACTCON.
            Asdu(C_IC_NA_1, COT_ACT, 1, [InfoObject(0, 21)]),
            # Deactivation of a set point.
            Asdu(C_SE_NC_1, COT_DEACT, 1, [InfoObject(100, 1.0)]),
            # Set point with cause 3: unknown cause.
            Asdu(C_SE_NC_1, COT_SPONT, 1, [InfoObject(100, 1.0)]),
            # Two objects in one set point.
            Asdu(C_SE_NC_1, COT_ACT, 1, [InfoObject(100, 1.0), InfoObject(101, 1.0)]),
        ]
        expect = [
            (COT_UNKNOWN_TYPE, True),
            (COT_UNKNOWN_COT, True),
            (COT_UNKNOWN_CA, True),
            (COT_ACTCON, True),
            (COT_DEACTCON, False),
            (COT_UNKNOWN_COT, True),
            (COT_ACTCON, True),
        ]
        for k, (asdu, (cot, neg)) in enumerate(zip(sends, expect, strict=True)):
            s.sendall(encode_i(k, k, encode_asdu(asdu)))
            got = decode_asdu(decode_apdu(frames()[0]).asdu)
            assert (got.cot, got.negative) == (cot, neg), k
        # An undecodable type: mirrored raw with COT 44.
        s.sendall(encode_i(7, 7, H("7f 01 06 00 01 00 00 00 00 00")))
        got_raw = decode_apdu(frames()[0]).asdu
        assert got_raw[0] == 0x7F and got_raw[2] == COT_UNKNOWN_TYPE | 0x40


@pytest.mark.parametrize(
    "payload",
    [
        b"\x00\x01\x02",  # bad start octet
        H("68 04 01 00 00 00") + H("68 0e 00 00 00 00 64 01 06 00 01 00 00 00 00 14"),
        encode_u(STARTDT_ACT) + encode_i(3, 0, H("64 01 06 00 01 00 00 00 00 14")),
        encode_u(STARTDT_ACT) + encode_s(5),  # acknowledges frames never sent
        encode_u(STARTDT_CON),  # a CON from the controlling station
        encode_u(STARTDT_ACT) + encode_i(0, 0, H("0d 05 03 00 01 00")),  # short
    ],
)
def test_station_survives_hostile_input(station: Iec104Station, payload: bytes) -> None:
    """Malformed / out-of-sequence data close that connection only."""
    with socket.create_connection((station.host, station.port), timeout=2) as s:
        s.sendall(payload)
        s.settimeout(2.0)
        try:
            while s.recv(4096):
                pass
        except ConnectionResetError:
            pass
    deadline = time.monotonic() + 2.0
    while not station.errors and time.monotonic() < deadline:
        time.sleep(0.01)
    assert station.errors and "ProtocolError" in station.errors[-1]
    c = _client(station)  # still serving
    station.update({1: 1.0}, T0)
    assert c.interrogate()[1] == 1.0
    c.close()


def test_client_detects_out_of_sequence_and_recovers(station: Iec104Station) -> None:
    c = _client(station)
    station.faults.out_of_sequence = 1
    with pytest.raises(ProtocolError, match="out of sequence"):
        c.interrogate()
    c.connect()  # 5.1: close and reconnect
    station.update({2: 4.0}, T0)
    assert c.interrogate()[2] == 4.0
    c.close()


def test_client_timeouts_and_drops(station: Iec104Station) -> None:
    # Faults are decided when the station sends an I-frame, so each step
    # is deterministic.  Only the steps that EXPECT t1 to expire use the
    # short t1; the others keep a generous one, so a slow (loaded CI)
    # runner cannot turn a late answer into a spurious t1 expiry.
    short, long_ = 0.2, 5.0
    c = _client(station, t1_s=long_)
    station.faults.silent = True
    c.t1_s = short
    with pytest.raises(ProtocolError, match="t1 expired"):
        c.interrogate()
    station.faults.silent = False
    c.t1_s = long_
    c.connect()
    station.faults.drop_after_frames = 1
    with pytest.raises(ProtocolError, match="closed"):
        c.interrogate()
    assert station.faults.drop_after_frames is None
    c.connect()
    station.faults.delay_s = 1.0  # longer than the short t1
    c.t1_s = short
    with pytest.raises(ProtocolError, match="t1"):
        c.set_point(100, 1.0)
    station.faults.delay_s = 0.0
    c.t1_s = long_
    # The station finishes the delayed command on the closed connection;
    # the new one queues in the listen backlog meanwhile.
    c.connect()
    station.faults.garbage = b"\x00\x00"
    with pytest.raises(ProtocolError, match="start octet"):
        c.interrogate()
    assert station.faults.garbage == b""
    c.connect()
    station.faults.negative_interrogation = True
    with pytest.raises(ProtocolError, match="negatively"):
        c.interrogate()
    c.close()
    with pytest.raises(ProtocolError, match="not connected"):
        c.interrogate()


def test_client_rejects_bad_acknowledgement() -> None:
    """A station that acknowledges frames never sent is a protocol error."""

    class BadAck(LoopbackServer):
        def serve_connection(self, conn: socket.socket) -> None:
            conn.settimeout(2.0)
            conn.recv(6)
            conn.sendall(encode_u(STARTDT_CON) + encode_s(9))
            self.wait(0.5)

    srv = BadAck("127.0.0.1", 0, "bad-ack")
    srv.start()
    try:
        c = Iec104Client(srv.host, srv.port, t1_s=1.0)
        with pytest.raises(ProtocolError, match="never sent"):
            c.connect()
        c.close()
    finally:
        srv.stop()


def test_windows_timers_and_keep_alive() -> None:
    """k / w windows with many objects; t3 test frames both ways."""
    now = [0.0]
    st = Iec104Station(_opts(k=2, w=1, t3_s=5.0), analog=range(1, 200), setpoints=[500])
    st.start()
    try:
        c = Iec104Client(st.host, st.port, k=2, w=1, t1_s=2.0, t3_s=5.0)
        c.connect()
        st.update({i: float(i) for i in range(1, 200)}, T0)
        assert len(c.interrogate()) == 199  # 13 spontaneous + 9 GI ASDUs, k = 2
        # Idle beyond t3: the client tests the link first.
        c.clock = lambda: now[0]
        c.last_rx = -10.0
        assert c.set_point(500, 1.0) == 1.0
        c.close(graceful=True)
    finally:
        st.stop()
    assert not st.errors


def test_station_timers_close_dead_link() -> None:
    """t3 TESTFR from the station; no answer within t1 closes the link."""
    now = [0.0]
    st = Iec104Station(
        _opts(t1_s=1.0, t2_s=0.5, t3_s=2.0), analog=[1], clock=lambda: now[0]
    )
    st.start()
    try:
        with socket.create_connection((st.host, st.port), timeout=2) as s:
            s.sendall(encode_u(STARTDT_ACT))
            reader = ApduReader()
            assert reader.feed(s.recv(4096)) == [encode_u(STARTDT_CON)]
            now[0] = 3.0  # idle > t3
            assert reader.feed(s.recv(4096)) == [encode_u(TESTFR_ACT)]
            now[0] = 5.0  # no TESTFR con within t1
            assert s.recv(4096) == b""
    finally:
        st.stop()
    assert not st.errors


def test_station_acknowledges_after_t2_and_drops_unacknowledged() -> None:
    """A full k window blocks piggy-backing: t2 forces an S-frame, then t1."""
    now = [0.0]
    st = Iec104Station(
        _opts(k=2, w=2, t1_s=1.0, t2_s=0.5, t3_s=100.0),
        analog=[1],
        clock=lambda: now[0],
    )
    st.start()
    try:
        with socket.create_connection((st.host, st.port), timeout=2) as s:
            reader = ApduReader()

            def frames() -> list[bytes]:
                out: list[bytes] = []
                while not out:
                    out = reader.feed(s.recv(4096))
                return out

            s.sendall(encode_u(STARTDT_ACT))
            assert frames() == [encode_u(STARTDT_CON)]
            gi = encode_asdu(Asdu(C_IC_NA_1, COT_ACT, 1, [InfoObject(0, 20)]))
            s.sendall(encode_i(0, 0, gi))
            got = frames()
            while len(got) < 2:
                got += frames()
            sent = [decode_apdu(f) for f in got]
            assert [(a.kind, a.recv_seq) for a in sent] == [("I", 1), ("I", 1)]
            s.sendall(encode_i(1, 0, gi))  # acknowledges nothing: window stays full
            time.sleep(0.2)
            now[0] = 0.6  # t2 elapsed: S-frame
            ack = decode_apdu(frames()[0])
            assert (ack.kind, ack.recv_seq) == ("S", 2)
            now[0] = 2.0  # the ACTCON was never acknowledged: t1 closes the link
            assert s.recv(4096) == b""
    finally:
        st.stop()
