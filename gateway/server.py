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
import threading
import time
from pathlib import Path
from dataclasses import dataclass, field
from typing import Any
from typing import NamedTuple

from websockets.asyncio.server import ServerConnection, serve
from websockets.exceptions import ConnectionClosed

from providers import (
    BailianAsrProvider,
    BailianLlmProvider,
    SiliconFlowAsrProvider,
    SiliconFlowLlmProvider,
    load_dashscope_api_key,
    synthesize_with_fallback,
)
from activity import Activity, THEMES
from debug_panel import CAMERA_MAGIC, DebugHub, process_request
from scene_vision import visible_faces, warmup as warmup_vision
import emotion as emotion_mod
import trajectory as trajectory_mod

LOG = logging.getLogger("icebreaker.gateway")
_DEFAULT_SF_ASR = SiliconFlowAsrProvider
_DEFAULT_SF_LLM = SiliconFlowLlmProvider
REPLY_TIMEOUT_SECONDS = 120
HINT_TIMEOUT_SECONDS = 30
MAX_CAPTURE_BYTES = 16000 * 2 * 30
MAX_TTS_BYTES = 900 * 1024
AMBIENT_MAGIC = b"IBAMBI1\x00"
WINDOW_MAGIC = b"IBAMBI2\x00"
ACTIVITY_IDLE_SECONDS = 15 * 60
SCENE_TIMEOUT_SECONDS = 20
SCENE_MAX_AGE_SECONDS = 120
REPLY_GRACE_SECONDS = 0.7
MAX_AMBIENT_BYTES = 16000 * 2 * 8
AMBIENT_ASR_TIMEOUT_SECONDS = 20
DEBUG = DebugHub()


def _combined_hint(frame, state) -> str:
    """把单轮情绪提示 + 跨轮社交状态提示合成一段给 LLM 的上下文。"""
    parts = []
    if frame is not None:
        parts.append(frame.prompt_hint())
    if state is not None:
        parts.append(state.prompt_hint())
    return "\n".join(p for p in parts if p)


def _provider_name() -> str:
    return os.getenv("ICEBREAKER_PROVIDER", "bailian").strip().lower() or "bailian"


def _load_siliconflow_api_key() -> str:
    key = os.getenv("SILICONFLOW_API_KEY")
    if key:
        return key
    api_file = Path(__file__).resolve().parent.parent / "API.txt"
    if not api_file.exists():
        return ""
    for line in api_file.read_text(encoding="utf-8").splitlines():
        if "siliconflow" in line.lower():
            for separator in ("：", ":"):
                if separator in line:
                    return line.split(separator, 1)[1].strip()
    return ""


def load_api_key() -> str:
    if _provider_name() != "siliconflow":
        key = load_dashscope_api_key()
        if key:
            return key
    return _load_siliconflow_api_key()


def _create_asr_provider():
    if SiliconFlowAsrProvider is not _DEFAULT_SF_ASR or _provider_name() == "siliconflow":
        return SiliconFlowAsrProvider(
            load_api_key(),
            os.getenv("SILICONFLOW_ASR_MODEL", "FunAudioLLM/SenseVoiceSmall"),
        )
    return BailianAsrProvider(
        load_api_key(),
        os.getenv("DASHSCOPE_ASR_MODEL", "qwen3-asr-flash"),
    )


def _create_llm_provider():
    if SiliconFlowLlmProvider is not _DEFAULT_SF_LLM or _provider_name() == "siliconflow":
        return SiliconFlowLlmProvider(
            load_api_key(),
            os.getenv("SILICONFLOW_MODEL", "Qwen/Qwen2.5-7B-Instruct"),
        )
    return BailianLlmProvider(
        load_api_key(),
        os.getenv("DASHSCOPE_LLM_MODEL", "qwen-flash"),
    )


def encode_event(event: str, **payload: Any) -> str:
    return json.dumps({"event": event, **payload}, ensure_ascii=False)


@dataclass
class HostOffer:
    token: str
    text: str
    read_aloud: bool
    created: float


class SpeechWindow(NamedTuple):
    pcm: bytes
    boundary: str
    speech_seq: int
    received: float


@dataclass
class Session:
    state: str = "connected"
    audio: bytearray = field(default_factory=bytearray)
    reply_task: asyncio.Task | None = None
    hint_task: asyncio.Task | None = None
    mock: bool = True
    turn: int = 0
    activity: Activity = field(default_factory=Activity)
    ambient_task: asyncio.Task | None = None
    ambient_pending: SpeechWindow | None = None
    hosting: bool = False
    speech_seq: int = 0
    offer: HostOffer | None = None
    last_input: float = field(default_factory=time.monotonic)
    scene_capture: str = ""
    scene_started: float = 0.0
    scene_task: asyncio.Task | None = None
    scene_observation: tuple | None = None


async def send_json(ws: ServerConnection, event: str, **payload: Any) -> None:
    await ws.send(encode_event(event, **payload))
    DEBUG.publish(ws, {"event": event, **payload})


async def cancel_reply(session: Session) -> int:
    session.offer = None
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
    session.ambient_pending = None
    if session.ambient_task is not None:
        session.ambient_task.cancel()
        await asyncio.gather(session.ambient_task, return_exceptions=True)
        session.ambient_task = None


async def offer_turn(ws, session, text, *, read_aloud=False):
    if not session.hosting or session.activity.state != "active":
        return
    token = secrets.token_hex(8)
    session.offer = HostOffer(token, text, read_aloud, time.monotonic())
    await send_json(ws, "host.offer", token=token, activity_id=session.activity.activity_id,
                    speech_seq=session.speech_seq, opener=read_aloud)


def addressed_request(text):
    # A quoted mention or ordinary table question must not claim the floor.
    match = re.fullmatch(r"\s*(?:你好[，,、 ]*)?破冰小子[，,、：:！! ]*(.{2,160})", text.strip())
    if not match:
        return None
    question = match[1].strip()
    if question.startswith(("说", "刚才说", "刚刚说", "问过", "这个名字")):
        return None
    if len(question.strip("，。？！,.?! ")) < 4 or re.search(
            r"(为什么|怎么|请问|帮我们|给我们|因为|然后|但是|如果)[，。？！,.?! ]*$", question):
        return None
    if re.search(r"什么|怎么|为什么|哪|能否|能不能|可不可以|吗[？?。！!]*$|请|推荐|给我们|帮我们|换个话题", question):
        return question
    return None


async def run_ambient(ws: ServerConnection, session: Session, job: SpeechWindow) -> None:
    activity = session.activity
    activity_id = activity.activity_id
    while job is not None:
        pcm, kind, speech_seq, received = job
        started = time.perf_counter()
        try:
            async with asyncio.timeout(AMBIENT_ASR_TIMEOUT_SECONDS):
                if session.mock:
                    text = "这是同桌聊天的 Mock 转写。"
                else:
                    text = await _create_asr_provider().transcribe(pcm)
            if (session.activity is not activity or activity.state != "active" or
                    activity.activity_id != activity_id):
                return
            if kind != "partial":
                activity.remember_ambient(text)
            await send_json(ws, "ambient.partial" if kind == "partial" else "ambient.final",
                            boundary=kind, text=text.strip()[:500],
                            asr_ms=round((time.perf_counter() - started) * 1000),
                            audio_ms=len(pcm) * 1000 // 32000,
                            ambient_segments=len(activity.ambient))
            if (kind == "final" and speech_seq == session.speech_seq and
                    session.ambient_pending is None and (question := addressed_request(text))):
                await asyncio.sleep(REPLY_GRACE_SECONDS)
                if (session.speech_seq == speech_seq and session.ambient_pending is None
                        and time.monotonic() - received <= 8):
                    await offer_turn(ws, session, question)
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
        kind = ("final", "partial", "cut")[packet[44]]
        pcm = packet[45:]
    else:
        pcm = packet[40:]
    if not 12800 <= len(pcm) <= MAX_AMBIENT_BYTES or len(pcm) % 2:
        await send_json(ws, "ambient.error", code="invalid_audio")
        return
    await cancel_hint(session)
    session.last_input = time.monotonic()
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


async def generate_hint(session: Session) -> str:
    prompt = (
        "请结合下面这桌咖啡馆活动的主题和最近对话，写1个适合所有人自愿回答的中文话题。"
        "用日常口语问一个好接的小问题，只输出话题本身，最多28个汉字。不要提到安静、尴尬、监测或摄像头，"
        "不询问隐私，不点名，不预设性别、关系或情绪，不用表情。"
    )
    activity = session.activity
    if activity.visible_faces is not None and time.monotonic() - activity.observed_at <= SCENE_MAX_AGE_SECONDS:
        if activity.visible_faces == 2 and activity.scene == "pair":
            prompt += "这桌确认了双人聊天，请给一个两人都可以分享的小问题。"
        elif activity.visible_faces >= 3 and activity.scene == "social":
            prompt += "这桌确认了同桌聊天，请给一个多人可随时加入的话题。"
    if session.mock:
        return "最近有没有一件让你觉得有趣的小事？"
    response = ""
    provider = _create_llm_provider()
    async for delta in provider.reply(
        prompt, history=list(session.activity.history), context=session.activity.context()
    ):
        response += delta
        if len(response) > 160:
            break
    return response.strip()[:80]


async def run_hint(ws: ServerConnection, session: Session, silence_ms: int,
                   request_id: int | None = None) -> None:
    correlation = {} if request_id is None else {"request_id": request_id}
    try:
        async with asyncio.timeout(HINT_TIMEOUT_SECONDS):
            if session.ambient_task is not None:
                await asyncio.shield(session.ambient_task)
            suggestion = await generate_hint(session)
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
    stage = "asr"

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
                recognized = await _create_asr_provider().transcribe(pcm)
            if transcript is None and opener is None:
                timings["asr"] = round((time.perf_counter() - stage_started) * 1000)
            if opener is None:
                await send_json(ws, "asr.final", text=recognized)
            if opener is None and not recognized.strip():
                outcome = "no_speech"
                await send_json(ws, "error", code="no_speech")
                return

            # 情绪识别：在 LLM 之前完成，供 prompt 与 TTS 共同使用
            frame = None
            await progress("emotion")
            try:
                frame = await emotion_mod.analyze_emotion(pcm, recognized)
                await send_json(ws, "emotion.update", **frame.for_wire())
            except Exception:
                LOG.exception("emotion analysis failed; continuing without it")
                frame = None
            timings["emotion"] = round((time.perf_counter() - stage_started) * 1000)

            # 情绪轨迹：把单轮情绪升级成"社交状态"，并给出回复策略
            policy = None
            state = None
            if frame is not None:
                try:
                    state = trajectory_mod.get_trajectory().observe(
                        frame, is_silent=not recognized.strip())
                    policy = state.reply_policy(frame)
                    await send_json(ws, "trajectory.update", **state.for_wire(),
                                    silence_ms=policy.silence_ms, pacing=policy.pacing)
                except Exception:
                    LOG.exception("trajectory failed; continuing without it")
                    state = None
                    policy = None

            if opener is None:
                await progress("llm")
            if opener is not None:
                response = opener
                await send_json(ws, "host.topic", text=response)
            elif session.mock:
                response = "欢迎来到破冰小子。今天想聊聊什么主题？"
                timings["llm_first"] = round((time.perf_counter() - stage_started) * 1000)
                await send_json(ws, "llm.delta", text=response)
            else:
                response = ""
                provider = _create_llm_provider()
                if session.activity.state == "active":
                    reply = provider.reply(recognized, history=list(session.activity.history),
                                           context=session.activity.context(recognized),
                                           emotion_hint=_combined_hint(frame, state))
                else:
                    reply = provider.reply(recognized,
                                           emotion_hint=_combined_hint(frame, state))
                async for delta in reply:
                    if delta.strip() and "llm_first" not in timings:
                        timings["llm_first"] = round((time.perf_counter() - stage_started) * 1000)
                    response += delta
                    await send_json(ws, "llm.delta", text=delta)
            if opener is None:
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
                # 优先用策略里的语气（已叠加状态影响），没有则退回单轮情绪参数
                style = policy.tts_style if policy is not None and policy.tts_style else (
                    emotion_mod.edge_tts_params(frame.emotion, frame.intensity)
                    if frame else None)
                audio = await synthesize_with_fallback(response, voice_style=style)
            timings["tts"] = round((time.perf_counter() - stage_started) * 1000)
            if not audio or len(audio) % 2 or len(audio) > MAX_TTS_BYTES:
                raise ValueError("Invalid PCM16 audio")
            audio_bytes = len(audio)
            await progress("sending")
            await send_json(ws, "tts.start", sample_rate=24000, format="pcm_s16le")
            for index, offset in enumerate(range(0, len(audio), 3200)):
                await send_json(
                    ws, "tts.audio", index=index,
                    audio=base64.b64encode(audio[offset:offset + 3200]).decode("ascii"),
                    sample_rate=24000, format="pcm_s16le",
                )
                await asyncio.sleep(0)  # Allow control messages to cancel a long reply.
            await send_json(ws, "tts.end")
            timings["send"] = round((time.perf_counter() - stage_started) * 1000)
            if session.activity.state == "active" and opener is None:
                session.activity.remember(recognized, response)
                await send_json(ws, "activity.state", **session.activity.snapshot())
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
        LOG.info("reply connection=%x turn=%d outcome=%s timings_ms=%s audio_bytes=%d",
                 id(session), session.turn, outcome, json.dumps(timings), audio_bytes)
        if not asyncio.current_task().cancelling():
            await send_json(ws, "reply.metrics", outcome=outcome, timings_ms=timings,
                            audio_bytes=audio_bytes)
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
    session.scene_observation = None
    if session.scene_task:
        session.scene_task.cancel()
        session.scene_task = None


async def inspect_snapshot(ws, session, capture_id, jpeg):
    try:
        count = await asyncio.to_thread(visible_faces, jpeg)
        if session.scene_capture != capture_id or time.monotonic() - session.scene_started > SCENE_TIMEOUT_SECONDS:
            return
        if session.activity.state == "active":
            if session.activity.vision_enabled:
                session.activity.visible_faces = count
                session.activity.observed_at = time.monotonic()
                await send_json(ws, "scene.updated", capture_id=capture_id)
            return
        mode = "pair" if count == 2 else "social"
        session.scene_observation = (capture_id, count, mode, time.monotonic())
        await send_json(ws, "scene.suggestion", capture_id=capture_id, visible_faces=count, scene=mode)
    except Exception as exc:
        LOG.warning("scene analysis failed (%s)", type(exc).__name__)
        await send_json(ws, "scene.error", capture_id=capture_id, code="vision_unavailable")
    finally:
        if session.scene_capture == capture_id:
            session.scene_capture = ""


async def handle_message(ws: ServerConnection, session: Session, message: str | bytes) -> None:
    if isinstance(message, bytes):
        if message.startswith(CAMERA_MAGIC):
            if session.scene_capture and message[8:40] == session.scene_capture.encode("ascii"):
                if (session.scene_task is None and 44 <= len(message) <= 40 + 128 * 1024 and
                        time.monotonic() - session.scene_started <= SCENE_TIMEOUT_SECONDS):
                    session.scene_task = asyncio.create_task(inspect_snapshot(
                        ws, session, session.scene_capture, message[40:]))
            else:
                DEBUG.snapshot(ws, message)
        elif message.startswith((AMBIENT_MAGIC, WINDOW_MAGIC)):
            await accept_ambient(ws, session, message)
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
    if event == "ambient.gap" and request.get("code") == "upload_backlog":
        DEBUG.publish(ws, {"event": "ambient.gap", "code": "upload_backlog"})
        return
    if event == "device.ready":
        session.hosting = request.get("hosting_v2") is True and not request.get("text_ui_test")
    if event == "scene.cancel":
        if session.scene_capture and session.scene_capture == request.get("capture_id"):
            clear_scene(session)
        return
    if event == "scene.request":
        capture_id = request.get("capture_id")
        active = session.activity.state == "active"
        allowed = session.activity.vision_enabled and request.get("activity_id") == session.activity.activity_id
        minimum_interval = 60 if active else 5
        if (not session.hosting or session.activity.state == "paused" or (active and not allowed) or
                request.get("consent") is not True or not isinstance(capture_id, str) or
                not re.fullmatch("[0-9a-f]{32}", capture_id) or
                (session.scene_started and time.monotonic() - session.scene_started < minimum_interval)):
            await send_json(ws, "scene.error", capture_id=capture_id, code="capture_unavailable")
            return
        clear_scene(session)
        session.scene_capture = capture_id
        session.scene_started = time.monotonic()
        await send_json(ws, "scene.capture", capture_id=capture_id)
        return
    if event == "camera.capture.error" and session.scene_capture and request.get("capture_id") == session.scene_capture:
        clear_scene(session)
        await send_json(ws, "scene.error", capture_id=request["capture_id"], code="capture_failed")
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
        await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        session.activity.end()
        session.activity = activity
        observation = session.scene_observation
        if (observation and request.get("scene_confirmation") == observation[0] and
                activity.scene == observation[2] and time.monotonic() - observation[3] <= SCENE_MAX_AGE_SECONDS):
            _, activity.visible_faces, _, activity.observed_at = observation
        clear_scene(session)
        session.speech_seq = 0
        session.last_input = time.monotonic()
        session.state = "idle"
        await send_json(ws, "activity.state", **activity.snapshot())
        await offer_turn(ws, session, activity.snapshot()["opener"], read_aloud=True)
    elif event == "activity.next":
        if (session.activity.state != "active" or request.get("activity_id") != session.activity.activity_id):
            await send_json(ws, "activity.error", code="invalid_activity_state")
            return
        await cancel_reply(session)
        await cancel_ambient(session)
        await cancel_hint(session)
        session.state = "idle"
        session.last_input = time.monotonic()
        themes = list(THEMES)
        session.activity.theme = themes[(themes.index(session.activity.theme) + 1) % len(themes)]
        await send_json(ws, "activity.state", **session.activity.snapshot())
        await offer_turn(ws, session, session.activity.snapshot()["opener"], read_aloud=True)
    elif event in {"activity.pause", "activity.resume", "activity.end", "activity.get"}:
        if event == "activity.get":
            await send_json(ws, "activity.state", **session.activity.snapshot())
            return
        expected = "paused" if event == "activity.resume" else "active"
        if event != "activity.end" and session.activity.state != expected:
            await send_json(ws, "activity.error", code="invalid_activity_state")
            return
        await cancel_reply(session)
        await cancel_hint(session)
        await cancel_ambient(session)
        clear_scene(session)
        session.last_input = time.monotonic()
        if event == "activity.end":
            session.activity.end()
        else:
            session.activity.vision_enabled = False
            session.activity.visible_faces = None
            session.activity.state = "paused" if event == "activity.pause" else "active"
            session.activity.renew_capture_id()
        session.state = "idle"
        await send_json(ws, "activity.state", **session.activity.snapshot())
    elif event == "activity.vision.set":
        enabled = request.get("enabled")
        if (session.activity.state != "active" or type(enabled) is not bool or
                request.get("activity_id") != session.activity.activity_id or
                (enabled and request.get("consent") is not True)):
            await send_json(ws, "activity.error", code="invalid_vision_permission")
            return
        clear_scene(session)
        session.activity.vision_enabled = enabled
        session.activity.visible_faces = None
        await cancel_hint(session)
        await send_json(ws, "activity.state", **session.activity.snapshot())
    elif event == "activity.hints.set":
        if session.activity.state not in {"active", "paused"} or not isinstance(request.get("enabled"), bool):
            await send_json(ws, "activity.error", code="invalid_hints_permission")
            return
        await cancel_hint(session)
        session.activity.hints_enabled = request["enabled"]
        await send_json(ws, "activity.state", **session.activity.snapshot())
    elif event == "host.accept":
        offer = session.offer
        if (not offer or request.get("token") != offer.token or time.monotonic() - offer.created > 5
                or request.get("activity_id") != session.activity.activity_id
                or session.activity.state != "active" or session.state not in {"idle", "interrupted"}):
            await send_json(ws, "host.expired", token=request.get("token"))
            return
        session.offer = None
        await cancel_hint(session)
        session.state = "thinking"
        session.turn += 1
        await send_json(ws, "session.state", state="listening", session_id=offer.token)
        session.reply_task = asyncio.create_task(run_reply(
            ws, session, b"", opener=offer.text if offer.read_aloud else None,
            transcript=None if offer.read_aloud else offer.text))
    elif event == "session.start":
        clear_scene(session)
        if session.activity.state in {"paused", "ended"}:
            await send_json(ws, "activity.error", code="activity_not_active")
            return
        session.last_input = time.monotonic()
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
        LOG.info("turn.interrupt connection=%x turn=%d cancel_ms=%d", id(session), session.turn, cancel_ms)
        await send_json(ws, "session.state", state=session.state, cancel_ms=cancel_ms)
    elif event == "session.end":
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
        await send_json(ws, "gateway.ready", protocol=1, mock=session.mock, hosting_v2=True)
        while True:
            deadlines = []
            if session.activity.state in {"active", "paused"}:
                deadlines.append(session.last_input + ACTIVITY_IDLE_SECONDS)
            if session.scene_capture:
                deadlines.append(session.scene_started + SCENE_TIMEOUT_SECONDS)
            if session.scene_observation:
                deadlines.append(session.scene_observation[3] + SCENE_MAX_AGE_SECONDS)
            timeout = min(deadlines) - time.monotonic() if deadlines else None
            try:
                message = await asyncio.wait_for(ws.recv(), timeout)
            except TimeoutError:
                now = time.monotonic()
                if ((session.scene_capture and now >= session.scene_started + SCENE_TIMEOUT_SECONDS) or
                        (session.scene_observation and now >= session.scene_observation[3] + SCENE_MAX_AGE_SECONDS)):
                    expired_id = session.scene_capture or session.scene_observation[0]
                    clear_scene(session)
                    await send_json(ws, "scene.error", capture_id=expired_id, code="scene_expired")
                if (session.activity.state in {"active", "paused"} and
                        now >= session.last_input + ACTIVITY_IDLE_SECONDS):
                    await handle_message(ws, session, '{"event":"activity.end"}')
                continue
            await handle_message(ws, session, message)
    except ConnectionClosed:
        pass
    finally:
        clear_scene(session)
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


async def run(host: str | list[str], port: int) -> None:
    async with serve(route_connection, host, port, process_request=process_request) as listener:
        addresses = [str(sock.getsockname()[0]) for sock in listener.sockets]
        LOG.info("Gateway listening on port %d at %s", port, ", ".join(addresses))
        await asyncio.Future()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", action="append", help="Listen address. Repeat to bind multiple interfaces.")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    threading.Thread(target=warmup_vision, daemon=True).start()
    asyncio.run(run(args.host or "127.0.0.1", args.port))


if __name__ == "__main__":
    main()
