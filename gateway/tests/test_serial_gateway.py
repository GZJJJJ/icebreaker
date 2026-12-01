import asyncio
import json
import logging
import queue
import zlib

import pytest

import serial_gateway as usb


def test_decoder_handles_partial_frames_noise_crc_and_magic_inside_binary():
    text = usb.frame(b"T", b'{"event":"device.ready"}')
    data = (usb.MAGIC + b"1234") * 30000
    binary = usb.frame(b"B", data)
    bad = text[:-1] + b"?"
    oversized = usb.HEADER.pack(usb.MAGIC, b"B", usb.MAX_PAYLOAD + 1, 0)
    stream = b"boot:ESP32 reset\r\n" + oversized + bad + binary + text
    decoder = usb.FrameDecoder()
    messages = []
    for offset in range(0, len(stream), 1021):
        messages.extend(decoder.feed(stream[offset:offset + 1021]))
    assert messages == [(b"B", data), (b"T", b'{"event":"device.ready"}')]


def test_wifi_status_bounds_nearby_utf8_and_suppresses_scan_counter_noise(caplog):
    port = FakeUart()
    port.port = "STATUS"
    updates = []
    link = usb.SerialSession(port, on_status=lambda ws, snapshot: updates.append((ws, snapshot)))
    caplog.set_level(logging.INFO, "icebreaker.usb")
    try:
        report = dict(nearby="很" * 16, scans=2, target="copper", camera=True, standby=False,
                      state="waiting", password="private-canary")
        link.accept_status(json.dumps(report).encode())
        report["scans"] = 3
        link.accept_status(json.dumps(report).encode())
        status = usb.get_serial_status("STATUS")
        assert status["nearby"] == "很" * 10 and status["scans"] == 3
        assert status["target"] == "copper" and status["camera"] and not status["standby"]
        assert len(caplog.records) == 1 and "private-canary" not in caplog.text
        link.accept_status(json.dumps(report).encode())
        assert len(updates) == 2 and updates[-1] == (link, {"port": "STATUS", **status})
        report.update(mic_reads=1300, voice_chunks=12, wake_sent=2, level=75.5,
                      speaker_bytes=192000, speaker_errors=0)
        link.accept_status(json.dumps(report).encode())
        assert link.serial_status["level"] == 75.5 and link.serial_status["wake_sent"] == 2
        assert link.serial_status["speaker_bytes"] == 192000 and link.serial_status["speaker_errors"] == 0
        assert len(updates) == 2 and len(caplog.records) == 1
        report.update(mic_reads="not a number", voice_chunks=-1, wake_sent=True)
        link.accept_status(json.dumps(report).encode())
        assert not {"mic_reads", "voice_chunks", "wake_sent"}.intersection(link.serial_status)
        link.accept_status(b'{"wifi_enabled":false,"target":"","ssid":"","ip":""}')
        assert link.serial_status["wifi_enabled"] is False and not link.serial_status["ssid"]
    finally:
        link.close()
    assert updates[-1][1] == {"port": "STATUS", "online": False}


class FakeUart:
    def __init__(self, **kwargs):
        self.options = kwargs
        self.port = None
        self.uplink = queue.Queue()
        self.sent = []
        self.closed = False
        self.acknowledge = True
        self.pong = True

    def open(self):
        assert self.dtr is False and self.rts is False
        assert self.options["baudrate"] == 921600

    @property
    def in_waiting(self):
        return 1

    def read(self, _):
        try:
            return self.uplink.get(timeout=0.01)
        except queue.Empty:
            return b""

    def write(self, packet):
        [(kind, payload)] = list(usb.FrameDecoder().feed(packet))
        self.sent.append((kind, payload))
        if kind == b"H":
            self.uplink.put(usb.frame(kind, b"oldnonce") + usb.frame(kind, payload))
        elif kind == b"P" and self.pong:
            self.uplink.put(usb.frame(kind))
        elif kind == b"T" and self.acknowledge:
            self.ack(payload)
        return len(packet)

    def ack(self, payload):
        self.uplink.put(usb.frame(b"A", zlib.crc32(payload).to_bytes(4, "big")))

    def close(self):
        self.closed = True


async def until(predicate):
    async with asyncio.timeout(2):
        while not predicate():
            await asyncio.sleep(0.005)


@pytest.mark.asyncio
async def test_bridge_uses_normal_messages_and_separate_wifi_status(monkeypatch, caplog):
    ports = []
    def create(**opts):
        ports.append(FakeUart(**opts))
        return ports[-1]
    monkeypatch.setattr(usb.serial, "Serial", create)
    established = asyncio.Event()
    cleaned = asyncio.Event()
    received = []

    async def handler(session):
        try:
            await session.send('{"event":"gateway.ready"}')
            established.set()
            while True:
                received.append(await session.recv())
        finally:
            cleaned.set()

    task = asyncio.create_task(usb.run_serial_gateway("TEST", handler))
    try:
        await asyncio.wait_for(established.wait(), 2)
        board = ports[0]
        board.uplink.put(usb.frame(b"S", json.dumps({"ssid": "copper", "ip": "172.20.10.3",
            "reason": 0, "password": "sensitive-canary"}).encode()) + usb.frame(b"T", b"hello") + usb.frame(b"B", b"pcm"))
        await until(lambda: len(received) == 2)
        assert received == ["hello", b"pcm"]
        assert usb.get_serial_status("TEST") == {"online": True, "ssid": "copper", "ip": "172.20.10.3", "reason": 0}
        assert "sensitive-canary" not in caplog.text
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
    assert cleaned.is_set() and board.closed and not usb.get_serial_status("TEST")["online"]


@pytest.mark.asyncio
async def test_cancelled_sender_still_drains_its_own_ack():
    board = FakeUart()
    board.port = "TEST"
    board.acknowledge = False
    session = usb.SerialSession(board)

    async def handler(ws):
        first = asyncio.create_task(ws.send("one"))
        await until(lambda: (b"T", b"one") in board.sent)
        first.cancel()
        await asyncio.gather(first, return_exceptions=True)
        second = asyncio.create_task(ws.send("two"))
        board.ack(b"two")
        await asyncio.sleep(0.03)
        assert (b"T", b"two") not in board.sent
        board.ack(b"one")
        await until(lambda: (b"T", b"two") in board.sent)
        assert not second.done()
        board.ack(b"two")
        await asyncio.wait_for(second, 1)
    await asyncio.wait_for(session.run(handler), 2)


@pytest.mark.asyncio
async def test_lost_ack_retries_one_number_and_keeps_identical_commands_distinct(monkeypatch):
    monkeypatch.setattr(usb, "ACK_RETRY_SECONDS", 0.03)
    board = FakeUart()
    board.port = "TEST"
    session = usb.SerialSession(board)

    async def handler(ws):
        ws.accept_status(b'{"sequenced_usb":true}')
        first = asyncio.create_task(ws.send("same"))
        one = (1).to_bytes(4, "big")
        two = (2).to_bytes(4, "big")
        await until(lambda: board.sent.count((b"D", one + b"same")) >= 2)
        board.uplink.put(usb.frame(b"K", one))
        await first
        second = asyncio.create_task(ws.send("same"))
        await until(lambda: (b"D", two + b"same") in board.sent)
        board.uplink.put(usb.frame(b"K", one))
        await asyncio.sleep(.01)
        assert not second.done()
        board.uplink.put(usb.frame(b"K", two))
        await second

    await asyncio.wait_for(session.run(handler), 2)


@pytest.mark.asyncio
async def test_normal_gateway_turn_runs_over_uart_without_wifi(monkeypatch):
    import server
    monkeypatch.setenv("ICEBREAKER_MOCK", "1")
    board = FakeUart()
    board.port = "TEST"
    session = usb.SerialSession(board)
    task = asyncio.create_task(session.run(server.connection_handler))
    def events():
        return [json.loads(payload)["event"] for kind, payload in board.sent if kind == b"T"]
    try:
        await until(lambda: "gateway.ready" in events())
        board.uplink.put(usb.frame(b"T", b'{"event":"session.start"}') +
                         usb.frame(b"B", bytes(3200)) + usb.frame(b"T", b'{"event":"audio.end"}'))
        await until(lambda: "tts.end" in events())
        assert "asr.final" in events() and "llm.delta" in events() and "tts.audio" in events()
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)


@pytest.mark.asyncio
async def test_missed_heartbeat_closes_handler_and_reconnects(monkeypatch):
    boards = []
    def create(**opts):
        board = FakeUart(**opts)
        board.pong = False
        boards.append(board)
        return board
    monkeypatch.setattr(usb.serial, "Serial", create)
    monkeypatch.setattr(usb, "HEARTBEAT_INTERVAL", 0.01)
    monkeypatch.setattr(usb, "LINK_TIMEOUT", 0.06)
    monkeypatch.setattr(usb, "RECONNECT_DELAY", 0.01)
    closed = []
    async def handler(ws):
        try:
            await ws.recv()
        finally:
            closed.append(ws.nonce)
    task = asyncio.create_task(usb.run_serial_gateway("TEST", handler))
    try:
        await until(lambda: len(boards) >= 2 and len(boards[1].sent) >= 2)
        assert boards[0].closed and len(closed) == 1
        assert boards[0].sent[0][1] != boards[1].sent[0][1]
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
