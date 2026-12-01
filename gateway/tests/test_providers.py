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
