"""One authorized 320x240 UVC frame, processed locally. Return an aggregate only."""

import io
from functools import lru_cache
from threading import Lock

import cv2
import numpy as np
from pathlib import Path


MODEL = Path(__file__).resolve().parent / "models" / "face_detection_yunet_2023mar.onnx"


def create_face_detector():
    # Load from bytes for Windows paths containing Chinese characters.
    detector = cv2.FaceDetectorYN.create("onnx", np.fromfile(MODEL, dtype=np.uint8),
                                         np.empty(0, dtype=np.uint8), (320, 240))
    detector.setScoreThreshold(0.75)
    return detector


def detect_faces(jpeg: bytes, detector=None):
    from PIL import Image

    with Image.open(io.BytesIO(jpeg)) as image:
        if image.format != "JPEG" or image.size != (320, 240):
            raise ValueError("unexpected_snapshot_format")
        image = image.convert("RGB")
    frame = cv2.cvtColor(np.asarray(image), cv2.COLOR_RGB2BGR)
    if detector is None:
        detector = create_face_detector()
    _, faces = detector.detect(frame)
    return image, faces


def visible_faces(jpeg: bytes) -> int:
    _, faces = detect_faces(jpeg)
    return 0 if faces is None else len(faces)


_expression_lock = Lock()
EXPRESSION_MODEL = Path(__file__).resolve().parents[1] / "vision_module/models/emotion-ferplus-8.onnx"
EXPRESSIONS = ("平静", "微笑", "惊讶样", "悲伤样", "生气样", "厌恶样", "害怕样", "轻蔑样")


@lru_cache(maxsize=1)
def expression_model():
    return cv2.dnn.readNetFromONNX(np.fromfile(EXPRESSION_MODEL, dtype=np.uint8))


def expression(gray, box):
    x, y, w, h = map(int, box)
    crop = gray[max(0, y):max(0, y+h), max(0, x):max(0, x+w)]
    if min(crop.shape) < 28:
        return "脸部太小"
    with _expression_lock:
        net = expression_model()
        net.setInput(cv2.dnn.blobFromImage(cv2.resize(crop, (64, 64), interpolation=cv2.INTER_AREA)))
        logits = net.forward().ravel()
    weights = np.exp(logits - logits.max())
    if weights.max() / weights.sum() < 0.65:
        return "不确定"
    return EXPRESSIONS[int(logits.argmax())]


def labeled_faces(jpeg, detector=None):
    image, faces = detect_faces(jpeg, detector)
    gray = np.asarray(image.convert("L"))
    labeled = []
    for face in (() if faces is None else faces):
        box = face[:4]
        try:
            label = expression(gray, box)
        except (OSError, cv2.error):
            label = "不确定"
        labeled.append((box, label))
    return image, labeled


def scene_expressions(jpeg):
    _, labeled = labeled_faces(jpeg)
    # Give the image reader a stable spatial reference without identifying people.
    labeled.sort(key=lambda face: (face[0][0] + face[0][2] / 2, face[0][1] + face[0][3] / 2))
    return tuple(label for _, label in labeled)
