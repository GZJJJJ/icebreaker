"""Regression tests for visible facial cues in camera snapshots."""

import scene_vision


def test_expression_order_uses_face_centers(monkeypatch):
    # The widest face starts furthest left, but its center is on the right.
    faces = [((10, 10, 160, 80), "平静"), ((40, 90, 30, 30), "微笑")]
    monkeypatch.setattr(scene_vision, "labeled_faces", lambda jpeg: (None, faces))

    assert scene_vision.scene_expressions(b"frame") == ("微笑", "平静")
