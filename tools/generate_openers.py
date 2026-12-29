"""Pre-generate 24 kHz mono PCM16LE opener audio files for firmware SPIFFS cache."""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

import httpx

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "gateway"))

from activity import SCENE_OPENERS, SCENES, THEMES  # noqa: E402
from providers import load_dashscope_api_key, strip_wav_header  # noqa: E402

DASHSCOPE_TTS_URL = "https://dashscope.aliyuncs.com/api/v1/services/aigc/multimodal-generation/generation"


def load_siliconflow_api_key() -> str:
    key = os.getenv("SILICONFLOW_API_KEY", "").strip()
    if key:
        return key
    api_file = ROOT / "API.txt"
    if not api_file.exists():
        return ""
    for line in api_file.read_text(encoding="utf-8").splitlines():
        if "siliconflow" in line.lower():
            for sep in ("：", ":"):
                if sep in line:
                    return line.split(sep, 1)[1].strip()
    return ""


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate SPIFFS opener PCM files.")
    parser.add_argument("--provider", choices=("bailian", "siliconflow"), default="bailian")
    parser.add_argument("--out-dir", default=str(ROOT / "firmware" / "spiffs_data"))
    parser.add_argument("--model", default="")
    parser.add_argument("--voice", default="")
    args = parser.parse_args()

    if args.provider == "bailian":
        api_key = load_dashscope_api_key()
        model = args.model or "qwen3-tts-flash"
        voice = args.voice or "Cherry"
        if not api_key:
            print("DASHSCOPE_API_KEY or Bailian entry in API.txt is required", file=sys.stderr)
            return 1
    else:
        api_key = load_siliconflow_api_key()
        model = args.model or "FunAudioLLM/CosyVoice2-0.5B"
        voice = args.voice or "FunAudioLLM/CosyVoice2-0.5B:anna"
        if not api_key:
            print("SILICONFLOW_API_KEY or SiliconFlow entry in API.txt is required", file=sys.stderr)
            return 1

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    with httpx.Client(timeout=30) as client:
        for scene in SCENES:
            for theme, (_, default_opener) in THEMES.items():
                text = SCENE_OPENERS.get(scene, {}).get(theme, default_opener)
                prefix = "op2" if scene == "social" else "op"
                target = out_dir / f"{prefix}_{scene}_{theme}.pcm"
                if args.provider == "bailian":
                    response = client.post(
                        DASHSCOPE_TTS_URL,
                        headers={"Authorization": f"Bearer {api_key}"},
                        json={
                            "model": model,
                            "input": {
                                "text": text,
                                "voice": voice,
                                "language_type": "Chinese",
                            },
                        },
                    )
                    response.raise_for_status()
                    url = response.json()["output"]["audio"]["url"]
                    wav_resp = client.get(url)
                    wav_resp.raise_for_status()
                    pcm = strip_wav_header(wav_resp.content)
                else:
                    response = client.post(
                        "https://api.siliconflow.cn/v1/audio/speech",
                        headers={"Authorization": f"Bearer {api_key}"},
                        json={
                            "model": model,
                            "input": text,
                            "voice": voice,
                            "response_format": "pcm",
                            "sample_rate": 24000,
                        },
                    )
                    response.raise_for_status()
                    pcm = response.content
                    if len(pcm) % 2:
                        pcm = pcm[:-1]
                target.write_bytes(pcm)
                print(f"wrote {target.name}: {len(pcm)} bytes ({len(pcm) / 48000:.2f}s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
