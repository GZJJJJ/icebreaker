"""Carry the normal device WebSocket messages over the board's CH343 UART."""

import asyncio
import contextlib
import json
import logging
import secrets
import struct
import time
import zlib

import serial


LOG = logging.getLogger("icebreaker.usb")
MAGIC = b"\x1eIBU1"
HEADER = struct.Struct(">5scII")
MAX_PAYLOAD = 512 * 1024
MAX_DOWNLINK = 16 * 1024 - 1  # UART receiver's JSON buffer includes its NUL terminator.
AUDIO_METRICS = ("mic_reads", "voice_chunks", "wake_sent", "level", "speaker_bytes", "speaker_errors")
HEARTBEAT_INTERVAL = 1.2
LINK_TIMEOUT = 9.0  # One long camera/audio uplink can occupy the UART for several seconds.
ACK_RETRY_SECONDS = 1.5
RECONNECT_DELAY = 1.5
_status = {}


def get_serial_status(port):
    """Return the last status for the currently open link without opening the COM port."""
    return dict(_status.get(port, {"online": False}))


def frame(kind, payload=b""):
    return HEADER.pack(MAGIC, kind, len(payload), zlib.crc32(payload)) + payload


class FrameDecoder:
    def __init__(self):
        self.buffer = bytearray()

    def feed(self, chunk):
        b = self.buffer
        b.extend(chunk)
        while b:
            start = b.find(MAGIC)
            if start < 0:
                del b[:max(0, len(b) - len(MAGIC) + 1)]
                break
            del b[:start]
            if len(b) < HEADER.size:
                break
            _, kind, size, crc = HEADER.unpack_from(b)
            if (kind not in (b"H", b"P", b"A", b"K", b"D", b"T", b"B", b"S") or size > MAX_PAYLOAD or
                    (kind in (b"H", b"P", b"A", b"K") and size != {b"H": 8, b"P": 0, b"A": 4, b"K": 4}[kind]) or
                    (kind == b"S" and size > 2048)):
                del b[:len(MAGIC)]
                continue
            end = HEADER.size + size
            if len(b) < end:
                break
            payload = bytes(b[HEADER.size:end])
            if zlib.crc32(payload) != crc:
                LOG.debug("USB checksum mismatch for %s frame (%d bytes)", kind, size)
                del b[:len(MAGIC)]
                continue
            del b[:end]
            yield kind, payload


async def _race(*coroutines, on_finish):
    tasks = [asyncio.create_task(coro) for coro in coroutines]
    try:
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in done:
            task.result()
    finally:
        on_finish()
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)


class SerialSession:
    def __init__(self, uart, on_status=None):
        self.uart = uart
        self.on_status = on_status
        self.nonce = secrets.token_bytes(8)
        self.hello = asyncio.Event()
        self.last_pong = 0.0
        self.writing = asyncio.Lock()
        self.inbound = asyncio.Queue(maxsize=32)
        self.outbound = asyncio.Queue(maxsize=32)
        self.send_waiters = set()
        self.ack = None
        self.sequenced = False
        self.sequence = 0
        self.closed = False

    @property
    def serial_status(self):
        return {"port": self.uart.port, **get_serial_status(self.uart.port)}

    def notify_status(self):
        if self.on_status:
            try:
                self.on_status(self, self.serial_status)
            except Exception as exc:
                LOG.warning("USB status display unavailable (%s)", type(exc).__name__)

    async def recv(self):
        return await self.inbound.get()

    async def send(self, message):
        if self.closed:
            raise ConnectionError("USB session closed")
        if not isinstance(message, str):
            raise TypeError("Board downlink requires a JSON text message")
        payload = message.encode("utf-8")
        if len(payload) > MAX_DOWNLINK:
            raise ValueError("Board downlink too large")
        delivered = asyncio.get_running_loop().create_future()
        self.send_waiters.add(delivered)
        try:
            self.outbound.put_nowait((payload, delivered))
            await delivered
        finally:
            self.send_waiters.discard(delivered)

    async def write(self, kind, payload=b""):
        packet = frame(kind, payload)
        async with self.writing:
            # Even when a turn is cancelled, its physical write must finish before another starts.
            job = asyncio.create_task(asyncio.to_thread(self.uart.write, packet))
            try:
                count = await asyncio.shield(job)
            except asyncio.CancelledError:
                await asyncio.gather(job, return_exceptions=True)
                raise
            if count != len(packet):
                raise ConnectionError("Partial USB frame write")

    def accept_status(self, payload):
        try:
            info = json.loads(payload)
        except (ValueError, UnicodeDecodeError):
            return
        if not isinstance(info, dict):
            return
        clean = {"online": True}
        if info.get("sequenced_usb") is True:
            self.sequenced = True
        if type(info.get("wifi_enabled")) is bool:
            clean["wifi_enabled"] = info["wifi_enabled"]
        for field in ("ssid", "target", "nearby", "ip", "reason", "state", "app_state", "last_fault", "standby", "camera", "scans"):
            value = info.get(field)
            if isinstance(value, str) and field != "scans":
                limit = 32 if field in ("ssid", "target", "nearby") else 64
                printable = "".join(c for c in value if c.isprintable())
                clean[field] = printable.encode("utf-8")[:limit].decode("utf-8", errors="ignore")
            elif field in ("state", "standby", "camera") and type(value) is bool:
                clean[field] = value
            elif field in ("reason", "state", "scans") and type(value) is int and 0 <= value <= 0xffffffff:
                clean[field] = value
        for field in AUDIO_METRICS:
            value = info.get(field)
            if (type(value) is int or (field == "level" and type(value) is float)) and 0 <= value <= 0xffffffff:
                clean[field] = value
        previous = _status.get(self.uart.port, {})
        _status[self.uart.port] = clean
        changed = {key for key in previous.keys() | clean.keys() if previous.get(key) != clean.get(key)}
        if changed.difference(AUDIO_METRICS):
            self.notify_status()
        if changed.difference(AUDIO_METRICS, {"scans"}):
            LOG.info("USB status %s %s", self.uart.port, json.dumps(clean, ensure_ascii=False))

    def dispatch(self, kind, payload):
        if kind == b"H" and payload == self.nonce:
            if not self.hello.is_set():
                _status[self.uart.port] = {"online": True}
                self.last_pong = time.monotonic()
                self.hello.set()
                self.notify_status()
        elif self.hello.is_set():
            if kind == b"P":
                self.last_pong = time.monotonic()
            elif kind in (b"A", b"K") and self.ack:
                expected_kind, token, waiter = self.ack
                if kind == expected_kind and int.from_bytes(payload, "big") == token and not waiter.done():
                    waiter.set_result(None)
            elif kind == b"S":
                self.accept_status(payload)
            elif kind in (b"T", b"B"):
                # A full queue must not prevent the reader from receiving a downlink ACK.
                self.inbound.put_nowait(payload.decode("utf-8") if kind == b"T" else payload)

    async def reader(self):
        decode = FrameDecoder()

        def read_chunk():
            return self.uart.read(min(16384, self.uart.in_waiting or 1))

        while True:
            job = asyncio.create_task(asyncio.to_thread(read_chunk))
            try:
                chunk = await asyncio.shield(job)
            except asyncio.CancelledError:
                await asyncio.gather(job, return_exceptions=True)
                raise
            for kind, payload in decode.feed(chunk):
                self.dispatch(kind, payload)

    async def writer(self):
        while True:
            payload, delivered = await self.outbound.get()
            if delivered.cancelled():
                continue
            waiter = asyncio.get_running_loop().create_future()
            try:
                if self.sequenced:
                    self.sequence = (self.sequence + 1) & 0xffffffff
                    packet = self.sequence.to_bytes(4, "big") + payload
                    self.ack = b"K", self.sequence, waiter
                    async with asyncio.timeout(LINK_TIMEOUT):
                        while not waiter.done():
                            await self.write(b"D", packet)
                            await asyncio.wait([waiter], timeout=ACK_RETRY_SECONDS)
                else:
                    self.ack = b"A", zlib.crc32(payload), waiter
                    await self.write(b"T", payload)
                    await asyncio.wait_for(waiter, LINK_TIMEOUT)
            finally:
                self.ack = None
                waiter.cancel()
            if not delivered.done():
                delivered.set_result(None)

    async def heartbeat(self):
        while True:
            if time.monotonic() - self.last_pong >= LINK_TIMEOUT:
                raise TimeoutError("USB heartbeat expired")
            await self.write(b"P")
            await asyncio.sleep(HEARTBEAT_INTERVAL)

    async def connect(self, handler):
        async with asyncio.timeout(6):
            while not self.hello.is_set():
                await self.write(b"H", self.nonce)
                with contextlib.suppress(TimeoutError):
                    await asyncio.wait_for(self.hello.wait(), 1.2)
        LOG.info("USB companion connected on %s", self.uart.port)
        await _race(self.heartbeat(), self.writer(), handler(self), on_finish=self.close)

    def close(self):
        if self.closed:
            return
        self.closed = True
        _status.pop(self.uart.port, None)
        for waiter in self.send_waiters:
            if not waiter.done():
                waiter.set_exception(ConnectionError("USB session closed"))
        self.notify_status()

    async def run(self, handler):
        await _race(self.reader(), self.connect(handler), on_finish=self.close)


async def run_serial_gateway(port, connection_handler, *, on_status=None):
    while True:
        uart = serial.Serial(port=None, baudrate=921600, bytesize=8, parity="N", stopbits=1,
                             timeout=0.08, write_timeout=2)
        uart.dtr = False
        uart.rts = False
        uart.port = port
        try:
            opening = asyncio.create_task(asyncio.to_thread(uart.open))
            try:
                await asyncio.shield(opening)
            except asyncio.CancelledError:
                await asyncio.gather(opening, return_exceptions=True)
                raise
            if hasattr(uart, "set_buffer_size"):
                # On Windows the default receive queue is smaller than a single camera frame.
                try:
                    uart.set_buffer_size(rx_size=MAX_PAYLOAD, tx_size=32768)
                except (OSError, NotImplementedError):
                    LOG.debug("USB driver kept its default buffer sizes")
            await SerialSession(uart, on_status=on_status).run(connection_handler)
        except (OSError, TimeoutError, UnicodeDecodeError, asyncio.QueueFull) as exc:
            LOG.warning("USB link unavailable on %s (%s)", port, type(exc).__name__)
        except Exception as exc:
            LOG.warning("USB session ended on %s (%s)", port, type(exc).__name__)
        finally:
            uart.close()
        await asyncio.sleep(RECONNECT_DELAY)
