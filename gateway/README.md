# Icebreaker Gateway

新版的固定节奏识别、主持接话、视觉授权和记忆回收见[桌面主持原型实施方案](../docs/HOSTING_PROTOTYPE.md)。下文的 `IBAMBI1` 是仍支持的旧固件协议；新版固件可发送 `IBAMBI2` 草稿和终稿。

`start.ps1` 默认运行真实服务，加 `-Mock` 可运行离线协议测试。设备只持有热点凭据，模型密钥在电脑端读取。

## 启动

```powershell
cd gateway
.\bootstrap.ps1
.\start.ps1
```

Gateway 使用独立 `.venv` 和 Python 3.12。项目脚本会检查依赖版本。

本机的 `.env` 已设 `ICEBREAKER_SERIAL_PORT=COM5`。`start.ps1` 会打开该串口，以 921600 波特率与板上的 CH343 通信，并在回环地址提供调试面板。电脑和设备可在不同网络。可用 `-SerialPort COM5` 显式选端口，`-NoHandsFree` 可关闭自动待客。沿用无线网关的其他设备可用 `-SerialPort ''` 启动局域网模式；该模式支持 UDP 38765 自动发现。

实机使用真实 Provider，可从项目根目录运行：

```powershell
.\gateway\start.ps1
```

本机配置使用 Windows 中文听写、阿里专属部署和 Windows 本地中文语音合成。项目根目录的 `.env` 中设置 `ICEBREAKER_TTS_PROVIDER=windows` 即可直接使用本机语音。`auto` 是默认值，优先使用 Edge，Windows 上在线合成失败时会回退到本机中文语音。已配置 SiliconFlow ASR Key 的环境会使用 SenseVoice 转写。
Gateway 必须在电脑上持续运行；关闭运行它的终端后，设备无法对话。脚本不安装系统服务、不设置开机自启。
设备在服务恢复后自动重连；正常 CLOSE 和网络异常均会重连，收到 `gateway.ready` 后空闲状态恢复。

### 可选的无线接入方式

Windows 移动热点共享电脑当前的联网适配器。使用 2.4 GHz 热点让 ESP32-S3 接入，固件中的 Gateway 地址填写热点虚拟网卡的 IPv4 地址和服务端口。电脑端 Gateway 只监听本机和热点接口，设备音视频走热点到 Gateway，UVC 检测留在本机。

在仓库根目录按实际监听地址和代理端口启动。下面的命令使用这台电脑的 Windows 热点地址和 FlClash HTTP 代理。

```powershell
& .\gateway\start.ps1 -ListenAddress @('127.0.0.1', '192.168.137.1') -Port 8766 -Proxy 'http://127.0.0.1:7890'
& .\gateway\.venv\Scripts\pythonw.exe .\gateway\camera_preview.py --port 8766
```

`-Proxy` 或环境变量 `ICEBREAKER_PROXY_URL` 可配置在线模型、ASR 和 Edge TTS 使用的代理。仅验证摄像头时可加 `-Mock`。

启动后打开 `http://127.0.0.1:8765/` 可进入本地调试面板。面板通过独立的 `/debug` WebSocket
旁听所选设备的新事件，内存显示 `asr.final`、`llm.delta`、`hint.suggestion`、处理耗时和错误；不回放历史，不转发音频，也不写入对话或图片文件。
先勾选已取得在场人员许可，再点击“拍摄一次快照”，才会向设备发出一次 `camera.capture`；每次拍摄都需重新勾选。
设备停止视频流后上传一帧 JPEG，图片只传至本机 Gateway，不送视觉模型或云端。支持取消，20 秒未完成自动超时。
结束活动、设备/调试通道断开、关闭页面、切换设备或手动清空时，清理页面文字和图片；关闭发起拍摄的页面也会取消该次拍摄。
面板的 HTTP 和 WebSocket 仅接受 loopback 连接并校验 Host/Origin；即使 Gateway 监听 `0.0.0.0`，局域网也不能访问面板。
设备 WebSocket 本身仍是可信内网开发接口，未添加设备身份认证，不能暴露到公网。

在仓库根目录运行下面的命令可打开独立的人脸检测窗口。先启动 Gateway，并让开发板连入同一个网络。窗口会等待设备连上。取得在场人员同意后，点击开始按钮即可逐张获取板上的 UVC 快照。收到一张并完成本地 YuNet 检测后，窗口间隔约一秒请求下一张。界面显示人脸框、可见脸数和最近一帧时间。点击停止、按 Esc 或关闭窗口都会取消当前预览。

```powershell
& .\gateway\.venv\Scripts\pythonw.exe .\gateway\camera_preview.py
```

需要先重启 Gateway 才能加载面板代码。对话文字可配合旧固件查看；手动拍照必须构建并烧录新版固件，旧固件会显示“快照需更新固件”，不会发送拍摄指令。
调试订阅队列最多 128 条，页面仅保留最新一轮文字和最近 100 个事件；慢订阅发生丢帧时会清空不完整文字并提示。
面板显示的数据仅保存在内存中。Edge TTS 会创建并清理临时音频文件。Windows 本机听写在电脑上处理语音；启用 SenseVoice 时，相应音频片段会上传到云 ASR。阿里模型接收当前请求及相关文字上下文。

开启会话视觉后，网关在对话开始及连续两次采样确认可见人数增加时，各发送一张设备场景 JPEG 给阿里视觉模型。默认使用 `qwen3-vl-plus`，可用 `ICEBREAKER_ALIYUN_VISION_MODEL` 指定该服务支持的其他视觉模型。网关将返回的环境、物品和动作摘要放入本场后续回复和冷场话题的提示词中，标注拍摄时间距今多久。暂停、关视觉和结束会话会清除摘要。

会话中，视觉模型根据画面选择 15、30、60 或 90 秒后复看；到期后使用下一张有效的活动采样帧。需要看现场的问题可触发一次即时拍摄。明确的看图指令直接拍，其他聊天由阿里模型根据提示词决定是否调用拍照工具。网关以单次请求编号匹配新照片。摄像头关闭或没有取得新照片时会说明原因。回忆刚才的画面时使用已有摘要。

每次上传会话照片给读图模型时，同一条消息也附上该 JPEG 检测到的人脸数，以及按脸中心从左到右排列的表情估计，脸部太小和不确定的结果均保留。普通聊天可参考近 16 秒的人数和表情汇总以及已完成的场景摘要。单独的调试快照和预览不会触发云端读图。

## 活动基础旁听

`activity.start` 的 `consent:true` 表示参与者已获告知并加入活动，也包括语音上下文采集，无额外旁听开关。设备不在上电、待机、暂停或结束时自动旁听；摄像头和冷场提示权限保持独立。

新固件自动上传 VAD 切出的语音片段，Gateway 只做 ASR 并更新最近 12 段、每段最多 500 字的内存上下文，不对每段调用 LLM/TTS。冷场建议与 K0 回复均可参考这些聊天内容；不识别说话人身份。暂停取消在途转写和排队片段，结束/断线清除活动内容，恢复后使用新 ID 拒绝迟到音频。

每段 ASR 最长等待 20 秒。队列容纳一个在途请求和一个最新待识别片段，过载跳过窗口时可报告 `ambient.gap`。K0 问答优先。主动播报在自然停顿处使用短暂的本地听音窗口判断是否让话。

面板“同桌聊天转写”显示最新一段和 `audio_ms/asr_ms`，与“语音识别原文 / AI 回复”分开；ASR 错误不会结束活动或自动重放旧语音。“清空面板”只清显示，不停止设备旁听；停止使用 K2 结束或 `/api/activity` 暂停。

协议：`ambient.speech` 撤销旧冷场建议；binary `IBAMBI1\0` + 32 字节 `activity_id` + PCM 是上下文片段，不得按 K0 问答 PCM 处理。`ambient.final/error/gap` 只供状态/调试，设备不会把它们当成主动回复。

`ICEBREAKER_ALIYUN_API_KEY` 从环境变量或仓库根目录的本地 `.env` 读取。使用专属部署时，在同一处设置 `ICEBREAKER_ALIYUN_BASE_URL` 为该部署的 HTTPS 兼容接口地址。`ICEBREAKER_ALIYUN_MODEL` 可指定部署的聊天模型。自动选择会优先使用服务列出的 `qwen-flash`。

首次克隆后，如需在预览和视觉问答中显示表情，请把 [FER+ 模型](https://media.githubusercontent.com/media/onnx/models/main/validated/vision/body_analysis/emotion_ferplus/model/emotion-ferplus-8.onnx) 下载到 `vision_module/models/emotion-ferplus-8.onnx`。缺少模型时仍能检测人脸，表情显示为“不确定”。

以下命令从项目根目录检查实际配置。

```powershell
& .\gateway\.venv\Scripts\python.exe .\gateway\check_env.py --providers
```

## 协议最小闭环

设备发送：

- `session.start`（设备每轮使用不同的 `session_id`；等待同 ID 的 `listening` 确认后才接受下行回复）
- binary PCM 音频帧，或 JSON `audio.input`
- `audio.end`
- `session.interrupt`
- `session.end`

Gateway 返回：

- `gateway.ready`
- `session.state`
- `asr.final`
- `llm.delta`
- `reply.stage`（`asr/llm/tts/sending`，附 `elapsed_ms`，不包含语音内容）
- `reply.metrics`（本轮各阶段毫秒数、结果代码、音频字节数；不包含密钥或识别文本）
- `tts.start`（`sample_rate:24000`，`format:pcm_s16le`）
- `tts.audio`（每帧最多 3200 bytes，base64 PCM16；Mock 为静音帧，真实模式使用配置的合成器）
- `tts.end`（整段发送完毕，设备转交本地播放器）
- `error`

活动开启时可传 `hints_enabled:true`；设备在本地检测到约 25 秒静默后发送 `hint.request`，Gateway 返回 `hint.suggestion`。建议不会自动合成或播放，只作为屏幕提示；暂停、结束、打断和断线会取消提示任务。

新版设备显示建议正文，K1 短按收起、长按切换提示权限。`hint.request` 可带 1..4294967295 的整数 `request_id`，Gateway 在建议及对应错误中原样回传；不带编号的旧客户端保持原协议。新版固件只接受当前请求编号，部署时需同步更新并重启 Gateway，不能只烧录固件而保留旧 Gateway。

Gateway 发送结束后返回 `session.state:idle`，只表示云端处理完成，不表示扬声器已播完。
设备必须以播放器完成回调更新实际状态。新会话、打断、结束、断线均取消旧任务并清空录音。
上行最多 30 秒（16 kHz mono PCM16）；下行最多 900 KiB；云端整轮超时为 120 秒。
异常只返回错误代码，不发送或记录 Provider 异常文本；Edge 转码取消时杀死并回收 FFmpeg 子进程。

## 回复延迟诊断

设备 `/api/stats` 保留 `reply_stage`、`last_error`、`cancel_ms` 和本轮 `timings_ms`。
`asr/llm/tts/send/total` 分别表示识别、完整文字生成、整段语音合成、服务端发送及总耗时；
`llm_first` 是 LLM 开始到首个非空白正文的等待，是 `llm` 的一部分，不能重复相加。
`cancel_ms` 是开始新轮时清理旧任务的耗时，不是 K0 的本地停播延迟。
服务端 `send` 只表示发送进入网络完成；设备仍要接收整段后才开始播放，不能当成端到端或声学延迟。
`0` 可能表示尚无测量、未执行、或小于 0.5 ms，结合阶段和错误代码判断。

日志分别记录 LLM headers/首正文/推理字符数及 TTS 下载/转码耗时，不记录推理正文。
收到 HTTP 200 不等于已经生成有效回复；思考型模型可能晚几秒才返回正文。

同一句合成语音，对比普通会话与“取消后立即开始下一轮”（真实 Provider，会发起云请求；不会从设备播放）：

```powershell
& .\.venv\Scripts\python.exe .\benchmark_latency.py --runs 1 --output "$env:TEMP/icebreaker-latency.json"
```

该探针测电脑到 Gateway 的协议耗时；不含 K0、麦克风、Wi-Fi 下传和实际出声。
免费服务有波动，少量样本不能证明固定 SLA，也不能把取消与慢请求简单当成因果。

## 验收

```powershell
.\test.ps1
```

离线测试覆盖正常会话、多轮、打断、重启/断线取消、空/超长/无效音频、ASR/LLM/TTS 失败与超时、FFmpeg 取消清理，禁止真实 Provider HTTP 请求。

面板 DOM/WebSocket 逻辑测试（可选 Node.js，从项目根目录运行）：

```powershell
node --test gateway/tests/test_debug_ui.cjs
```

此测试使用 DOM stub，不等于真实浏览器目视验收；Gateway 测试另覆盖真实本地 HTTP/WebSocket 连接、权限、事件转发和快照封装。

可选云 ASR 使用 SiliconFlow 的 `POST /v1/audio/transcriptions`，默认模型为 `FunAudioLLM/SenseVoiceSmall`。Windows 无该服务密钥时由已安装的中文语音识别器处理。在线语音合成使用 Edge，并通过 `imageio-ffmpeg` 转为 PCM16。
