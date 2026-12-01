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
@pytest.mark.parametrize("camera_test", [False, True])
async def test_preview_repeats_authorized_frames_and_cancels_pending_capture(monkeypatch, camera_test):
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
        worker = asyncio.create_task(asyncio.to_thread(camera_preview.preview_worker, port, commands, updates, closed, camera_test))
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
                        assert request.get("continuous", False) is camera_test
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
async def test_slow_preview_does_not_block_capture_or_compete_with_an_active_turn(monkeypatch):
    hub = DebugHub()
    monkeypatch.setattr(server, "DEBUG", hub)
    started, release, closed = threading.Event(), threading.Event(), threading.Event()
    commands, updates = queue.Queue(), queue.SimpleQueue()
    def slow_annotate(jpeg, detector):
        started.set()
        assert release.wait(4)
        return Image.new("RGB", (640, 480)), 0
    monkeypatch.setattr(camera_preview, "annotate", slow_annotate)
    jpeg = b"\xff\xd8test\xff\xd9"
    async with serve(server.route_connection, "127.0.0.1", 0, process_request=process_request) as app:
        port = app.sockets[0].getsockname()[1]
        worker = asyncio.create_task(asyncio.to_thread(camera_preview.preview_worker, port, commands, updates, closed, True))
        try:
            async with connect(f"ws://127.0.0.1:{port}") as device:
                await device.recv()
                await device.send('{"event":"device.ready","camera_capture":true}')
                while (await asyncio.to_thread(updates.get, True, 2))[0] != "ready":
                    pass
                commands.put("start")
                async def frame():
                    request = json.loads(await asyncio.wait_for(device.recv(), 2))
                    assert request["event"] == "camera.capture"
                    cid = request["capture_id"]
                    await device.send(json.dumps(dict(event="camera.snapshot", capture_id=cid, size=len(jpeg))))
                    await device.send(CAMERA_MAGIC + cid.encode() + jpeg)
                await frame()
                assert await asyncio.to_thread(started.wait, 2)
                # A second capture is issued while the first annotation is still blocked.
                board = next(iter(hub.devices))
                await asyncio.wait_for(_finish_during_thinking(device, hub, board, jpeg), 2)
                release.set()
                with pytest.raises(TimeoutError):
                    await asyncio.wait_for(device.recv(), 0.35)
                hub.publish(board, dict(event="session.state", state="idle"))
                await frame()
        finally:
            release.set()
            closed.set()
            await asyncio.wait_for(worker, 3)


async def _finish_during_thinking(device, hub, board, jpeg):
    request = json.loads(await device.recv())
    assert request["event"] == "camera.capture"
    hub.publish(board, dict(event="session.state", state="thinking"))
    cid = request["capture_id"]
    await device.send(json.dumps(dict(event="camera.snapshot", capture_id=cid, size=len(jpeg))))
    await device.send(CAMERA_MAGIC + cid.encode() + jpeg)
