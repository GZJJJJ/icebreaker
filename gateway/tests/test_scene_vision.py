"""Regression tests for visible facial cues in camera snapshots."""

import scene_vision


def test_expression_order_uses_face_centers(monkeypatch):
    # The widest face starts furthest left, but its center is on the right.
    faces = [((10, 10, 160, 80), "平静"), ((40, 90, 30, 30), "微笑")]
    monkeypatch.setattr(scene_vision, "labeled_faces", lambda jpeg: (None, faces))

    assert scene_vision.scene_expressions(b"frame") == ("微笑", "平静")


def test_missing_expression_model_keeps_face_boxes(monkeypatch):
    from PIL import Image

    image = Image.new("RGB", (320, 240))
    boxes = [(10, 15, 45, 50), (100, 25, 60, 70)]
    monkeypatch.setattr(scene_vision, "detect_faces", lambda jpeg, detector: (image, boxes))

    def unavailable():
        raise FileNotFoundError("missing FER+ model")

    monkeypatch.setattr(scene_vision, "expression_model", unavailable)
    _, labeled = scene_vision.labeled_faces(b"frame")
    assert labeled == [(box, "不确定") for box in boxes]
