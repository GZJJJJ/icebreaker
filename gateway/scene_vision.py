"""One authorized 320x240 UVC frame, processed locally. Return an aggregate only."""

import io
from pathlib import Path


MODEL = Path(__file__).resolve().parent / "models" / "face_detection_yunet_2023mar.onnx"


def detect_faces(jpeg: bytes):
    import cv2
    import numpy as np
    from PIL import Image

    with Image.open(io.BytesIO(jpeg)) as image:
        if image.format != "JPEG" or image.size != (320, 240):
            raise ValueError("unexpected_snapshot_format")
        image = image.convert("RGB")
    frame = cv2.cvtColor(np.asarray(image), cv2.COLOR_RGB2BGR)
    # Load from bytes for Windows paths containing Chinese characters.
    detector = cv2.FaceDetectorYN.create("onnx", np.fromfile(MODEL, dtype=np.uint8),
                                         np.empty(0, dtype=np.uint8), (320, 240))
    detector.setScoreThreshold(0.75)
    _, faces = detector.detect(frame)
    return image, faces


def visible_faces(jpeg: bytes) -> int:
    _, faces = detect_faces(jpeg)
    return 0 if faces is None else len(faces)
