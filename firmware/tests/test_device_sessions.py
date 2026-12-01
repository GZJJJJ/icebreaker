"""Opt-in board regression via the K0 queue and an offline Gateway on port 8765.

Stop the real Gateway first. The device must use this computer as its Gateway.
Microphone capture is exercised, but fake providers return silent TTS; no cloud calls.
"""

import argparse
import asyncio
from contextlib import AsyncExitStack
import json
import os
from pathlib import Path
import socket
import sys
import time

import httpx
from websockets.asyncio.server import serve
from websockets.exceptions import ConnectionClosed

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "gateway"))
import server as gateway
from activity import Activity, THEMES


async def run(url):
    failure = False
    transcript = "offline regression"
    spoken = []
    llm_inputs = []
    silent_audio = bytes(24000 * 2 * 3 // 2)  # 1.5 seconds, long enough to interrupt.

    class FakeAsr:
        def __init__(self, *args):
            pass

        async def transcribe(self, pcm):
            assert pcm and len(pcm) % 2 == 0
            if failure:
                return ""
            return transcript

    class FakeLlm:
        def __init__(self, *args):
            pass

        async def reply(self, text, **kwargs):
            llm_inputs.append((text, kwargs))
            yield "offline reply"

    async def silent_tts(text):
        spoken.append(text)
        return silent_audio

    def no_network(*args, **kwargs):
        raise AssertionError("Unexpected provider HTTP request")

    os.environ["ICEBREAKER_MOCK"] = "0"
    os.environ["ICEBREAKER_HANDS_FREE"] = "0"  # Manual-session bench exercises the physical override path.
    gateway.load_api_key = lambda: "offline-test"
    gateway.make_asr_provider = lambda *args: FakeAsr()
    gateway.make_llm_provider = FakeLlm
    gateway.synthesize_with_fallback = silent_tts
    connections = set()
    accepted = 0
    last_button = 0.0

    async def handler(ws):
        nonlocal accepted
        if ws.remote_address[0] != device_ip or connections:
            await ws.close(code=1008, reason="This bench accepts only the target device")
            return
        connections.add(ws)
        accepted += 1
        try:
            await gateway.connection_handler(ws)
        except ConnectionClosed:
            pass
        finally:
            connections.discard(ws)

    async with httpx.AsyncClient(base_url=url, timeout=5, trust_env=False) as client:
        device_ip = socket.gethostbyname(client.base_url.host)
        # Create the device HTTP client first; block only Provider HTTP afterwards.
        import providers
        providers.httpx.AsyncClient = no_network

        async def get(path):
            response = await client.get(path)
            response.raise_for_status()
            return response.json()

        async def wait_for(path, predicate, timeout=12):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                data = await get(path)
                if predicate(data):
                    return data
                await asyncio.sleep(0.04)
            raise AssertionError(f"Timed out waiting for {path}: {data}")

        async def state(name):
            return await wait_for("/health", lambda data: data["state"] == name)

        async def activity_action(action):
            response = await client.post("/api/activity", json={"action": action})
            response.raise_for_status()

        async def assert_capture_quiet():
            before = await wait_for("/health", lambda d: not d["capture_active"] and not d["ambient_listening"])
            assert not before["capture_requested"]
            await asyncio.sleep(0.5)  # Five read periods.
            after = await get("/health")
            assert not (after["capture_requested"] or after["capture_active"] or after["ambient_listening"])
            assert after["mic_reads"] == before["mic_reads"], "Microphone reads continued while stopped"
            assert after["ambient_segments_sent"] == before["ambient_segments_sent"]

        async def button(key=0):
            nonlocal last_button
            await asyncio.sleep(max(0, last_button + 0.6 - time.monotonic()))
            count = (await get("/health"))["button_presses"]
            response = await client.post(f"/api/button?key={key}")
            response.raise_for_status()
            if key == 0:
                await wait_for("/health", lambda data: data["button_presses"] == count + 1, 3)
            else:
                await asyncio.sleep(0.15)
            last_button = time.monotonic()

        async def turn(interrupt=False):
            before = await get("/api/stats")
            reads = (await get("/health"))["mic_reads"]
            await button()
            await state("listening")
            assert (await get("/health"))["capture_requested"]
            await wait_for("/health", lambda d: d["mic_reads"] >= reads + 3)
            await button()
            await state("speaking")
            playing = await get("/api/stats")
            assert playing["frames_rx"] > before["frames_rx"]
            assert playing["xio_output"] == 0xA4
            if interrupt:
                await button()
                activity = await get("/api/activity")
                await state("hosting" if activity["state"] == "active" else "interrupted")
            else:
                activity = await get("/api/activity")
                await state("hosting" if activity["state"] == "active" else "idle")
            await wait_for("/api/stats", lambda data: not data["player_busy"])
            done = await get("/api/stats")
            assert done["xio_output"] == 0x84
            assert done["decode_failures"] == done["play_failures"] == 0
            assert done["last_error"] == ""
            assert set(done["timings_ms"]) == {"asr", "llm_first", "llm", "tts", "send", "total"}
            assert all(value >= 0 for value in done["timings_ms"].values())
            assert done["cancel_ms"] >= 0
            if not interrupt:
                assert done["playback_wait_ms"] > 0
            assert not (await get("/health"))["capture_active"]

        async def play_topic(key, theme, *, finish=True):
            before = await get("/api/stats")
            speech_count = len(spoken)
            await button(key)
            active = await wait_for("/api/activity", lambda d: d["state"] == "active" and d["theme"] == theme)
            await state("speaking")
            expected = Activity(scene=active["scene"], theme=theme).snapshot()["opener"]
            assert spoken[speech_count:] == [expected], "Unexpected opener text or duplicate playback"
            assert (await get("/api/stats"))["frames_rx"] > before["frames_rx"]
            if finish:
                finished = await wait_for("/api/stats", lambda d: not d["player_busy"])
                assert finished["bytes_played"] >= before["bytes_played"] + len(silent_audio)
                await wait_for("/health", lambda d: d["state"] == "hosting" and d["ambient_listening"])
            return active

        async def reconnect(clean):
            before = accepted
            for ws in list(connections):
                if clean:
                    await ws.close(code=1012, reason="offline reconnect regression")
                else:
                    ws.transport.abort()
            await wait_for("/api/stats", lambda data: not data["connected"], 3)
            await wait_for("/api/stats", lambda data: data["connected"] and accepted > before)
            await state("idle")

        health = await get("/health")
        if health.get("firmware_mode") != "normal" or "mic_reads" not in health:
            raise RuntimeError("Use the normal hosting firmware with microphone counters for this bench")
        themes = list(THEMES)

        def next_theme(theme):
            return themes[(themes.index(theme) + 1) % len(themes)]

        async with serve(handler, "0.0.0.0", 8765) as listener, AsyncExitStack() as cleanup:
            for transport in await gateway.start_discovery(listener):
                cleanup.callback(transport.close)
            await wait_for("/api/stats", lambda data: data["connected"] and accepted > 0, 20)
            await state("idle")
            await assert_capture_quiet()
            await turn()
            await turn()  # Second normal turn, through the actual firmware path.
            await turn(interrupt=True)
            await turn()  # Restart after local interruption.
            await reconnect(clean=True)
            await turn()
            await reconnect(clean=False)
            await turn()
            failure = True
            await button()
            await state("listening")
            await button()
            await state("error")
            failed = await get("/api/stats")
            assert failed["last_error"] == "no_speech" and failed["reply_stage"] == "error"
            failure = False
            await turn()  # Diagnostic error is retained until the next turn starts.
            first_theme = next_theme((await get("/health"))["selected_theme"])
            await button(1)
            await wait_for("/health", lambda d: d["selected_theme"] == first_theme)
            activity = await play_topic(2, first_theme)
            assert not activity["camera_enabled"] and not activity["hints_enabled"]
            transcript = "第一桌的测试词水杉"
            await turn()
            await wait_for("/health", lambda data: data["ambient_listening"])
            await wait_for("/api/activity", lambda data: data["history_turns"] == 1)
            second_theme = next_theme(first_theme)
            activity = await play_topic(1, second_theme)
            assert activity["history_turns"] == 1
            await turn(interrupt=True)
            activity = await get("/api/activity")
            assert activity["state"] == "active" and activity["history_turns"] == 2
            await play_topic(1, next_theme(second_theme), finish=False)
            await activity_action("pause")
            await state("paused")
            await wait_for("/api/stats", lambda d: not d["player_busy"] and d["xio_output"] == 0x84)
            await button()
            await assert_capture_quiet()
            await activity_action("resume")
            await state("hosting")
            await button()
            recording = await state("listening")
            await wait_for("/health", lambda d: d["mic_reads"] >= recording["mic_reads"] + 3)
            await activity_action("pause")
            await state("paused")
            await assert_capture_quiet()
            assert (await get("/api/activity"))["history_turns"] == 2
            await activity_action("resume")
            await state("hosting")
            await turn()
            await wait_for("/api/activity", lambda data: data["history_turns"] == 3)
            await button(2)
            ended = await wait_for("/api/activity", lambda data: data["state"] == "ended")
            assert ended["history_turns"] == 0
            await button()
            await assert_capture_quiet()
            assert (await client.post("/api/activity", json={"action": "start"})).status_code == 400
            transcript = "第二桌开始"
            joined = await play_topic(2, (await get("/health"))["selected_theme"])
            assert joined["history_turns"] == 0
            await turn()
            question, background = llm_inputs[-1]
            assert question == transcript and background["history"] == []
            assert "水杉" not in background["context"]
            await play_topic(1, next_theme(joined["theme"]), finish=False)
            await button(2)
            await wait_for("/api/activity", lambda data: data["state"] == "ended")
            await state("idle")
            await wait_for("/api/stats", lambda d: not d["player_busy"] and d["xio_output"] == 0x84)
            await assert_capture_quiet()
            stats = await get("/api/stats")
            print(json.dumps({"result": "PASS", "turns": 13, "completed": 9,
                              "interrupted": 2, "paused_mid_recording": 1, "reconnects": accepted - 1,
                              "expected_errors": 1,
                              "firmware_elf": health["elf_sha256_prefix"],
                              "activity_flow": "join/opener/next/history/interrupt/pause_during_playback/pause_during_recording/resume/end/clear/rejoin/end_during_playback",
                              "frames_rx": stats["frames_rx"],
                              "decode_failures": stats["decode_failures"],
                              "play_failures": stats["play_failures"]}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("url", help="Trusted LAN device URL")
    asyncio.run(run(parser.parse_args().url))
