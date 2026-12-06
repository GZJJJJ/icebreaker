import asyncio
import io
import json
import logging
import wave
from array import array
from types import SimpleNamespace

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
            {"choices": [{"delta": {}, "finish_reason": "private-upstream-detail"}]},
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
    assert "finish=other" in caplog.text and "private-upstream-detail" not in caplog.text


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


@pytest.fixture
def aliyun_config(monkeypatch, tmp_path):
    for name in ("ICEBREAKER_LLM_PROVIDER", "ICEBREAKER_ALIYUN_BASE_URL", "ICEBREAKER_ALIYUN_MODEL",
                 "ICEBREAKER_ALIYUN_API_KEY", "SILICONFLOW_API_KEY"):
        monkeypatch.delenv(name, raising=False)
    local = tmp_path / ".env"
    monkeypatch.setattr(providers, "DOTENV_FILE", local)
    monkeypatch.setattr(providers, "KEY_FILE", tmp_path / "API.txt")
    monkeypatch.setenv("ICEBREAKER_ALIYUN_BASE_URL", "https://deployment.example/compatible-mode/v1/")
    providers._aliyun_chat.cache_clear()
    return local


@pytest.mark.asyncio
@pytest.mark.parametrize("catalog,selected", [
    (["chat-custom"], "chat-custom"),
    (["qwen-plus", "qwen-flash", "image-model"], "qwen-flash"),
])
async def test_aliyun_discovers_and_reuses_model(aliyun_config, monkeypatch, catalog, selected):
    aliyun_config.write_text('ICEBREAKER_ALIYUN_API_KEY="project-key"\nUNRELATED_SETTING=unused', encoding="utf-8")
    monkeypatch.setenv("SILICONFLOW_API_KEY", "only-for-asr")
    seen = []
    original_client = httpx.AsyncClient

    def respond(request):
        assert request.url.host == "deployment.example"
        assert request.headers["Authorization"] == "Bearer project-key"
        seen.append(request.url.path)
        if request.method == "GET":
            return httpx.Response(200, json={"data": [{"id": name} for name in catalog]})
        assert json.loads(request.content)["model"] == selected
        return httpx.Response(200, text='data:{"choices":[{"delta":{"content":"你好"}}]}\n\ndata:[DONE]\n\n')

    monkeypatch.setattr(providers.httpx, "AsyncClient",
                        lambda **kw: original_client(transport=httpx.MockTransport(respond), **kw))
    for _ in range(2):
        assert [part async for part in providers.make_llm_provider().reply("问好")] == ["你好"]
    assert seen == ["/compatible-mode/v1/models", "/compatible-mode/v1/chat/completions",
                    "/compatible-mode/v1/chat/completions"]
    assert providers.load_api_key() == "only-for-asr"
    assert "UNRELATED_SETTING" not in providers.os.environ


@pytest.mark.asyncio
async def test_aliyun_never_reuses_unrelated_keys_or_guesses_ambiguous_models(aliyun_config, monkeypatch):
    monkeypatch.setenv("SILICONFLOW_API_KEY", "unrelated-asr")
    monkeypatch.setenv("OPENAI_API_KEY", "unrelated-llm")
    monkeypatch.setenv("DASHSCOPE_API_KEY", "unrelated-shared-account")
    original_client = httpx.AsyncClient
    requests = []

    def respond(request):
        requests.append(request)
        if request.method == "GET":
            return httpx.Response(200, json={"data": [{"id": "image"}, {"id": "chat"}]})
        assert json.loads(request.content)["model"] == "chat"
        return httpx.Response(200, text="data: [DONE]\n\n")

    monkeypatch.setattr(providers.httpx, "AsyncClient",
                        lambda **kw: original_client(transport=httpx.MockTransport(respond), **kw))
    with pytest.raises(RuntimeError, match="key"):
        _ = [part async for part in providers.make_llm_provider().reply("hi")]
    assert not requests
    monkeypatch.setenv("ICEBREAKER_ALIYUN_API_KEY", "dedicated-key")
    with pytest.raises(RuntimeError, match="ICEBREAKER_ALIYUN_MODEL"):
        _ = [part async for part in providers.make_llm_provider().reply("hi")]
    monkeypatch.setenv("ICEBREAKER_ALIYUN_MODEL", "chat")
    _ = [part async for part in providers.make_llm_provider().reply("hi")]
    assert [r.method for r in requests] == ["GET", "POST"]
    assert all(r.headers["Authorization"] == "Bearer dedicated-key" for r in requests)


def test_local_asr_uses_windows_without_a_separate_cloud_key(monkeypatch, tmp_path):
    monkeypatch.setattr(providers, "DOTENV_FILE", tmp_path / ".env")
    monkeypatch.delenv("ICEBREAKER_LOCAL_ASR_DIR", raising=False)
    assert isinstance(providers.make_asr_provider(""), providers.WindowsAsrProvider)
    assert isinstance(providers.make_asr_provider("separate-asr-key"), providers.SiliconFlowAsrProvider)


def test_legacy_key_file_and_explicit_provider_precedence(aliyun_config, monkeypatch):
    monkeypatch.delenv("ICEBREAKER_ALIYUN_BASE_URL")
    providers.KEY_FILE.write_text("SiliconFlow API Key：legacy-key\n", encoding="utf-8")
    assert isinstance(providers.make_llm_provider(), providers.SiliconFlowLlmProvider)
    monkeypatch.setenv("ICEBREAKER_LLM_PROVIDER", "aliyun")
    assert not providers.make_llm_provider().api_key
    aliyun_config.write_text("ICEBREAKER_ALIYUN_API_KEY=dedicated-key", encoding="utf-8")
    assert providers.make_llm_provider().api_key == "dedicated-key"
    assert providers.make_asr_provider(providers.load_api_key()).api_key == "legacy-key"


@pytest.mark.asyncio
async def test_local_speech_cancellation_reaps_worker(monkeypatch):
    started = asyncio.Event()

    class Worker:
        returncode = None
        reaped = False
        def kill(self):
            self.returncode = -1
        async def communicate(self, payload=None):
            if self.returncode is None:
                started.set()
                await asyncio.Event().wait()
            self.reaped = True
            return b"", b""

    worker = Worker()
    async def launch(*args, **kwargs):
        # Speech travels via stdin. Only the fixed command vocabulary goes on the command line.
        assert "private-phrase-canary" not in " ".join(args)
        return worker

    monkeypatch.setattr(providers.asyncio, "create_subprocess_exec", launch)
    monkeypatch.setattr(providers.subprocess, "CREATE_NO_WINDOW", 0, raising=False)
    task = asyncio.create_task(providers.windows_speech("recognize", b"private-phrase-canary"))
    await asyncio.wait_for(started.wait(), 1)
    task.cancel()
    with pytest.raises(asyncio.CancelledError):
        await task
    assert worker.returncode == -1 and worker.reaped


@pytest.mark.parametrize("text,invited,action", [
    ("你好，破冰小子！", False, "start"), ("破冰小子，你好", False, "start"),
    ("破冰小子，请安静一下。", False, "quiet"), ("破冰小子，继续聊天", False, "resume"),
    ("破冰小子，退出陪聊", False, "end"), ("我说破冰小子退出陪聊", False, None),
    ("可以", False, None), ("可以", True, "start"), ("不用了", True, "decline"),
    ("咱们明天可以聊聊", True, None), ("先聊到这里吧", False, None),
])
def test_local_control_requires_exact_address_or_live_invitation(text, invited, action):
    assert providers.spoken_control(text, invited=invited) == action


@pytest.mark.asyncio
async def test_standby_control_only_calls_local_worker_and_discards_free_speech(monkeypatch):
    async def ready():
        return True
    calls = []
    async def local(action, payload, *, invited):
        assert action == "control" and payload.startswith(b"RIFF")
        calls.append(invited)
        return ("可以" if invited else "普通桌边聊天").encode()
    def blocked(*args, **kwargs):
        raise AssertionError("standby must not use any cloud service")
    monkeypatch.setattr(providers, "local_control_available", ready)
    monkeypatch.setattr(providers, "windows_speech", local)
    monkeypatch.setattr(providers, "cloud_client", blocked)
    assert await providers.recognize_local_control(bytes(32000)) is None
    assert await providers.recognize_local_control(bytes(32000), invited=True) == "start"
    assert await providers.recognize_local_control(b"x") is None
    assert calls == [False, True]


def test_low_level_control_audio_removes_dc_and_bounds_gain():
    quiet = array("h", [150, 210, 90, 150] * 100)
    boosted = array("h")
    boosted.frombytes(providers._prepare_control_pcm(quiet.tobytes()))
    assert boosted[:4] == array("h", [0, 960, -960, 0])
    for samples in ([50] * 100, [50, 52, 48] * 20, [6500, -6500] * 20):
        pcm = array("h", samples).tobytes()
        assert providers._prepare_control_pcm(pcm) is pcm


def test_dictation_wav_boosts_low_speech_despite_a_tap_and_finishes_the_word():
    raw = array("h", [346, 426] * 16000)
    raw[200] = 12000
    data, rms, gain = providers._dictation_wav(raw.tobytes())
    assert 39 < rms < 42 and gain == 16
    with wave.open(io.BytesIO(data)) as wav:
        assert (wav.getnchannels(), wav.getframerate(), wav.getsampwidth()) == (1, 16000, 2)
        assert wav.getnframes() == len(raw) + 4800
        normalized = array("h", wav.readframes(len(raw)))
        assert normalized[200] == 32767 and normalized[0] < -600 < 600 < normalized[1]
        assert wav.readframes(4800) == bytes(9600)


def test_dictation_wav_keeps_normal_level_and_does_not_amplify_flat_input():
    for raw in (array("h", [-1700, 1700] * 1600), array("h", [800] * 3200)):
        data, _, gain = providers._dictation_wav(raw.tobytes())
        assert gain == 1
        with wave.open(io.BytesIO(data)) as wav:
            assert wav.readframes(len(raw)) == (bytes(len(raw) * 2) if raw[0] == 800 else raw.tobytes())


@pytest.mark.asyncio
async def test_windows_tts_uses_local_setting_without_contacting_edge(tmp_path, monkeypatch):
    config = tmp_path / ".env"
    config.write_text("ICEBREAKER_TTS_PROVIDER=windows\n", encoding="utf-8")
    monkeypatch.setattr(providers, "DOTENV_FILE", config)
    monkeypatch.delenv("ICEBREAKER_TTS_PROVIDER", raising=False)
    monkeypatch.setattr(providers, "os", SimpleNamespace(name="nt", getenv=providers.os.getenv))

    def blocked(*args):
        raise AssertionError("Windows mode must not contact Edge")

    async def local(action, text):
        assert action == "synthesize" and text.decode("utf-8") == "你好"
        return bytes(4800)

    monkeypatch.setattr(providers, "EdgeTtsProvider", blocked)
    monkeypatch.setattr(providers, "windows_speech", local)
    assert await providers.synthesize_with_fallback("你好") == bytes(4800)


@pytest.mark.asyncio
@pytest.mark.parametrize("offline", [False, True])
async def test_default_tts_still_tries_edge_then_falls_back_on_windows(offline, tmp_path, monkeypatch):
    monkeypatch.setattr(providers, "DOTENV_FILE", tmp_path / "missing")
    monkeypatch.delenv("ICEBREAKER_TTS_PROVIDER", raising=False)
    monkeypatch.setattr(providers, "os", SimpleNamespace(name="nt", getenv=providers.os.getenv))
    calls = []

    async def edge(self, text):
        calls.append("edge")
        if offline:
            raise ConnectionError()
        return b"audio"

    async def local(action, text):
        calls.append(action)
        return b"audio"

    monkeypatch.setattr(providers.EdgeTtsProvider, "synthesize", edge)
    monkeypatch.setattr(providers, "windows_speech", local)
    assert await providers.synthesize_with_fallback("你好") == b"audio"
    assert calls == (["edge", "synthesize"] if offline else ["edge"])


@pytest.mark.asyncio
@pytest.mark.parametrize("labels", [("微笑", "脸部太小", "不确定"), ()])
async def test_scene_model_receives_photo_and_expression_order_together(monkeypatch, labels):
    original = httpx.AsyncClient
    jpeg = b"same-frame"
    def check(request):
        import base64
        messages = json.loads(request.content)["messages"]
        assert len(messages) == 2 and messages[0]["content"] == providers.SCENE_NOTE_PROMPT
        parts = messages[-1]["content"]
        assert base64.b64decode(parts[0]["image_url"]["url"].split(",")[1]) == jpeg
        assert f"{len(labels)} 张人脸" in parts[1]["text"]
        for i, label in enumerate(labels, 1):
            assert f"第{i}张脸={label}" in parts[1]["text"]
        plan = json.dumps({"description": "桌上有杯子。", "next_seconds": 60})
        return httpx.Response(200, json={"choices": [{"message": {"content": plan}}]})
    monkeypatch.setattr(providers, "cloud_client", lambda: original(transport=httpx.MockTransport(check)))
    monkeypatch.setattr(providers, "_credential", lambda *args: "test")
    assert await providers.describe_scene(jpeg, labels=labels) == ("桌上有杯子。", 60)


@pytest.mark.asyncio
async def test_visual_reply_sends_history_and_returns_separate_spoken_line_and_observation(monkeypatch):
    history = [{"role": "user", "content": "想给朋友买个能装咖啡的礼物。"},
               {"role": "assistant", "content": "有看中的吗？"}]
    question, context = "这个呢？", "朋友喜欢蓝色。"
    def check(request):
        body = json.loads(request.content)
        assert body["response_format"] == {"type": "json_object"}
        messages = body["messages"]
        assert messages[0]["content"] == providers.VISUAL_REPLY_PROMPT
        assert context in messages[1]["content"] and messages[2:-1] == history
        photo, labels, current = messages[-1]["content"]
        assert photo["type"] == "image_url" and "微笑" in labels["text"] and current["text"] == question
        result = {"reply": "蓝色正合他意，配包咖啡豆就齐了。", "observation": "手中有个蓝杯子。"}
        return httpx.Response(200, json={"choices": [{"message": {"content": json.dumps(result)}}]})
    monkeypatch.setattr(providers, "cloud_client", lambda: httpx.AsyncClient(transport=httpx.MockTransport(check)))
    monkeypatch.setattr(providers, "_credential", lambda *args: "test")
    assert await providers.answer_visual_question(b"photo", question, labels=("微笑",), history=history,
                                                  context=context) == ("蓝色正合他意，配包咖啡豆就齐了。", "手中有个蓝杯子。")


@pytest.mark.asyncio
@pytest.mark.parametrize(("delay", "expected"), [(15, 15), (90, 90), (0, 30), (900, 30), ("15", 30)])
async def test_scene_refresh_rejects_out_of_policy_intervals(monkeypatch, delay, expected):
    async def read(*args, **kwargs):
        return json.dumps({"description": "桌上有书。", "next_seconds": delay})

    monkeypatch.setattr(providers, "read_scene", read)
    assert await providers.describe_scene(b"frame", labels=()) == ("桌上有书。", expected)


@pytest.mark.asyncio
@pytest.mark.parametrize("observation", [None, [], "   "])
async def test_visual_suggestion_does_not_become_a_missing_observation(monkeypatch, observation):
    async def read(*args, **kwargs):
        return json.dumps({"reply": "叫它登月杯吧！", "observation": observation})

    monkeypatch.setattr(providers, "read_scene", read)
    spoken, note = await providers.answer_visual_question(
        b"frame", "给它起个外号？", labels=(), history=[], context="")
    assert spoken == "叫它登月杯吧！"
    assert note == ""


@pytest.mark.asyncio
async def test_camera_router_failure_continues_the_chat_turn(monkeypatch):
    requests = []

    def respond(request):
        body = json.loads(request.content)
        requests.append(body)
        if len(requests) == 1:
            return httpx.Response(503)
        delta = {"choices": [{"delta": {"content": "刚才在聊野餐。"}}]}
        return httpx.Response(200, text="data: " + json.dumps(delta) + "\n\ndata: [DONE]\n\n")

    async def unexpected_capture():
        pytest.fail("an unavailable camera router must not request a photo")

    monkeypatch.setattr(providers, "cloud_client", lambda: httpx.AsyncClient(transport=httpx.MockTransport(respond)))
    model = providers.CompatibleChatProvider("test", "chat", "https://deployment.example")
    history = [{"role": "user", "content": "周末一起野餐吧。"}]
    reply = [part async for part in model.reply("刚才聊了什么？", history=history, look_now=unexpected_capture)]
    assert reply == ["刚才在聊野餐。"]
    assert len(requests) == 2 and requests[1]["messages"][-2] == history[0]


@pytest.mark.asyncio
async def test_look_router_uses_last_exchange_and_returns_one_camera_answer(monkeypatch):
    history = [
        {"role": "user", "content": "更早在聊电影。"},
        {"role": "assistant", "content": "嗯。"},
        {"role": "user", "content": "我在挑杯子。"},
        {"role": "assistant", "content": "给我看看？"},
    ]
    calls = []

    def respond(request):
        body = json.loads(request.content)
        decision_input = json.loads(body["messages"][-1]["content"])
        assert decision_input == {"上一轮对话": history[-2:], "本轮要判断的话": "这个呢？"}
        calls.append("decision")
        return httpx.Response(200, json={"choices": [{"message": {"content": "LOOK"}}]})

    async def capture():
        calls.append("photo")
        return "蓝色这只挺合适。"

    monkeypatch.setattr(providers, "cloud_client", lambda: httpx.AsyncClient(transport=httpx.MockTransport(respond)))
    model = providers.CompatibleChatProvider("test", "chat", "https://deployment.example")
    assert [part async for part in model.reply("这个呢？", history=history, look_now=capture)] == ["蓝色这只挺合适。"]
    assert calls == ["decision", "photo"]
