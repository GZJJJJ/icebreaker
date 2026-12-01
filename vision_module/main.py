# -*- coding: utf-8 -*-
"""
破冰小子 · 现场社交态势感知原型
用法:
    python main.py <图片路径>
    python main.py <图片路径> --out result.json
输出:
    场景状态(每个人的情绪/视线 + 聊天进展 + 氛围) + 产品建议动作 (JSON)
"""
import argparse
import json
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from pipeline import analyze_image
from decision import decide


def main():
    parser = argparse.ArgumentParser(description="破冰小子 现场情绪感知原型")
    parser.add_argument("image", help="现场图片路径 (jpg/png)")
    parser.add_argument("--out", default=None, help="结果保存路径(JSON), 可选")
    args = parser.parse_args()

    if not os.path.exists(args.image):
        print("[错误] 找不到图片文件: %s" % args.image)
        sys.exit(1)

    try:
        scene = analyze_image(args.image)
    except Exception as e:
        print("[错误] 图片分析失败: %s" % e)
        sys.exit(2)

    result = {
        "image": os.path.abspath(args.image),
        "scene_state": scene,
        "decision": decide(scene),
    }

    text = json.dumps(result, ensure_ascii=False, indent=2)
    print(text)

    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(text)
        print("\n[已保存] %s" % args.out)


if __name__ == "__main__":
    main()
