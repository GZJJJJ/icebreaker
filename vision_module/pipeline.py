# -*- coding: utf-8 -*-
"""
流水线: Step1 预处理 -> Step2 人脸检测与跟踪 -> Step3 表情识别 -> Step4 场景状态
架构: YuNet(大姿态人脸检测, 解决低头/侧脸漏检) + MediaPipe(表情系数 + 头部姿态)
原型阶段为"单帧简化版", 时序融合留到下一里程碑, 接口保持不变。
"""
import math
import os

import cv2
import numpy as np
from PIL import Image as PILImage

import mediapipe as mp
from mediapipe.tasks import python as mp_python
from mediapipe.tasks.python import vision

_DIR = os.path.dirname(os.path.abspath(__file__))
YUNET_PATH = os.path.join(_DIR, "models", "face_detection_yunet_2023mar.onnx")
if not os.path.isfile(YUNET_PATH):
    YUNET_PATH = os.path.join(_DIR, "..", "gateway", "models", "face_detection_yunet_2023mar.onnx")
LANDMARKER_URL = ("https://storage.googleapis.com/mediapipe-models/face_landmarker/"
                  "face_landmarker/float16/1/face_landmarker.task")
LANDMARKER_PATH = os.path.join(_DIR, "models", "face_landmarker.task")
FERPLUS_URL = ("https://media.githubusercontent.com/media/onnx/models/main/"
               "validated/vision/body_analysis/emotion_ferplus/model/"
               "emotion-ferplus-8.onnx")
FERPLUS_PATH = os.path.join(_DIR, "models", "emotion-ferplus-8.onnx")
MAX_FACES = 6
YUNET_SCORE = 0.55          # YuNet 置信度阈值(调低以召回低头/侧脸)
EYE_DOWN_AWAY = 0.40        # 眼睛向下注视均值超过该值 -> 在看手机/桌面(头可能没低)
YAW_AWAY_DEG = 60.0         # 水平转头超过该角度(基本背离对话圈) -> 看向别处
                            # 注意: 30-60°的侧头是"在和旁边的人交流", 不算走神——
                            # 真实聊天中人们互相看对方而非看镜头
PITCH_AWAY_DEG = 18.0       # 低头/仰头超过该角度 -> 看向别处(低头看手机)
                            # 桌面机器人摄像头与面部近乎同高, 18度已是明显低头
NEG_CONF_MIN = 0.45         # FER+ 判负面情绪所需的最低概率(防误判)

# FER+ 输出类别顺序(固定) -> 项目标签映射
FERPLUS_LABELS = ["neutral", "happy", "surprised",
                  "negative", "negative", "negative", "negative", "negative"]
FERPLUS_DETAIL = ["neutral", "happiness", "surprise",
                  "sadness", "anger", "disgust", "fear", "contempt"]

_yunet = None
_landmarker = None
_ferplus = None


def _get_yunet():
    global _yunet
    if _yunet is None:
        # np.fromfile 支持中文路径, 再从内存缓冲加载模型(绕开OpenCV的路径限制)
        model_buf = np.fromfile(YUNET_PATH, dtype=np.uint8)
        _yunet = cv2.FaceDetectorYN.create("onnx", model_buf,
                                           np.array([], dtype=np.uint8),
                                           (320, 320))
        # 缓冲区重载可能不应用score_threshold参数, 这里显式设置以确保生效
        _yunet.setScoreThreshold(YUNET_SCORE)
    return _yunet


def _get_landmarker():
    """懒加载人脸关键点模型(首次运行自动下载, 约 3MB)。"""
    global _landmarker
    if _landmarker is None:
        if not os.path.exists(LANDMARKER_PATH):
            os.makedirs(os.path.dirname(LANDMARKER_PATH), exist_ok=True)
            print("[初始化] 首次运行, 正在下载人脸模型(约3MB)...")
            import urllib.request
            urllib.request.urlretrieve(LANDMARKER_URL, LANDMARKER_PATH)
            print("[初始化] 模型下载完成")
        with open(LANDMARKER_PATH, "rb") as f:
            model_bytes = f.read()
        options = vision.FaceLandmarkerOptions(
            # 用字节流加载模型: MediaPipe底层不支持含中文的文件路径
            base_options=mp_python.BaseOptions(model_asset_buffer=model_bytes),
            running_mode=vision.RunningMode.IMAGE,
            num_faces=1,  # 裁剪后逐脸分析, 每张裁剪图只需 1 张脸
            output_face_blendshapes=True,
            output_facial_transformation_matrixes=True,
        )
        _landmarker = vision.FaceLandmarker.create_from_options(options)
    return _landmarker


def _get_ferplus():
    """懒加载 FER+ 深度情绪模型(ONNX, 经 OpenCV dnn 从内存加载, 支持中文路径)。"""
    global _ferplus
    if _ferplus is None:
        if not os.path.exists(FERPLUS_PATH):
            os.makedirs(os.path.dirname(FERPLUS_PATH), exist_ok=True)
            print("[初始化] 正在下载深度情绪模型FER+(约33MB, 首次运行一次)...")
            import urllib.request
            urllib.request.urlretrieve(FERPLUS_URL, FERPLUS_PATH)
        buf = np.fromfile(FERPLUS_PATH, dtype=np.uint8)
        _ferplus = cv2.dnn.readNetFromONNX(buf)
    return _ferplus


def _emotion_from_ferplus(bgr, box):
    """
    深度情绪识别(主通道): FER+ 模型, 输入64x64灰度人脸, 输出8类情绪概率。
    返回 (emotion, detail, confidence) 或 None(模型不可用时走规则兜底)。
    detail 为细粒度标签(sadness/anger/...), 用于识别"伤心"等含蓄负面情绪。
    """
    try:
        net = _get_ferplus()
    except Exception as e:
        print("[警告] FER+模型不可用, 回退到规则识别: %s" % e)
        return None
    x, y, w, h = box
    H, W = bgr.shape[:2]
    x0, y0 = max(0, x), max(0, y)
    x1, y1 = min(W, x + w), min(H, y + h)
    if x1 - x0 < 16 or y1 - y0 < 16:
        return None
    face = bgr[y0:y1, x0:x1]
    gray = cv2.cvtColor(face, cv2.COLOR_BGR2GRAY)
    gray = cv2.resize(gray, (64, 64), interpolation=cv2.INTER_AREA)
    blob = gray.astype(np.float32).reshape(1, 1, 64, 64)
    net.setInput(blob)
    logits = net.forward().flatten()
    # softmax
    e = np.exp(logits - logits.max())
    probs = e / e.sum()
    idx = int(probs.argmax())
    emotion = FERPLUS_LABELS[idx]
    detail = FERPLUS_DETAIL[idx]
    conf = float(probs[idx])
    # 负面情绪需要足够的概率才判负面, 否则视为中性(防误判)
    if emotion == "negative" and conf < NEG_CONF_MIN:
        emotion, detail = "neutral", "neutral"
        conf = float(probs[0])
    return emotion, detail, round(conf, 2)


def _emotion_from_blendshapes(bs):
    """
    Step 3(规则版): 用 52 维面部表情系数近似判断情绪。
    smile: 嘴角上扬  frown: 撇嘴  jaw+brow_up: 惊讶  brow_down: 皱眉(负面)
    后续可替换为深度学习情绪分类模型, 本函数签名不变。
    """
    smile = (bs.get("mouthSmileLeft", 0) + bs.get("mouthSmileRight", 0)) / 2
    frown = (bs.get("mouthFrownLeft", 0) + bs.get("mouthFrownRight", 0)) / 2
    jaw = bs.get("jawOpen", 0)
    brow_up = bs.get("browInnerUp", 0)
    brow_down = (bs.get("browDownLeft", 0) + bs.get("browDownRight", 0)) / 2

    if smile > 0.35:
        return "happy", round(float(smile), 2)
    if frown > 0.30 or brow_down > 0.55:
        return "negative", round(float(max(frown, brow_down)), 2)
    if brow_up > 0.50 and jaw > 0.10:
        return "surprised", round(float(brow_up), 2)
    return "neutral", round(float(1.0 - smile), 2)


def _head_angles(transformation_matrix):
    """
    从 MediaPipe 的 4x4 头部变换矩阵提取欧拉角(度)。
    返回 (yaw水平转头, pitch低头仰头), 均为绝对角度近似值。
    """
    m = transformation_matrix
    r00, r10, r20 = m[0][0], m[1][0], m[2][0]
    r21, r22 = m[2][1], m[2][2]
    sy = math.sqrt(r00 * r00 + r10 * r10)
    if sy < 1e-6:
        yaw = math.atan2(-r20, 0.0)
    else:
        yaw = math.atan2(-r20, sy)
    pitch = math.atan2(r21, r22)
    return abs(math.degrees(yaw)), abs(math.degrees(pitch))


def _gaze(yaw_deg, pitch_deg, bs=None):
    """
    视线状态判定(三维信号):
    1. 俯角大 -> 低头(看手机/桌面)
    2. 大角度转头 -> 背离对话圈
    3. 眼睛向下注视 -> 看手机(头没低但眼睛朝下, 如手持手机)
    30-60°的侧头视为"在和旁边的人交流", 不算走神。
    """
    if yaw_deg > YAW_AWAY_DEG or pitch_deg > PITCH_AWAY_DEG:
        return "away"
    if bs is not None:
        eye_down = (bs.get("eyeLookDownLeft", 0) + bs.get("eyeLookDownRight", 0)) / 2
        if eye_down > EYE_DOWN_AWAY:
            return "away"
    return "at_scene"


def _detect_faces_bgr(bgr):
    """Step 2: YuNet 检测所有人脸框(对低头/侧脸更鲁棒)。返回 [(x,y,w,h,score)]。"""
    h, w = bgr.shape[:2]
    detector = _get_yunet()
    detector.setInputSize((w, h))
    ret, faces = detector.detect(bgr)
    boxes = []
    if faces is not None:
        for f in faces:
            x, y, fw, fh, score = int(f[0]), int(f[1]), int(f[2]), int(f[3]), float(f[-1])
            if score >= YUNET_SCORE:
                boxes.append((x, y, fw, fh, score))
    return boxes


def _crop_margin(rgb, x, y, w, h, ratio=0.35):
    """按比例外扩裁剪人脸区域, 给 MediaPipe 留出上下文。"""
    H, W = rgb.shape[:2]
    mx, my = int(w * ratio), int(h * ratio)
    x0, y0 = max(0, x - mx), max(0, y - my)
    x1, y1 = min(W, x + w + mx), min(H, y + h + my)
    return rgb[y0:y1, x0:x1]


def analyze_image(image_path):
    """
    主入口: 输入图片路径, 返回场景状态 dict。
    这是与外界对接的唯一接口, 后续加视频/HTTP时保持返回结构不变。
    """
    # Step 1: 预处理 —— Pillow 读取(支持中文路径), 得到 RGB 与 BGR 两份
    pil_img = PILImage.open(image_path).convert("RGB")
    rgb = np.array(pil_img)
    bgr = cv2.cvtColor(rgb, cv2.COLOR_RGB2BGR)

    landmarker = _get_landmarker()

    # Step 2: YuNet 找出所有人
    boxes = _detect_faces_bgr(bgr)

    persons = []
    for i, (x, y, w, h, score) in enumerate(boxes):
        # Step 3: 逐脸裁剪 -> MediaPipe 表情系数 + 头部姿态
        crop = _crop_margin(rgb, x, y, w, h)
        if crop.size == 0:
            continue
        mp_image = mp.Image(image_format=mp.ImageFormat.SRGB, data=np.ascontiguousarray(crop))
        det = landmarker.detect(mp_image)

        if not det.face_blendshapes:
            # 放大2倍重试一次(小脸/远脸更易识别)
            crop2 = cv2.resize(crop, None, fx=2, fy=2, interpolation=cv2.INTER_CUBIC)
            det = landmarker.detect(mp.Image(
                image_format=mp.ImageFormat.SRGB, data=np.ascontiguousarray(crop2)))

        if not det.face_blendshapes:
            # 兜底: YuNet确认了脸但MediaPipe读不出 => 极端姿态(如深低头), 计为低参与。
            # 框太小的视为误报, 直接跳过。
            if w >= 60:
                persons.append({
                    "id": i + 1,
                    "emotion": "unknown",
                    "confidence": round(score, 2),
                    "gaze": "away",
                    "note": "face detected but expression unreadable (extreme pose)",
                    "face_box": [x, y, w, h],
                })
            continue

        bs = {c.category_name: c.score for c in det.face_blendshapes[0]}

        # Step 3: 情绪识别 —— FER+深度模型为主, 表情系数规则为兜底
        fer = _emotion_from_ferplus(bgr, (x, y, w, h))
        if fer is not None:
            emotion, detail, conf = fer
            emotion_src = "ferplus"
        else:
            emotion, conf = _emotion_from_blendshapes(bs)
            detail = emotion if emotion != "unknown" else "unknown"
            emotion_src = "blendshapes"

        if det.facial_transformation_matrixes:
            yaw_deg, pitch_deg = _head_angles(det.facial_transformation_matrixes[0])
        else:
            yaw_deg, pitch_deg = 0.0, 0.0

        persons.append({
            "id": i + 1,
            "emotion": emotion,          # happy / negative / surprised / neutral
            "emotion_detail": detail,    # 细粒度: sadness / anger / happiness / ...
            "confidence": conf,
            "gaze": _gaze(yaw_deg, pitch_deg, bs),   # at_scene / away
            "head_yaw_deg": round(yaw_deg, 1),   # 调试用: 水平转头角度
            "head_pitch_deg": round(pitch_deg, 1),  # 调试用: 低头/仰头角度
            "face_box": [x, y, w, h],
        })

    # Step 4(单帧简化版): 聚合成聊天进展与整体氛围
    n = len(persons)
    positive = [p for p in persons if p["emotion"] in ("happy", "surprised")]
    negative = [p for p in persons if p["emotion"] == "negative"]
    # 低参与 = 明确的消极情绪, 读不出的极端姿态, 或"既平淡又不在对话中"(低头看手机/转头)
    low = [p for p in persons
           if p["emotion"] in ("negative", "unknown")
           or (p["emotion"] == "neutral" and p["gaze"] == "away")]
    engaged = [p for p in persons if p["gaze"] == "at_scene" or p["emotion"] != "neutral"]

    if n == 0:
        progress, atmosphere = "no_scene", "empty"
    elif len(low) * 2 > n:  # 严格多数人低参与才算冷场
        progress, atmosphere = "possible_cold_scene", "dull"
    elif positive and len(engaged) >= max(1, int(n * 0.6)):
        progress, atmosphere = "active_chat", "lively"
    else:
        progress, atmosphere = "ongoing_chat", "calm"

    return {
        "person_count": n,
        "persons": persons,
        "chat_progress": progress,
        "atmosphere": atmosphere,
    }
