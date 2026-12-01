"""Icebreaker Gateway: device WebSocket protocol and mock providers."""

import argparse
import asyncio
import base64
import binascii
import json
import logging
import os
import re
import secrets
import time
import warnings
from collections import Counter
from dataclasses import dataclass, field
from typing import Any
from typing import NamedTuple

try:
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", DeprecationWarning)
        import audioop
except ImportError:
    audioop = None

from websockets.asyncio.server import ServerConnection, serve
from websockets.exceptions import ConnectionClosed

import providers
from providers import load_api_key, make_asr_provider, make_llm_provider, synthesize_with_fallback
from activity import Activity, THEMES
from table_games import game_command, play
from debug_panel import CAMERA_MAGIC, MAX_CAMERA_BYTES, DebugHub, process_request
from discovery import start_discovery
from scene_vision import scene_expressions, visible_faces
from presence import (FOLLOWUP_SECONDS, FRAME_GAP_SECONDS, Presence, Standby,
                      closes_conversation, is_followup_text, occupancy)

LOG = logging.getLogger("icebreaker.gateway")
REPLY_TIMEOUT_SECONDS = 120
HINT_TIMEOUT_SECONDS = 30
MAX_CAPTURE_BYTES = 16000 * 2 * 30
MAX_TTS_BYTES = 900 * 1024
AMBIENT_MAGIC = b"IBAMBI1\x00"
WINDOW_MAGIC = b"IBAMBI2\x00"
LEGACY_WAKE_MAGIC = b"IBWAKE1\x00"
ACTIVITY_IDLE_SECONDS = 15 * 60
OFF_CAMERA_IDLE_SECONDS = 90
SCENE_TIMEOUT_SECONDS = 20
SCENE_REFRESH_SECONDS = 30
SCENE_MAX_AGE_SECONDS = 120
COMPANION_CAPTURE_MIN_SECONDS = 3
REPLY_GRACE_SECONDS = 0.7
FIRST_CUT_QUIET_SECONDS = 2.0
MAX_AMBIENT_BYTES = 16000 * 2 * 8
AMBIENT_ASR_TIMEOUT_SECONDS = 20
DEBUG = DebugHub()


def encode_event(event: str, **payload: Any) -> str:
    return json.dumps({"event": event, **payload}, ensure_ascii=False)


def tts_packets(pcm, compressed):
    block_bytes = 12800 if compressed else 3200
    state = (0, 0)
    for offset in range(0, len(pcm), block_bytes):
        data = pcm[offset:offset + block_bytes]
        metadata = {}
        if compressed:
            samples = len(data) // 2
            metadata = dict(samples=samples, predictor=state[0], step_index=state[1])
            if samples % 2:
                data += data[-2:]
            data, state = audioop.lin2adpcm(data, 2, state)
        yield data, metadata


@dataclass
class HostOffer:
    token: str
    text: str
    read_aloud: bool
    created: float
    reason: str


class SpeechWindow(NamedTuple):
    pcm: bytes
    boundary: str
    speech_seq: int
    received: float


@dataclass
class Session:
    state: str = "connected"
    tts_adpcm: bool = False
    audio: bytearray = field(default_factory=bytearray)
    reply_task: asyncio.Task | None = None
    hint_task: asyncio.Task | None = None
    mock: bool = True
    turn: int = 0
    activity: Activity = field(default_factory=Activity)
    ambient_task: asyncio.Task | None = None
    ambient_pending: SpeechWindow | None = None
    ambient_received: float = 0.0
    hosting: bool = False
    companion: bool = False
    presence: Presence = field(default_factory=Presence)
    host_turn: HostOffer | None = None
    speech_seq: int = 0
    offer: HostOffer | None = None
    last_input: float = field(default_factory=time.monotonic)
    off_camera_idle_at: float | None = None
    scene_capture: str = ""
    scene_started: float = 0.0
    scene_frame_deadline: float = 0.0
    scene_task: asyncio.Task | None = None
    scene_observation: tuple | None = None
    visual_labels: tuple[str, ...] | None = None
    visual_at: float = 0.0
    description_task: asyncio.Task | None = None
    scene_description: str = ""
    description_at: float = 0.0
    opening_frame_needed: bool = True
    next_description_at: float = 0
    question_capture_id: str = ""
    question_frame: asyncio.Future | None = None
    question_size: int = 0
    standby_frame: tuple[float, bytes, tuple[str, ...]] | None = None
    preview_analysis: asyncio.Task | None = None
    preview_since: float = 0.0
    preview_blocked: bool = False
    control_lock: asyncio.Lock = field(default_factory=asyncio.Lock)
    auto_enabled: bool = False
    hands_free: bool = False
    hands_free_table: bool = False
    standby_camera: bool = False
    standby: Standby = field(default_factory=Standby)
    scene_standby: bool = False
    start_reason: str = ""
    last_utterance_id: str = ""
    first_until: float = 0.0
    first_prefix: str | None = None  # An empty string means the first cut was heard but yielded no words.
    first_cut_task: asyncio.Task | None = None
    settled_cut_seq: int | None = None


def activity_snapshot(session):
    state = session.activity.snapshot()
    if session.hands_free:
        state["hands_free"] = session.hands_free_table
        if session.hands_free_table:
            state["start_reason"] = session.start_reason
    return state


def note_interaction(session, at):
    if session.off_camera_idle_at is not None:
        session.off_camera_idle_at = max(session.off_camera_idle_at, at + OFF_CAMERA_IDLE_SECONDS)


def note_final_words(session, text, received):
    if (session.off_camera_idle_at is not None and any(char.isalnum() for char in text) and
            (is_followup_text(text[:160]) or closes_conversation(text))):
        note_interaction(session, received)


def activity_expiry(session, now):
    if session.activity.state not in {"active", "paused"}:
        return None
    normal = (session.last_input + ACTIVITY_IDLE_SECONDS, "idle_timeout")
    deadline = session.off_camera_idle_at
    if deadline is None or session.activity.state != "active":
        return normal
    if now >= deadline:
        # Recheck only while real work is in flight. A fresh noise window after the
        # deadline cannot prolong the table, even with a continuously occupied ASR queue.
        if session.reply_task and not session.reply_task.done():
            deadline = now + 0.5
        elif (session.ambient_task and not session.ambient_task.done() and
              session.ambient_received <= deadline):
            deadline = min(now + 0.5, deadline + AMBIENT_ASR_TIMEOUT_SECONDS + REPLY_GRACE_SECONDS)
    return min(normal, (deadline, "off_camera_timeout"))


async def send_json(ws: ServerConnection, event: str, **payload: Any) -> None:
    await ws.send(encode_event(event, **payload))
    DEBUG.publish(ws, {"event": event, **payload})


async def cancel_reply(session: Session) -> int:
    await cancel_first_cut(session)
    session.offer = None
    session.host_turn = None
    session.presence.followup_until = 0.0
    session.first_prefix = None
    session.first_until = 0.0
    session.settled_cut_seq = None
    started = time.perf_counter()
    if session.reply_task is not None:
        session.reply_task.cancel()
        await asyncio.gather(session.reply_task, return_exceptions=True)
        session.reply_task = None
    session.audio.clear()
    return round((time.perf_counter() - started) * 1000)


async def cancel_hint(session: Session) -> None:
    if session.hint_task is not None:
        session.hint_task.cancel()
        await asyncio.gather(session.hint_task, return_exceptions=True)
        session.hint_task = None


async def cancel_ambient(session: Session) -> None:
    await cancel_first_cut(session)
    session.ambient_pending = None
    task, session.ambient_task = session.ambient_task, None
    if task is not None and task is not asyncio.current_task():
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)


async def cancel_first_cut(session):
    task, session.first_cut_task = session.first_cut_task, None
    if task is not None and task is not asyncio.current_task():
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)


def audible_outside_camera(session, reason):
    return (session.hands_free_table and not session.presence.seen_participants and
            reason in {"addressed", "resumed", "opener", "first_utterance", "first_clarification", "natural"})


async def offer_turn(ws, session, text, *, read_aloud=False, reason=None):
    now = time.monotonic()
    if (not session.hosting or session.activity.state != "active" or
            session.state not in {"idle", "interrupted"} or session.presence.muted):
        return
    reason = reason or ("opener" if read_aloud else "addressed")
    if reason == "addressed":
        session.presence.natural_paused = False
    if (session.companion and session.activity.vision_enabled and session.presence.candidate == 0 and
            now - session.presence.sampled_at <= FRAME_GAP_SECONDS and not audible_outside_camera(session, reason)):
        return
    token = secrets.token_hex(8)
    session.offer = HostOffer(token, text, read_aloud, now, reason)
    await send_json(ws, "host.offer", token=token, activity_id=session.activity.activity_id,
                    speech_seq=session.speech_seq, opener=reason == "opener", reason=reason)


async def yield_host(ws, session, reason):
    """A board can still be playing a host turn after the last PCM packet was sent."""
    session.offer = None
    if session.host_turn:
        token, session.host_turn = session.host_turn.token, None
        activity_id = session.activity.activity_id
        task, session.reply_task = session.reply_task, None
        session.state = "idle"
        if task is not None:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)
        await send_json(ws, "host.yield", activity_id=activity_id, token=token, reason=reason)


def solo_scene(session, now):
    return (session.companion and session.activity.state == "active" and
            session.activity.vision_enabled and session.presence.solo(now))


def solo_request(text):
    text = text.strip()
    if (4 <= len(text) <= 160 and
            re.match(r"^(?:请)?(?:你(?:觉得|会不会|能不能|可以|喜欢|知道)|"
                     r"(?:可以|能不能|能)陪我|陪我(?:聊|玩)|给我(?:讲|推荐|出)|帮我(?:选|想|推荐))", text) and
            not re.search(r"(?:觉得|可以|喜欢|知道|能不能|陪我|讲个|推荐|帮我想)[，。！？,.!? ]*$", text)):
        return text
    return None


def direct_conversation(session, now):
    return session.hands_free_table and (solo_scene(session, now) or (
        session.start_reason == "speech" and not session.presence.seen_participants and
        session.presence.candidate in {None, 0, 1}))


def avoids_new_photo(text):
    return bool(re.search(r"刚才|刚刚|上次|之前|刚拍|(?:别|不要|不用|不许|禁止)(?:再|重新)?(?:给我)?(?:拍|看|开摄像头)", text))


def asks_for_photo(text):
    words = re.sub(r"[，。？！、,.?!\s]", "", text)
    if avoids_new_photo(words):
        return False
    return bool(re.search(r"拍(?:一?[张下]|个)?(?:照|照片|相片)|(?:看看|看一眼)(?:我|镜头|桌上|这里|这边|这个|手里)|"
                          r"(?:我|我们)(?:现在|此刻)?在(?:干[啥什]|做[啥什])|"
                          r"(?:我|手里|手上).{0,6}(?:拿着|拿的|拿了).{0,5}(?:什么|啥)|"
                          r"(?:现在|此刻).{0,8}(?:看[到见]|画面里|桌上有).{0,8}(?:什么|啥)", words))


def addressed_request(text):
    # A quoted mention or ordinary table question must not claim the floor.
    match = re.fullmatch(r"\s*(?:你好[，,、 ]*)?破冰小子[，,、：:！! ]*(.{2,160})", text.strip())
    if not match:
        return None
    question = match[1].strip()
    if game_command(question) or asks_for_photo(question):
        return question
    if question.startswith(("说", "刚才说", "刚刚说", "问过", "这个名字")):
        return None
    if re.fullmatch(r"我(?:真的|有点|很|好)?(?:累了?|难过|开心|紧张|孤单|委屈|想哭)[。！!.]*", question):
        return question
    if len(question.strip("，。？！,.?! ")) < 4 or re.search(
            r"(为什么|怎么|请问|帮我们|给我们|因为|然后|但是|如果)[，。？！,.?! ]*$", question):
        return None
    if (re.search(r"什么|怎么|为什么|哪|几个人|几张脸|多少人|几人在|能否|能不能|可不可以|吗[？?。！!]*$|请|推荐|给我们|帮我们|换个话题", question)
            or re.match(r"^我(?:今天|昨天|这几天|最近|刚刚|小时候|有点|觉得|感觉|想跟你|想和你|好像|其实|很)", question)):
        return question
    return None


def conversation_request(session, text, now, first=False):
    if closes_conversation(text):
        return None
    if addressed := addressed_request(text):
        return "addressed", addressed
    if is_followup_text(text):
        if first:
            return "first_utterance", text.strip()
        if direct_conversation(session, now) and not session.presence.natural_paused:
            return "natural", text.strip()
    if solo_scene(session, now):
        if question := solo_request(text):
            return "solo_request", question
        if now < session.presence.followup_until and is_followup_text(text):
            return "followup", text.strip()
    return None


async def answer_final(ws, session, activity, activity_id, text, speech_seq, received, *,
                       first, first_unclear, max_age, grace_passed=False):
    control = (providers.spoken_control(text, direct=direct_conversation(session, time.monotonic()))
               if session.companion and not first_unclear else None)
    if control == "end":
        async with session.control_lock:
            if (session.activity is activity and activity.activity_id == activity_id and
                    speech_seq == session.speech_seq):
                await end_activity(ws, session, "voice_end")
        return
    mode = {"quiet": "quiet", "resume": "talk"}.get(control)
    if mode:
        session.presence.muted = mode == "quiet"
        session.presence.natural_paused = mode == "quiet"
        session.presence.followup_until = 0.0
        session.presence.welcome_at = session.presence.last_conversation = None
        if mode == "quiet":
            await yield_host(ws, session, "voice_quiet")
        await send_json(ws, "host.mode", mode=mode, activity_id=activity_id)
    if mode == "talk":
        await offer_turn(ws, session, "我在，接着聊吧。", read_aloud=True, reason="resumed")
    elif not mode and not session.presence.muted:
        now = time.monotonic()
        if first_unclear:
            if not grace_passed:
                await asyncio.sleep(REPLY_GRACE_SECONDS)
            if (session.activity is activity and activity.activity_id == activity_id and
                    session.speech_seq == speech_seq and session.ambient_pending is None and
                    session.offer is None and session.host_turn is None and
                    time.monotonic() - received <= max_age):
                await offer_turn(ws, session, "嗨，我在。刚才那句没听清，可以再说一遍吗？",
                                 read_aloud=True, reason="first_clarification")
        elif (solo_scene(session, now) or session.start_reason == "speech") and closes_conversation(text):
            session.presence.natural_paused = True
            session.presence.followup_until = 0.0
            session.presence.last_conversation = session.presence.welcome_at = None
        elif request := conversation_request(session, text, now, first):
            if not grace_passed:
                await asyncio.sleep(REPLY_GRACE_SECONDS)
            if (session.activity is activity and activity.activity_id == activity_id and
                    session.speech_seq == speech_seq and session.ambient_pending is None
                    and time.monotonic() - received <= max_age
                    and conversation_request(session, text, time.monotonic(), first) == request):
                reason, question = request
                await offer_turn(ws, session, question, reason=reason)
        elif session.companion and is_followup_text(text):
            session.presence.last_conversation = received


async def finish_quiet_first_cut(ws, session, activity, activity_id, seq, received, deadline):
    """The board trims trailing silence, so a full first buffer can be its last packet."""
    try:
        await asyncio.sleep(max(0, deadline - time.monotonic()))
        if (session.first_cut_task is not asyncio.current_task() or session.activity is not activity or
                activity.state != "active" or activity.activity_id != activity_id or
                session.state not in {"idle", "interrupted"} or session.speech_seq != seq or
                session.ambient_pending is not None or
                (session.ambient_task is not None and not session.ambient_task.done()) or
                session.offer is not None or session.host_turn is not None or session.first_prefix is None):
            return
        text, session.first_prefix = session.first_prefix, None
        session.first_until = 0
        session.settled_cut_seq = seq
        note_final_words(session, text, received)
        await answer_final(ws, session, activity, activity_id, text, seq, received,
                           first=True, first_unclear=not text.strip(), grace_passed=True,
                           max_age=AMBIENT_ASR_TIMEOUT_SECONDS + REPLY_GRACE_SECONDS)
    except (ConnectionError, ConnectionClosed):
        return
    finally:
        if session.first_cut_task is asyncio.current_task():
            session.first_cut_task = None


async def run_ambient(ws: ServerConnection, session: Session, job: SpeechWindow) -> None:
    activity = session.activity
    activity_id = activity.activity_id
    while job is not None:
        pcm, kind, speech_seq, received = job
        session.ambient_received = received
        started = time.perf_counter()
        try:
            async with asyncio.timeout(AMBIENT_ASR_TIMEOUT_SECONDS):
                if session.mock:
                    text = "这是同桌聊天的 Mock 转写。"
                else:
                    text = await make_asr_provider(load_api_key()).transcribe(pcm)
            if (session.activity is not activity or activity.state != "active" or
                    activity.activity_id != activity_id):
                return
            if kind != "partial":
                activity.remember_ambient(text)
            if kind == "final":
                note_final_words(session, text, received)
            await send_json(ws, "ambient.partial" if kind == "partial" else "ambient.final",
                            boundary=kind, text=text.strip()[:500],
                            asr_ms=round((time.perf_counter() - started) * 1000),
                            audio_ms=len(pcm) * 1000 // 32000,
                            ambient_segments=len(activity.ambient))
            first = received < session.first_until and (speech_seq == 0 or session.first_prefix is not None)
            if first and kind == "cut":
                # The first pre-roll may reach four seconds mid-sentence. Wait for a natural boundary.
                session.first_prefix = ((session.first_prefix or "") + text.strip())[-1000:]
                session.first_until = time.monotonic() + 15
                if speech_seq == session.speech_seq and session.ambient_pending is None:
                    deadline = max(received + FIRST_CUT_QUIET_SECONDS, time.monotonic() + REPLY_GRACE_SECONDS)
                    session.first_cut_task = asyncio.create_task(finish_quiet_first_cut(
                        ws, session, activity, activity_id, speech_seq, received, deadline))
            first_unclear = first and kind == "final" and not text.strip()
            if first and kind == "final":
                text = (session.first_prefix or "") + text.strip()
                session.first_prefix = None
                session.first_until = 0
            max_age = AMBIENT_ASR_TIMEOUT_SECONDS + REPLY_GRACE_SECONDS if first else 8
            if (kind == "final" and speech_seq == session.speech_seq and
                    session.ambient_pending is None and time.monotonic() - received <= max_age):
                await answer_final(ws, session, activity, activity_id, text, speech_seq, received,
                                   first=first, first_unclear=first_unclear, max_age=max_age)
        except asyncio.CancelledError:
            raise
        except Exception as exc:
            code = "asr_timeout" if isinstance(exc, TimeoutError) else "asr_failed"
            await send_json(ws, "ambient.error", code=code)
        job, session.ambient_pending = session.ambient_pending, None


async def accept_ambient(ws: ServerConnection, session: Session, packet: bytes) -> None:
    if session.activity.state != "active" or session.state not in {"idle", "interrupted"}:
        return
    if len(packet) < 40 or packet[8:40] != session.activity.activity_id.encode("ascii"):
        return
    kind, seq = "final", session.speech_seq
    if packet.startswith(WINDOW_MAGIC):
        if len(packet) < 45 or packet[44] > 2:
            await send_json(ws, "ambient.error", code="invalid_window")
            return
        seq = int.from_bytes(packet[40:44], "big")
        # A delayed copy of the already settled window must not prompt a second answer.
        if seq == session.settled_cut_seq:
            return
        kind = ("final", "partial", "cut")[packet[44]]
        pcm = packet[45:]
    else:
        pcm = packet[40:]
    if not 12800 <= len(pcm) <= MAX_AMBIENT_BYTES or len(pcm) % 2:
        await send_json(ws, "ambient.error", code="invalid_audio")
        return
    await cancel_first_cut(session)
    await cancel_hint(session)
    session.last_input = time.monotonic()
    if session.companion and seq == session.speech_seq:
        # An unfinished or truncated utterance can continue into the next window.
        session.presence.quiet_after = session.last_input + (2 if kind == "final" else 9)
    job = SpeechWindow(pcm, kind, seq, time.monotonic())
    if session.ambient_task is not None and not session.ambient_task.done():
        if session.ambient_pending is not None:
            if session.ambient_pending.boundary != "partial":
                if kind == "partial":
                    return
                await send_json(ws, "ambient.gap", code="asr_backlog")
        session.ambient_pending = job
    else:
        session.ambient_task = asyncio.create_task(run_ambient(ws, session, job))


def visual_enabled(session):
    if session.activity.state == "active":
        return session.activity.vision_enabled
    return session.activity.state in {"none", "ended"} and session.standby_camera


def reset_description(session):
    if session.description_task:
        session.description_task.cancel()
    session.description_task = None
    session.scene_description = ""
    session.opening_frame_needed = True


def describe_event(session, jpeg, reason, at, labels):
    if session.mock or not visual_enabled(session):
        return
    if reason != "periodic":
        reset_description(session)
    session.next_description_at = at + SCENE_REFRESH_SECONDS
    session.opening_frame_needed = False

    async def analyze():
        try:
            async with asyncio.timeout(12):
                description, delay = await providers.describe_scene(jpeg, labels=labels)
            if session.description_task is asyncio.current_task():
                session.scene_description = description
                session.description_at = at
                session.next_description_at = at + delay
                LOG.info("scene description ready event=%s next_seconds=%d", reason, delay)
        except Exception as exc:
            LOG.warning("scene description unavailable event=%s (%s)", reason, type(exc).__name__)

    session.description_task = asyncio.create_task(analyze())


def forget_visual(session):
    reset_description(session)
    if session.question_frame and not session.question_frame.done():
        session.question_frame.set_result(("disabled", None))
    session.standby_frame = None
    session.visual_labels = None
    session.visual_at = 0.0
    session.preview_since = time.monotonic()
    if session.preview_analysis:
        session.preview_analysis.cancel()
        session.preview_analysis = None


def describe_sample(session, jpeg, change, at, labels):
    if session.question_frame is not None:
        return
    if session.opening_frame_needed or change == "joined" or at >= session.next_description_at:
        reason = "joined" if change == "joined" else ("start" if session.opening_frame_needed else "periodic")
        describe_event(session, jpeg, reason, at, labels)


async def answer_from_camera(ws, session, question):
    disabled = "摄像头观察还没开启，开启后我就能帮你看。"
    if not visual_enabled(session):
        return disabled
    generation = session.preview_since
    try:
        async with asyncio.timeout(12):
            while True:
                if generation != session.preview_since or not visual_enabled(session):
                    return disabled
                session.question_capture_id = secrets.token_hex(16)
                session.question_size = 0
                session.question_frame = asyncio.get_running_loop().create_future()
                await send_json(ws, "camera.capture", capture_id=session.question_capture_id,
                                activity_id=session.activity.activity_id, consent=True, visual_question=True)
                status, jpeg = await session.question_frame
                if status != "busy":
                    break
                await asyncio.sleep(0.4)
        if generation != session.preview_since or not visual_enabled(session):
            return disabled
        if not jpeg:
            return "这次没拍到新画面，请检查摄像头，再让我看一眼。"
        at = time.monotonic()
        async with asyncio.timeout(12):
            labels = await asyncio.to_thread(scene_expressions, jpeg)
            if generation != session.preview_since or not visual_enabled(session):
                return disabled
            activity = session.activity
            active = activity.state == "active"
            context = activity.context(question) if active else ""
            previous = previous_scene_note(session, at)
            answer, observation = await providers.answer_visual_question(
                jpeg, question, labels=labels, history=list(activity.history) if active else [],
                context="\n".join(filter(None, (context, previous))))
        if generation != session.preview_since or not visual_enabled(session):
            return disabled
        reset_description(session)
        session.opening_frame_needed = not observation
        session.scene_description, session.description_at = observation, at
        session.next_description_at = at + SCENE_REFRESH_SECONDS
        LOG.info("scene description ready event=visual_question")
        return answer
    except TimeoutError:
        return "这次没能及时看清新画面，可以让我再看一次。"
    except Exception as exc:
        LOG.warning("visual question failed (%s)", type(exc).__name__)
        return "这次读取新画面失败了，可以让我再看一次。"
    finally:
        session.question_frame = None
        session.question_capture_id = ""


def note_visual(session, labels, at):
    if at >= session.visual_at:
        session.visual_labels, session.visual_at = labels, at


def preview_allowed(session):
    return (session.activity.state != "paused" and not session.preview_blocked and
            (not session.hands_free or session.standby_camera))


def previous_scene_note(session, now):
    if visual_enabled(session) and session.scene_description:
        age = int(now - session.description_at)
        return (f"本场较早的现场快照（约{age}秒前），只作聊天背景，现场可能已变化。"
                "相关时自然引用，以最新的人数观察和发言为准。场景描述：" +
                json.dumps(session.scene_description, ensure_ascii=False) + "\n")
    return ""


def model_context(session, query="", ws=None):
    active = session.activity.state == "active"
    context = session.activity.context(query) + "\n" if active else ""
    now = time.monotonic()
    context += previous_scene_note(session, now)
    labels = session.visual_labels if visual_enabled(session) else None
    at = session.visual_at if labels is not None else 0
    preview = DEBUG.shared_preview(ws) if preview_allowed(session) else None
    if preview and preview[0] >= max(at, session.preview_since):
        at, labels = preview
    if labels is None and not visual_enabled(session):
        return context + "本轮镜头观察已关闭，当前人数和表情未知。"
    if labels is None or now - at > FRAME_GAP_SECONDS:
        if solo_scene(session, now):
            return context + "最近的画面只看到一人，表情不确定。"
        return context + "本轮没有近期可用的画面，当前人数和表情未知。"
    context += f"本轮摄像头观察（约{int(now - at)}秒前）：画面中可见人脸 {len(labels)} 张。"
    if labels:
        context += "可见面部表情估计：" + "、".join(f"{label} {n} 张" for label, n in Counter(labels).items()) + "。"
        if len(labels) == 1:
            context += "画面只看到一人，用“你”回应。"
    else:
        context += "画面内未检测到人脸，表情未知，镜头外仍可能有人说话。"
    return context + "人数和表情问题按本轮观察回答。表情仅描述可见线索，不认人，不推断真实心情。"


async def conversation_context(session, ws, query=""):
    task = session.description_task
    if task and not task.done():
        # The vision request has its own deadline. Cancelling a chat turn must
        # not cancel scene analysis that subsequent turns can still use.
        await asyncio.wait({task})
    return model_context(session, query, ws)


async def generate_hint(session: Session, ws=None) -> str:
    prompt = (
        "现在轮到你主动接一句。像坐在同桌的朋友，说一句能直接念出来的口语，通常十到三十个字。"
        "顺着最近听清的一句，挑一个还没聊完的具体细节往下接。可以随口感叹，也可以只问一个好接的小问题。"
        "比如刚聊到露营时锅底烧糊了，可以问‘那顿饭最后吃上了吗？’；别把示例用到无关的话题上。"
        "别重复已经给过的答案或问过的问题，别切回预设活动主题，也别用采访、主持或出题的口吻。"
        "转写零碎时不要编细节。有人明确想结束、想安静，或只剩听不清的碎词时，只输出【略过】。"
        "别宣布冷场、点评表情、点名或追问隐私。只输出要说的原话，不写标签和解释。"
    )
    if session.mock:
        return "最近有没有一件让你觉得有趣的小事？"
    response = ""
    provider = make_llm_provider()
    context = await conversation_context(session, ws)
    if session.presence.last_lull_topic:
        context += "\n上次主动接话已经说过：" + session.presence.last_lull_topic
    async for delta in provider.reply(prompt, history=list(session.activity.history), context=context):
        response += delta
        if len(response) > 80:
            return ""
    line = response.strip().strip("“”\"").strip()
    if "【略过】" in line or "\n" in line or line == session.presence.last_lull_topic:
        return ""
    return line


async def run_hint(ws: ServerConnection, session: Session, silence_ms: int,
                   request_id: int | None = None) -> None:
    correlation = {} if request_id is None else {"request_id": request_id}
    try:
        async with asyncio.timeout(HINT_TIMEOUT_SECONDS):
            if session.ambient_task is not None:
                await asyncio.shield(session.ambient_task)
            suggestion = await generate_hint(session, ws)
            if not suggestion:
                await send_json(ws, "hint.error", code="empty_hint", **correlation)
                return
            await send_json(ws, "hint.suggestion", text=suggestion[:200], silence_ms=silence_ms,
                             spoken=False, **correlation)
    except asyncio.CancelledError:
        raise
    except TimeoutError:
        await send_json(ws, "hint.error", code="hint_timeout", **correlation)
    except Exception as exc:
        LOG.warning("hint failed (%s)", type(exc).__name__)
        await send_json(ws, "hint.error", code="hint_failed", **correlation)
    finally:
        session.hint_task = None


async def run_reply(ws: ServerConnection, session: Session, pcm: bytes, *,
                    transcript: str | None = None, opener: str | None = None) -> None:
    started = time.perf_counter()
    stage_started = started
    timings = {}
    outcome = "ok"
    audio_bytes = 0
    encoded_bytes = 0
    stage = "asr"
    presence = session.presence
    audience = presence.audience_revision if solo_scene(session, time.monotonic()) else None
    presence.followup_until = 0.0

    async def progress(name):
        nonlocal stage, stage_started
        stage = name
        stage_started = time.perf_counter()
        await send_json(ws, "reply.stage", stage=name,
                        elapsed_ms=round((stage_started - started) * 1000))

    try:
        async with asyncio.timeout(REPLY_TIMEOUT_SECONDS):
            await send_json(ws, "session.state", state="thinking")
            if transcript is None and opener is None:
                await progress("asr")
            if transcript is not None or opener is not None:
                recognized = transcript or ""
            elif session.mock:
                recognized = "这是一次 Mock 语音输入。"
            else:
                recognized = await make_asr_provider(load_api_key()).transcribe(pcm)
            if transcript is None and opener is None:
                timings["asr"] = round((time.perf_counter() - stage_started) * 1000)
            if opener is None:
                await send_json(ws, "asr.final", text=recognized)
            if opener is None and not recognized.strip():
                outcome = "no_speech"
                await send_json(ws, "error", code="no_speech")
                return

            command = game_command(recognized) if opener is None else None
            updated_game = None
            if command and command[0] == "guess" and not session.activity.games.clues_given:
                command = None
            if opener is None and not command:
                await progress("llm")
            if opener is not None:
                response = opener
                if session.host_turn and session.host_turn.reason == "conversation_lull":
                    await progress("llm")
                    try:
                        async with asyncio.timeout(6):
                            response = await generate_hint(session, ws)
                    except Exception as exc:
                        LOG.info("Skipping lull topic (%s)", type(exc).__name__)
                        response = ""
                    timings["llm"] = round((time.perf_counter() - stage_started) * 1000)
                    if not response:
                        session.host_turn = None
                        outcome = "skipped"
                        return
                await send_json(ws, "host.topic", text=response)
            elif command:
                if session.activity.state == "active":
                    updated_game, response = play(session.activity.games, session.activity.theme, command)
                else:
                    response = "短按 K2 加入这桌，就可以一起玩了。"
                await send_json(ws, "host.topic", text=response)
            elif session.mock:
                response = "欢迎来到破冰小子。今天想聊聊什么主题？"
                timings["llm_first"] = round((time.perf_counter() - stage_started) * 1000)
                await send_json(ws, "llm.delta", text=response)
            elif asks_for_photo(recognized):
                response = await answer_from_camera(ws, session, recognized)
                timings["llm_first"] = round((time.perf_counter() - stage_started) * 1000)
                await send_json(ws, "llm.delta", text=response)
            else:
                response = ""
                provider = make_llm_provider()
                options = {}
                if type(provider) is providers.CompatibleChatProvider and visual_enabled(session) and not avoids_new_photo(recognized):
                    options["look_now"] = lambda: answer_from_camera(ws, session, recognized)
                reply = provider.reply(recognized, history=list(session.activity.history),
                                       context=await conversation_context(session, ws, recognized), **options)
                async for delta in reply:
                    if delta.strip() and "llm_first" not in timings:
                        timings["llm_first"] = round((time.perf_counter() - stage_started) * 1000)
                    response += delta
                    await send_json(ws, "llm.delta", text=delta)
            if opener is None and not command:
                timings["llm"] = round((time.perf_counter() - stage_started) * 1000)
            if not response.strip():
                outcome = "empty_reply"
                await send_json(ws, "error", code="empty_reply")
                return

            await progress("tts")
            if session.mock:
                await asyncio.sleep(0.05)
                audio = bytes(3200 * 3)
            else:
                audio = await synthesize_with_fallback(response)
            timings["tts"] = round((time.perf_counter() - stage_started) * 1000)
            if not audio or len(audio) % 2 or len(audio) > MAX_TTS_BYTES:
                raise ValueError("Invalid PCM16 audio")
            audio_bytes = len(audio)
            await progress("sending")
            codec = "ima_adpcm" if session.tts_adpcm else "pcm_s16le"
            await send_json(ws, "tts.start", sample_rate=24000, format=codec)
            for index, (packet, metadata) in enumerate(tts_packets(audio, session.tts_adpcm)):
                await send_json(
                    ws, "tts.audio", index=index,
                    audio=base64.b64encode(packet).decode("ascii"),
                    sample_rate=24000, format=codec, **metadata,
                )
                encoded_bytes += len(packet)
                await asyncio.sleep(0)  # Allow control messages to cancel a long reply.
            await send_json(ws, "tts.end")
            if session.activity.state == "active" and opener is not None:
                session.activity.last_proactive_line = response
            if session.host_turn and session.host_turn.reason == "conversation_lull":
                presence.last_lull_topic = response
            timings["send"] = round((time.perf_counter() - stage_started) * 1000)
            if session.activity.state == "active" and opener is None:
                if updated_game is not None:
                    session.activity.games = updated_game
                session.activity.remember(recognized, response)
                finished = time.monotonic()
                note_interaction(session, finished + len(audio) / 48000)
                if (session.presence is presence and audience == presence.audience_revision and
                        not presence.muted and solo_scene(session, finished) and is_followup_text(recognized)):
                    # The device starts local playback on tts.end (24 kHz, 16-bit mono).
                    presence.followup_until = finished + len(audio) / 48000 + FOLLOWUP_SECONDS
                await send_json(ws, "activity.state", **activity_snapshot(session))
    except asyncio.CancelledError:
        outcome = "cancelled"
        raise
    except TimeoutError:
        outcome = "reply_timeout"
        await send_json(ws, "error", code="reply_timeout")
    except Exception as exc:
        # Provider exception strings can contain request details. Never log them.
        LOG.warning("%s failed (%s)", stage, type(exc).__name__)
        outcome = f"{stage}_failed"
        await send_json(ws, "error", code=f"{stage}_failed")
    finally:
        timings.setdefault(stage if stage != "sending" else "send",
                           round((time.perf_counter() - stage_started) * 1000))
        timings["total"] = round((time.perf_counter() - started) * 1000)
        LOG.info("reply connection=%x turn=%d outcome=%s timings_ms=%s audio_bytes=%d encoded_bytes=%d",
                 id(session), session.turn, outcome, json.dumps(timings), audio_bytes, encoded_bytes)
        if not asyncio.current_task().cancelling():
            await send_json(ws, "reply.metrics", outcome=outcome, timings_ms=timings,
                            audio_bytes=audio_bytes, encoded_bytes=encoded_bytes)
            session.state = "idle"
            await send_json(ws, "session.state", state="idle")


async def append_audio(ws: ServerConnection, session: Session, pcm: bytes) -> None:
    if session.state != "listening":
        await send_json(ws, "error", code="invalid_state", expected="listening")
    elif len(session.audio) + len(pcm) > MAX_CAPTURE_BYTES:
        session.audio.clear()
        session.state = "idle"
        await send_json(ws, "error", code="audio_too_long")
        await send_json(ws, "session.state", state="idle")
    else:
        session.audio.extend(pcm)


def clear_scene(session):
    session.scene_capture = ""
    session.scene_frame_deadline = 0.0
    session.scene_standby = False
    session.scene_observation = None
    if session.scene_task:
        if session.scene_task is not asyncio.current_task():
            session.scene_task.cancel()
        session.scene_task = None


async def start_activity(ws, session, activity, *, reason="", trigger_id=""):
    await cancel_reply(session)
    await cancel_hint(session)
    await cancel_ambient(session)
    clear_scene(session)
    if not reason or not session.standby_camera:
        forget_visual(session)
    else:
        reset_description(session)
    session.activity.end()
    session.activity = activity
    session.start_reason = reason
    session.hands_free_table = bool(reason)
    seen = session.standby.observers
    now = time.monotonic()
    if reason:
        activity.vision_enabled = session.standby_camera
    standby_frame, session.standby_frame = session.standby_frame, None
    if reason and standby_frame and now - standby_frame[0] <= FRAME_GAP_SECONDS:
        describe_event(session, standby_frame[1], "start", standby_frame[0], standby_frame[2])
    if (reason and activity.vision_enabled and seen.stable == seen.candidate and
            seen.stable and now - seen.sampled_at <= FRAME_GAP_SECONDS):
        activity.visible_faces, activity.observed_at = seen.stable, seen.sampled_at
        session.presence = seen
    else:
        session.presence = Presence()
    session.standby = Standby()
    session.speech_seq = 0
    session.last_input = now
    session.off_camera_idle_at = (now + OFF_CAMERA_IDLE_SECONDS
                                  if reason == "speech" and not session.presence.seen_participants else None)
    session.state = "idle"
    trigger = {}
    if reason:
        key = "utterance_id" if reason == "speech" else "capture_id"
        trigger = {key: trigger_id}
    if reason == "speech":
        session.last_utterance_id = trigger_id
        session.first_until = now + 15
    await send_json(ws, "activity.state", **activity_snapshot(session), **trigger)
    if reason == "speech":
        return  # The board sends the actual first utterance under the new activity ID.
    opener = "嗨，今天过得怎么样？" if reason == "presence" else activity.snapshot()["opener"]
    await offer_turn(ws, session, opener, read_aloud=True)


async def end_activity(ws, session, reason):
    await cancel_reply(session)
    await cancel_hint(session)
    await cancel_ambient(session)
    clear_scene(session)
    forget_visual(session)
    session.activity.end()
    session.hands_free_table = False
    session.start_reason = ""
    session.off_camera_idle_at = None
    session.presence = Presence()
    # Leaving on purpose must not prompt the same people to rejoin four seconds later.
    session.standby = Standby(wait_empty=reason not in {"empty_table", "off_camera_timeout"},
                              voice_after=time.monotonic() + (3 if reason == "empty_table" else 30))
    session.state = "idle"
    session.last_input = time.monotonic()
    await send_json(ws, "activity.state", reason=reason, **activity_snapshot(session))


async def standby_voice(ws, session, request):
    if (not session.hands_free or session.activity.state not in {"none", "ended"} or
            session.state not in {"connected", "idle", "interrupted"}):
        return
    ident = request.get("utterance_id")
    duration, voiced, rms = (request.get(key) for key in ("duration_ms", "voiced_ms", "peak_rms"))
    if (not isinstance(ident, str) or not re.fullmatch("[0-9a-f]{16}", ident) or
            ident == session.last_utterance_id or not all(type(v) is int for v in (duration, voiced, rms)) or
            not (0 <= voiced <= duration <= 8000 and 0 <= rms <= 32768)):
        return
    standby = session.standby
    seen = standby.observers
    now = time.monotonic()
    same_group = (standby.wait_empty and seen.stable and seen.sampled_at is not None and
                  now - seen.sampled_at <= FRAME_GAP_SECONDS)
    enough = duration >= 600 and voiced >= 400 and (voiced >= 800 or voiced * 2 >= duration) and rms >= 40
    allowed = enough and now >= standby.voice_after and not same_group
    DEBUG.publish(ws, {"event":"standby.voice", "duration_ms":duration, "voiced_ms":voiced,
                       "peak_rms":rms, "started":bool(allowed)})
    if allowed:
        activity = Activity.from_request({"consent": True, "scene":"social", "theme":"general"})
        await start_activity(ws, session, activity, reason="speech", trigger_id=ident)


async def update_presence(ws, session, capture_id, labels, now, jpeg, at):
    activity, presence = session.activity, session.presence
    count = len(labels)
    change = presence.observe(count, now)
    describe_sample(session, jpeg, change, at, labels)
    if presence.seen_participants:
        session.off_camera_idle_at = None
    await send_json(ws, "scene.updated", capture_id=capture_id, activity_id=activity.activity_id,
                    visible_faces=count, stable_faces=presence.stable, occupancy=occupancy(presence.stable),
                    change=change)
    if session.scene_capture != capture_id or session.activity is not activity:
        return
    if (count != presence.stable or count == 0) and session.offer and not audible_outside_camera(session, session.offer.reason):
        # A pending offer can no longer rely on its original audience.
        session.offer = None
    if (count != 1 and session.host_turn and session.host_turn.reason in {"solo_request", "followup", "natural"}
            and not audible_outside_camera(session, session.host_turn.reason)):
        await yield_host(ws, session, "audience_changed")
    empty_baseline = change == "baseline" and count == 0 and (not session.hands_free_table or presence.seen_participants)
    if change == "left" or empty_baseline:
        await yield_host(ws, session, "table_empty" if count == 0 else "participant_left")
        if session.activity is not activity or session.scene_capture != capture_id:
            return
        if count == 0:
            # A different table must join and grant capture again.
            await end_activity(ws, session, "empty_table")
        return
    if (session.state not in {"idle", "interrupted"} or
            (session.ambient_task is not None and not session.ambient_task.done()) or
            (session.offer and now - session.offer.created <= 5)):
        return
    line = presence.automatic_line(activity.scene, now)
    if line:
        reason, text = line
        await offer_turn(ws, session, text, reason=reason, read_aloud=True)


async def inspect_snapshot(ws, session, capture_id, jpeg):
    try:
        at = time.monotonic()
        if session.scene_standby or session.activity.state == "active":
            labels = await asyncio.to_thread(scene_expressions, jpeg)
            count = len(labels)
        else:
            count = await asyncio.to_thread(visible_faces, jpeg)
        # Commit the observation atomically with respect to a new table, pause, or manual turn.
        async with session.control_lock:
            now = time.monotonic()
            if session.scene_capture != capture_id or now - session.scene_started > SCENE_TIMEOUT_SECONDS:
                return
            if session.scene_standby:
                if not session.hands_free or not session.standby_camera:
                    return
                note_visual(session, labels, at)
                session.standby_frame = (at, jpeg, labels)
                standby = session.standby
                change, arrived = standby.observe(count, now)
                await send_json(ws, "scene.updated", capture_id=capture_id, standby=True, visible_faces=count,
                                stable_faces=standby.observers.stable, occupancy=occupancy(standby.observers.stable),
                                change=change)
                if arrived:
                    activity = Activity.from_request({"consent": True, "scene":"pair" if count == 2 else "social",
                                                      "theme":"general"})
                    await start_activity(ws, session, activity, reason="presence", trigger_id=capture_id)
                return
            if session.activity.state == "active":
                if session.activity.vision_enabled:
                    note_visual(session, labels, at)
                    session.activity.visible_faces = count
                    session.activity.observed_at = now
                    if session.companion:
                        await update_presence(ws, session, capture_id, labels, now, jpeg, at)
                    else:
                        change = session.presence.observe(count, now)
                        describe_sample(session, jpeg, change, at, labels)
                        await send_json(ws, "scene.updated", capture_id=capture_id)
                return
            mode = "pair" if count == 2 else "social"
            session.scene_observation = (capture_id, count, mode, now)
            await send_json(ws, "scene.suggestion", capture_id=capture_id, visible_faces=count, scene=mode)
    except Exception as exc:
        LOG.warning("scene analysis failed (%s)", type(exc).__name__)
        await send_json(ws, "scene.error", capture_id=capture_id, code="vision_unavailable")
    finally:
        if session.scene_capture == capture_id:
            session.scene_capture = ""


async def inspect_preview(owner, token, jpeg, at):
    try:
        labels = await asyncio.to_thread(scene_expressions, jpeg)
        if owner.chat_preview is token:
            owner.observation = at, labels
    except Exception as exc:
        LOG.debug("Preview analysis unavailable (%s)", type(exc).__name__)


async def handle_message(ws: ServerConnection, session: Session, message: str | bytes) -> None:
    async with session.control_lock:
        await handle_device_message(ws, session, message)


async def handle_device_message(ws: ServerConnection, session: Session, message: str | bytes) -> None:
    if isinstance(message, bytes):
        if message.startswith(CAMERA_MAGIC):
            if session.question_frame is not None and message[8:40] == session.question_capture_id.encode("ascii"):
                jpeg = message[40:]
                if not session.question_frame.done():
                    valid = (4 <= len(jpeg) == session.question_size <= MAX_CAMERA_BYTES and
                             jpeg.startswith(b"\xff\xd8") and jpeg.endswith(b"\xff\xd9"))
                    if valid and visual_enabled(session):
                        DEBUG.preview_scene(ws, jpeg)
                    session.question_frame.set_result(("received", jpeg if valid else None))
            elif session.scene_capture and message[8:40] == session.scene_capture.encode("ascii"):
                if (session.scene_task is None and 44 <= len(message) <= 40 + MAX_CAMERA_BYTES and
                        time.monotonic() - session.scene_started <= SCENE_TIMEOUT_SECONDS):
                    session.scene_frame_deadline = 0.0
                    DEBUG.preview_scene(ws, message[40:])
                    session.scene_task = asyncio.create_task(inspect_snapshot(
                        ws, session, session.scene_capture, message[40:]))
            else:
                frame = DEBUG.snapshot(ws, message)
                at = time.monotonic()
                if (frame and preview_allowed(session) and
                        (not session.preview_analysis or session.preview_analysis.done())):
                    jpeg, owner = frame
                    if not owner.observation or at - owner.observation[0] >= 0.75:
                        session.preview_analysis = asyncio.create_task(inspect_preview(owner, owner.chat_preview, jpeg, at))
        elif message.startswith((AMBIENT_MAGIC, WINDOW_MAGIC)):
            await accept_ambient(ws, session, message)
        elif message.startswith(LEGACY_WAKE_MAGIC):
            return
        else:
            await append_audio(ws, session, message)
        return

    try:
        request = json.loads(message)
    except json.JSONDecodeError:
        await send_json(ws, "error", code="invalid_json")
        return

    if not isinstance(request, dict) or not isinstance(request.get("event"), str):
        await send_json(ws, "error", code="invalid_message")
        return

    event = request.get("event")
    if session.question_frame is not None and request.get("capture_id") == session.question_capture_id:
        if event == "camera.capture.error" and not session.question_frame.done():
            session.question_frame.set_result((request.get("code"), None))
        elif event == "camera.snapshot":
            size = request.get("size")
            session.question_size = size if type(size) is int else 0
        return
    if event == "hands_free.voice":
        await standby_voice(ws, session, request)
        return
    if event == "ambient.gap" and request.get("code") == "upload_backlog":
        await cancel_first_cut(session)
        session.first_prefix = None
        session.first_until = 0
        DEBUG.publish(ws, {"event": "ambient.gap", "code": "upload_backlog"})
        return
    if event == "device.ready":
        forget_visual(session)
        session.tts_adpcm = request.get("tts_ima_v1") is True and audioop is not None
        session.hosting = request.get("hosting_v2") is True and not request.get("text_ui_test")
        session.companion = session.hosting and request.get("companion_v1") is True
        session.hands_free = session.auto_enabled and session.companion and request.get("auto_presence_v1") is True
        session.standby_camera = session.hands_free and request.get("standby_camera") is True
    if event == "hands_free.vision":
        enabled = request.get("enabled")
        if session.hands_free and type(enabled) is bool:
            forget_visual(session)
            if session.scene_standby:
                clear_scene(session)
            session.standby_camera = enabled
            session.preview_blocked = not enabled
            session.standby = Standby(wait_empty=session.standby.wait_empty, voice_after=session.standby.voice_after)
        return
    if event == "scene.cancel":
        if session.scene_capture and session.scene_capture == request.get("capture_id"):
            clear_scene(session)
        return
    if event == "scene.request":
        capture_id = request.get("capture_id")
        active = session.activity.state == "active"
        standby = request.get("standby") is True
        allowed = session.activity.vision_enabled and request.get("activity_id") == session.activity.activity_id
        minimum_interval = (COMPANION_CAPTURE_MIN_SECONDS if session.companion else 60) if active else 20
        if standby:
            minimum_interval = COMPANION_CAPTURE_MIN_SECONDS
        if (not session.hosting or session.activity.state == "paused" or (active and not allowed) or
                (standby and (not session.hands_free or not session.standby_camera or active or
                              session.state not in {"connected", "idle", "interrupted"})) or
                (not active and request.get("activity_id")) or
                request.get("consent") is not True or not isinstance(capture_id, str) or
                not re.fullmatch("[0-9a-f]{32}", capture_id) or
                (session.scene_started and time.monotonic() - session.scene_started < minimum_interval)):
            await send_json(ws, "scene.error", capture_id=capture_id, code="capture_unavailable")
            return
        if active and session.companion:
            # K0 can advance the board's turn counter without another microphone event.
            # Keep an older in-flight snapshot from rolling a newer speech event back.
            seq = request.get("speech_seq")
            if (type(seq) is int and 0 <= seq <= 0xffffffff and
                    0 < (seq - session.speech_seq) % (1 << 32) < (1 << 31)):
                await cancel_first_cut(session)
                session.speech_seq = seq
                session.offer = None
        clear_scene(session)
        session.scene_capture = capture_id
        session.scene_standby = standby
        session.scene_started = time.monotonic()
        await send_json(ws, "scene.capture", capture_id=capture_id)
        return
    if event == "camera.capture.error" and session.scene_capture and request.get("capture_id") == session.scene_capture:
        clear_scene(session)
        await send_json(ws, "scene.error", capture_id=request["capture_id"], code="capture_failed")
        return
    if (event == "camera.snapshot" and session.scene_capture and request.get("capture_id") == session.scene_capture):
        size = request.get("size")
        if (type(size) is int and 4 <= size <= MAX_CAMERA_BYTES and
                not session.scene_frame_deadline and session.scene_task is None):
            session.scene_frame_deadline = min(session.scene_started + SCENE_TIMEOUT_SECONDS,
                                               time.monotonic() + 1.0 + size / 30000)
        return
    if event in {"device.ready", "camera.capture.started", "camera.capture.error", "camera.snapshot"}:
        DEBUG.incoming(ws, request)
        return
    if event == "activity.start":
        try:
            activity = Activity.from_request(request)
        except ValueError as exc:
            await send_json(ws, "activity.error", code=str(exc))
            return
        observation = session.scene_observation
        if (observation and request.get("scene_confirmation") == observation[0] and
                activity.scene == observation[2] and time.monotonic() - observation[3] <= SCENE_MAX_AGE_SECONDS):
            _, activity.visible_faces, _, activity.observed_at = observation
        await start_activity(ws, session, activity)
    elif event == "activity.next":
        if (session.activity.state != "active" or request.get("activity_id") != session.activity.activity_id):
            await send_json(ws, "activity.error", code="invalid_activity_state")
            return
        await cancel_reply(session)
        await cancel_ambient(session)
        await cancel_hint(session)
        session.state = "idle"
        session.last_input = time.monotonic()
        note_interaction(session, session.last_input)
        themes = list(THEMES)
        session.activity.theme = themes[(themes.index(session.activity.theme) + 1) % len(themes)]
        await send_json(ws, "activity.state", **activity_snapshot(session))
        await offer_turn(ws, session, session.activity.snapshot()["opener"], read_aloud=True)
    elif event == "activity.end":
        await end_activity(ws, session, "manual")
    elif event in {"activity.pause", "activity.resume", "activity.get"}:
        if event == "activity.get":
            await send_json(ws, "activity.state", **activity_snapshot(session))
            return
        expected = "paused" if event == "activity.resume" else "active"
        if session.activity.state != expected:
            await send_json(ws, "activity.error", code="invalid_activity_state")
            return
        await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        clear_scene(session)
        forget_visual(session)
        session.presence = Presence(muted=session.presence.muted,
                                    seen_participants=session.presence.seen_participants)
        session.last_input = time.monotonic()
        note_interaction(session, session.last_input)
        session.activity.vision_enabled = False
        session.activity.visible_faces = None
        session.activity.state = "paused" if event == "activity.pause" else "active"
        session.activity.renew_capture_id()
        session.state = "idle"
        await send_json(ws, "activity.state", **activity_snapshot(session))
    elif event == "activity.vision.set":
        enabled = request.get("enabled")
        if (session.activity.state != "active" or type(enabled) is not bool or
                request.get("activity_id") != session.activity.activity_id or
                (enabled and request.get("consent") is not True)):
            await send_json(ws, "activity.error", code="invalid_vision_permission")
            return
        clear_scene(session)
        if enabled != session.activity.vision_enabled:
            forget_visual(session)
            if not enabled and session.companion:
                await yield_host(ws, session, "vision_disabled")
            session.presence = Presence(muted=session.presence.muted, last_spoken=session.presence.last_spoken,
                                        seen_participants=session.presence.seen_participants)
            session.scene_started = 0
        session.activity.vision_enabled = enabled
        session.preview_blocked = not enabled
        if session.hands_free:
            session.standby_camera = enabled
        session.activity.visible_faces = None
        await cancel_hint(session)
        await send_json(ws, "activity.state", **activity_snapshot(session))
    elif event == "activity.hints.set":
        if session.activity.state not in {"active", "paused"} or not isinstance(request.get("enabled"), bool):
            await send_json(ws, "activity.error", code="invalid_hints_permission")
            return
        await cancel_hint(session)
        session.activity.hints_enabled = request["enabled"]
        await send_json(ws, "activity.state", **activity_snapshot(session))
    elif event == "host.accept":
        offer = session.offer
        if offer and request.get("token") == offer.token:
            await cancel_hint(session)
        if (not offer or session.offer is not offer or session.presence.muted or
                request.get("token") != offer.token or time.monotonic() - offer.created > 5
                or request.get("activity_id") != session.activity.activity_id
                or session.activity.state != "active" or session.state not in {"idle", "interrupted"}
                or (offer.reason in {"solo_request", "followup", "natural"} and
                    conversation_request(session, offer.text, time.monotonic()) != (offer.reason, offer.text))):
            await send_json(ws, "host.expired", token=request.get("token"))
            return
        session.offer = None
        session.state = "thinking"
        session.host_turn = offer
        if session.companion:
            session.presence.spoke(offer.reason, time.monotonic())
        session.turn += 1
        await send_json(ws, "session.state", state="listening", session_id=offer.token)
        if session.host_turn is not offer:
            return
        session.reply_task = asyncio.create_task(run_reply(
            ws, session, b"", opener=offer.text if offer.read_aloud else None,
            transcript=None if offer.read_aloud else offer.text))
    elif event == "session.start":
        clear_scene(session)
        if session.activity.state in {"paused", "ended"}:
            await send_json(ws, "activity.error", code="activity_not_active")
            return
        session.last_input = time.monotonic()
        note_interaction(session, session.last_input)
        if session.companion:
            # A requested K0 exchange supersedes an earlier lull or welcome.
            session.presence.spoke("manual", session.last_input)
        if session.activity.state == "none":
            reset_description(session)
            frame, session.standby_frame = session.standby_frame, None
            if frame and session.last_input - frame[0] <= FRAME_GAP_SECONDS:
                describe_event(session, frame[1], "manual_start", frame[0], frame[2])
        cancel_ms = await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        session.turn += 1
        session.state = "listening"
        LOG.info("turn.start connection=%x turn=%d cancel_ms=%d", id(session), session.turn, cancel_ms)
        await send_json(ws, "session.state", state=session.state,
                        session_id=request.get("session_id"), cancel_ms=cancel_ms)
    elif event == "audio.input":
        try:
            pcm = base64.b64decode(request.get("audio", ""), validate=True)
        except (binascii.Error, ValueError, TypeError):
            await send_json(ws, "error", code="invalid_audio")
        else:
            await append_audio(ws, session, pcm)
    elif event == "audio.end":
        if session.state != "listening":
            await send_json(ws, "error", code="invalid_state", expected="listening")
        elif not session.audio:
            await send_json(ws, "error", code="empty_audio")
            session.state = "idle"
            await send_json(ws, "session.state", state="idle")
        elif len(session.audio) % 2:
            session.audio.clear()
            await send_json(ws, "error", code="invalid_audio")
            session.state = "idle"
            await send_json(ws, "session.state", state="idle")
        else:
            pcm = bytes(session.audio)
            session.audio.clear()
            session.state = "thinking"
            session.reply_task = asyncio.create_task(run_reply(ws, session, pcm))
    elif event == "session.interrupt":
        clear_scene(session)
        cancel_ms = await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        session.state = "interrupted"
        source = {"reason": "voice_barge_in"} if request.get("reason") == "voice_barge_in" else {}
        LOG.info("turn.interrupt connection=%x turn=%d cancel_ms=%d source=%s", id(session), session.turn,
                 cancel_ms, source.get("reason", "device"))
        await send_json(ws, "session.state", state=session.state, cancel_ms=cancel_ms, **source)
    elif event == "session.end":
        forget_visual(session)
        session.standby = Standby(wait_empty=True)
        clear_scene(session)
        await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        session.activity.end()
        session.state = "ended"
        await send_json(ws, "session.state", state=session.state)
    elif event == "hint.request":
        silence_ms = request.get("silence_ms")
        request_id = request.get("request_id")
        if request_id is not None and (type(request_id) is not int or not 1 <= request_id <= 0xffffffff):
            await send_json(ws, "hint.error", code="invalid_request_id")
            return
        correlation = {} if request_id is None else {"request_id": request_id}
        if session.activity.state != "active" or not session.activity.hints_enabled:
            await send_json(ws, "hint.error", code="hints_not_enabled", **correlation)
        elif (session.activity.visible_faces == 0 and
              time.monotonic() - session.activity.observed_at <= SCENE_MAX_AGE_SECONDS):
            await send_json(ws, "hint.error", code="no_visible_participants", **correlation)
        elif not isinstance(silence_ms, int) or silence_ms < 0 or silence_ms > 3600000:
            await send_json(ws, "hint.error", code="invalid_silence", **correlation)
        elif (session.reply_task is not None and not session.reply_task.done()) or session.hint_task is not None:
            await send_json(ws, "hint.error", code="busy", **correlation)
        else:
            session.hint_task = asyncio.create_task(run_hint(ws, session, silence_ms, request_id))
    elif event == "hint.dismiss":
        await cancel_hint(session)
    elif event == "ambient.speech":
        if (session.activity.state == "active" and
                request.get("activity_id") == session.activity.activity_id):
            await cancel_first_cut(session)
            if session.companion:
                session.last_input = time.monotonic()
                session.presence.quiet_after = session.last_input + 9
                await yield_host(ws, session, "speech")
            else:
                session.offer = None
            seq = request.get("speech_seq", 0)
            session.speech_seq = seq if type(seq) is int else 0
            await cancel_hint(session)
            await send_json(ws, "ambient.speech")
    else:
        await send_json(ws, "error", code="unknown_event", received_event=event)


async def connection_handler(ws: ServerConnection) -> None:
    session = Session()
    session.mock = os.getenv("ICEBREAKER_MOCK", "1").lower() not in {"0", "false", "no"}
    DEBUG.register(ws, session.mock)
    try:
        setting = os.getenv("ICEBREAKER_HANDS_FREE", "1").strip().lower()
        session.auto_enabled = setting not in {"0", "false", "no", "off"}
        await send_json(ws, "gateway.ready", protocol=1, mock=session.mock, hosting_v2=True, companion_v1=True,
                        hands_free_v1=False, auto_presence_v1=session.auto_enabled,
                        hands_free_status="ready" if session.auto_enabled else "disabled")
        while True:
            deadlines = []
            expiry = activity_expiry(session, time.monotonic())
            if expiry:
                deadlines.append(expiry[0])
            if session.scene_capture:
                deadlines.append(session.scene_frame_deadline or session.scene_started + SCENE_TIMEOUT_SECONDS)
            if session.scene_observation:
                deadlines.append(session.scene_observation[3] + SCENE_MAX_AGE_SECONDS)
            timeout = min(deadlines) - time.monotonic() if deadlines else None
            try:
                message = await asyncio.wait_for(ws.recv(), timeout)
            except TimeoutError:
                now = time.monotonic()
                if ((session.scene_capture and now >= (session.scene_frame_deadline or
                                                      session.scene_started + SCENE_TIMEOUT_SECONDS)) or
                        (session.scene_observation and now >= session.scene_observation[3] + SCENE_MAX_AGE_SECONDS)):
                    expired_id = session.scene_capture or session.scene_observation[0]
                    code = "frame_lost" if session.scene_frame_deadline else "scene_expired"
                    clear_scene(session)
                    await send_json(ws, "scene.error", capture_id=expired_id, code=code)
                async with session.control_lock:
                    now = time.monotonic()
                    expiry = activity_expiry(session, now)
                    if expiry and now >= expiry[0]:
                        await end_activity(ws, session, expiry[1])
                continue
            await handle_message(ws, session, message)
    except ConnectionClosed:
        pass
    finally:
        clear_scene(session)
        forget_visual(session)
        await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        session.activity.end()
        DEBUG.unregister(ws)


async def route_connection(ws: ServerConnection) -> None:
    if ws.request is not None and ws.request.path.split("?", 1)[0] == "/debug":
        await DEBUG.handle_viewer(ws)
    else:
        await connection_handler(ws)


async def run(host: str | list[str], port: int, serial_port: str | None = None) -> None:
    async with serve(route_connection, host, port, process_request=process_request) as listener:
        discovery = [] if serial_port else await start_discovery(listener)
        addresses = [str(sock.getsockname()[0]) for sock in listener.sockets]
        LOG.info("Gateway listening on port %d at %s", port, ", ".join(addresses))
        try:
            if serial_port:
                from serial_gateway import run_serial_gateway
                await run_serial_gateway(serial_port, connection_handler, on_status=DEBUG.usb_status)
            else:
                await asyncio.Future()
        finally:
            for transport in discovery:
                transport.close()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", action="append", help="Listen address. Repeat to bind multiple interfaces.")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--serial-port", help="USB-to-UART port for the board, e.g. COM5.")
    parser.add_argument("--no-hands-free", action="store_true", help="Wait for manual controls before capture.")
    args = parser.parse_args()
    if args.no_hands_free:
        os.environ["ICEBREAKER_HANDS_FREE"] = "0"
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    asyncio.run(run(args.host or "127.0.0.1", args.port, args.serial_port))


if __name__ == "__main__":
    main()
