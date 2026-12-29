import json
import logging

import edge_tts
import httpx
import pytest

import providers


@pytest.mark.asyncio
async def test_explicit_cloud_proxy_disables_http_environment_bypass(monkeypatch):
    proxy = "http://127.0.0.1:7890"
    monkeypatch.setenv("ICEBREAKER_PROXY_URL", proxy)
    monkeypatch.setenv("NO_PROXY", "*")
    requests = []
    original_client = httpx.AsyncClient

    def respond(request):
        requests.append(request.url.path)
        if request.url.path.endswith("/transcriptions"):
            return httpx.Response(200, json={"text": "代理测试"})
        return httpx.Response(200, text='data: {"choices":[{"delta":{"content":"通过"}}]}\n\n')

    def offline_client(*, timeout, **options):
        assert options == {"proxy": proxy, "trust_env": False}
        return original_client(timeout=timeout, transport=httpx.MockTransport(respond))

    monkeypatch.setattr(providers.httpx, "AsyncClient", offline_client)
    assert await providers.SiliconFlowAsrProvider("test").transcribe(bytes(3200)) == "代理测试"
    assert [part async for part in providers.SiliconFlowLlmProvider("test", "test").reply("代理测试")] == ["通过"]
    assert requests == ["/v1/audio/transcriptions", "/v1/chat/completions"]

    class ProxyProbe:
        def __init__(self, text, voice, *, proxy):
            assert proxy == "http://127.0.0.1:7890"

        async def save(self, path):
            raise ConnectionError("proxy unavailable")

    monkeypatch.setattr(edge_tts, "Communicate", ProxyProbe)
    with pytest.raises(ConnectionError, match="proxy unavailable"):
        await providers.EdgeTtsProvider().synthesize("代理测试")


@pytest.mark.asyncio
async def test_llm_keeps_selected_model_and_reads_only_spoken_content(monkeypatch, caplog):
    original_client = httpx.AsyncClient

    def respond(request):
        body = json.loads(request.content)
        assert body["model"] == "deepseek-ai/DeepSeek-R1-0528-Qwen3-8B"
        assert body["max_tokens"] == 160
        assert "enable_thinking" not in body  # Not honored by this model in the real probe.
        assert body["messages"][0]["content"] == providers.SYSTEM_PROMPT
        assert "30字以内" in providers.SYSTEM_PROMPT and "只给答案" in providers.SYSTEM_PROMPT
        chunks = [
            {"choices": [{"delta": {"reasoning_content": "private-reasoning-canary"}}]},
            {"choices": []},
            {"choices": [{"delta": {"content": "2"}}]},
            {"choices": [{"delta": {}, "finish_reason": "stop"}]},
        ]
        sse = "".join("data: " + json.dumps(chunk) + "\n\n" for chunk in chunks)
        return httpx.Response(200, text=sse + "data: [DONE]\n\n")

    def offline_client(*args, **kwargs):
        return original_client(transport=httpx.MockTransport(respond), **kwargs)

    monkeypatch.setattr(providers.httpx, "AsyncClient", offline_client)
    caplog.set_level(logging.INFO, logger="icebreaker.providers")
    model = providers.SiliconFlowLlmProvider("secret-key-canary", "deepseek-ai/DeepSeek-R1-0528-Qwen3-8B")
    assert [delta async for delta in model.reply("请只回答一加一等于几")] == ["2"]
    assert "first_content_ms=" in caplog.text and "reasoning_chars=" in caplog.text
    assert "private-reasoning-canary" not in caplog.text and "secret-key-canary" not in caplog.text


@pytest.mark.asyncio
async def test_llm_adds_context_and_history_before_current_input(monkeypatch):
    original_client = httpx.AsyncClient
    history = [{"role": "user", "content": "我喜欢旅行"},
               {"role": "assistant", "content": "想去哪座城市？"}]

    def respond(request):
        messages = json.loads(request.content)["messages"]
        assert messages[0] == {"role": "system", "content": providers.SYSTEM_PROMPT}
        assert messages[1]["role"] == "user" and "旅行主题" in messages[1]["content"]
        assert messages[2:4] == history
        assert messages[-1] == {"role": "user", "content": "刚才聊的是什么？"}
        return httpx.Response(200, text='data: {"choices":[{"delta":{"content":"旅行"}}]}\n\ndata: [DONE]\n\n')

    monkeypatch.setattr(providers.httpx, "AsyncClient",
                        lambda **kw: original_client(transport=httpx.MockTransport(respond), **kw))
    model = providers.SiliconFlowLlmProvider("offline", "deepseek-ai/DeepSeek-R1-0528-Qwen3-8B")
    assert [part async for part in model.reply("刚才聊的是什么？", history=history, context="旅行主题")] == ["旅行"]


def test_strip_wav_header_handles_standard_extra_and_streaming_sizes():
    pcm = b"\x01\x02\x03\x04\x05\x06"
    standard = providers.pcm_to_wav(pcm, 24000)
    assert providers.strip_wav_header(standard) == pcm

    # Bailian streaming WAV sets data chunk size to 0x7fffffff.
    streaming = bytearray(standard)
    streaming[40:44] = (0x7FFFFFFF).to_bytes(4, "little")
    assert providers.strip_wav_header(bytes(streaming)) == pcm

    # Extra LIST chunk before data chunk (with odd size padding).
    extra = b"LIST" + (3).to_bytes(4, "little") + b"abc\x00"
    fmt_and_data = standard[12:36] + extra + b"data" + (len(pcm)).to_bytes(4, "little") + pcm
    riff = b"RIFF" + (4 + len(fmt_and_data)).to_bytes(4, "little") + b"WAVE" + fmt_and_data
    assert providers.strip_wav_header(riff) == pcm

    with pytest.raises(ValueError, match="Invalid WAV"):
        providers.strip_wav_header(b"NOT_A_WAV" * 10)
    with pytest.raises(ValueError, match="Invalid WAV"):
        providers.strip_wav_header(standard[:44])  # header only, empty pcm


@pytest.mark.asyncio
async def test_bailian_asr_llm_tts_and_fallback(monkeypatch, caplog):
    original_client = httpx.AsyncClient
    fake_pcm = b"\x10\x00\x20\x00" * 100
    streaming_wav = bytearray(providers.pcm_to_wav(fake_pcm, 24000))
    streaming_wav[40:44] = (0x7FFFFFFF).to_bytes(4, "little")
    fail_tts = False

    def respond(request):
        if request.url.path == "/compatible-mode/v1/chat/completions":
            body = json.loads(request.content)
            if body.get("stream"):
                assert body["model"] == "qwen-flash"
                assert body["messages"][0]["content"] == providers.SYSTEM_PROMPT
                assert "不要夹杂英文单词" in providers.SYSTEM_PROMPT
                sse = (
                    'data: {"choices":[{"delta":{"reasoning_content":"secret-thought"}}]}\n\n'
                    'data: {"choices":[{"delta":{"content":"你好！"}}]}\n\n'
                    'data: {"choices":[{"delta":{},"finish_reason":"stop"}]}\n\n'
                    'data: [DONE]\n\n'
                )
                return httpx.Response(200, text=sse)
            assert body["model"] == "qwen3-asr-flash"
            part = body["messages"][0]["content"][0]
            assert part["type"] == "input_audio"
            assert part["input_audio"]["data"].startswith("data:audio/wav;base64,")
            return httpx.Response(200, json={"choices": [{"message": {"content": " 破冰小子你好 "}}]})
        if request.url.path == "/api/v1/services/aigc/multimodal-generation/generation":
            if fail_tts:
                return httpx.Response(500, json={"message": "boom"})
            body = json.loads(request.content)
            assert body["model"] == "qwen3-tts-flash"
            assert body["input"]["voice"] == "Cherry"
            assert body["input"]["language_type"] == "Chinese"
            return httpx.Response(200, json={"output": {"audio": {"url": "https://cdn.example/out.wav"}}})
        if request.url.host == "cdn.example":
            return httpx.Response(200, content=bytes(streaming_wav))
        raise AssertionError(f"Unexpected request: {request.url}")

    monkeypatch.setattr(
        providers.httpx, "AsyncClient",
        lambda **kw: original_client(transport=httpx.MockTransport(respond), **kw),
    )
    caplog.set_level(logging.INFO, logger="icebreaker.providers")

    asr = providers.BailianAsrProvider("ds-secret-canary")
    assert await asr.transcribe(bytes(3200)) == "破冰小子你好"

    llm = providers.BailianLlmProvider("ds-secret-canary")
    assert [d async for d in llm.reply("你好")] == ["你好！"]
    assert "secret-thought" not in caplog.text and "ds-secret-canary" not in caplog.text

    tts = providers.BailianTtsProvider("ds-secret-canary")
    assert await tts.synthesize("你好") == fake_pcm

    monkeypatch.setenv("ICEBREAKER_PROVIDER", "bailian")
    assert await providers.synthesize_with_fallback("你好", api_key="ds-secret-canary") == fake_pcm

    # On Bailian TTS failure, synthesize_with_fallback falls back to Edge TTS.
    fail_tts = True
    called = []

    class FakeEdge:
        def __init__(self, voice):
            called.append(voice)

        async def synthesize(self, text):
            return b"\x00\x00" * 16

    monkeypatch.setattr(providers, "EdgeTtsProvider", FakeEdge)
    assert await providers.synthesize_with_fallback("你好", api_key="ds-secret-canary") == b"\x00\x00" * 16
    assert len(called) == 1


@pytest.mark.asyncio
async def test_edge_tts_retries_once_on_no_audio_received(monkeypatch):
    attempts = 0

    class FlakyEdge:
        def __init__(self, text, voice, *, proxy):
            pass

        async def save(self, path):
            nonlocal attempts
            attempts += 1
            if attempts == 1:
                raise edge_tts.exceptions.NoAudioReceived("transient")
            raise RuntimeError("reached_retry")

    monkeypatch.setattr(edge_tts, "Communicate", FlakyEdge)
    with pytest.raises(RuntimeError, match="reached_retry"):
        await providers.EdgeTtsProvider().synthesize("测试重试")
    assert attempts == 2
