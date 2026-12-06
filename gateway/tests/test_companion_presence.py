import asyncio
import time

import pytest
from websockets.asyncio.client import connect
from websockets.asyncio.server import serve

import presence
import server
from test_ambient import Socket, event, packet
from test_hosting import send, until


def test_two_matching_frames_and_fresh_baseline_after_camera_gap():
    p = presence.Presence()
    counts = [2, 2, 0, 2, 3, 3, 1, 1]
    assert [p.observe(count, 4 * i) for i, count in enumerate(counts)] == [
        "pending", "baseline", "pending", "steady", "pending", "joined", "pending", "left"]
    assert p.stable == 1
    assert p.observe(5, 400) == "pending" and p.stable is None
    assert p.observe(5, 404) == "baseline" and p.welcome_at is None


def test_lull_waits_for_speech_and_does_not_repeat_without_an_answer():
    p = presence.Presence(stable=2, candidate=2, sampled_at=118, last_conversation=105, last_spoken=104)
    assert p.automatic_line("pair", 119.99) is None
    reason, _ = p.automatic_line("pair", 120)
    assert reason == "conversation_lull"
    assert p.automatic_line("meeting", 120) is None
    p.quiet_after = 130
    assert p.automatic_line("pair", 120) is None
    p.spoke(reason, 130)
    p.observe(2, 134)
    assert p.automatic_line("pair", 134) is None
    for now in range(138, 155, 4):
        p.observe(2, now)
        assert p.automatic_line("pair", now) is None
    p.last_conversation = 154
    p.observe(2, 168)
    assert p.automatic_line("pair", 168) is None
    assert p.automatic_line("pair", 169)[0] == reason


@pytest.mark.asyncio
async def test_scene_photo_at_start_and_confirmed_join_only(monkeypatch):
    ws, s = Socket(), server.Session(hosting=True, companion=True, mock=False)
    photos = []
    async def describe(jpeg, *, labels):
        photos.append(jpeg)
        return jpeg.decode(), 60

    monkeypatch.setattr(server.providers, "describe_scene", describe)
    await event(ws, s, "activity.start", consent=True)
    aid = s.activity.activity_id
    await event(ws, s, "activity.vision.set", activity_id=aid, enabled=True, consent=True)
    for i, count in enumerate((1, 1, 2, 1, 2, 2, 2)):
        s.scene_capture = str(i)
        now = time.monotonic()
        await server.update_presence(ws, s, str(i), ("平静",)*count, now, f"frame{i}".encode(), now)
        await asyncio.sleep(0)
    assert photos == [b"frame0", b"frame5"]
    assert "frame5" in server.model_context(s) and "frame0" not in server.model_context(s)
    due = s.next_description_at
    assert due - s.description_at == 60
    server.describe_sample(s, b"early", "steady", due - 0.01, ("微笑", "平静"))
    server.describe_sample(s, b"periodic", "steady", due, ("微笑", "平静"))
    await s.description_task
    assert photos == [b"frame0", b"frame5", b"periodic"]
    await event(ws, s, "activity.pause")
    assert "frame5" not in server.model_context(s)


@pytest.mark.asyncio
async def test_visual_question_uses_correlated_new_frame_and_obeys_permission(monkeypatch):
    ws, s = Socket(), server.Session(hosting=True, companion=True, mock=False)
    question = "你知道我现在在干什么吗"
    assert server.asks_for_photo(question)
    assert not server.asks_for_photo("你刚才看到了什么")
    assert not server.asks_for_photo("不要拍照")
    await event(ws, s, "activity.start", consent=True)
    aid = s.activity.activity_id
    assert "没开启" in await server.answer_from_camera(ws, s, question)
    await event(ws, s, "activity.vision.set", enabled=True, consent=True, activity_id=aid)
    s.activity.remember("我在练花式接水。", "练到哪一招了？")
    s.activity.remember_ambient("接完水还要转一下杯子。")
    s.scene_description, s.description_at = "桌上有一个空杯子。", time.monotonic() - 20
    jpeg = b"\xff\xd8test\xff\xd9"
    seen = []
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("微笑",))
    async def read(frame, prompt, *, labels, history, context):
        seen.append(frame)
        assert labels == ("微笑",)
        assert prompt == question
        assert history == s.activity.history and history[-1]["content"] == "练到哪一招了？"
        assert "转一下杯子" in context and "秒前" in context and "空杯子" in context
        return "杯子举起来了，这招要叫什么？", "一只手举着杯子。"
    monkeypatch.setattr(server.providers, "answer_visual_question", read)
    work = asyncio.create_task(server.answer_from_camera(ws, s, question))
    await asyncio.sleep(0)
    cid = ws.events[-1]["capture_id"]
    await event(ws, s, "camera.snapshot", capture_id=cid, size=len(jpeg))
    await server.handle_message(ws, s, server.CAMERA_MAGIC + b"0"*32 + jpeg)
    assert not work.done() and not seen
    await server.handle_message(ws, s, server.CAMERA_MAGIC + cid.encode() + jpeg)
    assert "杯子" in await work and seen == [jpeg]
    assert s.scene_description == "一只手举着杯子。"
    assert "这招" not in server.model_context(s)
    work = asyncio.create_task(server.answer_from_camera(ws, s, question))
    await asyncio.sleep(0)
    await event(ws, s, "camera.capture.error", capture_id=ws.events[-1]["capture_id"], code="camera_not_found")
    assert "没拍到" in await work and seen == [jpeg]
    work = asyncio.create_task(server.answer_from_camera(ws, s, question))
    await asyncio.sleep(0)
    await event(ws, s, "activity.vision.set", enabled=False, activity_id=aid)
    assert "没开启" in await work and seen == [jpeg]


@pytest.mark.asyncio
@pytest.mark.parametrize("line,spoken", [("后来赶上末班车了吗？", True), ("【略过】", False)])
async def test_accepted_lull_uses_recent_conversation_or_stays_quiet(monkeypatch, line, spoken):
    ws, s = Socket(), server.Session(hosting=True, companion=True, mock=False)
    await event(ws, s, "activity.start", consent=True)
    s.activity.remember_ambient("雨太大了，我们一路跑去赶末班车。")
    s.activity.remember("今天去哪儿玩？", "去了西湖。")
    s.presence.last_lull_topic = "路上雨大吗？"

    class Model:
        async def reply(self, prompt, *, context, history):
            assert "赶末班车" in context and "路上雨大吗" in context
            assert history[-1]["content"] == "去了西湖。"
            yield line

    audio = []
    async def synthesize(text):
        audio.append(text)
        return bytes(3200)

    monkeypatch.setattr(server, "make_llm_provider", Model)
    monkeypatch.setattr(server, "synthesize_with_fallback", synthesize)
    await server.offer_turn(ws, s, "", reason="conversation_lull", read_aloud=True)
    await event(ws, s, "host.accept", token=s.offer.token, activity_id=s.activity.activity_id)
    await s.reply_task
    assert audio == ([line] if spoken else [])
    assert s.presence.last_lull_topic == (line if spoken else "路上雨大吗？")
    assert s.activity.last_proactive_line == (line if spoken else "")
    if spoken:
        assert line in s.activity.context("赶上了")
        s.activity.end()
        assert line not in s.activity.context()
    assert ws.events[-2]["outcome"] == ("ok" if spoken else "skipped")


@pytest.mark.asyncio
async def test_camera_protocol_greets_yields_and_ends_an_empty_table(monkeypatch):
    monkeypatch.setenv("ICEBREAKER_MOCK", "1")
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    monkeypatch.setattr(presence, "WELCOME_COOLDOWN_SECONDS", 0)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    async with serve(server.connection_handler, "127.0.0.1", 0) as listener:
        async with connect(f"ws://127.0.0.1:{listener.sockets[0].getsockname()[1]}") as ws:
            assert (await until(ws, "gateway.ready"))["companion_v1"]
            await send(ws, "device.ready", hosting_v2=True, companion_v1=True)
            await send(ws, "activity.start", consent=True)
            aid = (await until(ws, "activity.state"))["activity_id"]
            opening = await until(ws, "host.offer")
            await send(ws, "host.accept", activity_id=aid, token=opening["token"])
            await until(ws, "reply.metrics")
            # Local K0 cancellation advances the board's counter even if nobody speaks.
            await send(ws, "session.interrupt")
            await until(ws, "session.state")
            await send(ws, "activity.vision.set", activity_id=aid, enabled=True, consent=True)
            await until(ws, "activity.state")

            frame_id = 0
            async def frame(count):
                nonlocal frame_id
                frame_id += 1
                cid = f"{frame_id:032x}"
                await send(ws, "scene.request", activity_id=aid, capture_id=cid, consent=True, speech_seq=1)
                assert (await until(ws, "scene.capture"))["capture_id"] == cid
                await ws.send(server.CAMERA_MAGIC + cid.encode() + f"{count:04}".encode())
                return await until(ws, "scene.updated")

            assert (await frame(2))["stable_faces"] is None
            assert (await frame(2))["occupancy"] == "pair"
            assert (await frame(3))["change"] == "pending"
            assert (await frame(2))["change"] == "steady"
            assert (await frame(3))["change"] == "pending"
            assert (await frame(3))["change"] == "joined"
            welcome = await until(ws, "host.offer")
            assert welcome["reason"] == "participant_joined" and not welcome["opener"]
            assert welcome["speech_seq"] == 1
            await send(ws, "host.accept", activity_id=aid, token=welcome["token"])
            await until(ws, "tts.end")
            await until(ws, "reply.metrics")
            # Playback can still be live after the gateway sends the final PCM.
            await frame(1)
            assert (await frame(1))["change"] == "left"
            stopped = await until(ws, "host.yield")
            assert stopped["token"] == welcome["token"] and stopped["reason"] == "participant_left"
            await frame(0)
            assert (await frame(0))["occupancy"] == "empty"
            ended = await until(ws, "activity.state")
            assert (ended["state"], ended["camera_enabled"], ended["activity_id"]) == ("ended", False, "")
            await send(ws, "scene.request", consent=True, activity_id=aid, capture_id="b"*32)
            assert (await until(ws, "scene.error"))["code"] == "capture_unavailable"


@pytest.mark.asyncio
async def test_voice_controls_and_solo_requests_follow_current_floor(monkeypatch):
    s, ws = server.Session(mock=False, hosting=True, companion=True), Socket()
    phrases = []
    class Asr:
        async def transcribe(self, pcm):
            return phrases.pop()

    monkeypatch.setattr(server, "make_asr_provider", lambda key: Asr())
    monkeypatch.setattr(server, "load_api_key", lambda: "")
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    await event(ws, s, "activity.start", consent=True)
    aid = s.activity.activity_id
    await event(ws, s, "activity.vision.set", enabled=True, activity_id=aid, consent=True)
    async def speak(text):
        phrases.append(text)
        await event(ws, s, "ambient.speech", activity_id=aid, speech_seq=s.speech_seq + 1)
        await server.handle_message(ws, s, packet(s))
        await s.ambient_task

    now = time.monotonic()
    s.presence.observe(1, now)
    await speak("给我讲个笑话")
    assert s.offer is None
    s.presence.observe(1, now)
    await speak("给我讲个笑话")
    assert s.offer.reason == "solo_request"
    await speak("破冰小子，安静一下。")
    assert s.presence.muted and s.offer is None
    await speak("破冰小子，能帮我们推荐一本书吗？")
    assert s.offer is None
    await speak("破冰小子，继续陪聊！")
    assert not s.presence.muted and s.offer.reason == "resumed"
    s.presence.observe(2, now)
    await speak("你觉得今天吃什么？")
    assert s.offer is None
    await speak("破冰小子，今天可以吃什么？")
    assert s.offer.reason == "addressed"
    token = s.offer.token
    await event(ws, s, "ambient.speech", activity_id=aid, speech_seq=s.speech_seq + 1)
    await event(ws, s, "host.accept", activity_id=aid, token=token)
    assert ws.events[-1]["event"] == "host.expired"


@pytest.mark.asyncio
async def test_ongoing_speech_leaves_camera_running_and_blocks_welcome(monkeypatch):
    ws, s = Socket(), server.Session(hosting=True, companion=True)
    await event(ws, s, "activity.start", consent=True)
    aid = s.activity.activity_id
    await event(ws, s, "activity.vision.set", activity_id=aid, enabled=True, consent=True)
    await event(ws, s, "ambient.speech", activity_id=aid, speech_seq=4)
    monkeypatch.setattr(server, "COMPANION_CAPTURE_MIN_SECONDS", 0)
    monkeypatch.setattr(server, "scene_expressions", lambda jpeg: ("不确定",) * int(jpeg))
    monkeypatch.setattr(presence, "WELCOME_COOLDOWN_SECONDS", 0)
    for i, count in enumerate([1, 1, 2, 2]):
        cid = f"{i+1:032x}"
        # Older capture events must not roll the current microphone sequence back.
        await event(ws, s, "scene.request", activity_id=aid, capture_id=cid, consent=True, speech_seq=3)
        await server.handle_message(ws, s, server.CAMERA_MAGIC + cid.encode() + f"{count:04}".encode())
        await s.scene_task
        assert s.offer is None
    assert ws.events[-1]["change"] == "joined" and s.speech_seq == 4
    assert s.presence.welcome_at is not None
    await event(ws, s, "session.start", session_id="manual")
    assert s.presence.welcome_at is None


@pytest.mark.asyncio
async def test_solo_conversation_continues_after_answer_and_finishes_without_a_prompt(monkeypatch):
    ws, s = Socket(), server.Session(mock=False, hosting=True, companion=True)
    phrases, contexts = [], []
    entered, release = asyncio.Event(), asyncio.Event()

    class Asr:
        async def transcribe(self, pcm):
            return phrases.pop()
    class Llm:
        async def reply(self, text, **kwargs):
            contexts.append(kwargs["context"])
            yield "忙了一天吗？我在听。"
    async def tts(text):
        entered.set()
        await release.wait()
        return bytes(3200)

    monkeypatch.setattr(server, "make_asr_provider", lambda key: Asr())
    monkeypatch.setattr(server, "make_llm_provider", Llm)
    monkeypatch.setattr(server, "load_api_key", lambda: "")
    monkeypatch.setattr(server, "synthesize_with_fallback", tts)
    monkeypatch.setattr(server, "REPLY_GRACE_SECONDS", 0)
    await event(ws, s, "activity.start", consent=True)
    aid = s.activity.activity_id
    await event(ws, s, "activity.vision.set", enabled=True, activity_id=aid, consent=True)
    for _ in range(2):
        s.presence.observe(1, time.monotonic())

    async def speak(text):
        phrases.append(text)
        await event(ws, s, "ambient.speech", activity_id=aid, speech_seq=s.speech_seq + 1)
        await server.handle_message(ws, s, packet(s))
        await s.ambient_task
    async def accept():
        await event(ws, s, "host.accept", activity_id=aid, token=s.offer.token)

    await speak("破冰小子，我今天有点累。")
    assert s.offer.reason == "addressed"
    await accept()
    await asyncio.wait_for(entered.wait(), 1)
    assert not s.presence.followup_until and "只看到一人" in contexts[-1]
    release.set()
    await s.reply_task
    assert 24 < s.presence.followup_until - time.monotonic() < 26
    await speak("嗯嗯。")
    assert s.offer is None
    await speak("其实我刚走了好多路。")
    assert s.offer.reason == "followup"
    await accept()
    await s.reply_task
    await speak("玩猜词")
    assert s.offer.reason == "followup"
    await accept()
    await s.reply_task
    await speak("再给个线索")
    assert s.offer.reason == "followup"
    await accept()
    await s.reply_task
    assert s.activity.games.clues_given == 2 and len(contexts) == 2
    await speak("先聊到这儿吧，谢谢。")
    assert s.offer is None and not s.presence.followup_until and s.presence.last_conversation is None
    await speak("今天还去花市买了花。")
    assert s.offer is None


@pytest.mark.asyncio
async def test_followup_needs_success_and_stable_audience_through_delivery(monkeypatch):
    ws, s = Socket(), server.Session(mock=False, hosting=True, companion=True)
    await event(ws, s, "activity.start", consent=True)
    await event(ws, s, "activity.vision.set", enabled=True, activity_id=s.activity.activity_id, consent=True)
    p = s.presence
    p.observe(1, time.monotonic())
    p.observe(1, time.monotonic())
    class Llm:
        async def reply(self, text, **kwargs):
            yield "想先聊聊哪一件事？"
    monkeypatch.setattr(server, "make_llm_provider", Llm)
    async def fail(text):
        raise ValueError("no audio")
    monkeypatch.setattr(server, "synthesize_with_fallback", fail)
    await server.run_reply(ws, s, b"", transcript="我今天有点累")
    assert not p.followup_until
    async def changed(text):
        p.observe(2, time.monotonic())
        p.observe(1, time.monotonic())
        return bytes(1600)
    monkeypatch.setattr(server, "synthesize_with_fallback", changed)
    await server.run_reply(ws, s, b"", transcript="我今天有点累")
    assert not p.followup_until
    s.mock = True
    await server.run_reply(ws, s, b"", opener="欢迎加入。")
    assert not p.followup_until
    await server.run_reply(ws, s, b"", transcript="给我讲个故事")
    assert server.conversation_request(s, "明天我打算出去看看", time.monotonic())[0] == "followup"
    p.followup_until = time.monotonic() - 0.1
    assert server.conversation_request(s, "明天我打算出去看看", time.monotonic()) is None
    p.followup_until = time.monotonic() + 25
    p.observe(2, time.monotonic())
    assert not p.followup_until
    assert server.conversation_request(s, "破冰小子，我很累", time.monotonic()) == ("addressed", "我很累")
    assert server.conversation_request(s, "我很累", time.monotonic()) is None
    p.followup_until = time.monotonic() + 25
    await event(ws, s, "session.interrupt")
    assert not p.followup_until


def test_expired_welcome_is_not_spoken_after_conversation_quiets():
    observers = presence.Presence()
    for when, count in [(0, 1), (4, 1), (8, 2), (12, 2)]:
        observers.observe(count, when)

    resume_at = 12 + presence.WELCOME_WINDOW_SECONDS + 1
    observers.quiet_after = resume_at
    for when in range(16, resume_at, 4):
        observers.observe(2, when)
        assert observers.automatic_line("pair", when) is None
    observers.observe(2, resume_at)
    assert observers.automatic_line("pair", resume_at) is None
    assert observers.welcome_at is None


@pytest.mark.asyncio
async def test_revoking_vision_discards_an_inflight_model_answer(monkeypatch):
    ws, session = Socket(), server.Session(hosting=True, companion=True, mock=False)
    await event(ws, session, "activity.start", consent=True)
    aid = session.activity.activity_id
    await event(ws, session, "activity.vision.set", enabled=True, consent=True, activity_id=aid)
    entered, release = asyncio.Event(), asyncio.Event()

    async def delayed_answer(*args, **kwargs):
        entered.set()
        await release.wait()
        return "这只杯子挺好。", "桌上有杯子。"

    monkeypatch.setattr(server.providers, "answer_visual_question", delayed_answer)
    monkeypatch.setattr(server, "scene_expressions", lambda frame: ())
    work = asyncio.create_task(server.answer_from_camera(ws, session, "看看这个？"))
    try:
        async with asyncio.timeout(3):
            await asyncio.sleep(0)
            cid = ws.events[-1]["capture_id"]
            jpeg = b"\xff\xd8frame\xff\xd9"
            await event(ws, session, "camera.snapshot", capture_id=cid, size=len(jpeg))
            await server.handle_message(ws, session, server.CAMERA_MAGIC + cid.encode() + jpeg)
            await entered.wait()
            await event(ws, session, "activity.vision.set", enabled=False, activity_id=aid)
            release.set()
            assert "没开启" in await work
        assert session.scene_description == ""
        assert "杯子" not in server.model_context(session)
    finally:
        release.set()
        work.cancel()
        await asyncio.gather(work, return_exceptions=True)
