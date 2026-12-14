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


def load_api_key() -> str:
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
    parser.add_argument("--out-dir", default=str(ROOT / "firmware" / "spiffs_data"))
    parser.add_argument("--model", default="FunAudioLLM/CosyVoice2-0.5B")
    parser.add_argument("--voice", default="FunAudioLLM/CosyVoice2-0.5B:anna")
    args = parser.parse_args()

    api_key = load_api_key()
    if not api_key:
        print("SILICONFLOW_API_KEY or API.txt is required", file=sys.stderr)
        return 1

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    with httpx.Client(timeout=30) as client:
        for scene in SCENES:
            for theme, (_, default_opener) in THEMES.items():
                text = SCENE_OPENERS.get(scene, {}).get(theme, default_opener)
                prefix = "op2" if scene == "social" else "op"
                target = out_dir / f"{prefix}_{scene}_{theme}.pcm"
                response = client.post(
                    "https://api.siliconflow.cn/v1/audio/speech",
                    headers={"Authorization": f"Bearer {api_key}"},
                    json={
                        "model": args.model,
                        "input": text,
                        "voice": args.voice,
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
