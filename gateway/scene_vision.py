"""One authorized 320x240 UVC frame, processed locally. Return an aggregate only."""

import threading
from pathlib import Path


MODEL = Path(__file__).resolve().parent / "models" / "face_detection_yunet_2023mar.onnx"
_DETECTOR_LOCK = threading.Lock()
_DETECTOR = None


def _get_detector():
    global _DETECTOR
    if _DETECTOR is not None:
        return _DETECTOR
    with _DETECTOR_LOCK:
        if _DETECTOR is None:
            import cv2
            import numpy as np

            # Load from bytes for Windows paths containing Chinese characters.
            detector = cv2.FaceDetectorYN.create(
                "onnx",
                np.fromfile(MODEL, dtype=np.uint8),
                np.empty(0, dtype=np.uint8),
                (320, 240),
            )
            detector.setScoreThreshold(0.75)
            _DETECTOR = detector
        return _DETECTOR


def warmup():
    """Pre-import vision libraries and load the YuNet detector once."""
    from PIL import Image  # noqa: F401

    _get_detector()


def _decode_bgr_320x240(jpeg: bytes):
    import cv2
    import numpy as np

    if not isinstance(jpeg, (bytes, bytearray, memoryview)):
        raise ValueError("unexpected_snapshot_format")
    buf = bytes(jpeg)
    if len(buf) < 4 or buf[:2] != b"\xff\xd8" or buf[-2:] != b"\xff\xd9":
        raise ValueError("unexpected_snapshot_format")
    arr = np.frombuffer(buf, dtype=np.uint8)
    frame = cv2.imdecode(arr, cv2.IMREAD_COLOR)
    if frame is None or frame.shape != (240, 320, 3):
        raise ValueError("unexpected_snapshot_format")
    return frame


def detect_faces(jpeg: bytes):
    import cv2
    from PIL import Image

    frame = _decode_bgr_320x240(jpeg)
    detector = _get_detector()
    with _DETECTOR_LOCK:
        _, faces = detector.detect(frame)
    image = Image.fromarray(cv2.cvtColor(frame, cv2.COLOR_BGR2RGB))
    return image, faces


def visible_faces(jpeg: bytes) -> int:
    frame = _decode_bgr_320x240(jpeg)
    detector = _get_detector()
    with _DETECTOR_LOCK:
        _, faces = detector.detect(frame)
    return 0 if faces is None else len(faces)
