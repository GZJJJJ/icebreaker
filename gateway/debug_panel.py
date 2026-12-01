"""Loopback-only, bounded live diagnostics. No conversation or image persistence."""

import asyncio
import base64
import ipaddress
import json
import secrets
import time
from dataclasses import dataclass, field
from pathlib import Path

from websockets.datastructures import Headers
from websockets.http11 import Response
from websockets.exceptions import ConnectionClosed


CAMERA_MAGIC = b"IBJPEG1\x00"
MAX_CAMERA_BYTES = 128 * 1024
CAPTURE_TIMEOUT_SECONDS = 20
PAGE = Path(__file__).with_name("debug.html")
EVENTS = {
    "gateway.ready", "session.state", "activity.state", "reply.stage", "reply.metrics",
    "asr.final", "llm.delta", "hint.suggestion", "hint.error", "activity.error", "error",
    "ambient.final", "ambient.partial", "ambient.error", "ambient.gap", "ambient.speech", "host.topic",
    "scene.updated", "scene.error", "host.mode", "host.yield", "standby.voice",
}


def encode(event, **payload):
    return json.dumps({"event": event, **payload}, ensure_ascii=False)


def local_request(connection, request):
    remote = connection.remote_address
    if not remote or not ipaddress.ip_address(remote[0]).is_loopback:
        return False
    port = connection.local_address[1]
    hosts = {f"127.0.0.1:{port}", f"localhost:{port}", f"[::1]:{port}"}
    host_values = request.headers.get_all("Host")
    origin_values = request.headers.get_all("Origin")
    if len(host_values) != 1 or len(origin_values) > 1:
        return False
    host = host_values[0].lower()
    return host in hosts and (not origin_values or origin_values[0] == f"http://{host}")


def process_request(connection, request):
    path = request.path.split("?", 1)[0]
    if path not in {"/", "/debug", "/debug.html"}:
        return connection.respond(404, "Not found\n")
    # Browser pages cannot connect to the device endpoint. Devices have no Origin.
    if request.headers.get("Upgrade", "").lower() == "websocket" and path == "/":
        if request.headers.get_all("Origin"):
            return connection.respond(403, "Device endpoint does not accept browser clients\n")
        return None
    if not local_request(connection, request):
        return connection.respond(403, "Debug panel is available on loopback only\n")
    if request.headers.get("Upgrade", "").lower() == "websocket":
        if path == "/debug":
            return None
        return connection.respond(404, "Not found\n")
    body = PAGE.read_bytes()
    return Response(200, "OK", Headers([
        ("Content-Type", "text/html; charset=utf-8"),
        ("Content-Length", str(len(body))),
        ("Cache-Control", "no-store"),
        ("X-Content-Type-Options", "nosniff"),
        ("Content-Security-Policy", "default-src 'none'; script-src 'unsafe-inline'; "
         "style-src 'unsafe-inline'; img-src blob:; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'"),
    ]), body)


@dataclass(eq=False)
class Viewer:
    follow_scene: bool = False
    chat_preview: object | None = None
    observation: tuple | None = None
    queue: asyncio.Queue = field(default_factory=lambda: asyncio.Queue(maxsize=128))
    device_id: str | None = None


@dataclass
class Device:
    connection_id: str = field(default_factory=lambda: secrets.token_hex(8))
    camera: bool = False
    ambient: bool = False
    mock: bool = True
    state: str = "connected"
    capture_id: str | None = None
    capture_owner: Viewer | None = None
    capture_timer: asyncio.TimerHandle | None = None
    snapshot_size: int = 0
    continuous: bool = False
    usb: dict | None = None
    hands_free: bool = False
    wake_status: str = "unknown"
    table_state: str = "none"
    automatic_table: bool = False
    last_voice: dict | None = None
    start_reason: str = ""


class DebugHub:
    def __init__(self):
        self.devices = {}
        self.viewers = set()

    def enqueue(self, viewer, event, **payload):
        if viewer.queue.full():
            while not viewer.queue.empty():
                viewer.queue.get_nowait()
            viewer.queue.put_nowait(encode("debug.gap"))
        viewer.queue.put_nowait(encode(event, **payload))

    def status(self, viewer=None):
        def usb_snapshot(ws, device):
            if device.usb is None:
                return None
            live = getattr(ws, "serial_status", None) or {}
            counts = {field: live[field] for field in ("mic_reads", "voice_chunks", "wake_sent", "level",
                                                       "speaker_bytes", "speaker_errors")
                      if field in live}
            return {**device.usb, **counts}

        devices = [{"id": d.connection_id, "camera": d.camera, "ambient": d.ambient, "mock": d.mock,
                    "state": d.state, "usb": usb_snapshot(ws, d),
                    "hands_free": d.hands_free, "wake_status": d.wake_status,
                    "table_state": d.table_state, "automatic_table": d.automatic_table,
                    "start_reason": d.start_reason, "last_voice": d.last_voice}
                   for ws, d in self.devices.items()]
        for target in ([viewer] if viewer else self.viewers):
            self.enqueue(target, "debug.status", devices=devices)

    def register(self, ws, mock):
        self.devices[ws] = Device(mock=mock, usb=getattr(ws, "serial_status", None))
        self.status()

    def usb_status(self, ws, status):
        device = self.devices.get(ws)
        if device and device.usb != status:
            device.usb = dict(status)
            self.status()

    def unregister(self, ws):
        self.cancel_capture(ws, "device_disconnected")
        device = self.devices.pop(ws, None)
        if device:
            self.publish_reset(device, "device_disconnected")
        self.status()

    def publish_reset(self, device, reason):
        for viewer in self.viewers:
            if viewer.device_id == device.connection_id:
                while not viewer.queue.empty():
                    viewer.queue.get_nowait()
                self.enqueue(viewer, "debug.reset", reason=reason)

    def publish(self, ws, payload):
        device = self.devices.get(ws)
        if device is None:
            return
        event = payload["event"]
        changed = False
        if event == "gateway.ready":
            device.wake_status = payload.get("hands_free_status", "unknown")
        elif event == "activity.state":
            state = payload.get("state")
            automatic = payload.get("hands_free") is True
            device.start_reason = payload.get("start_reason", "")
            if (state, automatic) != (device.table_state, device.automatic_table):
                device.table_state = state
                device.automatic_table = automatic
                changed = True
        elif event == "standby.voice":
            device.last_voice = {key: payload[key] for key in ("duration_ms", "voiced_ms", "peak_rms", "started")}
            device.last_voice["checked_at"] = time.time()
        if event == "session.state":
            device.state = payload["state"]
        if event == "activity.state" and payload.get("state") in {"paused", "ended"}:
            self.cancel_capture(ws, "activity_stopped")
            if payload["state"] == "ended":
                self.publish_reset(device, "activity_ended")
        if event == "session.state" and payload.get("state") in {"ended", "interrupted"}:
            self.cancel_capture(ws, "session_stopped")
            if payload["state"] == "ended":
                self.publish_reset(device, "session_ended")
        if changed:
            self.status()
        if event not in EVENTS and not event.startswith("camera."):
            return
        # Audio frames and provider credentials never enter debug queues.
        for viewer in self.viewers:
            if viewer.device_id == device.connection_id:
                self.enqueue(viewer, "debug.event", connection_id=device.connection_id,
                             timestamp=time.time(), payload=payload)

    def publish_capture(self, device, viewer, payload):
        if viewer is not None and viewer in self.viewers:
            self.enqueue(viewer, "debug.event", connection_id=device.connection_id,
                         timestamp=time.time(), payload=payload)

    def preview_scene(self, ws, jpeg):
        device = self.devices.get(ws)
        if device is None:
            return
        for viewer in self.viewers:
            if viewer.follow_scene and viewer.device_id == device.connection_id:
                self.publish_capture(device, viewer, {"event": "camera.scene.data",
                                     "jpeg_base64": base64.b64encode(jpeg).decode("ascii")})

    def shared_preview(self, ws):
        device = self.devices.get(ws)
        if device:
            return max((v.observation for v in self.viewers if v.device_id == device.connection_id
                        and v.chat_preview and v.observation), default=None, key=lambda frame: frame[0])

    def cancel_capture(self, ws, code):
        device = self.devices.get(ws)
        if device is None or device.capture_id is None:
            return
        capture_id = device.capture_id
        owner = device.capture_owner
        if device.capture_timer:
            device.capture_timer.cancel()
        device.capture_id = None
        device.capture_owner = None
        device.snapshot_size = 0
        device.capture_timer = None
        self.publish_capture(device, owner, {"event": "camera.capture.error", "code": code,
                                             "capture_id": capture_id})

    def incoming(self, ws, payload):
        device = self.devices.get(ws)
        if device is None:
            return
        event = payload["event"]
        if event == "device.ready":
            device.camera = payload.get("camera_capture") is True
            device.ambient = payload.get("ambient_context") is True
            device.hands_free = (device.wake_status == "ready" and payload.get("auto_presence_v1") is True
                                 and payload.get("companion_v1") is True and payload.get("hosting_v2") is True
                                 and not payload.get("text_ui_test"))
            self.status()
        elif event in {"camera.capture.started", "camera.capture.error", "camera.snapshot"}:
            if device.capture_id is None or payload.get("capture_id") != device.capture_id:
                return
            if event == "camera.capture.error":
                code = payload.get("code")
                allowed = {"busy", "capture_failed", "upload_failed", "cancelled", "not_authorized",
                           "camera_no_memory", "camera_not_found", "camera_timeout", "camera_open_failed",
                           "camera_start_failed", "camera_frame_failed"}
                self.cancel_capture(ws, code if isinstance(code, str) and code in allowed else "capture_failed")
            elif event == "camera.snapshot":
                size = payload.get("size")
                if type(size) is not int or not 4 <= size <= MAX_CAMERA_BYTES:
                    self.cancel_capture(ws, "invalid_size")
                else:
                    device.snapshot_size = size
                    if device.continuous and device.capture_timer:
                        device.capture_timer.cancel()
                        device.capture_timer = asyncio.get_running_loop().call_later(
                            0.8 + size / 30000, self.cancel_capture, ws, "frame_lost")
            else:
                self.publish(ws, {"event": event, "capture_id": device.capture_id})

    def snapshot(self, ws, packet):
        device = self.devices.get(ws)
        if device is None or device.capture_id is None:
            return
        # Binary envelope: magic (8), ASCII capture_id (32), JPEG bytes.
        capture_id = packet[8:40].decode("ascii", errors="replace")
        if capture_id != device.capture_id:
            return
        jpeg = packet[40:]
        if (len(jpeg) != device.snapshot_size or len(jpeg) > MAX_CAMERA_BYTES or
                jpeg[:2] != b"\xff\xd8" or jpeg[-2:] != b"\xff\xd9"):
            self.cancel_capture(ws, "invalid_jpeg")
            return
        owner = device.capture_owner
        self.publish_capture(device, owner, {
            "event": "camera.snapshot.data", "capture_id": capture_id, "size": len(jpeg),
            "jpeg_base64": base64.b64encode(jpeg).decode("ascii"),
        })
        device.capture_timer.cancel()
        device.capture_id = None
        device.capture_owner = None
        device.snapshot_size = 0
        device.capture_timer = None
        if owner and owner.chat_preview:
            return jpeg, owner

    async def cancel_on_device(self, ws):
        try:
            await ws.send(encode("camera.cancel"))
        except (ConnectionClosed, ConnectionError):
            pass

    async def command(self, viewer, request):
        event = request.get("event")
        if event == "debug.select":
            viewer.follow_scene = False
            viewer.chat_preview = viewer.observation = None
            for ws, device in list(self.devices.items()):
                if device.capture_owner is viewer:
                    self.cancel_capture(ws, "cancelled")
                    await self.cancel_on_device(ws)
            while not viewer.queue.empty():
                viewer.queue.get_nowait()
            device_id = request.get("device_id")
            viewer.device_id = device_id if isinstance(device_id, str) else None
            self.enqueue(viewer, "debug.reset", reason="device_selected")
            self.status(viewer)
            return
        ws = next((ws for ws, d in self.devices.items() if d.connection_id == viewer.device_id), None)
        if event == "camera.follow" and ws is not None:
            viewer.follow_scene = request.get("consent") is True
            viewer.chat_preview = object() if viewer.follow_scene and request.get("share_observations") is True else None
            viewer.observation = None
            return
        if event == "camera.standby.set":
            if request.get("consent") is not True or type(request.get("enabled")) is not bool:
                self.enqueue(viewer, "debug.error", code="consent_required")
            elif ws is None or not (self.devices[ws].usb or {}).get("standby"):
                self.enqueue(viewer, "debug.error", code="usb_standby_required")
            else:
                await ws.send(encode(event, enabled=request["enabled"], consent=True))
            return
        if event not in {"camera.capture", "camera.cancel"}:
            self.enqueue(viewer, "debug.error", code="unknown_event")
        elif ws is None:
            self.enqueue(viewer, "debug.error", code="device_not_connected")
        elif event == "camera.cancel":
            if self.devices[ws].capture_owner is viewer:
                self.cancel_capture(ws, "cancelled")
                await self.cancel_on_device(ws)
        elif request.get("consent") is not True:
            self.enqueue(viewer, "debug.error", code="consent_required")
        elif not self.devices[ws].camera:
            self.enqueue(viewer, "debug.error", code="camera_firmware_update_required")
        elif self.devices[ws].capture_id:
            self.enqueue(viewer, "debug.error", code="camera_busy")
        else:
            device = self.devices[ws]
            device.capture_id = secrets.token_hex(16)
            device.capture_owner = viewer
            device.continuous = request.get("continuous") is True

            def expire():
                self.cancel_capture(ws, "capture_timeout")
                asyncio.create_task(self.cancel_on_device(ws))

            device.capture_timer = asyncio.get_running_loop().call_later(CAPTURE_TIMEOUT_SECONDS, expire)
            self.publish(ws, {"event": "camera.capture.requested", "capture_id": device.capture_id})
            try:
                options = {"continuous": True} if request.get("continuous") is True else {}
                await ws.send(encode("camera.capture", capture_id=device.capture_id, consent=True, **options))
            except (ConnectionClosed, ConnectionError):
                self.cancel_capture(ws, "device_disconnected")

    async def handle_viewer(self, ws):
        viewer = Viewer()
        self.viewers.add(viewer)
        self.status(viewer)

        async def send_events():
            while True:
                await ws.send(await viewer.queue.get())

        sender = asyncio.create_task(send_events())
        try:
            async for message in ws:
                try:
                    if not isinstance(message, str) or len(message) > 1024:
                        raise ValueError
                    request = json.loads(message)
                    if not isinstance(request, dict) or not isinstance(request.get("event"), str):
                        raise ValueError
                except (ValueError, json.JSONDecodeError):
                    self.enqueue(viewer, "debug.error", code="invalid_message")
                    continue
                await self.command(viewer, request)
        except ConnectionClosed:
            pass
        finally:
            self.viewers.discard(viewer)
            sender.cancel()
            await asyncio.gather(sender, return_exceptions=True)
            for device_ws, device in list(self.devices.items()):
                if device.capture_owner is viewer:
                    self.cancel_capture(device_ws, "cancelled")
                    await self.cancel_on_device(device_ws)
