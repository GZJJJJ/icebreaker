# 情绪功能上板操作指南（ESP-IDF 版）

> 针对仓库 [GZJJJJ/icebreaker](https://github.com/GZJJJJ/icebreaker)
> 固件：ESP-IDF · 网关：SiliconFlow + Edge TTS

---

## 0. 先看清实际情况

| 项目 | 说明 |
|---|---|
| 固件框架 | **ESP-IDF**（不是 openvela/NuttX） |
| 通信 | **WiFi WebSocket**，网关推 JSON 事件 |
| ASR / LLM / TTS | 硅基流动 SenseVoice → DeepSeek → **Edge TTS** |
| TTS 音频格式 | **24000Hz / pcm_s16le**，分块 base64 下发 |
| 情绪识别 | 本地韵律 + SiliconFlow 文本模型融合（**听不到语调**） |
| 情绪对声音的影响 | 仅 rate / pitch / volume（Edge TTS 无情感标签） |

⚠️ **能力边界（务必向评委/队友说明）**：
本项目用的是 Edge TTS，**不支持** `[empathetic]` 这类情感标签和自然语言语气指令。
所以"拟人化"只能做到**语速/音调/音量的情绪化控制 + 话术调整**，
达不到百炼/火山那种"笑着说话"的级别。这是供应商能力差异，不是实现问题。

---

## 1. 已完成的改动（本仓库内）

### 固件侧（新增 2 文件 + 改 3 处）

```
firmware/main/
├── ice_emotion.h          ★新增  情绪状态机头文件
├── ice_emotion.c          ★新增  状态机实现（纯 C，无堆分配）
├── ice_emotion_link.h     ★新增  与固件主流程的桥接
├── ice_emotion_link.c     ★新增  线程安全的读写封装
├── gateway_client.c       ~修改   handle_json() 增加 emotion.update 分支
└── CMakeLists.txt         ~修改   注册 2 个新源文件
```

### 网关侧（新增 1 文件 + 改 2 文件）

```
gateway/
├── emotion.py             ★新增  韵律分析 + SiliconFlow 文本分类 + 融合
├── server.py              ~修改   run_reply() 插入情绪识别 + 推送 emotion.update
├── providers.py           ~修改   LLM 支持 emotion_hint；EdgeTTS 支持 voice_style
└── test_emotion_chain.py  ★新增  不联网的链路测试
```

---

## 2. 上传到 GitHub（在你自己的机器上操作）

### 方式 A：直接在 GitHub 网页上传

1. 打开 https://github.com/GZJJJJ/icebreaker
2. 进入 `firmware/main/`，点 **Add file → Upload files**
3. 拖入 `ice_emotion.h`、`ice_emotion.c`、`ice_emotion_link.h`、`ice_emotion_link.c`
4. 提交信息写：`feat: 增加情绪状态机与桥接层`
5. 同理上传 `gateway/emotion.py`、`gateway/test_emotion_chain.py`
6. **修改**的 3 个文件（`gateway_client.c`、`CMakeLists.txt`、`server.py`、`providers.py`）
   需要网页编辑，建议用方式 B

### 方式 B：命令行（推荐，能一次提交所有改动）

在**你的 Windows 电脑**上：

```powershell
# 1. 把仓库克隆到本地（如果你还没有本地副本）
git clone https://github.com/GZJJJJ/icebreaker.git
cd icebreaker

# 2. 把工作区里的改动文件覆盖进去
#    这里的 <工作区> 是 DSH 的默认工作区路径
$ws = "C:\Users\star\Documents\deepseek-harness\default-workspace\_icebreaker_repo"
Copy-Item "$ws\firmware\main\ice_emotion.*"        firmware\main\ -Force
Copy-Item "$ws\firmware\main\ice_emotion_link.*"   firmware\main\ -Force
Copy-Item "$ws\firmware\main\gateway_client.c"     firmware\main\ -Force
Copy-Item "$ws\firmware\main\CMakeLists.txt"       firmware\main\ -Force
Copy-Item "$ws\gateway\emotion.py"                 gateway\ -Force
Copy-Item "$ws\gateway\server.py"                  gateway\ -Force
Copy-Item "$ws\gateway\providers.py"               gateway\ -Force
Copy-Item "$ws\gateway\test_emotion_chain.py"      gateway\ -Force

# 3. 检查改了什么
git status
git diff --stat

# 4. 提交推送
git add -A
git commit -m "feat(voice): 增加用户情绪识别与情绪化语音回复"
git push
```

> ⚠️ 注意：`gateway_client.c`、`server.py`、`providers.py`、`CMakeLists.txt`
> 都是**修改过的文件**，直接覆盖会丢失别人可能做过的新改动。
> 如果队友近期改过这几个文件，请先 `git pull`，再手动合并（见第 3 节）。

---

## 3. 如果队友改过同名文件（手动合并）

只需要加这几处，都不影响原有逻辑：

### 3.1 `firmware/main/CMakeLists.txt`

```cmake
SRCS "app_main.c" "board.c" "gateway_client.c" "audio_player.c" "usb_diag.c"
     "ice_emotion.c" "ice_emotion_link.c"      # ← 加这一行
```

### 3.2 `firmware/main/gateway_client.c`

顶部加：
```c
#include "ice_emotion_link.h"
```

在 `handle_json()` 里 `asr.final` 分支之后、`llm.delta` 之前插入：
```c
} else if (strcmp(name->valuestring, "emotion.update") == 0) {
    const cJSON *emotion = cJSON_GetObjectItemCaseSensitive(root, "emotion");
    const cJSON *intensity_j = cJSON_GetObjectItemCaseSensitive(root, "intensity");
    const cJSON *confidence_j = cJSON_GetObjectItemCaseSensitive(root, "confidence");
    const cJSON *trend_j = cJSON_GetObjectItemCaseSensitive(root, "trend");
    const cJSON *rid_j = cJSON_GetObjectItemCaseSensitive(root, "request_id");
    if (cJSON_IsString(emotion)) {
        ice_emotion_link_update(
            emotion->valuestring,
            cJSON_IsNumber(intensity_j) ? (float)intensity_j->valuedouble : 0.5f,
            cJSON_IsNumber(confidence_j) ? (float)confidence_j->valuedouble : 0.5f,
            cJSON_IsString(trend_j) ? trend_j->valuestring : NULL,
            cJSON_IsNumber(rid_j) ? (uint32_t)rid_j->valueint : 0);
    }
}
```

### 3.3 `gateway/server.py`

顶部：
```python
import emotion as emotion_mod
```

`run_reply()` 中，`asr.final` 之后、`progress("llm")` 之前：
```python
frame = None
await progress("emotion")
try:
    frame = await emotion_mod.analyze_emotion(pcm, recognized)
    await send_json(ws, "emotion.update", **frame.for_wire())
except Exception:
    LOG.exception("emotion analysis failed; continuing without it")
    frame = None
timings["emotion"] = round((time.perf_counter() - stage_started) * 1000)
```

LLM 调用处加 `emotion_hint=frame.prompt_hint() if frame else ""`；
TTS 调用处加 `voice_style=emotion_mod.edge_tts_params(...) if frame else None`。

### 3.4 `gateway/providers.py`

见文件内注释，共 4 处小改动（`reply` 签名、`system` 拼接、`synthesize` 签名、`Communicate` 参数）。

---

## 4. 编译与烧录

### 4.1 环境

需要 **ESP-IDF v5.x**。Windows 上用官方安装器或：

```powershell
# 确认已安装（任选其一）
idf.py --version
```

> 你们仓库有 `firmware/build.ps1`，先看它怎么调用的，沿用同一套环境。
> 如果 ESP-IDF 没装，官方推荐用离线安装包：
> https://dl.espressif.com/dl/esp-idf/

### 4.2 编译

```powershell
cd firmware

# 用仓库自带脚本（推荐，它可能设置了目标板型）
.\build.ps1

# 或手动
idf.py set-target esp32s3
idf.py build
```

**编译成功标志**：最后出现 `Project build complete.`

**如果报错，按报错信息对照**：

| 报错 | 原因 | 处理 |
|---|---|---|
| `ice_emotion.h: No such file` | 文件没放对位置 | 确认在 `firmware/main/` 下 |
| `xSemaphoreCreateMutex undefined` | FreeRTOS 头没包含 | 检查 `ice_emotion_link.c` 的 include |
| `cJSON_GetObjectItemCaseSensitive undefined` | CMakeLists 缺 `json` 依赖 | 该项目已有，检查是否误删 |
| `undefined reference to ice_emotion_link_update` | CMakeLists 没加新文件 | 补 SRCS |
| 编译后固件变大很多 | 正常 | 状态机约 2~3KB |

### 4.3 烧录

```powershell
# 确认串口（设备管理器里看 CH343 的 COM 号）
idf.py -p COM3 flash monitor

# 退出 monitor: Ctrl + ]
```

**常见问题**：
- 烧录失败 `Failed to connect` → 按住板子 BOOT 键再上电，或换 USB 线
- 端口被占用 → 关掉其他串口工具
- `monitor` 乱码 → 检查波特率（默认 115200）

---

## 5. 启动网关

```powershell
cd gateway

# 首次需要，之后用 start.ps1
.\bootstrap.ps1

# 启动（需要 SILICONFLOW_API_KEY）
$env:SILICONFLOW_API_KEY = "sk-你的key"
.\start.ps1
```

网关启动后，板子会自动连上。

---

## 6. 验证是否真的生效

### 6.1 看串口日志

按下 K0 说话，正常时应看到：

```
I (12345) gateway_client: ASR received: 24 bytes
I (12400) emotion: accepted rid=1 emo=anxious(int=0.62,conf=0.71,trend=steady,tone=soothe,rate=0.92,pitch=0.98,neg_streak=1)
```

**关键看这三个字段**：
- `emo=` 情绪判对了吗
- `tone=` 语气切换了吗（anxious → soothe）
- `rate=` 语速变了吗（应 < 0.98）

### 6.2 对比听感

准备两句话，分别说：
- 一次平静地说：「我今天去图书馆了」
- 一次带着紧张说：「那个……我有点不太会说话」

**期望**：第二次回复的语速更慢、音调更低，内容先共情再提问。

### 6.3 逐项检查表

| # | 检查 | 命令/方法 | 通过标准 |
|---|---|---|---|
| A1 | 情绪事件到达 | 串口看 `emotion.update` | 未报 `dropped` |
| A2 | 语气切换 | 串口看 `tone=` | 非恒为 warm |
| A3 | 语速变化 | 串口看 `rate=` | 随情绪变动 |
| A4 | 内容变化 | 听回复 | 紧张时先共情 |
| A5 | 不阻塞对话 | 连续说 3 轮 | 都能正常回复 |
| A6 | 网关容错 | 拔网线 | 显示错误但可恢复 |

---

## 7. 已知限制与后续

1. **听不到语调**：当前用文本 + 韵律特征近似，准确率不如多模态模型。
   若后续有百炼账号，把 `emotion.py` 的 `analyze_emotion` 换成 omni 调用即可，
   函数签名和返回结构不用变。
2. **Edge TTS 拟人化上限低**：想要真正"有人味"，需换支持情感参数的 TTS。
3. **屏幕未联动**：可以后续在 `board_display_status()` 里加上情绪显示。
4. **板载麦克风**：目前靠按键录音，与情绪识别无关，但影响体验完整性。

---

## 8. 回滚

所有改动都可逆：

- **网关**：去掉 `server.py` 里的 `emotion.update` 推送即可，其余代码有默认值不会报错
- **固件**：从 `CMakeLists.txt` 移除两个新文件，`gateway_client.c` 的分支留着也无害（收到事件就忽略）

环境变量总开关：
```powershell
$env:ICEBREAK_EMOTION_TEXT = "0"   # 关闭文字模型，只用本地韵律
```
