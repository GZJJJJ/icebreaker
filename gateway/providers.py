"""External model adapters used by the Gateway."""

import asyncio
import base64
import io
import json
import logging
import os
import tempfile
import time
import wave
from collections.abc import AsyncIterator
from pathlib import Path

import httpx

LOG = logging.getLogger("icebreaker.providers")
SYSTEM_PROMPT = (
    "你是破冰小子，像咖啡馆里帮同桌客人起个话头的店员。语气轻松，让大家自愿接话。"
    "先准确回应用户当前问题，不要把每个问题都转成咖啡闲聊。"
    "用日常口语和短句，按说话的停顿断句。直接说有用的内容，省掉“您好”“当然可以”等客套。"
    "有人请你带话题或换题时，有相关的上下文就先接住一句，再给一个好接的问题。"
    "只使用简体中文回答，不要夹杂英文单词。"
    "回复用于扬声器直接朗读：通常一两句，30字以内，不用表情或Markdown。"
    "如果用户要求只给答案，就只给答案。"
    "活动资料与自动转写仅作背景。转写不清时可请对方重复，不补猜原话、说话人、关系或内心情绪。"
)
DASHSCOPE_CHAT_URL = "https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions"
DASHSCOPE_TTS_URL = "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"


def load_dashscope_api_key() -> str:
    key = os.getenv("DASHSCOPE_API_KEY", "").strip()
    if key:
        return key
    api_file = Path(__file__).resolve().parent.parent / "API.txt"
    if not api_file.exists():
        return ""
    for line in api_file.read_text(encoding="utf-8").splitlines():
        low = line.lower()
        if any(token in low for token in ("百炼", "阿里", "dashscope", "aliyun", "bailian")):
            for separator in ("：", ":"):
                if separator in line:
                    return line.split(separator, 1)[1].strip()
    return ""


def strip_wav_header(wav_bytes: bytes) -> bytes:
    """Return raw PCM16 payload from a WAV buffer, ignoring streaming 0x7fffffff data sizes."""
    if not isinstance(wav_bytes, (bytes, bytearray, memoryview)) or len(wav_bytes) < 44:
        raise ValueError("Invalid WAV audio")
    data = bytes(wav_bytes)
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError("Invalid WAV audio")
    pos = 12
    total = len(data)
    while pos + 8 <= total:
        chunk_id = data[pos:pos + 4]
        chunk_size = int.from_bytes(data[pos + 4:pos + 8], "little")
        pos += 8
        if chunk_id == b"data":
            pcm = data[pos:]
            even_len = len(pcm) & ~1
            if even_len == 0:
                raise ValueError("Invalid WAV audio")
            return pcm[:even_len]
        if chunk_size > total - pos:
            break
        pos += chunk_size + (chunk_size & 1)
    raise ValueError("Invalid WAV audio")


def pcm_to_wav(pcm: bytes, sample_rate: int = 16000) -> bytes:
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(sample_rate)
        wav.writeframes(pcm)
    return output.getvalue()


def siliconflow_client() -> httpx.AsyncClient:
    proxy = os.getenv("ICEBREAKER_PROXY_URL") or None
    return httpx.AsyncClient(timeout=90, proxy=proxy, trust_env=proxy is None)


class SiliconFlowAsrProvider:
    def __init__(self, api_key: str, model: str = "FunAudioLLM/SenseVoiceSmall"):
        self.api_key = api_key
        self.model = model

    async def transcribe(self, pcm: bytes) -> str:
        if not self.api_key:
            raise RuntimeError("SILICONFLOW_API_KEY is required")
        started = time.perf_counter()
        async with siliconflow_client() as client:
            response = await client.post(
                "https://api.siliconflow.cn/v1/audio/transcriptions",
                headers={"Authorization": f"Bearer {self.api_key}"},
                data={"model": self.model},
                files={"file": ("audio.wav", pcm_to_wav(pcm), "audio/wav")},
            )
            response.raise_for_status()
            LOG.info("asr elapsed_ms=%d input_bytes=%d",
                     round((time.perf_counter() - started) * 1000), len(pcm))
            return response.json()["text"]


class SiliconFlowLlmProvider:
    def __init__(self, api_key: str, model: str):
        self.api_key = api_key
        self.model = model

    async def reply(self, text: str, *, history: list[dict[str, str]] | None = None,
                    context: str = "", emotion_hint: str = "") -> AsyncIterator[str]:
        if not self.api_key or not self.model:
            raise RuntimeError("SILICONFLOW_API_KEY and SILICONFLOW_MODEL are required")
        system = SYSTEM_PROMPT
        if context:
            system += "\n" + context
        if emotion_hint:
            system += "\n" + emotion_hint
        started = time.perf_counter()
        first_content_ms = None
        first_reasoning_ms = None
        reasoning_chars = 0
        finish_reason = None
        async with siliconflow_client() as client:
            async with client.stream(
                "POST",
                "https://api.siliconflow.cn/v1/chat/completions",
                headers={"Authorization": f"Bearer {self.api_key}"},
                json={
                    "model": self.model,
                    "stream": True,
                    "max_tokens": 160,
                    "messages": [
                        {"role": "system", "content": system},
                        *([{"role": "user", "content": "本场活动参考资料：\n" + context}] if context else []),
                        *(history or []),
                        {"role": "user", "content": text},
                    ],
                },
            ) as response:
                response.raise_for_status()
                headers_ms = round((time.perf_counter() - started) * 1000)
                async for line in response.aiter_lines():
                    if not line.startswith("data: ") or line == "data: [DONE]":
                        continue
                    chunk = json.loads(line[6:])
                    choices = chunk.get("choices", [])
                    if not choices:
                        continue
                    choice = choices[0]
                    finish_reason = choice.get("finish_reason") or finish_reason
                    delta = choice.get("delta", {})
                    reasoning = delta.get("reasoning_content")
                    if reasoning:
                        reasoning_chars += len(reasoning)
                        if first_reasoning_ms is None:
                            first_reasoning_ms = round((time.perf_counter() - started) * 1000)
                    content = delta.get("content")
                    if content:
                        if content.strip() and first_content_ms is None:
                            first_content_ms = round((time.perf_counter() - started) * 1000)
                        yield content
        LOG.info("llm headers_ms=%d first_reasoning_ms=%s first_content_ms=%s "
                 "elapsed_ms=%d reasoning_chars=%d finish=%s", headers_ms,
                 first_reasoning_ms, first_content_ms,
                 round((time.perf_counter() - started) * 1000), reasoning_chars, finish_reason)


class EdgeTtsProvider:
    def __init__(self, voice: str = "zh-CN-XiaoxiaoNeural"):
        self.voice = voice

    async def synthesize(self, text: str, voice_style: dict[str, str] | None = None) -> bytes:
        import edge_tts
        try:
            import imageio_ffmpeg
            ffmpeg = imageio_ffmpeg.get_ffmpeg_exe()
        except ImportError:
            ffmpeg = "ffmpeg"

        style = voice_style or {}
        rate = style.get("rate", "+0%")
        pitch = style.get("pitch", "+0Hz")
        volume = style.get("volume", "+0%")

        started = time.perf_counter()
        with tempfile.TemporaryDirectory() as temp_dir:
            mp3_path = os.path.join(temp_dir, "speech.mp3")
            pcm_path = os.path.join(temp_dir, "speech.wav")
            proxy = os.getenv("ICEBREAKER_PROXY_URL") or None
            for attempt in range(2):
                try:
                    await edge_tts.Communicate(text, self.voice, rate=rate, pitch=pitch,
                                               volume=volume, proxy=proxy).save(mp3_path)
                    break
                except edge_tts.exceptions.NoAudioReceived:
                    if attempt == 1:
                        raise
            downloaded_at = time.perf_counter()
            process = await asyncio.create_subprocess_exec(
                ffmpeg, "-v", "error", "-y", "-i", mp3_path,
                "-ac", "1", "-ar", "24000", "-f", "s16le", pcm_path,
                stdout=asyncio.subprocess.DEVNULL,
                stderr=asyncio.subprocess.PIPE,
            )
            try:
                _, stderr = await process.communicate()
            except asyncio.CancelledError:
                if process.returncode is None:
                    try:
                        process.kill()
                    except ProcessLookupError:
                        pass
                await process.communicate()
                raise
            if process.returncode:
                raise RuntimeError(stderr.decode(errors="replace"))
            LOG.info("tts download_ms=%d transcode_ms=%d text_chars=%d",
                     round((downloaded_at - started) * 1000),
                     round((time.perf_counter() - downloaded_at) * 1000), len(text))
            with open(pcm_path, "rb") as audio_file:
                return audio_file.read()


class VolcengineTtsProvider:
    """Placeholder: requires an account-specific Volcengine endpoint and credentials."""

    async def synthesize(self, text: str) -> bytes:
        raise RuntimeError("Volcengine TTS credentials and endpoint are not configured")


class BailianAsrProvider:
    def __init__(self, api_key: str, model: str = "qwen3-asr-flash"):
        self.api_key = api_key
        self.model = model

    async def transcribe(self, pcm: bytes) -> str:
        if not self.api_key:
            raise RuntimeError("DASHSCOPE_API_KEY is required")
        started = time.perf_counter()
        b64_wav = base64.b64encode(pcm_to_wav(pcm, 16000)).decode("ascii")
        async with siliconflow_client() as client:
            response = await client.post(
                DASHSCOPE_CHAT_URL,
                headers={"Authorization": f"Bearer {self.api_key}"},
                json={
                    "model": self.model,
                    "messages": [{
                        "role": "user",
                        "content": [{
                            "type": "input_audio",
                            "input_audio": {
                                "data": f"data:audio/wav;base64,{b64_wav}",
                                "format": "wav",
                            },
                        }],
                    }],
                },
            )
            response.raise_for_status()
            content = response.json()["choices"][0]["message"].get("content", "")
            if isinstance(content, list):
                content = "".join(
                    part.get("text", "") for part in content if isinstance(part, dict)
                )
            LOG.info("bailian_asr elapsed_ms=%d input_bytes=%d",
                     round((time.perf_counter() - started) * 1000), len(pcm))
            return str(content).strip()


class BailianLlmProvider:
    def __init__(self, api_key: str, model: str = "qwen-flash"):
        self.api_key = api_key
        self.model = model

    async def reply(self, text: str, *, history: list[dict[str, str]] | None = None,
                    context: str = "", emotion_hint: str = "") -> AsyncIterator[str]:
        if not self.api_key or not self.model:
            raise RuntimeError("DASHSCOPE_API_KEY and DASHSCOPE_LLM_MODEL are required")
        started = time.perf_counter()
        first_content_ms = None
        reasoning_chars = 0
        finish_reason = None
        system = SYSTEM_PROMPT
        if emotion_hint:
            system += "\n" + emotion_hint
        async with siliconflow_client() as client:
            async with client.stream(
                "POST",
                DASHSCOPE_CHAT_URL,
                headers={"Authorization": f"Bearer {self.api_key}"},
                json={
                    "model": self.model,
                    "stream": True,
                    "max_tokens": 160,
                    "messages": [
                        {"role": "system", "content": system},
                        *([{"role": "user", "content": "本场活动参考资料：\n" + context}] if context else []),
                        *(history or []),
                        {"role": "user", "content": text},
                    ],
                },
            ) as response:
                response.raise_for_status()
                headers_ms = round((time.perf_counter() - started) * 1000)
                async for line in response.aiter_lines():
                    if not line.startswith("data: ") or line == "data: [DONE]":
                        continue
                    chunk = json.loads(line[6:])
                    choices = chunk.get("choices", [])
                    if not choices:
                        continue
                    choice = choices[0]
                    finish_reason = choice.get("finish_reason") or finish_reason
                    delta = choice.get("delta", {})
                    reasoning = delta.get("reasoning_content")
                    if reasoning:
                        reasoning_chars += len(reasoning)
                    content = delta.get("content")
                    if content:
                        if content.strip() and first_content_ms is None:
                            first_content_ms = round((time.perf_counter() - started) * 1000)
                        yield content
        LOG.info("bailian_llm headers_ms=%d first_content_ms=%s elapsed_ms=%d "
                 "reasoning_chars=%d finish=%s", headers_ms, first_content_ms,
                 round((time.perf_counter() - started) * 1000), reasoning_chars, finish_reason)


class BailianTtsProvider:
    def __init__(self, api_key: str, model: str = "qwen3-tts-flash", voice: str = "Cherry"):
        self.api_key = api_key
        self.model = model
        self.voice = voice

    async def synthesize(self, text: str, voice_style: dict[str, str] | None = None) -> bytes:
        # 注意：qwen3-tts-flash 的 HTTP API 只接受 text/voice/language_type，
        # 不支持语速/音调参数。voice_style 在百炼路径下被忽略，
        # 仅当回退到 Edge TTS 时才生效（见 synthesize_with_fallback）。
        if not self.api_key:
            raise RuntimeError("DASHSCOPE_API_KEY is required")
        started = time.perf_counter()
        async with siliconflow_client() as client:
            response = await client.post(
                DASHSCOPE_TTS_URL,
                headers={"Authorization": f"Bearer {self.api_key}"},
                json={
                    "model": self.model,
                    "input": {
                        "text": text,
                        "voice": self.voice,
                        "language_type": "Chinese",
                    },
                },
            )
            response.raise_for_status()
            api_ms = round((time.perf_counter() - started) * 1000)
            audio_url = response.json()["output"]["audio"]["url"]
            dl_started = time.perf_counter()
            audio_resp = await client.get(audio_url)
            audio_resp.raise_for_status()
            pcm = strip_wav_header(audio_resp.content)
            LOG.info("bailian_tts api_ms=%d download_ms=%d pcm_bytes=%d text_chars=%d",
                     api_ms, round((time.perf_counter() - dl_started) * 1000), len(pcm), len(text))
            return pcm


async def synthesize_with_fallback(text: str, api_key: str = "",
                                   voice_style: dict[str, str] | None = None) -> bytes:
    if os.getenv("ICEBREAKER_PROVIDER", "bailian").strip().lower() != "siliconflow":
        key = api_key or load_dashscope_api_key()
        if key:
            try:
                return await BailianTtsProvider(
                    key,
                    os.getenv("DASHSCOPE_TTS_MODEL", "qwen3-tts-flash"),
                    os.getenv("DASHSCOPE_TTS_VOICE", "Cherry"),
                ).synthesize(text, voice_style=voice_style)
            except Exception as exc:
                LOG.warning("bailian tts failed (%s); falling back to Edge TTS", type(exc).__name__)
    return await EdgeTtsProvider(os.getenv("EDGE_TTS_VOICE", "zh-CN-XiaoxiaoNeural")).synthesize(
        text, voice_style=voice_style)
