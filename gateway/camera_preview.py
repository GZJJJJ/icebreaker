"""Local desktop preview of frames captured by the Icebreaker UVC module."""

import argparse
import base64
import json
import queue
import threading
import time
import tkinter as tk
from datetime import datetime

import cv2
from PIL import Image, ImageDraw, ImageTk
from websockets.exceptions import WebSocketException
from websockets.sync.client import connect

from scene_vision import detect_faces


INTERVAL = 0.25
CAPTURE_TIMEOUT = 22.0
MAX_TRANSIENT_ERRORS = 3
TRANSIENT_CAPTURE_ERRORS = {"capture_failed", "upload_failed", "capture_timeout", "busy"}
TITLE = "破冰小子 · 人脸检测"


def annotate(jpeg):
    image, faces = detect_faces(jpeg)
    image = image.resize((640, 480), Image.Resampling.BILINEAR)
    draw = ImageDraw.Draw(image)
    count = 0 if faces is None else len(faces)
    if faces is not None:
        for x, y, width, height, *_ in faces:
            draw.rectangle((round(2 * x), round(2 * y), round(2 * (x + width)),
                            round(2 * (y + height))), outline="#54e1a3", width=3)
    return image, count


def preview_connection(ws, commands, updates, closed):
    def send(event, **fields):
        ws.send(json.dumps({"event": event, **fields}))

    selected = None
    active = False
    deadline = None
    next_capture = 0.0
    consecutive_errors = 0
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
                consecutive_errors = 0
                next_capture = time.monotonic()
                updates.put(("active", "正在采集第一帧…"))

            now = time.monotonic()
            if deadline is not None and now >= deadline:
                deadline = None
                consecutive_errors += 1
                if consecutive_errors < MAX_TRANSIENT_ERRORS:
                    updates.put(("active", "重试抓拍中 · capture_timeout"))
                    next_capture = now + 0.5
                else:
                    updates.put(("idle", "拍摄超时 · 请检查板上的 UVC 模组"))
                    return
            if active and deadline is None and now >= next_capture:
                send("camera.capture", consent=True)
                deadline = now + CAPTURE_TIMEOUT
                now = time.monotonic()
            recv_timeout = 0.2
            if active and deadline is None:
                recv_timeout = max(0.02, min(0.2, next_capture - now))
            try:
                message = json.loads(ws.recv(timeout=recv_timeout))
            except TimeoutError:
                continue

            event = message["event"]
            if event == "debug.status":
                devices = message["devices"]
                available = [device["id"] for device in devices if device["camera"]]
                if selected and selected not in available:
                    updates.put(("idle", "设备已断开 · 等待重新连接"))
                    return
                if not selected and len(available) == 1:
                    selected = available[0]
                    send("debug.select", device_id=selected)
                    updates.put(("ready", "设备在线 · 等待开始"))
                elif not selected and devices:
                    reason = "发现多个摄像设备 · 请仅保留要演示的破冰小子" if available else "设备在线 · 等待摄像头能力"
                    updates.put(("idle", reason))
            elif event == "debug.reset" and message.get("reason") != "device_selected":
                updates.put(("idle", "设备状态已重置 · 预览停止"))
                return
            elif event == "debug.gap":
                updates.put(("idle", "预览通道丢失事件 · 请重新开始"))
                return
            elif active and event == "debug.error":
                updates.put(("idle", "预览停止 · " + message["code"]))
                return
            elif active and event == "debug.event" and message.get("connection_id") == selected:
                payload = message["payload"]
                payload_event = payload["event"]
                if payload_event == "activity.state" and payload.get("state") in {"paused", "ended"}:
                    updates.put(("idle", "活动已暂停或结束 · 预览停止"))
                    return
                if payload_event == "camera.capture.error":
                    deadline = None
                    code = payload["code"]
                    if code in TRANSIENT_CAPTURE_ERRORS:
                        consecutive_errors += 1
                        if consecutive_errors < MAX_TRANSIENT_ERRORS:
                            updates.put(("active", "重试抓拍中 · " + code))
                            next_capture = time.monotonic() + 0.5
                            continue
                    updates.put(("idle", "相机未返回画面 · " + code))
                    return
                if payload_event == "camera.snapshot.data" and deadline is not None:
                    deadline = None
                    consecutive_errors = 0
                    try:
                        image, count = annotate(base64.b64decode(payload["jpeg_base64"], validate=True))
                    except (ValueError, OSError, cv2.error) as exc:
                        updates.put(("idle", "画面处理失败 · " + type(exc).__name__))
                        return
                    updates.put(("frame", (image, count, datetime.now().strftime("%H:%M:%S"))))
                    next_capture = time.monotonic() + INTERVAL
    finally:
        if deadline is not None:
            try:
                send("camera.cancel")
            except WebSocketException:
                pass


def preview_worker(port, commands, updates, closed):
    uri = f"ws://127.0.0.1:{port}/debug"
    while not closed.is_set():
        try:
            with connect(uri, proxy=None, open_timeout=2, close_timeout=0.5, max_size=256 * 1024) as socket:
                preview_connection(socket, commands, updates, closed)
        except (OSError, TimeoutError, WebSocketException):
            updates.put(("idle", "等待本机 Gateway 启动…"))
        if not closed.is_set():
            # A reconnect never inherits an earlier start press.
            updates.put(("reconnecting", None))
            closed.wait(1.5)


class PreviewWindow:
    def __init__(self, root, port):
        self.root = root
        self.photo = None
        self.running = False
        self.closed = threading.Event()
        self.commands = queue.Queue()
        self.updates = queue.SimpleQueue()

        root.title(TITLE)
        root.configure(bg="#111a24", padx=24, pady=18)
        root.resizable(False, False)
        tk.Label(root, text="人脸检测", bg="#111a24", fg="#f0f6fb",
                 font=("Microsoft YaHei UI", 20, "bold")).pack(anchor="w")
        self.status = tk.Label(root, text="正在连接 Gateway…", bg="#111a24", fg="#a4bfd0",
                               font=("Microsoft YaHei UI", 10))
        self.status.pack(anchor="w", pady=(1, 12))
        self.canvas = tk.Canvas(root, width=640, height=480, bg="#0b121a", highlightthickness=0)
        self.canvas.pack()
        self.detail = tk.Label(root, bg="#111a24", fg="#d8e7ed", font=("Microsoft YaHei UI", 11))
        self.detail.pack(anchor="w", pady=(12, 8))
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
        tk.Label(controls, text="320 × 240 · 本机处理", bg="#111a24", fg="#a4bfd0",
                 font=("Microsoft YaHei UI", 10)).pack(side="right")
        self.clear_frame("等待设备画面")
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<Escape>", lambda _: self.stop_preview())
        self.worker = threading.Thread(target=preview_worker, args=(port, self.commands, self.updates, self.closed),
                                       daemon=True)
        self.worker.start()
        root.after(60, self.update)

    def clear_frame(self, label):
        self.canvas.delete("all")
        self.photo = None
        self.canvas.create_text(320, 240, text=label, fill="#a4bfd0", font=("Microsoft YaHei UI", 13))
        self.detail.configure(text="可见人脸 —")

    def start_preview(self):
        self.running = True
        self.start.configure(state="disabled")
        self.stop.configure(state="normal")
        self.commands.put("start")

    def stop_preview(self):
        if self.running:
            self.running = False
            self.stop.configure(state="disabled")
            self.status.configure(text="采集已停止")
            self.clear_frame("采集已停止")
            self.commands.put("stop")

    def update(self):
        while not self.updates.empty():
            kind, value = self.updates.get()
            if kind == "frame" and self.running:
                image, count, captured_at = value
                self.photo = ImageTk.PhotoImage(image)
                self.canvas.delete("all")
                self.canvas.create_image(0, 0, image=self.photo, anchor="nw")
                self.detail.configure(text=f"可见人脸 {count} 张   ·   最近一帧 {captured_at}")
                self.status.configure(text="检测中 · 来自破冰小子 UVC 模组")
            elif kind == "ready":
                self.status.configure(text=value)
                self.start.configure(state="normal")
            elif kind == "active" and self.running:
                self.status.configure(text=value)
            elif kind in {"idle", "reconnecting"}:
                self.running = False
                self.start.configure(state="disabled")
                self.stop.configure(state="disabled")
                if value is not None:
                    self.status.configure(text=value)
                    self.clear_frame("等待设备画面")
        self.root.after(30, self.update)

    def close(self):
        self.closed.set()
        self.worker.join(timeout=1)
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=TITLE)
    parser.add_argument("--port", type=int, default=8765, help="本机 Gateway 端口")
    parser.add_argument("--interval", type=float, default=INTERVAL, help="连续预览采集间隔（秒）")
    args = parser.parse_args()
    globals()["INTERVAL"] = max(0.05, args.interval)
    from scene_vision import warmup
    threading.Thread(target=warmup, daemon=True).start()
    root = tk.Tk()
    PreviewWindow(root, args.port)
    root.mainloop()


if __name__ == "__main__":
    main()
