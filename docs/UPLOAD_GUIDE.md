# 上传指南（当前 GitHub 状态）

## 现状

- **我无法代你上传**：本机到 github.com 的 443 端口连接超时，且没有任何 GitHub 凭据
  （无 token、无 SSH key）。
- 所有改动已经在本地提交好了，提交信息：`feat(voice): 情绪轨迹状态机与响应时机自适应（方向二+三）`
- 提交基于远端当前 HEAD `e8dccc0 Add official UVC camera snapshots`

## 只要 3 步，在你自己的电脑上推送

```powershell
# 1. 进入仓库（如果本地没有，先 clone）
cd C:\Users\star\Documents\deepseek-harness\default-workspace\_icebreaker_repo

# 2. 拉一下远端（队友可能已经推了新提交）
git pull --rebase origin main

# 3. 推送
git push origin main
```

> 第 2 步的 `--rebase` 是必须的：因为这个仓库是 `--depth 1` 浅克隆，
> 如果队友推过新提交，直接 `git push` 会被拒绝。
> 如果 `git pull --rebase` 报冲突，说明队友改了同名的文件（见下面的冲突处理）。

## 如果 push 被拒绝（rejected）

报错类似 `Updates were rejected because the remote contains work...`，说明队友推了新内容：

```powershell
git pull --rebase origin main
git push origin main
```

## 如果提示没有权限（Authentication failed）

GitHub 需要凭据，二选一：

```powershell
# 方式 A：装了 GitHub CLI 的话
gh auth login

# 方式 B：用 Personal Access Token（推荐）
# 1. 打开 https://github.com/settings/tokens 新建 token，勾选 repo
# 2. 推送时用户名填 GitHub 用户名，密码填这个 token
git push https://<用户名>:<token>@github.com/GZJJJJ/icebreaker.git main
```

## 如果我改的文件和别人冲突

我改动并新增的完整清单（**如果队友改过同名文件，请按此清单逐项合并**）：

| 文件 | 状态 | 说明 |
|---|---|---|
| `gateway/emotion.py` | 新增 | 情绪识别（韵律+文本融合） |
| `gateway/trajectory.py` | 新增 | 情绪轨迹状态机（方向二） |
| `gateway/server.py` | 修改 | 插入情绪识别、轨迹、推送事件 |
| `gateway/providers.py` | 修改 | LLM 情绪提示 / EdgeTTS 语气参数 |
| `gateway/test_emotion_chain.py` | 新增 | 链路测试 |
| `gateway/test_trajectory.py` | 新增 | 轨迹测试 |
| `gateway/test_server_emotion.py` | 新增 | 接线检查 |
| `firmware/main/ice_emotion.h/.c` | 新增 | 情绪状态机 |
| `firmware/main/ice_emotion_link.h/.c` | 新增 | 桥接层 |
| `firmware/main/gateway_client.c` | 修改 | 解析 emotion.update / trajectory.update |
| `firmware/main/app_main.c` | 修改 | 初始化 + 情绪闸门 |
| `firmware/main/CMakeLists.txt` | 修改 | 注册新源文件 |
| `docs/EMOTION_DEPLOY.md` | 新增 | 上板操作指南 |
| `docs/EMOTION_ETHICS.md` | 新增 | 伦理边界说明 |

## 验证（可选，推送后做）

```powershell
cd gateway
python test_emotion_chain.py
python test_trajectory.py
python test_server_emotion.py
```

预期三行都是 `ALL TESTS PASSED (0 failures)`。
