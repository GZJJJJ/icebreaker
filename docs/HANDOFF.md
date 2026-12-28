# 给仓库协作者的说明（情绪功能提交）

> 提交者：无写权限的协作者（通过文件/补丁提交）
> 基线：`72756a1 Add standalone direct-cloud hosting, on-device face detection, and UVC reliability fixes`

## 本次改动是什么

在已有的语音链路（ESP-IDF 固件 + Python Gateway）上，增加了三块能力：

1. **情绪识别**——从用户主动提交的一句话里，判断语气倾向（6 类）
2. **情绪轨迹状态机**——把单轮情绪升级成跨轮「社交状态」（cold_start → warming → engaged → cooling → stalled）
3. **响应时机自适应**——根据社交状态决定：要不要说话、说几句、留白多久、是否主动找话题

## 改了哪些文件

### 新增（11 个）

| 文件 | 说明 |
|---|---|
| `gateway/emotion.py` | 情绪识别（本地韵律特征 + SiliconFlow 文本模型融合） |
| `gateway/trajectory.py` | 情绪轨迹状态机 + ReplyPolicy（方向二+三） |
| `firmware/main/ice_emotion.h` | 板端情绪状态机头文件 |
| `firmware/main/ice_emotion.c` | 板端状态机实现（纯 C，无堆分配） |
| `firmware/main/ice_emotion_link.h` | 固件桥接头文件 |
| `firmware/main/ice_emotion_link.c` | 桥接实现（线程安全） |
| `gateway/test_emotion_chain.py` | 情绪链路测试（不联网） |
| `gateway/test_trajectory.py` | 轨迹状态机测试 |
| `gateway/test_server_emotion.py` | server 接线检查 |
| `docs/EMOTION_DEPLOY.md` | 上板操作指南 |
| `docs/EMOTION_ETHICS.md` | 与产品原则的边界说明 |

### 修改（5 个）——**这是你要重点看的**

| 文件 | 改了什么 | 行数 |
|---|---|---|
| `firmware/main/CMakeLists.txt` | SRCS 末尾加 `ice_emotion.c`、`ice_emotion_link.c` | +1 行 |
| `firmware/main/app_main.c` | 加 `#include`、`ice_emotion_link_init()`、冷场提示的情绪闸门 | +5 行 |
| `firmware/main/gateway_client.c` | 加 `#include`、`emotion.update` 和 `trajectory.update` 两个事件分支 | +29 行 |
| `gateway/server.py` | 导入两个模块、run_reply 里插入情绪识别+轨迹、LLM 提示与 TTS 风格接入 | +50 行 |
| `gateway/providers.py` | `reply()` 加 `emotion_hint`、`synthesize()` 加 `voice_style`、EdgeTTS 传 rate/pitch/volume | +25 行 |

> 这说明**修改都是「插入」式的**，没有删除或重构原有代码。

## 怎么用最省事

### 方式 A：git bundle（推荐，一条命令）

`emotion.bundle` 里包含 2 个已 rebase 的提交，基于 `72756a1`：

```bash
git fetch /path/to/emotion.bundle main:emotion-wip
git checkout emotion-wip
git push origin emotion-wip:main     # 或先看 diff 再决定
```

> 如果期间 main 又有新提交，先 `git pull --rebase origin main` 再推。

### 方式 B：补丁文件

`emotion.patch` 是 `git format-patch` 的标准补丁：

```bash
git checkout main && git pull
git am /path/to/emotion.patch
git push
```

如果 `git am` 冲突（说明这期间改过同名文件），改用 `git apply --3way`.

### 方式 C：直接拷文件

`files/` 目录里有全部 17 个文件（含修改过的 5 个），按目录结构拷进仓库，
然后 `git add -A && git commit && git push`。

> ⚠️ 方式 C 会整文件覆盖修改过的 5 个文件。如果这期间别人改过它们，会丢改动。
> 所以推荐 A 或 B。

## 验证（不联网，30 秒）

```bash
cd gateway
python test_emotion_chain.py     # 链路
python test_trajectory.py        # 轨迹状态机
python test_server_emotion.py    # 接线检查
```

三行都应该输出 `ALL TESTS PASSED (0 failures)`。

固件部分（需要 gcc）：

```bash
gcc -O2 -Wall -Wextra -std=c11 -I firmware/main \
    firmware/main/ice_emotion.c <test_ice_emotion.c 的路径> -o test_emotion -lm
./test_emotion
```

## 注意事项

1. **`docs/PRODUCT_GOALS.md` 不要动**：情绪识别与它的「不做情绪识别」条款有冲突，
   处理建议在 `docs/EMOTION_ETHICS.md` 里，需要团队确认后再改。
2. **ESP-IDF 编译未验证**：提交者机器上没有 ESP-IDF 工具链，
   C 代码只在 gcc 下验证了逻辑正确。合并后请先 `idf.py build` 一下。
3. **准确率未实测**：没有 API Key，情绪识别的实际准确度需要上机跑才知道。
4. **Edge TTS 有拟人化上限**：它不支持情感标签，只能调 rate/pitch/volume。

## 冲突时的对照

如果 `git am` 冲突，只需要看这 4 个文件：

| 文件 | 冲突点 | 解法 |
|---|---|---|
| `CMakeLists.txt` | SRCS 列表 | 把 `"ice_emotion.c" "ice_emotion_link.c"` 加进现有列表末尾 |
| `app_main.c` | include / 冷场条件 / 初始化 | 保留两边：`#include "standalone_host.h"` + `#include "ice_emotion_link.h"`；条件里加 `mood_allows_hint`；`usb_diag_start(camera_capture_callback)` 前加 `ice_emotion_link_init()` |
| `server.py` | 导入 / run_reply | 保留两边的 import；在 `progress("emotion")` 后插入情绪+轨迹 |
| `providers.py` | system message / Communicate | 保留 `system` 与 `context` 的引用资料消息；Communicate 同时传 rate/pitch/volume 和 proxy |
