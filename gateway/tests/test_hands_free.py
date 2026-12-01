import asyncio
import time

import pytest
from websockets.asyncio.client import connect
from websockets.asyncio.server import serve

import server
from test_ambient import Socket, event
from test_hosting import send, until



async def standby_device(ws, s, camera=True):
    await event(ws, s, "device.ready", hosting_v2=True, companion_v1=True,
                auto_presence_v1=True, standby_camera=camera)


@pytest.mark.asyncio
async def test_direct_controls_and_thanks_in_a_solo_conversation(monkeypatch):
    ws, s = Socket(), server.Session(auto_enabled=True)
    await standby_device(ws, s)
    await voice(ws, s)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)

    async def say(text):
        await server.answer_final(ws, s, s.activity, s.activity.activity_id, text, s.speech_seq,
                                  time.monotonic(), first=False, first_unclear=False, max_age=20)

    await say("谢谢你。")
    assert not s.presence.natural_paused and not s.offer
    await say("今天去公园散步了。")
    assert s.offer.reason == "natural" and s.presence.last_spoken is None
    await say("请安静一下。")
    assert s.presence.muted and s.offer is None
    await say("可以说话了。")
    assert not s.presence.muted and s.offer.reason == "resumed"
    await event(ws, s, "host.accept", activity_id=s.activity.activity_id, token=s.offer.token)
    await s.reply_task
    assert s.presence.last_spoken is not None
    for _ in range(2):
        s.presence.observe(2, time.monotonic())
    await say("结束聊天")
    assert s.activity.state == "active"
    await say("破冰小子，结束聊天。")
    assert s.activity.state == "ended"


def test_tts_packets_match_reference_across_odd_block_boundary():
    if server.audioop is None:
        pytest.skip("IMA encoder unavailable")
    import struct
    samples = [(i * 919) % 65536 - 32768 for i in range(12803)]
    pcm = struct.pack(f"<{len(samples)}h", *samples)
    assert b"".join(packet for packet, _ in server.tts_packets(pcm, False)) == pcm
    packets = list(server.tts_packets(pcm, True))
    assert [meta["samples"] for _, meta in packets] == [6400, 6400, 3]
    reconstructed = bytearray()
    for packet, meta in packets:
        raw, _ = server.audioop.adpcm2lin(packet, 2, (meta["predictor"], meta["step_index"]))
        reconstructed.extend(raw[:2 * meta["samples"]])
    encoded, _ = server.audioop.lin2adpcm(pcm + pcm[-2:], 2, None)
    expected, _ = server.audioop.adpcm2lin(encoded, 2, None)
    assert reconstructed == expected[:len(pcm)]


@pytest.mark.asyncio
async def test_announced_scene_without_jpeg_retries_at_next_sample(monkeypatch):
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    monkeypatch.setenv("ICEBREAKER_HANDS_FREE", "1")
    async with serve(server.connection_handler, "127.0.0.1", 0) as app:
        async with connect(f"ws://127.0.0.1:{app.sockets[0].getsockname()[1]}") as ws:
            await until(ws, "gateway.ready")
            await send(ws, "device.ready", hosting_v2=True, companion_v1=True,
                       auto_presence_v1=True, standby_camera=True)
            for cid in ("a"*32, "b"*32):
                await send(ws, "scene.request", standby=True, consent=True, capture_id=cid, activity_id="")
                assert (await until(ws, "scene.capture"))["capture_id"] == cid
                if cid.startswith("a"):
                    await send(ws, "camera.snapshot", capture_id=cid, size=3200)
                    error = await asyncio.wait_for(until(ws, "scene.error"), 3)
                    assert error["code"] == "frame_lost" and error["capture_id"] == cid


async def voice(ws, s, ident="a"*16, duration=2100, voiced=1200, peak=220, **fields):
    await event(ws, s, "hands_free.voice", utterance_id=ident, duration_ms=duration,
                voiced_ms=voiced, peak_rms=peak, **fields)


def segment(s, seq, kind):
    return (server.WINDOW_MAGIC + s.activity.activity_id.encode() + seq.to_bytes(4, "big") +
            bytes([kind]) + bytes(32000))


async def frame(ws, s, count, i):
    cid = f"{i:032x}"
    active = s.activity.state == "active"
    await event(ws, s, "scene.request", capture_id=cid, consent=True, standby=not active,
                activity_id=s.activity.activity_id if active else "")
    assert ws.events[-1]["event"] == "scene.capture"
    await server.handle_message(ws, s, server.CAMERA_MAGIC + cid.encode() + f"{count:04}".encode())
    await s.scene_task


@pytest.mark.asyncio
async def test_visible_arrival_greets_and_departure_clears_before_next_group(monkeypatch):
    ws, s = Socket(), server.Session(auto_enabled=True)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    await standby_device(ws, s)
    await frame(ws, s, 1, 1)
    assert s.activity.state == "none"
    await frame(ws, s, 1, 2)
    joined = next(e for e in ws.events if e["event"] == "activity.state")
    assert joined["hands_free"] and joined["start_reason"] == "presence" and joined["capture_id"] == f"{2:032x}"
    assert s.offer.reason == "opener" and s.activity.vision_enabled
    assert server.conversation_request(s, "今天过得有点累。", time.monotonic())[0] == "natural"
    aid = s.activity.activity_id
    s.activity.remember("第一桌的词", "好")
    await frame(ws, s, 2, 3)
    await frame(ws, s, 2, 4)
    assert server.conversation_request(s, "今天过得有点累。", time.monotonic()) is None
    await frame(ws, s, 0, 5)
    await frame(ws, s, 0, 6)
    assert ws.events[-1]["reason"] == "empty_table" and not s.activity.history
    await frame(ws, s, 3, 7)
    await frame(ws, s, 3, 8)
    assert s.activity.activity_id != aid and s.activity.state == "active" and s.offer.reason == "opener"


@pytest.mark.asyncio
@pytest.mark.parametrize("cut_first", [True, False])
async def test_off_camera_speech_starts_without_asr_and_answers_saved_first_sentence(monkeypatch, cut_first):
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    await standby_device(ws, s)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: pytest.fail("used ASR before starting"))
    await frame(ws, s, 0, 1)
    await frame(ws, s, 0, 2)
    await voice(ws, s, continuing=cut_first)
    assert ws.events[-1]["start_reason"] == "speech" and ws.events[-1]["utterance_id"] == "a"*16
    assert s.activity.state == "active" and s.offer is None
    await frame(ws, s, 0, 3)
    await frame(ws, s, 0, 4)
    assert s.activity.state == "active" and s.offer is None
    phrases = (["我刚从山上下来，"] if cut_first else []) + ["今天过得有点累。", "昨天也走了很远。"]
    class Asr:
        async def transcribe(self, pcm):
            return phrases.pop(0)
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    if cut_first:
        await server.handle_message(ws, s, segment(s, 0, 2))
        await s.ambient_task
        assert s.offer is None
        await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=1)
    await server.handle_message(ws, s, segment(s, s.speech_seq, 0))
    await s.ambient_task
    assert s.offer.reason == "first_utterance"
    expected = ("我刚从山上下来，" if cut_first else "") + "今天过得有点累。"
    assert s.offer.text == expected
    s.mock = True
    await event(ws, s, "host.accept", activity_id=s.activity.activity_id, token=s.offer.token)
    await s.reply_task
    assert s.activity.history[0]["content"] == expected and any(e["event"] == "tts.end" for e in ws.events)
    s.mock = False
    await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=2)
    await server.handle_message(ws, s, segment(s, 2, 0))
    await s.ambient_task
    assert s.offer.reason == "natural"


@pytest.mark.asyncio
async def test_noise_paused_manual_end_and_duplicate_voice_reports_are_ignored(monkeypatch):
    ws, s = Socket(), server.Session(auto_enabled=True)
    await standby_device(ws, s, camera=False)
    for duration, voiced, rms in [(500, 400, 500), (1600, 500, 455), (1650, 1200, 18), (8500, 8200, 150)]:
        await voice(ws, s, duration=duration, voiced=voiced, peak=rms)
        assert s.activity.state == "none"
    await voice(ws, s, duration=700, voiced=500)
    assert s.activity.state == "active" and not s.activity.vision_enabled
    await event(ws, s, "activity.pause")
    await voice(ws, s, ident="b"*16)
    assert s.activity.state == "paused"
    await event(ws, s, "activity.end")
    await voice(ws, s, ident="b"*16)
    assert s.activity.state == "ended"
    s.standby.voice_after = time.monotonic() - 1
    await voice(ws, s)
    assert s.activity.state == "ended"
    await voice(ws, s, ident="b"*16)
    assert s.activity.state == "active"
    await event(ws, s, "activity.end")
    await event(ws, s, "hands_free.vision", enabled=True)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    for i, count in enumerate([2, 2, 0, 0, 1, 1]):
        await frame(ws, s, count, i + 1)
        assert (s.activity.state == "active") == (i == 5)


@pytest.mark.asyncio
@pytest.mark.parametrize("cut", [None, "", "刚才我想说"])
async def test_unclear_first_final_asks_once_after_board_acceptance(monkeypatch, cut):
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    await standby_device(ws, s)
    await voice(ws, s, continuing=cut is not None)
    parts = ([cut] if cut is not None else []) + ["   ", ""]
    class Asr:
        async def transcribe(self, pcm):
            return parts.pop(0)
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ())
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    await frame(ws, s, 0, 1)
    await frame(ws, s, 0, 2)
    if cut is not None:
        await server.handle_message(ws, s, segment(s, 0, 2))
        await s.ambient_task
        assert s.offer is None
        await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=1)
    await server.handle_message(ws, s, segment(s, s.speech_seq, 0))
    await s.ambient_task
    offer = s.offer
    assert offer.reason == "first_clarification" and offer.read_aloud
    assert not any(e["event"] == "tts.start" for e in ws.events)
    await frame(ws, s, 0, 3)
    assert s.offer is offer
    s.mock = True
    await event(ws, s, "host.accept", activity_id=s.activity.activity_id, token=offer.token)
    await s.reply_task
    assert [e["text"] for e in ws.events if e["event"] == "host.topic"] == [offer.text]
    s.mock = False
    await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=2)
    await server.handle_message(ws, s, segment(s, 2, 0))
    await s.ambient_task
    assert s.offer is None
    assert len([e for e in ws.events if e["event"] == "host.offer"]) == 1


@pytest.mark.asyncio
@pytest.mark.parametrize("change", ["speech", "pause", "empty_table"])
async def test_unclear_first_turn_yields_during_grace(monkeypatch, change):
    final_ready = asyncio.Event()
    class Output(Socket):
        async def send(self, message):
            await super().send(message)
            if self.events[-1]["event"] == "ambient.final":
                final_ready.set()
    class Asr:
        async def transcribe(self, pcm):
            return ""
    ws, s = Output(), server.Session(auto_enabled=True, mock=False)
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0.1)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    await standby_device(ws, s)
    await voice(ws, s)
    if change == "empty_table":
        await frame(ws, s, 1, 1)
        await frame(ws, s, 1, 2)
    await server.handle_message(ws, s, segment(s, 0, 0))
    task = s.ambient_task
    await asyncio.wait_for(final_ready.wait(), 1)
    if change == "speech":
        await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=1)
    elif change == "pause":
        await event(ws, s, "activity.pause")
    else:
        await frame(ws, s, 0, 3)
        await frame(ws, s, 0, 4)
    await asyncio.gather(task, return_exceptions=True)
    assert not any(e["event"] in {"host.offer", "tts.start"} for e in ws.events)


@pytest.mark.asyncio
@pytest.mark.parametrize(("transcript", "reason"), [("今天有点累", "first_utterance"), ("", "first_clarification")])
async def test_trimmed_first_cut_settles_once_without_a_final(monkeypatch, transcript, reason):
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    calls = []
    class Asr:
        async def transcribe(self, pcm):
            calls.append(len(pcm))
            return transcript
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "FIRST_CUT_QUIET_SECONDS", 0.03)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0.01)
    await standby_device(ws, s)
    await voice(ws, s, duration=3100, voiced=3000, continuing=True)
    header = server.WINDOW_MAGIC + s.activity.activity_id.encode() + bytes(4)
    cut = header + bytes([2]) + bytes(3400 * 32)
    await server.handle_message(ws, s, cut)
    await s.ambient_task
    assert s.offer is None
    await asyncio.wait_for(s.first_cut_task, 1)
    assert s.offer.reason == reason
    if transcript:
        assert s.offer.text == transcript
    s.mock = True
    await event(ws, s, "host.accept", activity_id=s.activity.activity_id, token=s.offer.token)
    await s.reply_task
    await server.handle_message(ws, s, cut)
    await server.handle_message(ws, s, header + bytes([0]) + bytes(32000))
    assert len([e for e in ws.events if e["event"] == "host.offer"]) == 1
    assert calls == [3400 * 32]


@pytest.mark.asyncio
@pytest.mark.parametrize("action", ["speech", "partial", "pause", "restart", "disconnect"])
async def test_first_cut_fallback_cancelled_when_floor_changes(monkeypatch, action):
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    class Asr:
        async def transcribe(self, pcm):
            return "山上的风"
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "FIRST_CUT_QUIET_SECONDS", 0.1)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    await standby_device(ws, s)
    await voice(ws, s)
    await server.handle_message(ws, s, segment(s, 0, 2))
    await s.ambient_task
    timer = s.first_cut_task
    assert timer and not timer.done()
    if action == "speech":
        await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=1)
    elif action == "partial":
        await server.handle_message(ws, s, segment(s, 0, 1))
        await s.ambient_task
    elif action == "restart":
        await event(ws, s, "activity.end")
        await event(ws, s, "activity.start", consent=True)
    elif action == "disconnect":
        await server.cancel_ambient(s)
    else:
        await event(ws, s, "activity.pause")
    await asyncio.gather(timer, return_exceptions=True)
    assert not any(e.get("reason") in {"first_utterance", "first_clarification"} for e in ws.events)


@pytest.mark.asyncio
async def test_first_cut_asr_finishes_after_next_window_is_already_queued(monkeypatch):
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    entered, release = asyncio.Event(), asyncio.Event()
    parts = ["山上的风", "闻起来像松针。"]
    class Asr:
        async def transcribe(self, pcm):
            entered.set()
            await release.wait()
            return parts.pop(0)
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "FIRST_CUT_QUIET_SECONDS", 0)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    await standby_device(ws, s)
    await voice(ws, s)
    await server.handle_message(ws, s, segment(s, 0, 2))
    await entered.wait()
    await event(ws, s, "ambient.speech", activity_id=s.activity.activity_id, speech_seq=1)
    await server.handle_message(ws, s, segment(s, 1, 0))
    assert s.ambient_pending
    release.set()
    await s.ambient_task
    assert s.offer.text == "山上的风闻起来像松针。"
    assert s.first_cut_task is None and len([e for e in ws.events if e["event"] == "host.offer"]) == 1


@pytest.mark.asyncio
async def test_off_camera_table_expires_during_continuous_noise(monkeypatch):
    class Asr:
        async def transcribe(self, pcm):
            return {1: "", 2: "嗯嗯", 3: "房间里的声音"}[pcm[0]]
    monkeypatch.setenv("ICEBREAKER_MOCK", "0")
    monkeypatch.setattr(server, "load_api_key", lambda: "")
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "OFF_CAMERA_IDLE_SECONDS", 0.22)
    heard = []
    async with serve(server.connection_handler, "127.0.0.1", 0) as listener:
        async with connect(f"ws://127.0.0.1:{listener.sockets[0].getsockname()[1]}") as ws:
            await send(ws, "device.ready", hosting_v2=True, companion_v1=True, auto_presence_v1=True)
            await send(ws, "hands_free.voice", utterance_id="a"*16, duration_ms=2000, voiced_ms=1200, peak_rms=180)
            aid = (await until(ws, "activity.state"))["activity_id"]
            async def noise():
                seq = 0
                while True:
                    seq += 1
                    signal = 1 + seq % 3
                    await send(ws, "ambient.speech", activity_id=aid, speech_seq=seq)
                    kind = 1 if signal == 3 else 0  # Only a partial has words.
                    await ws.send(server.WINDOW_MAGIC + aid.encode() + seq.to_bytes(4, "big") +
                                  bytes([kind]) + bytes([signal]) * 16000)
                    heard.append(signal)
                    await asyncio.sleep(0.015)
            noise_task = asyncio.create_task(noise())
            try:
                ended = await until(ws, "activity.state")
                assert ended["reason"] == "off_camera_timeout" and ended["state"] == "ended"
                assert ended["ambient_segments"] == 0 and set(heard) == {1, 2, 3}
            finally:
                noise_task.cancel()
                await asyncio.gather(noise_task, return_exceptions=True)


@pytest.mark.asyncio
async def test_off_camera_clock_accepts_real_final_and_defers_to_confirmed_faces(monkeypatch):
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    class Asr:
        async def transcribe(self, pcm):
            return "今天有点累。"
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    await standby_device(ws, s)
    await voice(ws, s)
    s.off_camera_idle_at -= 70
    deadline = s.off_camera_idle_at
    for i in range(1, 3):
        await frame(ws, s, 0, i)
    assert s.off_camera_idle_at == deadline
    await server.handle_message(ws, s, segment(s, 0, 0))
    await s.ambient_task
    assert s.off_camera_idle_at >= deadline + 70
    await frame(ws, s, 1, 3)
    assert s.off_camera_idle_at is not None
    await frame(ws, s, 1, 4)
    assert s.off_camera_idle_at is None
    for enabled in (False, True):
        await event(ws, s, "activity.vision.set", enabled=enabled, consent=True, activity_id=s.activity.activity_id)
    await frame(ws, s, 0, 5)
    assert s.activity.state == "active"
    await frame(ws, s, 0, 6)
    assert ws.events[-1]["reason"] == "empty_table"


@pytest.mark.asyncio
async def test_only_predeadline_asr_gets_a_bounded_extension(monkeypatch):
    entered, finish = asyncio.Event(), asyncio.Event()
    class Asr:
        async def transcribe(self, pcm):
            entered.set()
            await finish.wait()
            return "今天有点累。"
    ws, s = Socket(), server.Session(auto_enabled=True, mock=False)
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    await standby_device(ws, s)
    await voice(ws, s)
    await server.handle_message(ws, s, segment(s, 0, 0))
    await asyncio.wait_for(entered.wait(), 1)
    deadline = s.ambient_received + 0.01
    s.off_camera_idle_at = deadline
    assert server.activity_expiry(s, deadline + 0.02)[0] > deadline + 0.02
    late = deadline + server.AMBIENT_ASR_TIMEOUT_SECONDS + 1
    assert server.activity_expiry(s, late)[0] <= late
    s.off_camera_idle_at = s.ambient_received - 0.01
    assert server.activity_expiry(s, deadline)[0] < deadline
    finish.set()
    await s.ambient_task
    assert s.off_camera_idle_at >= s.ambient_received + server.OFF_CAMERA_IDLE_SECONDS


@pytest.mark.asyncio
async def test_off_camera_timeout_allows_slow_reply_and_device_playback(monkeypatch):
    entered, finish = asyncio.Event(), asyncio.Event()
    class Asr:
        async def transcribe(self, pcm):
            return "说说春天的味道。"
    class Llm:
        async def reply(self, *args, **kwargs):
            entered.set()
            await finish.wait()
            yield "春天的雨有泥土香。"
    async def tts(text):
        return bytes(48000 // 4)  # 250 ms of local playback after tts.end.
    monkeypatch.setenv("ICEBREAKER_MOCK", "0")
    monkeypatch.setattr(server, "load_api_key", lambda: "")
    monkeypatch.setattr(server, "make_asr_provider", lambda *_: Asr())
    monkeypatch.setattr(server, "make_llm_provider", Llm)
    monkeypatch.setattr(server, "synthesize_with_fallback", tts)
    monkeypatch.setattr(server, "OFF_CAMERA_IDLE_SECONDS", 0.10)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    async with serve(server.connection_handler, "127.0.0.1", 0) as listener:
        async with connect(f"ws://127.0.0.1:{listener.sockets[0].getsockname()[1]}") as ws:
            await send(ws, "device.ready", hosting_v2=True, companion_v1=True, auto_presence_v1=True)
            await send(ws, "hands_free.voice", utterance_id="a"*16, duration_ms=2000, voiced_ms=1200, peak_rms=180)
            aid = (await until(ws, "activity.state"))["activity_id"]
            await ws.send(server.WINDOW_MAGIC + aid.encode() + bytes(5 + 16000))
            offer = await until(ws, "host.offer")
            await send(ws, "host.accept", token=offer["token"], activity_id=aid)
            await asyncio.wait_for(entered.wait(), 1)
            await asyncio.sleep(0.15)
            await send(ws, "activity.get")
            assert (await until(ws, "activity.state"))["state"] == "active"
            finish.set()
            await until(ws, "tts.end")
            await until(ws, "reply.metrics")
            await asyncio.sleep(0.15)
            await send(ws, "activity.get")
            assert (await until(ws, "activity.state"))["state"] == "active"
            assert (await until(ws, "activity.state"))["reason"] == "off_camera_timeout"


@pytest.mark.asyncio
@pytest.mark.parametrize("setting", ["0", "1"])
async def test_auto_presence_handshake_without_local_speech_engine_and_legacy_fallback(monkeypatch, setting):
    async def fail(*args):
        pytest.fail("standby tried to recognize speech")
    monkeypatch.setattr(server.providers, "local_control_available", fail)
    monkeypatch.setenv("ICEBREAKER_HANDS_FREE", setting)
    async with serve(server.connection_handler, "127.0.0.1", 0) as listener:
        async with connect(f"ws://127.0.0.1:{listener.sockets[0].getsockname()[1]}") as ws:
            ready = await until(ws, "gateway.ready")
            assert ready["auto_presence_v1"] == (setting == "1") and not ready["hands_free_v1"]
            await send(ws, "device.ready", hosting_v2=True, companion_v1=True, hands_free_v1=True)
            await ws.send(server.LEGACY_WAKE_MAGIC + b"0"*32 + bytes(16000))
            await send(ws, "hands_free.voice", utterance_id="a"*16, duration_ms=2100, voiced_ms=1100, peak_rms=201)
            await send(ws, "activity.get")
            assert (await until(ws, "activity.state"))["state"] == "none"
