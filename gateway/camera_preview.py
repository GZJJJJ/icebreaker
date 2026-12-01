"""Local desktop preview of frames captured by the Icebreaker UVC module."""

import argparse
import base64
import json
import queue
import threading
import time
import tkinter as tk
from datetime import datetime
from functools import lru_cache

import cv2
from PIL import Image, ImageDraw, ImageFont, ImageTk
from websockets.exceptions import WebSocketException
from websockets.sync.client import connect

from scene_vision import create_face_detector, labeled_faces


INTERVAL = 1.0
CAPTURE_TIMEOUT = 22.0
TITLE = "破冰小子 · 人脸与表情实时观察"
@lru_cache(maxsize=1)
def label_font():
    return ImageFont.truetype("msyh.ttc", 16)


def annotate(jpeg, detector=None):
    image, faces = labeled_faces(jpeg, detector)
    image = image.resize((640, 480), Image.Resampling.BILINEAR)
    draw = ImageDraw.Draw(image)
    for (x, y, width, height), label in faces:
        left = max(0, min(540, round(2*x)))
        top = max(0, min(455, round(2*y)-24))
        draw.rectangle((round(2 * x), round(2 * y), round(2 * (x + width)),
                        round(2 * (y + height))), outline="#54e1a3", width=3)
        draw.rectangle((left, top, left + 86, top + 23), fill="#122c27")
        draw.text((left + 4, top), label, font=label_font(), fill="white")
    return image, len(faces)


def render_frames(frames, updates):
    detector = None
    while (item := frames.get()) is not None:
        encoded, stamp = item
        try:
            if detector is None:
                detector = create_face_detector()
            image, count = annotate(base64.b64decode(encoded, validate=True), detector)
        except (ValueError, OSError, cv2.error) as exc:
            updates.put(("retry", "画面处理失败 · " + type(exc).__name__))
            continue
        updates.put(("frame", (image, count, stamp)))


def replace_pending(frames, item):
    # A single producer and a single consumer; keep the newest unprocessed frame.
    try:
        frames.get_nowait()
    except queue.Empty:
        pass
    frames.put_nowait(item)


def preview_connection(ws, commands, updates, closed, camera_test=False):
    def send(event, **fields):
        ws.send(json.dumps({"event": event, **fields}))

    selected = None
    active = False
    deadline = None
    next_capture = 0.0
    shared_camera = False
    audio_until = 0.0
    last_request = 0.0
    frames = queue.Queue(maxsize=1)
    renderer = threading.Thread(target=render_frames, args=(frames, updates), daemon=True)
    renderer.start()
    updates.put(("idle", "等待破冰小子连接 Gateway…"))
    try:
        while not closed.is_set():
            try:
                command = commands.get_nowait()
            except queue.Empty:
                command = None
            if command == "stop":
                return
            if command == "start" and selected:
                active = True
                send("camera.follow", consent=True, share_observations=True)
                next_capture = time.monotonic() + (5 if shared_camera and not camera_test else 0)
                updates.put(("active", "正在采集第一帧…"))

            now = time.monotonic()
            if deadline is not None and now >= deadline:
                updates.put(("idle", "拍摄超时 · 请检查板上的 UVC 模组"))
                return
            # An upper bound for this optional display consumer on the shared serial link.
            due = max(next_capture, audio_until, last_request + (1 / 6 if camera_test else 0))
            if active and deadline is None and now >= due:
                send("camera.capture", consent=True, **({"continuous": True} if camera_test else {}))
                last_request = now
                deadline = now + CAPTURE_TIMEOUT
            try:
                timeout = min(0.2, due - now) if active and deadline is None and due > now else 0.2
                message = json.loads(ws.recv(timeout=timeout))
            except TimeoutError:
                continue

            event = message["event"]
            if event == "debug.status":
                devices = message["devices"]
                available = [device["id"] for device in devices if device["camera"] and device.get("table_state") != "paused"]
                shared_camera = any(d.get("hands_free") and (d.get("usb") or {}).get("camera")
                                    for d in devices if d["id"] in available)
                if selected and selected not in available:
                    paused = any(d["id"] == selected and d.get("table_state") == "paused" for d in devices)
                    updates.put(("idle", "设备已暂停采集" if paused else "设备已断开 · 等待重新连接"))
                    return
                if not selected and len(available) == 1:
                    selected = available[0]
                    send("debug.select", device_id=selected)
                    updates.put(("ready", "设备在线 · 等待开始"))
                elif not selected and devices:
                    reason = "设备在线 · 等待摄像头能力"
                    if available:
                        reason = "发现多个摄像设备 · 请仅保留要演示的破冰小子"
                    elif any(d.get("table_state") == "paused" for d in devices):
                        reason = "设备已暂停采集"
                    updates.put(("idle", reason))
            elif event == "debug.reset" and message.get("reason") != "device_selected":
                if camera_test and message.get("reason") in {"activity_ended", "session_ended"}:
                    deadline = None
                    audio_until = 0.0
                    updates.put(("speech", "等待说话"))
                    continue
                updates.put(("idle", "设备状态已重置 · 预览停止"))
                return
            elif event == "debug.gap":
                updates.put(("idle", "预览通道丢失事件 · 请重新开始"))
                return
            elif active and event == "debug.error":
                if message.get("code") == "camera_busy":
                    deadline = None
                    next_capture = time.monotonic() + 0.4
                    continue
                updates.put(("idle", "预览停止 · " + message["code"]))
                return
            elif active and event == "debug.event" and message.get("connection_id") == selected:
                payload = message["payload"]
                payload_event = payload["event"]
                if payload_event in {"ambient.final", "asr.final"}:
                    words = payload.get("text", "").strip()
                    updates.put(("speech", "听到「" + words + "」" if words else "收到声音，没听清"))
                elif payload_event == "session.state" and payload.get("reason") == "voice_barge_in":
                    updates.put(("speech", "听到插话，已停播"))
                if payload_event == "reply.stage" and payload.get("stage") == "sending":
                    audio_until = time.monotonic() + 12
                    updates.put(("active", "正在传送回复语音 · 保留最近一帧"))
                if payload_event == "session.state" and payload.get("state") in {"listening", "thinking"}:
                    audio_until = time.monotonic() + CAPTURE_TIMEOUT
                if payload_event in {"reply.metrics", "host.yield"} or (payload_event == "session.state" and
                        payload.get("state") in {"idle", "interrupted", "ended"}):
                    audio_until = 0.0
                if payload_event == "activity.state" and (payload.get("state") == "paused" or
                        (payload.get("state") == "ended" and not camera_test)):
                    updates.put(("idle", "活动已暂停或结束 · 预览停止"))
                    return
                if payload_event == "camera.capture.error":
                    deadline = None
                    if payload["code"] in {"cancelled", "not_authorized"}:
                        return
                    if payload["code"] not in {"busy", "frame_lost"}:
                        updates.put(("retry", "等待摄像头画面 · " + payload["code"]))
                    quick_retry = camera_test and payload["code"] in {"busy", "frame_lost"}
                    next_capture = time.monotonic() + (0.25 if quick_retry else 2)
                if payload_event == "camera.scene.data" or (payload_event == "camera.snapshot.data" and deadline is not None):
                    if payload_event == "camera.snapshot.data":
                        deadline = None
                    stamp = datetime.now().strftime("%H:%M:%S.%f")[:-3] if camera_test else datetime.now().strftime("%H:%M:%S")
                    replace_pending(frames, (payload["jpeg_base64"], stamp))
                    next_capture = time.monotonic()
                    if not camera_test:
                        next_capture += 5 if shared_camera else INTERVAL
    finally:
        if deadline is not None:
            try:
                send("camera.cancel")
            except WebSocketException:
                pass
        replace_pending(frames, None)
        renderer.join()


def preview_worker(port, commands, updates, closed, camera_test=False):
    uri = f"ws://127.0.0.1:{port}/debug"
    while not closed.is_set():
        try:
            with connect(uri, proxy=None, open_timeout=2, close_timeout=0.5, max_size=256 * 1024) as socket:
                preview_connection(socket, commands, updates, closed, camera_test)
        except (OSError, TimeoutError, WebSocketException):
            updates.put(("idle", "等待本机 Gateway 启动…"))
        if not closed.is_set():
            # A reconnect never inherits an earlier start press.
            updates.put(("reconnecting", None))
            closed.wait(1.5)


class PreviewWindow:
    def __init__(self, root, port, live=False, camera_test=False):
        self.root = root
        self.photo = None
        self.running = False
        self.live = live
        self.candidate = self.stable = None
        self.change = ""
        self.closed = threading.Event()
        self.commands = queue.Queue()
        self.updates = queue.SimpleQueue()

        root.title(TITLE)
        root.configure(bg="#111a24", padx=24, pady=18)
        root.resizable(False, False)
        tk.Label(root, text="人脸与表情观察", bg="#111a24", fg="#f0f6fb",
                 font=("Microsoft YaHei UI", 20, "bold")).pack(anchor="w")
        self.status = tk.Label(root, text="正在连接 Gateway…", bg="#111a24", fg="#a4bfd0",
                               font=("Microsoft YaHei UI", 10))
        self.status.pack(anchor="w", pady=(1, 12))
        self.canvas = tk.Canvas(root, width=640, height=480, bg="#0b121a", highlightthickness=0)
        self.canvas.pack()
        self.detail = tk.Label(root, bg="#111a24", fg="#d8e7ed", font=("Microsoft YaHei UI", 11))
        self.detail.pack(anchor="w", pady=(12, 8))
        self.speech = tk.Label(root, text="等待说话", bg="#111a24", fg="#f0f6fb", wraplength=620,
                               justify="left", font=("Microsoft YaHei UI", 11))
        self.speech.pack(anchor="w", pady=(0, 8))
        controls = tk.Frame(root, bg="#111a24")
        controls.pack(fill="x")
        self.start = tk.Button(controls, text="在场人员同意后开始检测", command=self.start_preview,
                               bg="#1fae80", fg="#071714", disabledforeground="#82989a",
                               font=("Microsoft YaHei UI", 10), padx=12, pady=5, state="disabled", relief="flat")
        self.start.pack(side="left")
        self.stop = tk.Button(controls, text="停止采集", command=self.stop_preview, bg="#26384a",
                              fg="#f0f6fb", disabledforeground="#8ca1b2", font=("Microsoft YaHei UI", 10),
                              padx=12, pady=5, state="disabled", relief="flat")
        self.stop.pack(side="left", padx=8)
        tk.Label(controls, text="320 × 240 · 本机人脸检测", bg="#111a24", fg="#a4bfd0",
                 font=("Microsoft YaHei UI", 10)).pack(side="right")
        self.clear_frame("等待设备画面")
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<Escape>", lambda _: self.stop_preview())
        self.worker = threading.Thread(target=preview_worker, args=(port, self.commands, self.updates, self.closed, camera_test),
                                       daemon=True)
        self.worker.start()
        root.after(60, self.update)

    def clear_frame(self, label):
        self.stable = self.candidate = None
        self.change = ""
        self.root.title(TITLE)
        self.canvas.delete("all")
        self.image_item = None
        self.photo = None
        self.canvas.create_text(320, 240, text=label, fill="#a4bfd0", font=("Microsoft YaHei UI", 13))
        self.detail.configure(text="可见人脸 —")

    def start_preview(self):
        self.running = True
        self.start.configure(state="disabled")
        self.stop.configure(state="normal")
        self.commands.put("start")

    def stop_preview(self):
        self.live = False
        self.speech.configure(text="")
        if self.running:
            self.running = False
            self.stop.configure(state="disabled")
            self.status.configure(text="采集已停止")
            self.clear_frame("采集已停止")
            self.commands.put("stop")

    def update(self):
        latest_image = None
        while not self.updates.empty():
            kind, value = self.updates.get()
            if kind == "frame" and self.running:
                image, count, captured_at = value
                latest_image = image
                if self.candidate == count and self.stable != count:
                    if self.stable is not None:
                        delta = count - self.stable
                        self.change = f"   ·   {captured_at} 画面人数{'增加' if delta > 0 else '减少'} {abs(delta)}"
                    self.stable = count
                self.candidate = count
                self.detail.configure(text=f"可见人脸 {count} 张{self.change}   ·   最近一帧 {captured_at}")
                self.root.title(f"{TITLE} · {count} 张脸 · {captured_at}")
                self.status.configure(text="会话视觉开启：开场、有人加入、定时复看或视觉提问时发图给阿里模型")
            elif kind == "speech" and self.running:
                self.speech.configure(text=value)
            elif kind == "ready":
                self.status.configure(text=value)
                self.start.configure(state="normal")
                if self.live and not self.running:
                    self.start_preview()
            elif kind == "active" and self.running:
                self.status.configure(text=value)
            elif kind == "retry" and self.running:
                self.status.configure(text=value)
                if self.photo is None:
                    self.clear_frame(value)
                self.root.title(TITLE + " · " + value)
            elif kind in {"idle", "reconnecting"}:
                latest_image = None
                self.running = False
                self.speech.configure(text="等待说话")
                self.start.configure(state="disabled")
                self.stop.configure(state="disabled")
                if value is not None:
                    self.status.configure(text=value)
                    self.clear_frame("等待设备画面")
        if latest_image is not None and self.running:
            self.photo = ImageTk.PhotoImage(latest_image)
            if self.image_item is None:
                self.canvas.delete("all")
                self.image_item = self.canvas.create_image(0, 0, image=self.photo, anchor="nw")
            else:
                self.canvas.itemconfigure(self.image_item, image=self.photo)
        self.root.after(30, self.update)

    def close(self):
        self.closed.set()
        self.worker.join(timeout=1)
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=TITLE)
    parser.add_argument("--port", type=int, default=8765, help="本机 Gateway 端口")
    parser.add_argument("--camera-test", action="store_true", help="持续测试摄像头，收到一帧后立即请求下一帧")
    parser.add_argument("--live", action="store_true", help="设备就绪后自动连续预览，断开后等待重连")
    args = parser.parse_args()
    cv2.setNumThreads(1)
    root = tk.Tk()
    PreviewWindow(root, args.port, args.live or args.camera_test, args.camera_test)
    root.mainloop()


if __name__ == "__main__":
    main()
