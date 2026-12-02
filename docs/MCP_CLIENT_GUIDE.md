# MahoV2 MCP 接入指南（M6-M3 收官）

> **这份文件只回答一件事**：怎样把 **MahoV2 引擎**挂到你的 AI 客户端上，让模型**直接改场景、跑 Lua、试玩、撤销、看画面**。
> 引擎侧的一切（26 个工具、6 个资源、三种传输、帧安全点）都在 `MahoMCP.dll` 里；宿主可执行文件是
> `MahoAgentHost.exe`（**只在 `editor` 预设里生成**，因为它需要 Editor-only 的 `AssimpImporter`）。

---

## 0. 60 秒上手

```powershell
cd MahoV2

# 1) 一次性配置 + 构建（AgentHost / MahoMCP 只在 editor 预设里存在）
cmake --preset editor
cmake --build --preset editor-debug        # 或 editor-release

# 2) 手工看一眼协议（每个请求一行 JSON-RPC 2.0，回答也一行）
'{"jsonrpc":"2.0","id":1,"method":"initialize","params":{}}' | .\build\editor\bin\Debug\MahoAgentHost.exe --mcp-stdio --headless --empty-scene
```

第二条命令你会看到：**`stdout` 只有一行 JSON**，所有日志/诊断都在 `stderr`。这就是 `--mcp-stdio` 的全部契约。

> `--headless` 表示不开窗口；`--empty-scene` 表示**不要内置的 48 物体演示场景**（只留 1 个主相机 + 1 块地面），
> 这正是"让 AI 从零搭场景"的起点。想看人类视角就**去掉 `--headless`**：会出现一个 640×360 的实时预览窗，
> **右键拖拽 = 环绕（Orbit）、滚轮 = 缩放、`W/A/S/D` = 平移、`Q/E` = 升降、`ESC` = 退出**。

---

## 1. 客户端配置（复制即可）

### 1.1 Claude Desktop / Claude Code（`claude_desktop_config.json`）

```json
{
  "mcpServers": {
    "maho-engine": {
      "command": "C:\\Users\\<you>\\Desktop\\Hiyajo\\MahoV2\\build\\editor\\bin\\Release\\MahoAgentHost.exe",
      "args": ["--mcp-stdio", "--headless", "--empty-scene", "--feature-level=desktop"]
    }
  }
}
```

### 1.2 Cursor（`.cursor/mcp.json`，或 Settings → MCP）

```json
{
  "mcpServers": {
    "maho-engine": {
      "command": "C:/Users/<you>/Desktop/Hiyajo/MahoV2/build/editor/bin/Release/MahoAgentHost.exe",
      "args": ["--mcp-stdio", "--headless", "--empty-scene"]
    }
  }
}
```

### 1.3 DSH / 任意支持 stdio MCP 的 Agent

DSH 的 MCP 服务器条目形状与上面一致：**命令 + 参数**，传输是 `stdio`（子进程管道）。例如：

```json
{
  "mcpServers": {
    "maho": {
      "type": "stdio",
      "command": "C:\\Users\\<you>\\Desktop\\Hiyajo\\MahoV2\\build\\editor\\bin\\Debug\\MahoAgentHost.exe",
      "args": ["--mcp-stdio", "--empty-scene"]
    }
  }
}
```

> 想**看着 AI 干活**就把 `--headless` 去掉：同一个进程会开一个真实 Win32 预览窗，AI 的每一次
> `scene.create_entity` / `inspect.capture_frame` 都直接出现在窗口里。

### 1.4 脚本 / 远程 Agent（TCP 回环，不是 stdio）

```powershell
# 端口由 OS 分配：宿主在 stderr 打印精确的一行，脚本照抄即可
.\MahoAgentHost.exe --mcp-port=0 --empty-scene
# [AgentHost] MCP_TCP_READY port=49812
```

```python
import json, socket
s = socket.create_connection(("127.0.0.1", 49812))
def rpc(method, params=None, id=1):
    frame = {"jsonrpc": "2.0", "id": id, "method": method}
    if params is not None: frame["params"] = params
    s.sendall((json.dumps(frame) + "\n").encode())
    return json.loads(s.makefile("rb").readline())
print(rpc("tools/list")["result"]["tools"][0]["name"])
```

`--mcp-port=<N>`（`N != 0`）就是固定端口。监听地址**永远是 `127.0.0.1`**，绝不暴露公网。

### 1.5 三种传输的取舍

| 传输 | 怎么开 | 什么时候用 |
|---|---|---|
| `stdio` | `--mcp-stdio` | **首选**：客户端把引擎当子进程挂载。`stdout` 100% 是 JSON-RPC，父进程关掉 `stdin`（或调用 `engine.shutdown`）引擎就优雅退出 |
| `127.0.0.1` TCP | `--mcp-port=<N>`（`0` = 自动端口） | 脚本、多客户端、远程 agent、以及"宿主已经在跑，我后来才连"的场景 |
| 同进程直调 | `IMCPService::ProcessJsonRpc(json, Control)` | 单元测试 / 嵌入调用，零 socket 开销 |

---

## 2. 26 个工具速查表

> 每个工具的 `inputSchema` 都是完整 JSON Schema（`tools/list` 原样返回）。**所有场景写操作自动包 `Transaction`**，
> 所以 `history.undo` 永远安全。时间单位：秒；角度单位：弧度；坐标：世界空间 `[x, y, z]`。

### 2.1 `scene.*` — 场景 / ECS（8）

| 工具 | 参数 | 说明 |
|---|---|---|
| `scene.list_entities` | — | 列出活动容器里每个实体的 `{index, generation, hasTransform/hasVelocity/hasMesh/hasCamera, position}` |
| `scene.get_entity` | `index`, `generation?` | 用反射 JSON 导出该实体拥有的组件（Transform / Velocity / MeshRender / Camera） |
| `scene.create_entity` | `position?`, `rotation?`, `scale?`, `meshId?`, `color?`, `visible?`, `camera?` | 建实体（内建网格：`0`=Cube、`1`=Plane、`2`=Sphere；`camera:true` 再加一个相机组件）。**Undo 销毁 / Redo 恢复** |
| `scene.patch_component` | `index`, `component`, `patch`, `generation?` | 用反射编解码器**只覆盖你给的字段**（例：`{"Position":[1,2,3]}`）；Before/After 差量入撤销栈 |
| `scene.destroy_entity` | `index`, `generation?` | 先快照组件再销毁 → Undo 能把实体原样建回来 |
| `scene.spawn_prefab` | `guid`, `position?` | 按 guid 实例化 `PF_*.masset` 预制体（缺依赖自动 `RequestLoadAsync` + `WaitForAll`） |
| `scene.save` | `path` | 把活动容器写成 `.mscene`（**以 `/` 开头 = 走 VFS**） |
| `scene.load` | `path`, `clearFirst?` | 读回 `.mscene`（`clearFirst=true` 替换整个世界） |

### 2.2 `asset.*` — 资产管线（5）

| 工具 | 参数 | 说明 |
|---|---|---|
| `asset.import_dcc` | `sourcePath`, `outputDir`, `uniformScale?`, `flipUVs?` | `.glb/.gltf/.fbx/.obj/.stl/.ply` → `T_*` / `M_*` / `SM_*` / `PF_*` `.masset` |
| `asset.import_image` | `sourcePath`, `outputDir` | `.png/.jpg/.tga/.bmp/.hdr` → `T_*.masset` |
| `asset.scan_content` | `dir` | 索引目录下所有 `.masset`（只读文件头） |
| `asset.list_registry` | `filterType?` | 列出注册表：guid / 类型名 / 物理·虚拟路径 / 依赖边 |
| `asset.reload` | `guid` | 按 guid 原地热重载（句柄不变） |

### 2.3 `script.*` / `sim.*` — 脚本与试玩（5）

| 工具 | 参数 | 说明 |
|---|---|---|
| `script.exec_lua` | `code` | 在活动脚本后端执行一段 Lua，返回类型化结果（`type` + `value`）。宿主另外注册了 `Game.GetEntityCount()` / `Game.GetPositionY(entity)` / `Game.SetPositionY(entity, y)` 三个桥 |
| `script.reload_file` | `path` | 执行一个 `.lua` **文件**（支持 UTF-8 中文路径） |
| `sim.enter_play` | — | 克隆编辑态到隔离的 `"PlayWorld"` 并切过去（编辑器的 Play 按钮） |
| `sim.exit_play` | — | 销毁克隆、恢复**逐字节不变**的编辑态 |
| `sim.step_frames` | `frames`, `dt?` | 请求确定性步进：帧数 + 可选固定 dt（宿主用 `FixedStepDt` 覆盖本帧仿真步长） |

### 2.4 `inspect.*` — AI 的眼睛（4）

| 工具 | 参数 | 说明 |
|---|---|---|
| `inspect.capture_frame` | `outputPath`, `cameraPosition?`, `cameraTarget?` | **任意机位即时重拍**：给了机位就临时改主相机 → **当场渲染 1 帧** → 截 PNG → **还原机位**；返回真实 IHDR 宽高/字节数/`slot`/`renderedNow` |
| `inspect.gpu_timings` | — | 上一完成帧每个 RDG Pass 的 GPU 毫秒 |
| `inspect.memory_snapshot` | — | `FMemory::CaptureSnapshot()`：每 Tag 当前/峰值字节与分配次数 |
| `inspect.recent_logs` | `maxCount?`（默认 50，上限 5000） | 日志尾部（sequence / level / timestamp / category / message） |

### 2.5 `history.*` — 安全网（3）

| 工具 | 参数 | 说明 |
|---|---|---|
| `history.undo` | — | 撤销最新一条事务（反射差量或结构性命令） |
| `history.redo` | — | 重做 |
| `history.list` | — | `canUndo/canRedo/undoCount/redoCount` + 两栈摘要 + 完整审计 JSON |

### 2.6 `engine.*` — 生命周期（1）

| 工具 | 参数 | 说明 |
|---|---|---|
| `engine.shutdown` | — | 让宿主**优雅**离开帧循环并 `exit 0`（回答先写出去再退）。`stdio` 下**关掉 `stdin`** 效果相同 |

---

## 3. 6 个只读资源

| URI | 内容 |
|---|---|
| `maho://scene/summary` | 实体数 + 试玩态 + 每个实体的 `{index, generation}` |
| `maho://scene/document` | 活动容器的 `.mscene` 全文（与 `scene.save` 写入的字节相同） |
| `maho://assets/registry` | 全部 `.masset` 的 guid / 类型名 / 路径 / 依赖边 |
| `maho://profiler/gpu_timings` | 上一完成帧的 per-RDG-pass GPU 毫秒 |
| `maho://memory/snapshot` | `FMemory::CaptureSnapshot()` 分 Tag 表 |
| `maho://history/transactions` | `ExportHistoryJson()`：多步撤销审计 |

标准信封：`initialize` / `notifications/initialized` / `ping` / `tools/list` / `tools/call` /
`resources/list` / `resources/read` / `resources/templates/list`。错误码：`-32700` 解析失败、`-32601` 方法不存在、
`-32602` 参数非法、`-32002` 资源不存在；**工具内部失败**走 MCP 约定（`isError: true` + `content[0].text`）。

---

## 4. 给 Agent 的一段"开场白"（可直接粘进 system prompt）

```text
你现在通过 MCP 连着一台运行中的 MahoV2 3D 引擎。你的操作会直接改变它正在渲染的世界。

工作方式：
1. 先 tools/list 看能力，再 inspect.capture_frame 拍照确认当前画面。
2. 改场景用 scene.*：create_entity 建、patch_component 改、destroy_entity 删。
   每一次写都会进撤销栈，history.undo 一定撤得掉 —— 所以大胆试。
3. 想从别的角度看，就给 inspect.capture_frame 传 cameraPosition / cameraTarget：
   引擎会当场渲染那个机位再截图，不会打扰场景。
4. 逻辑用 script.exec_lua 跑（Game.GetEntityCount() / Game.GetPositionY(e) / Game.SetPositionY(e, y) 可用）。
5. 收工调 engine.shutdown，让引擎正常退出（不要直接杀进程）。
```

---

## 5. 排查清单

| 症状 | 原因 / 处理 |
|---|---|
| 客户端"连上了但立刻断开" | 十有八九是 `stdout` 被别的东西写了。`--mcp-stdio` 下**只能**由 `MahoMCP` 写协议帧：宿主自己已经把日志流切到 `stderr`（`MAHO_LOG_STDERR=1` + `ILog::SetConsoleStream(Stderr)`） |
| `tools/list` 少于 26 | 你挂的是旧二进制；重新 `cmake --build --preset editor-debug` |
| 找不到 `MahoAgentHost.exe` | 它是 `editor` 预设专属（`Runtime` 构建里 0 个 `*AgentHost*` / `*MCP*` 产物，这是设计） |
| `inspect.capture_frame` 的 `renderedNow:false` | 宿主没安装"渲染一帧"钩子（`FMCPFrameControl::RenderOneFrameFn`）。`MahoAgentHost` 装了；自研宿主需要自己接 |
| `engine.shutdown` 之后进程还在 | 只有**宿主**能退：工具只置 `FMCPFrameControl::bExitRequested`，宿主要在帧尾看到它并 `RequestExit()` |
| TCP 连不上 | 端口看 `stderr` 的 `MCP_TCP_READY port=<P>`；只监听 `127.0.0.1` |
| 中文路径写不出文件 | 路径在 JSON 里必须正确转义（`\` → `\\`），或直接用 `/` |

---

## 6. 自测：真实外部进程实战脚本

```powershell
# 两种传输 + 全流程（真子进程管道 / 真 Win32 窗口 + 真 TCP socket）
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release
```

它断言的东西就是"接入成功"的定义：`stdout` 每一行都是合法 JSON-RPC（0 杂音）、`tools/list == 26`、
从零建场景 → `patch_component` → `undo/redo` → `script.exec_lua` → **两个机位各截一张真 PNG（像素哈希不同、非全黑）**
→ `scene.save` → `engine.shutdown` 优雅 `exit 0`。

详细交付数据见 [M6_MCP_HANDOFF.md](M6_MCP_HANDOFF.md) 的 M3 章节。