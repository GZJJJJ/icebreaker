import asyncio
import io
import json
import queue
import threading

import pytest
from PIL import Image
from websockets.asyncio.client import connect
from websockets.asyncio.server import serve

import camera_preview
import server
from debug_panel import CAMERA_MAGIC, DebugHub, process_request


@pytest.mark.asyncio
async def test_preview_repeats_authorized_frames_and_cancels_pending_capture(monkeypatch):
    monkeypatch.setattr(server, "DEBUG", DebugHub())
    monkeypatch.setattr(camera_preview, "INTERVAL", 0.02)
    image = io.BytesIO()
    Image.new("RGB", (320, 240)).save(image, "JPEG")
    jpeg = image.getvalue()
    commands, updates, closed = queue.Queue(), queue.SimpleQueue(), threading.Event()

    async def update(kind):
        while True:
            received_kind, value = await asyncio.to_thread(updates.get, True, 2)
            if received_kind == kind:
                return value

    async with serve(server.route_connection, "127.0.0.1", 0, process_request=process_request) as app:
        port = app.sockets[0].getsockname()[1]
        worker = asyncio.create_task(asyncio.to_thread(camera_preview.preview_worker, port, commands, updates, closed))
        try:
            async with connect(f"ws://127.0.0.1:{port}") as device:
                assert json.loads(await device.recv())["event"] == "gateway.ready"
                await device.send('{"event":"device.ready","camera_capture":true}')
                await update("ready")
                with pytest.raises(TimeoutError):
                    await asyncio.wait_for(device.recv(), 0.05)
                commands.put("start")
                async with asyncio.timeout(4):
                    requests = []
                    for _ in range(2):
                        request = json.loads(await device.recv())
                        assert request["event"] == "camera.capture" and request["consent"] is True
                        capture_id = request["capture_id"]
                        requests.append(capture_id)
                        await device.send(json.dumps({"event": "camera.snapshot", "capture_id": capture_id,
                                                      "size": len(jpeg)}))
                        await device.send(CAMERA_MAGIC + capture_id.encode("ascii") + jpeg)
                        frame, faces, _ = await update("frame")
                        assert frame.size == (640, 480) and faces == 0
                    assert len(set(requests)) == 2
                    assert json.loads(await device.recv())["event"] == "camera.capture"
                    commands.put("stop")
                    assert json.loads(await device.recv())["event"] == "camera.cancel"
                await update("ready")
                with pytest.raises(TimeoutError):
                    await asyncio.wait_for(device.recv(), 0.05)
        finally:
            closed.set()
            await asyncio.wait_for(worker, 3)


@pytest.mark.asyncio
async def test_preview_recovers_from_transient_capture_error(monkeypatch):
    monkeypatch.setattr(server, "DEBUG", DebugHub())
    monkeypatch.setattr(camera_preview, "INTERVAL", 0.02)
    image = io.BytesIO()
    Image.new("RGB", (320, 240)).save(image, "JPEG")
    jpeg = image.getvalue()
    commands, updates, closed = queue.Queue(), queue.SimpleQueue(), threading.Event()

    async def update(kind):
        while True:
            received_kind, value = await asyncio.to_thread(updates.get, True, 3)
            if received_kind == kind:
                return value

    async with serve(server.route_connection, "127.0.0.1", 0, process_request=process_request) as app:
        port = app.sockets[0].getsockname()[1]
        worker = asyncio.create_task(asyncio.to_thread(camera_preview.preview_worker, port, commands, updates, closed))
        try:
            async with connect(f"ws://127.0.0.1:{port}") as device:
                assert json.loads(await device.recv())["event"] == "gateway.ready"
                await device.send('{"event":"device.ready","camera_capture":true}')
                await update("ready")
                commands.put("start")
                async with asyncio.timeout(5):
                    req1 = json.loads(await device.recv())
                    assert req1["event"] == "camera.capture"
                    await device.send(json.dumps({"event": "camera.capture.error",
                                                  "code": "capture_failed",
                                                  "capture_id": req1["capture_id"]}))
                    status_msg = await update("active")
                    while "重试" not in status_msg:
                        status_msg = await update("active")
                    req2 = json.loads(await device.recv())
                    assert req2["event"] == "camera.capture"
                    cid2 = req2["capture_id"]
                    await device.send(json.dumps({"event": "camera.snapshot", "capture_id": cid2,
                                                  "size": len(jpeg)}))
                    await device.send(CAMERA_MAGIC + cid2.encode("ascii") + jpeg)
                    frame, faces, _ = await update("frame")
                    assert frame.size == (640, 480) and faces == 0
                    assert json.loads(await device.recv())["event"] == "camera.capture"
                    commands.put("stop")
                    assert json.loads(await device.recv())["event"] == "camera.cancel"
                await update("ready")
        finally:
            closed.set()
            await asyncio.wait_for(worker, 3)
