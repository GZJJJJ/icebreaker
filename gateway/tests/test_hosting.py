"""Exercise the same socket protocol as the board, with offline audio providers."""

import asyncio
import io
import json

import pytest
from websockets.asyncio.client import connect
from websockets.asyncio.server import serve

import server
from activity import Activity
from scene_vision import visible_faces


async def until(ws, event):
    async with asyncio.timeout(3):
        while True:
            packet = json.loads(await ws.recv())
            if packet["event"] == event:
                return packet


async def send(ws, event, **fields):
    await ws.send(json.dumps({"event": event, **fields}))


@pytest.mark.asyncio
async def test_one_table_flow(monkeypatch):
    recognized = []
    class Asr:
        def __init__(self, *args): pass
        async def transcribe(self, pcm):
            return recognized.pop(0)

    class Llm:
        def __init__(self, *args): pass
        async def reply(self, text, **kwargs):
            assert "露营" in kwargs["context"]
            yield "一起选一个周末吧。"

    spoken = []
    async def tts(text):
        spoken.append(text)
        return bytes(3200)

    monkeypatch.setenv("ICEBREAKER_MOCK", "0")
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    monkeypatch.setattr(server, "load_api_key", lambda: "")
    monkeypatch.setattr(server, "SiliconFlowAsrProvider", Asr)
    monkeypatch.setattr(server, "SiliconFlowLlmProvider", Llm)
    monkeypatch.setattr(server, "synthesize_with_fallback", tts)
    seen = []
    def detect(jpeg):
        seen.append(jpeg)
        return 2
    monkeypatch.setattr(server, "visible_faces", detect)
    async with serve(server.connection_handler, "127.0.0.1", 0) as listener:
        port = listener.sockets[0].getsockname()[1]
        async with connect(f"ws://127.0.0.1:{port}") as ws:
            await until(ws, "gateway.ready")
            await send(ws, "device.ready", hosting_v2=True)
            cid = "a" * 32
            jpeg = b"\xff\xd8jpeg\xff\xd9"
            packet = server.CAMERA_MAGIC + cid.encode() + jpeg
            await ws.send(packet)
            await send(ws, "scene.request", consent=False, capture_id=cid)
            await until(ws, "scene.error")
            assert seen == []
            await send(ws, "scene.request", consent=True, capture_id=cid)
            await until(ws, "scene.capture")
            await ws.send(packet)
            assert (await until(ws, "scene.suggestion"))["scene"] == "pair"
            assert seen == [jpeg]
            # Override the suggested pair mode at confirmation.
            await send(ws, "activity.start", consent=True, scene="social", theme="film", scene_confirmation=cid)
            state = await until(ws, "activity.state")
            assert state["scene"] == "social"
            aid = state["activity_id"]
            offer = await until(ws, "host.offer")
            await send(ws, "host.accept", token=offer["token"], activity_id=aid)
            await until(ws, "tts.end")
            await until(ws, "reply.metrics")
            assert spoken == [state["opener"]]
            audio = aid.encode() + bytes(16000)
            for kind, text in [(1, "破冰小子，帮我们选"), (0, "周末一起去露营吧"),
                               (2, "破冰小子，请帮我们推荐"), (0, "破冰小子，帮我们推荐一个活动？")]:
                recognized.append(text)
                await ws.send(server.WINDOW_MAGIC + aid.encode() + bytes(4) + bytes([kind]) + bytes(16000))
                e = await until(ws, "ambient.partial" if kind == 1 else "ambient.final")
                assert e["text"] == text
                if kind == 1:
                    assert e["ambient_segments"] == 0
            offer = await until(ws, "host.offer")
            await send(ws, "ambient.speech", activity_id=aid, speech_seq=1)
            await send(ws, "host.accept", token=offer["token"], activity_id=aid)
            await until(ws, "host.expired")
            recognized.append("破冰小子，帮我们推荐一个活动？")
            await ws.send(server.AMBIENT_MAGIC + audio)
            offer = await until(ws, "host.offer")
            assert offer["speech_seq"] == 1
            await send(ws, "host.accept", token=offer["token"], activity_id=aid)
            await until(ws, "tts.end")
            assert spoken[-1] == "一起选一个周末吧。"
            await until(ws, "reply.metrics")
            await send(ws, "activity.next", activity_id=aid)
            assert (await until(ws, "activity.state"))["theme"] == "reading"
            await send(ws, "activity.end")
            assert (await until(ws, "activity.state"))["ambient_segments"] == 0


@pytest.mark.asyncio
async def test_inactivity_ends_even_without_another_message(monkeypatch):
    monkeypatch.setattr(server, "ACTIVITY_IDLE_SECONDS", 0.05)
    async with serve(server.connection_handler, "127.0.0.1", 0) as listener:
        async with connect(f"ws://127.0.0.1:{listener.sockets[0].getsockname()[1]}") as ws:
            await send(ws, "activity.start", consent=True)
            state = await until(ws, "activity.state")
            await ws.send(server.AMBIENT_MAGIC + state["activity_id"].encode() + bytes(16000))
            await until(ws, "ambient.final")
            end = await until(ws, "activity.state")
            assert end["state"] == "ended" and end["ambient_segments"] == 0


def test_earlier_table_context_and_ambiguous_address():
    a = Activity.from_request({"consent": True})
    a.remember_ambient("大家第一次露营是在杭州。")
    for i in range(20):
        a.remember_ambient(f"后来聊了别的话题{i}")
    assert "杭州" in a.context("第一次露营在哪里")
    a.end()
    assert "杭州" not in a.context("第一次露营在哪里")
    for text in ["她说破冰小子能做什么", "破冰小子，帮我们", "你知道去哪里吗？", "破冰小子说的是什么？"]:
        assert server.addressed_request(text) is None


def test_bundled_yunet_decodes_only_camera_sized_jpeg():
    from PIL import Image
    import scene_vision
    scene_vision.warmup()
    d1 = scene_vision._get_detector()
    image = io.BytesIO()
    Image.new("RGB", (320, 240)).save(image, "JPEG")
    assert visible_faces(image.getvalue()) == 0
    assert scene_vision._get_detector() is d1
    image = io.BytesIO()
    Image.new("RGB", (640, 480)).save(image, "JPEG")
    with pytest.raises(ValueError, match="unexpected_snapshot_format"):
        visible_faces(image.getvalue())


@pytest.mark.asyncio
async def test_periodic_vision_needs_separate_grant_and_expires_on_pause(monkeypatch):
    from test_ambient import Socket, event
    s, ws = server.Session(hosting=True), Socket()
    monkeypatch.setattr(server, "visible_faces", lambda jpeg: 0)
    await event(ws, s, "activity.start", consent=True, hints_enabled=True)
    aid = s.activity.activity_id
    fields = dict(consent=True, activity_id=aid, capture_id="b"*32)
    await event(ws, s, "scene.request", **fields)
    assert ws.events[-1]["event"] == "scene.error"
    await event(ws, s, "activity.vision.set", enabled=True, activity_id=aid, consent=True)
    await event(ws, s, "scene.request", **fields)
    assert ws.events[-1]["event"] == "scene.capture"
    await server.handle_message(ws, s, server.CAMERA_MAGIC + b"b"*32 + b"jpeg")
    await s.scene_task
    assert s.activity.visible_faces == 0
    await event(ws, s, "hint.request", silence_ms=25000)
    assert ws.events[-1]["code"] == "no_visible_participants"
    await event(ws, s, "scene.request", **fields)
    assert ws.events[-1]["event"] == "scene.error"
    await event(ws, s, "activity.pause")
    assert not s.activity.vision_enabled and s.activity.visible_faces is None
    await event(ws, s, "activity.resume")
    await event(ws, s, "scene.request", **fields)
    assert ws.events[-1]["event"] == "scene.error"
