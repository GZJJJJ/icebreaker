# 破冰小子（Icebreaker）

面向主题咖啡馆多人桌的 AI 社交主持设备原型。

## 最终交付目标

做出可展示、可受控试用的完整桌面社交主持原型：参与者自愿加入，经许可用摄像头辅助推荐场景，由用户确认模式和主题；设备简短开场，支持多轮接话与换题，并结合语音活动和获准的视觉线索提供保守的冷场轻提示。交流主体是同桌的人，不是 AI；随时可停播、停止音视频采集/上传或结束活动。

视觉只提供可见线索与可纠正的建议，不推断性别、恋爱关系或内心情绪。恋爱/约会主题由用户主动选择；多人不直接等同于会议。开发版已接入 UVC 快照、本机 YuNet 和可纠正的双人/同桌候选。

当前开发版采用中文状态屏，支持**双模运行**：
1. **独立直连模式（可脱离笔记本）**：5V 供电 + 2.4 GHz Wi-Fi 直连**阿里云百炼**（`qwen3-asr-flash` ASR → `qwen-flash` LLM → `qwen3-tts-flash` 24 kHz WAV/PCM TTS，保留硅基流动兼容），板端运行主持状态机、SPIFFS 16 组开场白离线缓存、端侧离线人脸计数（`esp-dl` `ESPDET_PICO_416_416_FACE`）及内置网页配网/调试台（`http://<设备IP>/`）。
2. **PC Gateway 模式（完全保留兼容）**：在设备网页控制台或 `firmware/build.ps1 -GatewayUri` 填入电脑 Gateway 地址即可切回 `gateway/server.py`（默认同样走阿里云百炼，支持 `-Provider siliconflow` 切回硅基流动），继续使用本机 OpenCV YuNet（`gateway/scene_vision.py`、`gateway/models/face_detection_yunet_2023mar.onnx`）与 `vision_module/`。

整机仍待现场试用，首版范围为受控原型。

详细范围、隐私边界和验收标准见 [产品目标文档](docs/PRODUCT_GOALS.md)。

当前开发版的设备操作、语音分段、视觉授权、记忆清理及实机验收步骤见[桌面主持原型实施方案](docs/HOSTING_PROTOTYPE.md)。正常固件和 Gateway 需要配套更新。

## 项目目标

### 当前技术基线

- DNESP32S3B V1.1 设备联网
- K0 按键控制录音开始/结束
- Gateway 串联阿里云百炼 `qwen3-asr-flash` ASR → `qwen-flash` LLM → `qwen3-tts-flash` TTS（保留硅基流动与 Edge TTS 兼容/回退）
- ES8311 + 板载扬声器播放
- 播报中本地打断，旧音频清理，下一轮可恢复
- ST7789 状态屏显示联网、聆听、思考、播报、打断和错误状态

### 技术基线验收项（不代表全部已实测达标）

- 连续多轮会话
- 打断后重新录音和回复
- Gateway 断线重连
- 空识别、Provider 失败、超长音频和播放失败恢复
- 本地功放控制正确：蜂鸣器关闭，扬声器播放时开启

### 暂不纳入

- 从画面推断性别、恋爱关系或情绪，以及个人身份识别
- 未经许可的环境拍摄/上传或持续视频监控
- OpenVela 迁移
- 商业后台、计费和门店设备管理
- 免费云服务上的固定低延迟 SLA

## 目录

- `firmware/`：ESP-IDF 固件
- `gateway/`：Python WebSocket Gateway 和 Provider 适配
- `vision_module/`：PC 端视觉实验与人脸检测模块（保留 YuNet 管线）
- `archive/local/`：本机历史研究和大文件归档，不进入 Git
- `tools/`：硬件联调与开场白离线缓存预生成工具（如 `tools/generate_openers.py`）
- `gateway/LATENCY.md`：语音链路延迟测量与限制
- `firmware/README.md`：板级构建、烧录和验收说明

## 安全边界

凭据、Wi-Fi 配置、flash dump、构建产物和本地会话文件不提交到仓库。Provider API Key 只从项目根目录本地配置或环境变量读取。

Gateway 不使用系统默认 Python。首次运行 `gateway\bootstrap.ps1`，以后用 `gateway\start.ps1` 或 `gateway\test.ps1`；专用环境固定 Python 3.12.12，不需要调整 Anaconda。

## 下一步

1. 配好本机 Wi-Fi、Gateway 地址，在正常模式固件上验证按键、连续问答、暂停与清理。
2. 在多人交谈、重叠讲话和咖啡馆噪声下测断句、漏窗、误接话和实际首音时间。
3. 验证单次授权和独立的每分钟采样许可，实测相机热插拔与并行语音，再进行桌面外壳和多人试用。

摄像头接口和选型见 [CAMERA_SELECTION.md](docs/CAMERA_SELECTION.md)。

电脑本地调试面板：启动 `gateway\start.ps1` 后打开 `http://127.0.0.1:8765/`，实时查看识别原文、AI 回复、冷场建议、耗时和错误；新版固件支持授权单帧快照预览。面板仅限本机访问，不自动保存内容，详见 [Gateway 文档](gateway/README.md)。

## 期末验收交付与一键核验

- **全套期末验收材料**：见 [期末验收/README_交付总览.md](期末验收/README_交付总览.md)（含 8 份独立项目文档 `.md`/`.docx`、14 页答辩 PPT、演示视频分镜脚本、答辩发言稿与 Q&A 备查、现场核对清单）。
- **工具链与关键依赖版本**：ESP-IDF `v5.5.6`（`esp-dl 3.3.17`、`human_face_detect 0.5.3`、`esp_new_jpeg 1.0.2`、`usb_host_uvc 2.6.0`、`esp_websocket_client 1.8.0`）；Python `3.12.12`（`websockets 15.0.1`、`httpx 0.28.1`、`pytest 8.4.2`、`edge-tts 7.3.1`、`opencv-python-headless 4.14.0.94`）。
- **一键核验命令**（离线镜像校验 + 70 项 pytest + 6 项面板测试 + 7 组 C 固件单测 + 内存统计）：
  ```powershell
  powershell -ExecutionPolicy Bypass -File .\期末验收\03_现场验收工具与清单\verify_acceptance.ps1
  ```
  现场连板时可追加 `-DeviceIp <设备IP> -VisionTest`。
