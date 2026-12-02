# Maho 引擎开发者指南（MahoV2）

欢迎来到 **Maho**！这是一个纯 **C++20**、零第三方核心依赖、以 **自动多线程调度** 和 **运行时匿名插件（DLL）模块化** 为核心理念的游戏引擎。

> **核心承诺**：在 Maho 上写业务代码时，你不需要手写互斥锁、不需要手写依赖图宏、不需要担心跨线程回调崩溃。你只需要关注两件事——**数据怎么组织**、**模块边界怎么划**，剩下的多线程并行和依赖排序交给引擎自动完成。

---

## 目录

1. [环境准备与第一次运行](#1-环境准备与第一次运行)
2. [先建立 3 个核心心智模型](#2-先建立-3-个核心心智模型)
3. [快速上手：写出你的第一段自动并行代码](#3-快速上手写出你的第一段自动并行代码)
   - [方式 A：静态签名任务（推荐用于常规每帧系统 / ECS）](#方式-a静态签名任务推荐用于常规每帧系统--ecs)
   - [方式 B：动态两段式闭包（推荐用于 RenderPass / 运行期分支）](#方式-b动态两段式闭包推荐用于-renderpass--运行期分支)
   - [单次便捷派发与二级缓冲并行录制](#单次便捷派发与二级缓冲并行录制)
4. [跨模块事件通信：用 `TEventChannel` 替代回调](#4-跨模块事件通信用-teventchannel-替代回调)
5. [需要固定 OS 线程的模块：使用 `FThreadedServer`](#5-需要固定-os-线程的模块使用-fthreadedserver)
6. [开发并热插拔你的第一个匿名插件 DLL](#6-开发并热插拔你的第一个匿名插件-dll)
7. [构建配置矩阵与断言规范](#7-构建配置矩阵与断言规范)
8. [新开发者必须牢记的 7 条红线](#8-新开发者必须牢记的-7-条红线)
9. [代码目录速查](#9-代码目录速查)
   - [9.1 Hub-and-Spoke 资产模型：三行用法（Step 4.4）](#91-hub-and-spoke-资产模型三行用法step-44)
   - [9.2 试玩示例命令（M3 收官后）](#92-试玩示例命令m3-收官后)
10. [用脚本驱动游戏逻辑：`Script` + `LuaScript`](#10-用脚本驱动游戏逻辑script--luascript)
11. [虚拟文件系统：`VFS` + `.mpak`（B1 底座）](#11-虚拟文件系统vfs--mpakb1-底座)
12. [轻量反射 + 双后端序列化：`Reflect` + `Archive`（B2 底座）](#12-轻量反射--双后端序列化reflect--archiveb2-底座)
13. [确定性内存底座：`FMemory` + `FFrameArena` + `FPoolAllocator`（B3 底座）](#13-确定性内存底座fmemory--fframearena--fpoolallocatorb3-底座)
14. [RHI / Render 工业上限：几何池 + Compute + GPU Timestamp（B4 底座）](#14-rhi--render-工业上限几何池--compute--gpu-timestampb4-底座)
15. [事务撤销 + 目录文件监视：`Transaction` + `FileWatch`（B5 底座，M5 收官）](#15-事务撤销--目录文件监视transaction--filewatchb5-底座m5-收官)
16. [AI-Native：引擎内置标准 MCP 服务端 `MahoMCP`（M6-M2 → M3 收官）](#16-ai-native引擎内置标准-mcp-服务端-mahomcpm6-m2--m3-收官)

---

## 1. 环境准备与第一次运行

### 工具要求
- **CMake 3.25+**
- **C++20 编译器**：Windows 推荐 Visual Studio 2022（MSVC，普通 CMD/PowerShell 即可直接构建）；Linux/macOS 使用 GCC 12+ / Clang 16+ + Ninja

### 编译并运行内置沙盒

```powershell
cd MahoV2

# 1. Windows 默认（Visual Studio 2022，任意普通 CMD / PowerShell 直接运行，无需配 PATH）
cmake --preset runtime
cmake --build --preset runtime-debug
.\build\runtime\bin\Debug\MahoSandbox.exe

# 2. 游戏侧 3D 全链路（ECS + 异步资产 + 声明式 HUD + 双特征热插拔）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=30 --test-hotreload --test-resize

# 3. 若需 Agent 版本（含 Editor-only 的 AssimpImporter + 轻量宿主 MahoAgentHost.exe）
cmake --preset editor
cmake --build --preset editor-debug
.\build\editor\bin\Debug\MahoAgentHost.exe           # 640x360 3D 场景 + Game UI HUD + Lua + 截屏/存盘/试玩
.\build\editor\bin\Debug\MahoSandbox.exe

# 如果已安装 Ninja 并在 Developer Command Prompt（或 Linux/macOS）中，也可使用 Ninja 预设：
# cmake --preset ninja-runtime
# cmake --build --preset ninja-runtime-debug
# .\build\ninja-runtime\bin\Debug\MahoSandbox.exe
```

看到如下输出，说明你的环境和 M0 核心底座全部正常：

```text
[MahoV2 Sandbox] checks=1471 failures=0
```

> 所有可执行文件与插件 DLL 都会自动输出到 `build/<preset>/bin/<Config>/` 下，无需手动拷贝 DLL 或改 `PATH`。
> **`runtime` 预设永远不会生成 `Assimp*.dll` / `MahoAgentHost.exe`**，`TYPE Editor` 的插件在 configure
> 阶段就会被跳过（打印 `[Maho] Skipping Editor-only plugin:`）。

---

## 2. 先建立 3 个核心心智模型

在写代码前，先花 1 分钟理解 Maho 和传统 OOP 引擎的三个区别：

1. **函数参数签名 = 依赖声明（零手写宏）**
   - 要读一份数据，参数写 `TRead<T>`；要改一份数据，参数写 `TWrite<T>`。
   - 引擎的账本 `FMemoryAccessLedger` 会根据每个参数携带的 `(类型, 实例地址, 读/写)` 自动推导 RAW（写→读）、WAW（写→写）、WAR（读→写）依赖边。
   - **不同对象/不同数组元素地址不同 → 自动多核并行**；碰同一块内存 → 自动按提交顺序串行，**你永远不用手写 `mutex`**。
2. **数据事件流替代同步多播回调**
   - Maho **故意不提供**传统的 `Delegate / Event.Broadcast()`。因为同步回调会在未知的 Worker 线程上悄悄修改别模块的内存，制造竞态和析构悬垂（UAF）。
   - 跨模块发事件一律写入 `TEventChannel<FMyEvent>`，所有订阅模块以 `TRead<TEventChannel<FMyEvent>>` 读取——天然受调度器排序，且多个订阅者自动并行。
3. **绝对帧号 `Frame` 与环形槽位 `Slot` 分离**
   - 宿主每帧调用 `const FFrameAdvance Adv = System.Advance(Frame);`（`Frame` 严格递增：`1, 2, 3...`）。
   - `Advance` 会自动等待 `Frame - K` 帧完成（`K` 为在飞帧数，默认 2），并返回当前安全可复用的槽位 `Adv.Slot = Frame % K`。

---

## 3. 快速上手：写出你的第一段自动并行代码

在任意模块中，引入聚合头文件即可拿到全部 Core 能力：

```cpp
#include <Core/MahoCore.h>
using namespace Maho;
```

### 方式 A：静态签名任务（推荐用于常规每帧系统 / ECS）

适合每帧结构稳定、高频运行的系统（物理、动画、AI、变换更新等）。特点：**录一次结构，每帧零堆分配复用提交**。

#### 第 1 步：定义纯数据和任务函数

```cpp
struct FBody {
    float Position = 0.0f;
    float Velocity = 1.0f;
};

struct FFrameSummary {
    float FirstPos = 0.0f;
};

// 如果两个基础类型（如两个 float）需要区分逻辑区域，定义一个空 Tag 结构体即可
struct FLastReportTag {};

// 任务 1：更新单个刚体（TWrite 表示可变写入）
void SimulateBody(TWrite<FBody> Body, float Dt)
{
    Body->Position += Body->Velocity * Dt;
}

// 任务 2：汇总（TRead 只暴露 const 访问，误写会在编译期直接报错）
void Tally(TRead<FBody> FirstBody, TWrite<FFrameSummary> Slot)
{
    Slot->FirstPos = FirstBody->Position;
}

// 任务 3：带 Tag 的标量输出
void Report(TRead<FFrameSummary> Slot, TWrite<float, FLastReportTag> OutReport)
{
    *OutReport = Slot->FirstPos;
}
```

#### 第 2 步：初始化时录制一次结构（`FTaskBuffer`）

```cpp
FWorkerPool Pool(0);          // 0 = 自动按 CPU 核心数创建（可用环境变量 MAHO_PARALLELISM 覆盖）
FTaskSystem System(Pool, 2);  // K = 2 帧流水线在飞

std::array<FBody, 100>        Bodies{};
std::array<FFrameSummary, 2>  Slots{};
float                         LastReport = 0.0f;

// 录制是纯结构（不含帧号、不含对象指针），只需在启动时录一次
FTaskBuffer FrameBuffer;
FrameBuffer.Begin();
FrameBuffer.Record<&SimulateBody>(Bodies.size()); // 100 个并行节点
FrameBuffer.Record<&Tally>();                     // 1 个节点
FrameBuffer.Record<&Report>();                    // 1 个节点
FrameBuffer.End();
```

#### 第 3 步：每帧填入数据并提交（稳态零堆分配）

```cpp
FTaskSupplies Supplies; // 复用的线性字节 Arena，跨帧零分配

for (std::uint64_t Frame = 1; Frame <= 100; ++Frame)
{
    const FFrameAdvance Adv = System.Advance(Frame);

    Supplies.Clear();
    // 一行 std::span 自动展开给 100 个 SimulateBody 节点，彼此无假边、全核并行！
    Supplies.Add<&SimulateBody>(std::span{ Bodies }, 0.016f);
    // Tally 只读 Bodies[0]，因此精确只等 Body[0] 完成，不等其余 99 个！
    Supplies.Add<&Tally>(Read(Bodies[0]), Write(Slots[Adv.Slot]));
    // Report 读 Slots[Adv.Slot]，自动排在 Tally 之后
    Supplies.Add<&Report>(Read(Slots[Adv.Slot]), Write<FLastReportTag>(LastReport));

    System.Submit(FrameBuffer, Supplies);
}

System.Wait(); // 退出前排空所有在飞帧
```

---

### 方式 B：动态两段式闭包（推荐用于 RenderPass / 运行期分支）

当你**在运行期才知道要读哪些对象、或者要按条件决定要不要跑某个任务**（例如 RDG RenderPass、视锥剔除后的动态任务），使用 `System.AddTask`（底层为 64 字节内联 SBO 的 `TUniqueFunction`，**零堆分配且原生支持捕获 `std::unique_ptr` 等 move-only 对象**）：

```cpp
// Setup 阶段（在提交线程同步运行，极轻）：通过 FTaskBuilder 声明本闭包碰什么，拿回句柄
// Execute 阶段（返回的 Lambda，在 Worker 池异步执行）：只按值捕获拿到的句柄
System.AddTask("DynamicAudit", [&](FTaskBuilder& B)
{
    auto Latest   = B.Read<FLastReportTag>(LastReport); // 与方式 A 共享同一份账本，自动接在 Report 后面！
    auto AuditOut = B.Write(AuditSum);

    return [Latest, AuditOut]()
    {
        *AuditOut += *Latest;
    };
});
```

### 方式 C：万级数据分片并行（`ParallelFor` + `TReadSpan`/`TWriteSpan`）

当 ECS 组件池有几千到上万个元素时，不要为每个元素建一个图节点，直接用 `System.ParallelFor(Name, Count, GrainSize, Setup)`：

```cpp
// 10,000 个元素按 GrainSize=256 自动拆成 40 个并行分片；账本里只占 1 个区间槽位！
System.ParallelFor("Sim10k", Bodies.size(), 256, [&](FTaskBuilder& B)
{
    auto Writable = B.WriteSpan(Bodies);
    return [Writable, Dt](std::size_t Begin, std::size_t End)
    {
        for (std::size_t I = Begin; I < End; ++I)
        {
            Writable[I].Position += Writable[I].Velocity * Dt;
        }
    };
});

// 精确字节区间冲突检测：无论下游是读整个 ReadSpan(Bodies) 还是单元素 Read(Bodies[5000])，
// 都会自动识别重叠区间并精确等待 Sim10k 全部完成！
System.AddTask("InspectOne", [&](FTaskBuilder& B)
{
    auto Elem = B.Read(Bodies[5000]);
    return [Elem]() { /* 安全读取 Bodies[5000] */ };
});
```

### 调度可视化与卡死诊断（`FTaskTrace`）

开发期可随时开关 `Maho::GetTaskTrace()`，一键导出每帧的并行时间线与自动推导的 DAG 依赖边（`Shipping` 构建下零开销自动裁剪）：

```cpp
auto& Trace = Maho::GetTaskTrace();
Trace.SetEnabled(true);
// ... 跑几帧 ...
Trace.SetEnabled(false);
Trace.WriteChromeTraceFile("trace.json"); // 拖进 https://ui.perfetto.dev 或 chrome://tracing
Trace.WriteGraphvizDotFile("dag.dot");    // 用 Graphviz 查看自动推导的完整依赖图
```

同时 `FTaskGraph::Wait()` 内置 3 秒 Stall Watchdog，一旦任务死循环或外部锁死，会自动把当前卡住的活跃节点名与剩余 `Unmet` 计数打印到 `stderr`。

> **方式 A 与方式 B 完全互通**：你可以先 `Submit(FrameBuffer, Supplies)`，再紧接着 `AddTask(...)`，两者共用同一个 `FMemoryAccessLedger` 和 `FTaskGraph`，依赖边自动无缝衔接。

---

### 单次便捷派发与二级缓冲并行录制

- **不想提前建 `FTaskBuffer` 的临时静态任务**：直接调用 `System.Dispatch<&SimulateBody>(std::span{ Bodies }, Dt);`。
- **大场景多线程并行录制**：多个子系统可以各自构造独立的二级 `FTaskBuffer` 并 `Begin / Record / End`，最后由主缓冲合并：
  ```cpp
  Primary.Begin();
  Primary.Append(PhysicsBuf);
  Primary.Append(AnimationBuf);
  Primary.End();
  ```
- **显式自定义排序语义（`Snapshot` 通道）**：如果你的数据类型是不可变快照（如 Game→Render 镜像表），不希望产生“写→读”阻塞 K 帧流水线，可特化 trait：
  ```cpp
  namespace Maho {
  template <>
  struct TAccessOrdering<FRenderSceneSnapshot, void> {
      static constexpr EAccessOrdering Value = EAccessOrdering::Snapshot;
  };
  }
  ```

---

## 4. 跨模块事件通信：用 `TEventChannel` 替代回调

### 单生产者 → 多消费者并行消费

```cpp
struct FDamageEvent { std::uint32_t TargetId; float Amount; };

// 1. 生产模块：拿到 TWrite 往里塞事件
void CombatSystem(TWrite<TEventChannel<FDamageEvent>> OutEvents)
{
    OutEvents->Emplace(42u, 25.0f);
}

// 2. 音频模块 & UI 模块：都拿 TRead -> 自动排在 CombatSystem 之后，且音频和 UI 并行执行！
void AudioSystem(TRead<TEventChannel<FDamageEvent>> Events, TWrite<FAudioState> Audio)
{
    for (const FDamageEvent& E : *Events) { /* 播音效 */ }
}

void HudSystem(TRead<TEventChannel<FDamageEvent>> Events, TWrite<FHudState> Hud)
{
    for (const FDamageEvent& E : *Events) { /* 飘伤害数字 */ }
}

// 3. 帧尾清理（TWrite 自动等音频和 UI 都读完再清空，不释放容量）
void ClearDamageEvents(TWrite<TEventChannel<FDamageEvent>> Events)
{
    Events->Clear();
}
```

### 多核并发生产者 → 汇聚消费（`TParallelEventSink`）

如果一个 Parallel-For 的 100 个任务**同时**产生事件：

```cpp
TParallelEventSink<FDamageEvent> Sink(Pool);
TEventChannel<FDamageEvent>      Channel;

// 1. 多个并发任务以 TRead(Sink) 身份同时调用 PushConcurrent（每 Worker 独立桶，无跨核争锁）
System.AddTask("ParallelHit", [&](FTaskBuilder& B) {
    auto S = B.Read(Sink);
    return [S]() { S->PushConcurrent({ 1u, 10.0f }); };
});

// 2. 一个汇聚节点拿 TWrite(Sink) + TWrite(Channel) -> 自动等待所有并发生产者结束后确定性汇入
System.AddTask("DrainHits", [&](FTaskBuilder& B) {
    auto S = B.Write(Sink);
    auto C = B.Write(Channel);
    return [S, C]() { S->DrainTo(*C); };
});
```

---

## 5. 需要固定 OS 线程的模块：使用 `FThreadedServer`

像 **Win32 窗口消息泵（Platform）**、**Vulkan 队列提交（RHI）**、**磁盘异步 IO** 这类对 OS 线程亲和性有硬性要求的模块，不要自己 `std::thread`，直接用 `FThreadedServer`：

```cpp
Maho::FThreadedServer RhiThread("RHI"); // 调试器里线程名会直接显示为 "RHI"
RhiThread.Initialize();

// 1. 异步 FIFO 投递（值语义 Mailbox，绝不阻塞调用者）
RhiThread.Post([CmdList]() { SubmitToVulkan(CmdList); });

// 2. 同步编组并拿返回值（支持可重入：如果已经在 RHI 线程里调用，原地直跑绝不自锁）
int Format = RhiThread.Invoke([]() -> int {
    return QuerySwapchainFormat();
});

// 3. 收尾时安全排空并停线程
RhiThread.Shutdown(); // 内部先 Flush() 跑完队列再退出线程
```

---

## 6. 开发并热插拔你的第一个匿名插件 DLL

Maho 的插件是**真正匿名、运行时可安装/卸载的 DLL**：主程序和其他消费模块**不链接**插件的 `.lib`，只共享纯虚接口头文件。

### 第 1 步：定义纯接口头（不含任何实现和导出依赖）

新建 `Plugins/MyPhysics/Public/MyPhysics/IMyPhysics.h`（**每个插件在自己的 `Public/<PluginName>/` 下维护纯接口**）：

```cpp
#pragma once
#include <cstdint>

struct IMyPhysics
{
    virtual ~IMyPhysics() = default;
    virtual void Step(float Dt) = 0;
    virtual std::int32_t GetBodyCount() const = 0;
};
```

### 第 2 步：创建插件实现与 `CMakeLists.txt`

新建 `Plugins/MyPhysics/CMakeLists.txt` —— `maho_add_plugin()` 会自动生成 `MyPhysicsApi.h`，并因存在 `Public/` 自动生成**纯头文件** `MyPhysics.Interfaces` 目标（只带 include 路径，**绝不链接 `MyPhysics.lib`**）：

```cmake
maho_add_plugin(
    NAME MyPhysics
    TYPE Runtime              # 若为仅编辑器插件，填 Editor（Runtime 构建会自动跳过）
    HEADERS
        Public/MyPhysics/IMyPhysics.h
    SOURCES
        Private/MyPhysics.cpp
    # 接口头自身依赖、但不想对外传递的接口目标写这里：
    # INTERFACE_DEPS  Log.Interfaces
)
```

消费者（宿主或其他插件）只需 `target_link_libraries(Consumer PRIVATE MyPhysics.Interfaces)`，即可获得 `MyPhysics/Public/` 的 include 路径，运行期仍用 `Maho::GetService<IMyPhysics>()` 匿名解析。

新建 `Plugins/MyPhysics/Private/MyPhysics.cpp`：

```cpp
#include <Core/MahoCore.h>
#include <MyPhysics/IMyPhysics.h>

namespace
{
class FMyPhysicsModule final : public Maho::IModule, public IMyPhysics
{
public:
    bool Startup(Maho::FModuleContext& Ctx) override
    {
        // 向全局无 RTTI 服务表注册接口（不产生跨 DLL 链接依赖）
        return Ctx.Services.Register<IMyPhysics>(this);
    }

    void Shutdown(Maho::FModuleContext& Ctx) override
    {
        // 卸载前必须注销服务、停止自己的 FThreadedServer
        Ctx.Services.Unregister<IMyPhysics>(this);
    }

    void Step(float Dt) override { /* ... */ }
    std::int32_t GetBodyCount() const override { return 128; }
};
}

// 声明依赖模块列表（无依赖传 nullptr；有依赖写 {"Log", "Platform", nullptr}）
MAHO_IMPLEMENT_MODULE(FMyPhysicsModule, "MyPhysics", nullptr)
```

> **为什么安全**：`MAHO_IMPLEMENT_MODULE` 导出的 C ABI 描述符同时把 `CreateModule` 和 `DestroyModule` 留在 `MyPhysics.dll` 内部执行，彻底规避 Windows 跨 DLL `delete` 崩溃。

### 第 3 步：在宿主中运行时安装、跨模块获取指针与安全卸载

```cpp
Maho::FModuleManager Modules;

// 关键一步：绑定卸载前排空围栏，保证 FreeLibrary 时没有任何 Worker 在跑该 DLL 的代码！
Modules.SetQuiescenceFence([&System]() { System.Wait(); });

// 可选：开启 Shadow-Copy（Windows 开发期加载临时副本，保持原 DLL 文件不被锁，随时重编热重载）
Modules.SetShadowCopyEnabled(true);

// 1. 运行时匿名安装（单个或批量自动按依赖拓扑排序加载）
Modules.Install("MyPhysics");
// 或：Modules.InstallBatch(std::array<std::string_view, 2>{ "GameModule", "MyPhysics" });

// 2. 任意模块零链接获取服务指针（无 RTTI，跨 DLL O(1) 查找）
if (auto* Physics = Maho::GetService<IMyPhysics>())
{
    Physics->Step(0.016f);
}

// 3. 热重载（自动排空 -> Shutdown -> 销毁 -> FreeLibrary 删影子副本 -> 重新拷贝加载）
//    Modules.Reload("MyPhysics");

// 4. 如果需要调用匿名 DLL 里的传统 extern "C" 函数，也支持直查：
//    auto Fn = Modules.GetSymbolAs<int(*)()>("MyPhysics", "MyCExport");

// 5. 运行时安全卸载（若有其他模块依赖它，Uninstall 会拒绝；需级联卸载调用 UninstallCascade）
Modules.Uninstall("MyPhysics");
```

完整可运行范例请直接参考 [IScoringService.h](Samples/SandboxInterfaces/Public/IScoringService.h)、[SandboxPlugin.cpp](Samples/SandboxPlugin/Private/SandboxPlugin.cpp) 与 [Main.cpp](Samples/Sandbox/Private/Main.cpp) 中的 `TestAnonymousPluginLifecycle()`。

---

## 7. 构建配置矩阵与断言规范

### 双轴配置矩阵

由 [MahoBuildConfig.cmake](cmake/MahoBuildConfig.cmake) 统一注入，禁止手写配置头文件，禁止用 `NDEBUG`/`_DEBUG` 区分配置：

| 配置 \ 目标 | `Runtime` | `Editor` | 说明 |
|---|---|---|---|
| **`Debug`** | ✅ `runtime-debug` | ✅ `editor-debug` | 未优化 + 全部检查/诊断开启 |
| **`Release`** | ✅ `runtime-release` | ✅ `editor-release` | 全优化 + **保留检查/诊断**（给美术/QA 的版本） |
| **`Shipping`** | ✅ `runtime-shipping` | ❌ **禁止** | 全优化 + 裁剪 `MAHO_CHECK`/`MAHO_ENSURE`/Trace/Stats |

常用宏：`MAHO_EDITOR_BUILD`、`MAHO_RUNTIME_BUILD`、`MAHO_BUILD_DEBUG`、`MAHO_BUILD_RELEASE`、`MAHO_BUILD_SHIPPING`、`MAHO_DO_CHECK`、`MAHO_DO_ENSURE`。

### 三档断言语义（`Core/Base/Fatal.h`）

| 宏 | 语义 | Shipping 是否生效 | 适用场景 |
|---|---|---|---|
| `MAHO_CHECK(expr)` / `MAHO_CHECKF(...)` | 契约破坏 → 立即致命中止 | 裁剪为空操作 | 内部代码逻辑 bug（**禁止放带副作用的表达式**） |
| `MAHO_VERIFY(expr)` | 永远生效 → 立即致命中止 | **保留** | Shipping 也不可妥协的不变量 |
| `MAHO_ENSURE(expr)` / `MAHO_ENSURE_BREAK(...)` | 只报一次、不中止（有调试器时断住） | 裁剪为空操作 | 外部资产/用户输入导致的可降级异常 |

日志模块启动后可调用 `Maho::SetErrorSink(MyLogCallback)` 接管全部错误输出，退出前调用 `Maho::SetErrorSink(nullptr)` 解绑。

---

## 8. 新开发者必须牢记的 7 条红线

1. **禁止绕过 `TRead`/`TWrite` 偷改共享数据**：静态任务尽量写成无状态自由函数/静态函数；在动态闭包（`AddTask`）里不要按引用捕获外部可变业务对象，一律先经 `B.Read()`/`B.Write()` 拿句柄再按值捕获。
2. **禁止在 `FTaskSupplies` 传入非平凡拷贝对象或临时右值**：`Read(临时对象)` 已在编译期 `= delete` 拦死；传入 `FTaskSupplies` 的对象必须在 `Advance(Frame + K)` 淘汰该帧之前保持地址稳定（不要对正在被任务读写的 `std::vector` 做扩容搬家）。
3. **禁止给 `FTaskSystem::Advance()` 传非递增帧号或槽位号**：永远传单调绝对帧号（`1, 2, 3...`），槽位由 `Adv.Slot` 返回。
4. **跨 DLL 传递且可能被另一模块销毁的类，必须标 `MAHO_<NAME>_API`**：否则 Windows 上可能因 COMDAT vtable 析构触发 `0xC0000005`（匿名插件模块推荐用纯虚接口 + `MAHO_IMPLEMENT_MODULE` 的配对 `CreateModule`/`DestroyModule`）。
5. **非依赖关系的软服务指针不要跨帧缓存**：模块 B 如果未在 `Dependencies` 声明依赖模块 A，每帧安全点应重新调用 `Maho::GetService<IA>()` 判空，防止模块 A 卸载后悬垂。
6. **不要把第三方库引入 `Engine/Core/`**：`MahoCore` 必须保持零第三方依赖；第三方库只在各自插件的 `Private/` 隔离引入。
7. **新建可执行文件必须调用 `maho_attach_global_new(<exe>)`**：全进程所有自研 DLL + EXE 都编同一份 `GlobalNewOverride.cpp`（`maho_add_plugin` 自动附加，STATIC 库自动跳过），少一个模块就是「一侧 CRT 堆、另一侧 `FMemory` 堆」的跨 DLL 堆错配 —— 那是运行期静默 `0xC0000005`，不是编译错误。

---

## 9. 代码目录速查

> 本节反映 **M0 ~ M5-B5 + M6-M1/M2 全部落地后**的真实目录：23 个 runtime 匿名插件（含 `Script` + `LuaScript` +
> B1 的 `VFS` + B2 的 `Reflect` / `Archive` + B5 的 `Transaction` / `FileWatch`）+ 2 个 `TYPE Editor` 插件
> （`AssimpImporter` + M2 的 `MahoMCP`）+ 6 个示例目标（`SandboxPlugin.dll` 与 5 个可执行文件；其中
> `MahoAgentHost` 只在 editor 预设里生成）。
> **M6-M2 的新增**：`Projects/DefaultGame/Plugins/Editor/MahoMCP/`（`MahoMCP.dll`，`TYPE Editor`）——
> 零三方依赖的标准 **MCP（JSON-RPC 2.0）** 服务端，3 种传输（`stdio` / `127.0.0.1` TCP / 同进程直调）、
> 6 组共 **26 个工具** + **6 个只读资源**，所有场景写操作自动包 `Transaction`（多步 Undo/Redo）。
> `MahoAgentHost` 的插件数是 **25**（22 + `Transaction` + `FileWatch` + `MahoMCP`）。
> **M6-M3 的增强**：`Log` 插件新增 `ELogConsoleStreamType` + `ILog::SetConsoleStream`（并在构造/启动时读
> `MAHO_LOG_STDERR`），`MahoMCP` 新增第 26 个工具 `engine.shutdown` + `FMCPFrameControl::RenderOneFrameFn`
> （任意机位**当场重绘一帧再截图**）+ `stdio` EOF 自动退出；`MahoAgentHost` 变成**双模 AI 宿主**
> （`--mcp-stdio` / `--mcp-port=N` / `--empty-scene` / 右键 Orbit + 滚轮缩放 + WASD 自由漫游 + MCP 计数 HUD）。
> **M6-M1 的减负**：`EditorCore` / `EditorViewport` / `EditorInspector` / `EditorConsole` / `EditorPlugins`
> 与 `Samples/EditorApp` 已**物理删除**；`UIFeature` 瘦身为**单上下文 Game UI 渲染器**（无 DockSpace /
> MainMenuBar / 双 ImGuiContext / ForwardGameInputFromEditor），`RenderKit` 瘦身为 **2-RT 管线**
> （`Scene3DColor`/`Scene3DDepth` → `GameCompositeColor`），新增 `IRHI::ReadbackTexture` +
> `RenderKit::CaptureFrameToRgba8/CaptureFrameToPng`（AI 的眼睛）、`.mscene` JSON 场景序列化与多
> `ECS Registry` 的 `EnterPlayMode`/`ExitPlayMode`。
> B3 不新增 DLL：内存底座是 `Engine/Core` 内的 `Memory/`（`FMemory` + `FFrameArena` + `FPoolAllocator`），
> 加上一份被**每个自研 DLL/EXE** 编译的 `GlobalNewOverride.cpp`；B4 不新增 DLL 而是补齐 `RHI` / `Render`
> 的 Compute / SSBO / StorageImage / 可释放几何池 / GPU Timestamp；B5 是两个新的 `Common/` 插件。

```text
MahoV2/
├── CMakeLists.txt                       # 顶层工程入口（严格单向：Engine/Core -> Engine/Runtime ->
│                                        #   Plugins -> Projects/DefaultGame -> Samples）
├── CMakePresets.json                    # VS2022 / Ninja 预设（runtime 三档 + editor 两档）
├── cmake/
│   ├── MahoBuildConfig.cmake            # 双轴构建配置宏与 Shipping×Editor 守卫
│   ├── MahoPlugin.cmake                 # maho_add_plugin() / maho_add_interface_plugin() 声明式插件函数
│   │                                    #   + maho_attach_global_new()（全进程 C++ 堆统一接管）
│   └── PluginApi.h.in                   # 自动生成 <Name>Api.h 的模板
├── ThirdParty/imgui/                    # 本地 ImGui 1.91.9 Docking（只有 UIFeature 编它，零外网下载）
├── ThirdParty/lua/                      # Lua 5.4.7 官方 C 源码（32 个 .c + 头文件），只被 LuaScript 的私有静态库编
├── ThirdParty/sol2/include/sol/         # sol2 3.x 头文件，只被 LuaScript/Private 的一个 TU include
├── Engine/                              # 纯引擎底座（零业务概念、零三方依赖）
│   ├── Core/                            # MahoCore.dll
│   │   ├── Public/Core/
│   │   │   ├── MahoCore.h               # 聚合头文件
│   │   │   ├── Base/                    # Export, Fatal, TypeList, TypeToken, UniqueFunction
│   │   │   ├── Memory/                  # Memory.h（FMemory / IMalloc / EMemoryTag / FScopedMemoryTag）,
│   │   │   │                            #   FrameArena.h（FFrameArena + TFrameAllocator<T>）,
│   │   │   │                            #   PoolAllocator.h（FPoolAllocator + TPoolAllocator<T>）
│   │   │   ├── Module/                  # Assembly(Shadow-Copy), ServiceRegistry, Module(InstallBatch/Reload)
│   │   │   └── Task/                    # WorkerPool, ThreadedServer, TaskHandle, TaskGraph, TaskTrace,
│   │   │                                # Access(TRead/Write + Span), AccessLedger(区间冲突+GC),
│   │   │                                # EventChannel, TaskBuffer, TaskBuilder, TaskSystem
│   │   └── Private/
│   │       ├── Memory/                  # Memory.cpp（唯一真源 + 原子分 Tag 统计）,
│   │       │                            #   FrameArena.cpp, PoolAllocator.cpp,
│   │       │                            #   GlobalNewOverride.cpp（每个自研 DLL/EXE 各编一份）
│   │       └── Task/                    # WorkerPool, ThreadedServer, TaskGraph, TaskTrace, AccessLedger
│   └── Runtime/                         # MahoRuntime.dll（极简宿主壳：只依赖 MahoCore，零插件概念）
│       ├── Public/Runtime/              # CommandLine.h, FrameClock.h, EngineRuntime.h（含 GetFrameArena()）
│       └── Private/                     # 装插件 + 纯帧循环（每帧开头 FrameArena.Reset()）；不知道窗口 / CVar / 日志
├── Plugins/                             # 【纯引擎机制层】18 个零业务假设的插件（不含任何游戏/编辑器代码）
│   ├── Common/{Paths,Name,Config,Log}/  # 4 个独立匿名 DLL（CVar 注册表在 Config）
│   ├── Common/VFS/                      # VFS.dll（B1）：虚拟文件系统 —— Physical / Memory /
│   │                                    #   .mpak / Custom 多挂载优先级覆盖 + 路径穿越防护 +
│   │                                    #   FNV-1a64 完整性校验；Asset / LuaScript / Config
│   │                                    #   在 '/' 开头的虚拟路径上透明收口
│   ├── Common/Reflect/                  # Reflect.dll（B2）：轻量反射表 —— EReflectFieldType +
│   │                                    #   IReflectRegistry（线程安全值拷贝查询）+ 纯头文件
│   │                                    #   TReflectTypeBuilder<T>（零宏 / 零 UHT / 偏移真机测量）
│   ├── Common/Archive/                  # Archive.dll（B2）：版本化双后端序列化 —— "MARC" 紧凑
│   │                                    #   二进制 + RFC-8259 JSON；少字段保默认 / 多字段跳过 /
│   │                                    #   乱序还原；零三方（JSON 与二进制编解码器全手写）
│   ├── Common/Transaction/              # Transaction.dll（B5）：纯机制事务/撤销 —— 通用命令
│   │                                    #   FTransactionAction{Do,Undo} + 任意已反射结构体的
│   │                                    #   Before/After 差量（走 Archive）+ 嵌套合并 / 逆序回滚 /
│   │                                    #   FScopedTransaction(RAII) / MaxHistory / ExportHistoryJson
│   ├── Common/FileWatch/                # FileWatch.dll（B5）：Win32 ReadDirectoryChangesW + OVERLAPPED
│   │                                    #   异步目录监听（零轮询）+ 按路径防抖 + 多消费者游标
│   │                                    #   + UTF-8 char8_t 路径；公开头零 <Windows.h>
│   ├── Platform/                        # Win32 + Headless 窗口/消息泵（FThreadedServer，线程亲和）
│   ├── Math/                            # 纯头文件数学插件（INTERFACE-only）
│   ├── ECS/                             # ECS.dll：多实例 Archetype + 16 KB Chunk 数据容器
│   │                                    #   IECSRegistry（纯容器）+ IECSService（CreateRegistry/DestroyRegistry）
│   │                                    #   零 World / 零 System / 零 Phase / 零业务组件
│   ├── Asset/                           # Asset.dll：★ 独立中央资源管理器 Hub（纯 CPU / 零格式 / 零 GPU）
│   │                                    #   运行期编解码注册表 + 环路安全依赖闭包流式加载包
│   │                                    #   + 引用计数归零自动卸载 + 热重载 + 多消费者游标事件环
│   ├── RHI/                             # RHI.dll：Vulkan 1.3 / 1.1 双轨 + Validation + 采样器
│   ├── Render/                          # Render.dll：扁平 RDG + 具名持久 RT 注册表 + PSO 缓存 + 工厂注册表
│   ├── UI/                              # UI.dll：声明式组件树（零 imgui、零 GPU、可跨线程）
│   ├── Script/                          # Script.dll：语言无关脚本主机（零 Lua / 零 sol2 / 零三方）
│   └── LuaScript/                       # LuaScript.dll：Lua 5.4.7 后端（匿名插件，唯一见 Lua/sol2 的 TU）
├── Projects/                            # 【项目侧：所有具体游戏/标准资产/3D 套件/编辑器插件物理隔离在这里】
│   └── DefaultGame/
│       ├── CMakeLists.txt
│       └── Plugins/
│           ├── StandardAssets/          # StandardAssets.dll：FTexture2D/FStaticMesh/FMaterial/FPrefab +
│           │                            #   stb_image / stb_image_write / OBJ 编解码（Asset.dll 零格式依赖）
│           │                            #   Startup 把 4 个标准类型注册进 Hub、3 个注册进反射表
│           │                            #   （FMaterialAsset/FPrefabNode/FPrefabAsset），Shutdown 反序注销
│           ├── Components/              # 纯头文件组件（Transform/Velocity/MeshRender/Camera + EBuiltinMesh）；
│           │                            #   FMeshRenderComponent 另带 MeshAssetGuid/AlbedoAssetGuid（持久身份，
│           │                            #   设备句柄 AlbedoTexture 仍是 trivially copyable 的 8 字节值）
│           ├── GameWorld/               # GameWorld.dll：项目特化世界（托管 DefaultGameWorld + SetActiveRegistry
│           │                            #   + EGameWorldSystemPhase 调度 + SpawnPrefab / SpawnPrefabByGuid
│           │                            #   层级实例化：优先复用 Hub 流式包里已驻留的依赖资产；
│           │                            #   ★ M6-M1：4 个标准组件 + 2 个 .mscene 文档类型全部注册 Reflect，
│           │                            #   SaveSceneToString/LoadSceneFromString(+File) 走 Archive JSON，
│           │                            #   EnterPlayMode/ExitPlayMode 用独立 "PlayWorld" Registry 隔离回滚）
│           ├── SceneMirror/             # SceneMirror.dll：活动世界的 ECS -> Render 不可变快照桥（PostSimulation）
│           ├── RenderKit/               # RenderKit.dll：FLocalVertexFactory + 内置 Cube/Plane/Sphere +
│           │                            #   GPU 资产镜像 + 每帧消费 Hub 生命周期事件自动回收/重建镜像
│           │                            #   + 项目 2-RT 管线（Scene3DColor/Scene3DDepth -> GameCompositeColor）
│           │                            #   + ★ AI 的眼睛：CaptureFrameToRgba8 / CaptureFrameToPng（真 PNG 写盘）
│           ├── MeshFeature/             # MeshFeature.dll：Lambert 不透明 + AlphaBlend 两条管线
│           ├── UIFeature/               # UIFeature.dll：唯一 ImGui 翻译边界（单上下文 Game UI），展平后纯经 IRHI 绘制
│           └── Editor/                  # 2 个 TYPE Editor 匿名插件（runtime 预设不生成任何产物）
│               ├── AssimpImporter/      # Assimp -> .masset（TYPE Editor，Runtime 零 Assimp 产物）
│               └── MahoMCP/             # ★ M6-M2/M3：标准 MCP 服务端（stdio / 127.0.0.1 TCP / 同进程直调）
│                                        #   Public/MahoMCP/IMCP.h（零 Windows.h / 零 winsock2 / 零三方；
│                                        #   FMCPFrameControl 含 RenderOneFrameFn 函数指针 + bExitRequested）
│                                        #   Private/{MiniJson,McpTransport,McpTools}.h + MahoMCPModule.cpp
│                                        #   帧安全点 PumpRequests()；26 工具（6 组）/ 6 资源；写操作自动 Transaction
│                                        #   McpTransport：stdio EOF -> IsPeerClosed -> bExitRequested；Stop() 先 flush 应答
├── Samples/                             # 宿主可执行文件（只链 MahoRuntime + *.Interfaces，零插件 .lib）
│   ├── SandboxInterfaces/               # 纯接口头示例（IScoringService.h）
│   ├── SandboxPlugin/                   # 匿名插件 DLL 示例（SandboxPlugin.dll）
│   ├── Sandbox/                         # 功能与高并发压测沙盒（含纯 Asset.dll 独立测试 + Hub 中央资源
│   │                                    #   管理器测试 + StandardAssets 单请求拉 4 类资产闭环 +
│   │                                    #   ★ M6-M1 .mscene 存盘/清空/读盘 + PlayMode 隔离回滚单测）
│   ├── WindowDemo/                      # 窗口/输入/配置最小样例
│   ├── RHIDemo/                         # RHI 直连样例（Desktop + Mobile + resize）
│   ├── Scene3DDemo/                     # 游戏侧 3D 全链路（21 插件 + HUD + 真 PNG/OBJ/.masset）
│   └── AgentHost/                       # ★ AI-native 双模宿主 MahoAgentHost.exe（仅 editor 预设）
│       ├── CMakeLists.txt               #   只链 MahoRuntime + *.Interfaces，零插件 .lib
│       ├── Config/AgentHost.ini         #   独立配置：r.FramesInFlight=3 / r.VSync=1 / 640x360 / "MahoV2 Agent Host"
│       └── Private/Main.cpp             #   25 插件乱序安装 + 3D 场景 + Game UI HUD + Lua 行为脚本 +
│                                        #   --test-assets / --test-capture / --test-scene / --test-playmode /
│                                        #   --test-mcp / --test-hotreload / --test-resize / --dump-trace +
│                                        #   ★ M3：--mcp-stdio / --mcp-port=N / --empty-scene + 自由漫游相机
└── docs/
    ├── M2_HANDOFF.md / M2_*_PLAN.md     # M2 基线与各步执行规范
    ├── M3_HANDOFF.md                    # ★ M3 交接总入口（Step 3.0 -> 3.4 全部交付报告）
    ├── MCP_CLIENT_GUIDE.md              # ★ M6-M3：Claude / Cursor / DSH 接入配置 + 26 工具 + 6 资源速查
    └── M3_STEP3_{0..4}_*_PLAN.md        # M3 各步执行规范（3.4 = 终极收官）
```

> **M4 Step 4.3 的分层**：`Plugins/ECS`（`ECS.dll`）只是**纯多实例数据容器机制** ——
> `IECSService::CreateRegistry` 按需创建任意多个互相隔离的 `IECSRegistry`（编辑器态 / PIE / 预览 / 测试），
> 它没有 World、没有 System、没有 Phase，也不知道怎么在帧里被驱动。**项目特化世界**在
> `Projects/DefaultGame/Plugins/GameWorld`（`GameWorld.dll`）：托管 `DefaultGameWorld` 与活动容器
> （`SetActiveRegistry`）、定义 `EGameWorldSystemPhase`（Simulation → PostSimulation）并按阶段调度
> `IGameWorldSystem`、以及 `SpawnPrefab` 把 `FPrefabAsset` 层级组合成世界坐标的 ECS 实体。
> 因此「引擎机制」与「本项目的世界语义」现在物理隔离，下一个项目换成它自己的 `GameWorld` 即可。
>
> **M4 Step 4.4 的分层（Hub-and-Spoke 资产模型）**：`Plugins/Asset`（`Asset.dll`）从「一个可被驱动的
> 异步资产库」升级为**独立中央资源管理器 Hub**，它自己就会做四件事，下游不再需要逐资产驱动：
> ① **运行期编解码注册表** —— 业务插件用 `RegisterAssetType<T>()` 把类型发布进来，加载器因此可以只凭
> `.masset` 头里的**类型名**解码（不必在调用点点名 C++ 类型）；② **依赖闭包流式加载包** ——
> `RequestLoadAsync({ Guid })` 从注册表依赖边做 **BFS 并带 `visited` 集合**，`A <-> B` 环路必然终止，
> 一个句柄钉住整棵依赖树；③ **引用计数自动卸载** —— `AddRef`/`ReleaseRef`，计数归零的槽位**自己销毁**
> 并广播 `Unloading`；④ **热重载 + 多消费者游标事件环** —— `ReloadAssetAsync` 原地换载荷（句柄与计数不变）
> 并广播 `Reloaded`，每个下游各持一个 `uint64_t` 游标读同一份事件，互不窃取。
> 三个 **Spoke** 因此变成纯反应式：`StandardAssets` 启动时注册 4 个标准类型；
> `RenderKit` 每帧 `SetupPasses` 消费事件自动销毁/重建 GPU 镜像（`SyncAssetMirrors`）；
> `GameWorld::SpawnPrefabByGuid` 直接复用流式包里已就绪的 prefab/mesh/material/texture。
> 典型闭环：**一次 `RequestLoadAsync(PrefabGuid)` → `SpawnPrefabByGuid` 上屏 → `ReleaseLoadRequest`
> → `RenderKit` 因 `Unloading` 自动回收显存**。
>
> **M4 Step 4.5 的分层（`Engine/Runtime` 彻底解耦）**：`MahoRuntime.dll` 现在**只依赖 `MahoCore`** ——
> 零 `<Platform/...>` / `<Config/...>` / `<Log/...>` include，零 `IPlatform` / `ICVarRegistry`，
> 零 `CreateWindow` / `WindowDesc` / `bCreateWindow`。窗口的创建 / 轮询 / 销毁回到**宿主**：
> 样本自己 `Platform->CreateWindow(...)`，并在 `Runtime.Run` 的回调里 `Platform->PollEvents(...)`；
> `Run()` 本身只是 `Clock.Tick() -> TaskSystem->Advance(Frame) -> OnFrame(...)`。`K` 由宿主通过
> `FEngineConfig::ResolveFramesInFlight` 从 `Config` 的 `r.FramesInFlight` 读出来（该 CVar 仍是唯一真源，
> 另支持 `--frames-in-flight=K` 覆写），因此 `r.FramesInFlight=3` 的既有行为一行未改。根 `CMakeLists.txt`
> 恢复严格单向顺序 `Engine/Core -> Engine/Runtime -> Plugins -> Projects/DefaultGame -> Samples`：
> Runtime 配置在 Plugins **之前**，这层若再写一句插件 include 会直接编译失败。

### 9.1 Hub-and-Spoke 资产模型：三行用法（Step 4.4）

```cpp
// ① 业务插件把自己的类型发布进 Hub（启动时一次，卸载前反序注销）
Asset->RegisterAssetType<FMyAsset>();

// ② 一个请求钉住整棵依赖树：不需要点名任何 C++ 类型，也不需要逐资产写循环
const Maho::FAssetRequestHandle Package = Asset->RequestLoadAsync(PrefabGuid);

// ③ 世界直接复用这个包；释放包 = 计数归零的资产自动卸载 + 下游镜像收到 Unloading 自动回收
World->SpawnPrefabByGuid(PrefabGuid, { 0.0f, 0.0f, 0.0f }, &Spawned);
// ……
Asset->ReleaseLoadRequest(Package);
```

> 热重载同理：`Asset->ReloadAssetAsync(Handle)` → 原地换载荷（句柄 / 计数不变）→ 下游收到 `Reloaded`
> 自动重建 GPU 镜像。每个下游自己持一个 `std::uint64_t Cursor` 调 `ReadLifecycleEvents(Cursor, Out)`，
> **多消费者互不窃取**，也不需要任何回调注册。

### 9.2 试玩示例命令（M6-M1 收官后）

```powershell
# ── Agent 宿主（只在 editor 预设里存在：它需要 Editor-only 的 AssimpImporter）────────────────
cmake --preset editor
cmake --build --preset editor-debug
.\build\editor\bin\Debug\MahoAgentHost.exe                            # 真窗口 640x360
.\build\editor\bin\Debug\MahoAgentHost.exe --feature-level=desktop    # Vulkan 1.3
.\build\editor\bin\Debug\MahoAgentHost.exe --feature-level=mobile     # Vulkan 1.1

# 交互：右键拖拽=环绕(Orbit)、滚轮=缩放、W/A/S/D=平移、Q/E=升降、ESC=退出
# HUD 是声明式视图（零 ImGui 调用）：FPS / 实体数 / MCP 模式与已服务请求数

# ── 全链路自动化（无头，CI 友好）───────────────────────────────────────────────────────
.\build\editor\bin\Debug\MahoAgentHost.exe --headless --feature-level=desktop --frames=220 `
    --test-assets --test-capture --test-scene --test-playmode --test-mcp --test-hotreload --test-resize `
    --dump-trace=build\trace.json

# ── MCP 端到端（真 TCP 客户端，跑遍 26 工具 / 6 资源 / 错误码）─────────────────────────
.\build\editor\bin\Debug\MahoAgentHost.exe --headless --frames=200 --test-mcp
# stdout 末尾会打印：mcpTools=26 mcpResources=6 mcpRequests=55 mcpPumped=55 mcpStopMs=2.3

# ── M3：把引擎挂成一个标准 MCP 子进程（stdout 100% 纯 JSON-RPC 2.0）─────────────────────
'{"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}}' |
    .\build\editor\bin\Debug\MahoAgentHost.exe --mcp-stdio --headless --empty-scene

# ── M3：真 Win32 预览窗 + TCP（端口由 OS 分配，宿主在 stderr 打印 MCP_TCP_READY）────────
.\build\editor\bin\Debug\MahoAgentHost.exe --mcp-port=0 --empty-scene
# [AgentHost] MCP_TCP_READY port=49812

# ── M3：外部真进程 MCP 客户端实战验收（stdio 管道 + TCP 窗口两条链路，Debug & Release）──
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release

# ── 游戏侧（runtime 预设）─────────────────────────────────────────────────────────────
cmake --preset runtime
cmake --build --preset runtime-debug
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=mobile --frames=30
.\build\runtime\bin\Debug\MahoRHIDemo.exe --test-resize --frames=30
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only
.\build\runtime\bin\Debug\MahoSandbox.exe
```

`MahoAgentHost` 的 10 个自动化开关（可任意组合，也都能在真窗口下跑）：

| 开关 | 验证内容 |
|---|---|
| `--test-assets` | 临时真 `.png` + `.obj` 异步解码建实体参与绘制；`.gltf` + `.tga` → `AssimpImporter` → `.masset` → `ScanContentRoot` → **单次 `Asset->RequestLoadAsync(PrefabGuid)` 拉整棵依赖树** → `GameWorld->SpawnPrefabByGuid` 上屏（并断言实体上写入了 `MeshAssetGuid`/`AlbedoAssetGuid`）；退出时清理 |
| `--test-capture` | ★ AI 的眼睛：`RenderKit->CaptureFrameToPng(slot, ...)` 写盘 → `StandardAssets->DecodeImageBytes` 解回 → **硬断言**尺寸等于渲染靶、颜色数 > 100、非全黑、非背景像素 > 1000；同时验证 VFS `"/..."` 目标分支 |
| `--test-scene` | 运行中的 3D 场景存 `.mscene` → `Clear()` → 读盘还原 → 再存一次必须**逐字节相同**；还原后的场景继续出图 |
| `--test-playmode` | `EnterPlayMode` 克隆出隔离的 `"PlayWorld"`，在里面对坐标/实体集做改动，`ExitPlayMode` 后编辑态 `.mscene` **逐字节不变** |
| `--test-mcp` | ★ **M2**：`MCP->StartTcp(0)`（OS 分配空闲端口）→ 独立线程的**真实 `127.0.0.1` TCP 客户端**发换行 JSON-RPC 2.0 → `initialize` / `notifications/initialized` / `ping` / `tools/list`（26 工具）/ `resources/list`（6 资源）/ `resources/read`（6 份合法 JSON）→ 5 组工具闭环（`scene.create_entity` → `patch_component` → `history.undo/redo` → `destroy` → `spawn_prefab` → `script.exec_lua` → `sim.enter_play/exit_play` → `scene.save/load` → `inspect.capture_frame` 真 PNG + **两个不同机位各重绘一帧并断言像素不同** + `gpu_timings` / `memory_snapshot` / `recent_logs`）→ 错误码 `-32700/-32601/-32602` 后仍存活 → `engine.shutdown` 在**一次性**控制对象上置位（不真退）→ `StopServer()` 实测 < 100 ms |
| `--test-hotreload` | `MeshFeature.dll` 运行期卸载/重装（`features 3→2→3`，PSO 缓存命中） |
| `--test-resize` | `Resize(0,0)` 保留离屏靶 → 恢复后场景靶跟随 swapchain 真实 extent |
| `--dump-trace=<path>` | 导出 Chrome Trace JSON，断言含 `Motion.Integrate` / `SceneMirror.PublishSnapshot` / `Render.SceneClearPass` / `MeshFeature.DrawMeshes` / `UIFeature.DrawUI` / `Render.PresentPass` / `Render.SubmitFrame`，并断言**逐帧提交顺序**：3D 必须在 UI 合成之前 |
| `--mcp-stdio` | ★ **M3**：把自己变成一个标准 MCP **子进程**。启动前 `_putenv_s("MAHO_LOG_STDERR","1")`（`Log.dll` 从第一条日志起就写 `stderr`）+ 启动后 `ILog::SetConsoleStream(Stderr)`，因此 `stdout` **一字节非协议杂音都没有**；`stdin` EOF（父进程退出）自动变成 `bExitRequested`，绝不孤儿驻留 |
| `--mcp-port=<N>` | ★ **M3**：`127.0.0.1:<N>` 的 TCP MCP 监听（`N=0` 由 OS 分配），绑定成功后**立刻在 `stderr` 打印 `[AgentHost] MCP_TCP_READY port=<P>`** 供外部脚本秒级握手 |
| `--empty-scene` | ★ **M3**：跳过内置 48 物体演示（连 Lua 行为 actor 也不建），世界只剩 **1 个主相机 + 1 块地面** —— AI 从零搭场景的空白画布 |

> 详细交付数据（全 5 矩阵实测、PE 导入表、trace 命中次数、踩坑记录）见
> [docs/M6_MCP_HANDOFF.md](docs/M6_MCP_HANDOFF.md)（M6-M1）；历史阶段见
> [docs/M4_HANDOFF.md](docs/M4_HANDOFF.md)（Step 4.1 → 4.5）。

---

## 10. 用脚本驱动游戏逻辑：`Script` + `LuaScript`

脚本被拆成两个插件，**职责物理分离**——这是整件事最重要的设计决定：

| 插件 | 是什么 | 链接 / include |
|---|---|---|
| `Plugins/Script/` → `Script.dll` | **语言无关脚本主机**：`IScriptService`（多后端注册 / 活跃切换 / 转发）+ `IScriptLanguage`（语言后端契约）+ 纯值 ABI | 只有 `MahoCore`；`Public/` 里**零 `<lua.h>`、零 `<sol/sol.hpp>`、零三方** |
| `Plugins/LuaScript/` → `LuaScript.dll` | **Lua 5.4.7 语言后端**（匿名插件，无 `Public/`）：拥有 `lua_State`、槽表与全部三方代码 | 私有静态库编 Lua；`ThirdParty/{lua,sol2}` 只 `PRIVATE` include |

`LuaScript.dll` 启动时向 `Script.dll` 注册 `"Lua"` 后端、卸载时自动注销；`Script.dll` **从不 `new`/`delete`**
后端（实例归后端自己的模块所有，`delete` 留在 `new` 的那个 DLL 里）。两者的 `dumpbin /DEPENDENTS`
都只有 `MahoCore.dll + CRT + KERNEL32.dll`：Lua 是**静态吸收**的，没有任何三方 DLL。

### 10.1 三条 ABI（这就是"语言无关"的全部）

```cpp
enum class EScriptValueType : std::uint8_t { Nil, Bool, Int64, Double, String };
struct FScriptValue { /* 五个成员，见 IScript.h */ };        // 唯一能跨边界的值
struct FScriptHandle { std::uint32_t Index, Generation; };   // 8 字节代次值句柄，零裸指针 delete
using FScriptNativeFn = TUniqueFunction<FScriptValue(std::span<const FScriptValue>)>;
```

- **值**：`FScriptValue` 只有 5 种类型，任何后端都实现这 5 种的互转；
- **句柄**：`LoadModule` 返回的表格由后端用 `{Index, Generation}` 槽表管理，释放后代次 +1，
  旧句柄被**拒绝**而不是解引用回收内存；
- **原生函数**：`FScriptNativeFn` 是 C++ 可调用体，由后端包装成 VM 函数——项目代码因此永远不需要
  看见 `sol::object`。

### 10.2 三十行接入一个脚本驱动的实体

```cpp
#include <Script/IScript.h>          // 唯一需要包含的头，零 Lua 依赖

Maho::IScriptService* Script = Maho::GetScriptService();

// 1) 把 C++ 能力暴露给任意脚本语言（这里是 ECS 变换写入）
Script->RegisterNativeFunction("Game", "SetPositionY",
    [World](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
    {
        auto* Transform = World->GetComponent<Maho::FTransformComponent>(UnpackEntity(Args[0].AsInt()));
        if (Transform == nullptr) { return Maho::FScriptValue::MakeNil(); }
        Transform->Position.Y = static_cast<float>(Args[1].AsNumber());
        return Maho::FScriptValue::MakeDouble(Transform->Position.Y);
    });

// 2) 加载一个真实 .lua 文件，它 `return` 一张表（路径可以是 UTF-8 中文目录）
const Maho::FScriptHandle Actor = Script->LoadModule("Saved/AgentHostTest/书架/behavior_actor.lua");

// 3) 每帧驱动：CallMethod == Lua 的 `Actor:OnUpdate(Dt)`（自动把表作为 self 传入）
const std::array<Maho::FScriptValue, 1> Args{ Maho::FScriptValue::MakeDouble(Dt) };
const Maho::FScriptCallResult R = Script->CallMethod(Actor, "OnUpdate", Args);
if (!R.bSucceeded) { /* R.ErrorMessage 就是 Lua 的原始报错，绝不抛异常 */ }

// 4) 热重载：句柄不变，代码换成新的；5) 释放：旧句柄立刻失效
Script->ReloadModule(Actor, Path);
Script->ReleaseModule(Actor);
```

脚本侧（`behavior_actor.lua`）：

```lua
local Actor = {}
function Actor:OnStart(EntityId) self.Entity = EntityId; return Game.GetEntityCount() end
function Actor:OnUpdate(Dt)      self.Time = self.Time + Dt
                                 local Y = 0.6 + 1.2 * math.sin(self.Time * 2.5)
                                 Game.SetPositionY(self.Entity, Y)
                                 return Y end
return Actor
```

### 10.3 后端行为（必须知道的 5 条）

1. **沙箱库**：只打开 `base / package / coroutine / string / table / math / utf8`；
   **`os` / `io` / `debug` 不开**，脚本无法 `os.execute` 逃逸。
2. **`print` 重定向**：`print(...)` 直接进 `MAHO_LOG_INFO("Lua", ...)`，脚本输出就是引擎日志。
3. **UTF-8 路径**：文件按字节读入（`std::filesystem::path(char8_t...)` 走宽字符 API）后交给
   `safe_script(bytes, chunkname)`，所以 `C:\...\书架\...` 这类路径和英文路径完全一样可用
   （`safe_script_file` 在 MSVC 下会按 ANSI 代码页解释窄路径，是一条经典死路）。
4. **重装后端不丢绑定**：`RegisterNativeFunction` 的绑定缓存在**服务**里（不是后端里），
   `LuaScript.dll` 运行期卸载再装回来时会自动重放，包括"在后端存在之前就注册"的那些。
5. **零跨 DLL 异常**：所有 `safe_script` / `protected_function` 调用都带 `sol::script_pass_on_error`，
   失败只表现为 `FScriptCallResult::bSucceeded == false` + `ErrorMessage`。

### 10.4 红线（reviewer 会逐条看）

- 项目 / 示例代码里**零 `#include <lua.h>`、零 `#include <sol/sol.hpp>`**（只有 `LuaScript/Private/` 的一个 TU 例外）；
- `ThirdParty/lua` 与 `ThirdParty/sol2` 只在 `Plugins/LuaScript/CMakeLists.txt` 里以 `PRIVATE` 出现，
  Lua 以私有 `STATIC` 库（`/W0` + `_CRT_SECURE_NO_WARNINGS`）链接，**不导出给任何其他目标**；
- `Script/Public/` 零 Lua、零 sol2、零三方、零 `Delegate`；类别命名一律 `Type`；
- **脚本能力完全没有碰 `Engine/Core/` 与 `Engine/Runtime/`**（它整个是插件层；Step 4.5 之后
  `Engine/Runtime/` 自己也只依赖 `MahoCore`，见 §9 的 4.5 注记）。

验收实测（`MahoSandbox` 的 `TestScriptAndLuaPlugin()` + `MahoAgentHost` 的每帧驱动）与 PE 导入表证据见
[docs/M4_HANDOFF.md](docs/M4_HANDOFF.md) 的 Step 4.2 一节。

---

## 11. 虚拟文件系统：`VFS` + `.mpak`（B1 底座）

`Plugins/Common/VFS/` → `VFS.dll`（纯机制、零三方、零跨插件 `.lib`）。它是一张**挂载表**：
每个挂载点把某个虚拟目录（`"/"` 或 `"/Game"`）接到一种存储上，路由规则是
**高 `Priority` 优先，同优先级「后挂载」优先** —— 这就是 Patch / Mod 的覆盖语义，
`Unmount` 掉补丁包，底座内容立刻回来，不需要重载任何东西。

| 后端 | 说明 |
| --- | --- |
| `Physical` | 真实目录（可读写；`MountPhysical(..., bReadOnly)` 可锁成只读） |
| `Memory` | 进程内字节存储，**零落盘**（补丁层 / 测试夹具） |
| `Pak` | 只读 `.mpak` 归档：可从**文件**挂（payload 留在盘上）或从**内存镜像**挂 |
| `Custom` | 任何模块自己实现的 `IVFSBackend`，经 `MountBackend` 加入 |

`.mpak` v1 是 `MPAK` 魔数 + 32 字节头 + 紧密 payload + TOC（路径 / 偏移 / 长度 / 压缩类型 / FNV-1a64）。
挂载只解析头部与 TOC；全量读取**每次校验** FNV-1a64（篡改 1 字节即 `false`），
`ReadFileRange` 直接 `seek` 到 `DataOffset + Offset`，所以「扫包里的 `.masset` 头」只花 8 KB 的 IO。

```cpp
#include <VFS/IVFS.h>          // 纯接口 + 值类型，零平台头

Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();   // 可选：没装 VFS.dll 时是 nullptr

// 1) 打一个包（真 .masset + 脚本 + 配置可以打进同一个包）
using Maho::FVFSPakEntryInput;
std::vector<FVFSPakEntryInput> Entries = {
    { "Assets/Group.masset", GroupBytes },   // 相对路径，自动规范化（"a\\b" -> "a/b"）
    { "Scripts/actor.lua",   ScriptBytes },
    { "Config/game.ini",     IniBytes },
};
Vfs->BuildPakFile("Saved/bundle.mpak", Entries);

// 2) 挂上去（priority 100：压过任何低优先级的同名挂载）
const Maho::FVFSMountHandle Bundle = Vfs->MountPak("/Bundle", "Saved/bundle.mpak", 100);

// 3) 三个消费者直接吃 "/..." 虚拟路径，零解压
Asset->ScanContentRoot("/Bundle/Assets");                  // 只读 .masset 头建索引
Asset->RequestLoadAsync(GroupGuid);                        // 整棵依赖树直接从包里读
Script->LoadModule("/Bundle/Scripts/actor.lua", &Err);     // Lua 源码直接从包里执行
Config->LoadFile("/Bundle/Config/game.ini");               // INI 直接从包里解析

Vfs->Unmount(Bundle);
```

三条必须记住的规则：

1. **`Asset` / `LuaScript` / `Config` 不声明 `"VFS"` 依赖** —— 它们在运行期 `GetVFS()` 探测，
   `'/'` 开头**且**探测到服务时才走 VFS，其余路径（`IPaths` 别名、绝对物理路径、`procedural://`）
   行为一行没变。**既有零 VFS 测试因此 100% 兼容**；
2. **路径穿越永远被拒**：任何含 `..` / `.` 段、空路径、`:` 的虚拟路径都在进入后端之前返回 `false`；
3. **物理路径一律 UTF-8**（`char8_t` 区间构造），`...\书架\...` 这种目录和英文目录完全一样可用。

验收（`MahoSandbox` 的 `TestVFSPlugin()`，108 条断言：中文物理目录 / Memory / 优先级覆盖与回落 /
穿越拒绝 / 打包挂载与篡改检测 / 自定义后端 / **`Asset`+`LuaScript`+`Config` 单包闭环**）、
全 5 矩阵与 35 次真机运行的实测数据见 [docs/M5_FOUNDATION_HANDOFF.md](docs/M5_FOUNDATION_HANDOFF.md)。

---

## 12. 轻量反射 + 双后端序列化：`Reflect` + `Archive`（B2 底座）

两个插件、零三方、零 UHT、零交叉 `.lib`：

| 插件 | 做什么 |
| --- | --- |
| `Plugins/Common/Reflect/` → `Reflect.dll` | 一张进程级**反射表**：`EReflectFieldType`（15 种）+ `FReflectFieldDesc` / `FReflectTypeDesc` + `IReflectRegistry`（`GetReflectRegistry()`，线程安全、**查询返回值拷贝**）+ 纯头文件 `TReflectTypeBuilder<T>` |
| `Plugins/Common/Archive/` → `Archive.dll` | **版本化双后端序列化**：`"MARC"` 紧凑二进制 + RFC-8259 JSON，同一套字段表自动两种格式 |

### 12.1 声明一次，两种格式

```cpp
#include <Reflect/IReflect.h>
#include <Archive/IArchive.h>

// ① 在拥有该类型的插件里声明字段（零宏；偏移由默认构造的局部实例量出来，
//    因此含 std::string / std::vector 的非标准布局结构体也合法）
Maho::TReflectTypeBuilder<FMaterialAsset>("FMaterialAsset", /*SchemaVersion=*/1)
    .Field("Name", &FMaterialAsset::Name)
    .FieldVec4("BaseColor", &FMaterialAsset::BaseColor)
    .FieldVec3("EmissiveColor", &FMaterialAsset::EmissiveColor)
    .Field("Metallic", &FMaterialAsset::Metallic,
           { .MinValue = 0.0f, .MaxValue = 1.0f, .DragSpeed = 0.01f, .bHasRange = true })
    .Field("bDoubleSided", &FMaterialAsset::bDoubleSided)
    .FieldGuid("AlbedoTextureGuid", &FMaterialAsset::AlbedoTextureGuid)
    .Register(*Maho::GetReflectRegistry());     // Shutdown 里反序 UnregisterType

// ② 两种格式，同一个调用点
Maho::IArchiveService* Archive = Maho::GetArchiveService();   // 没装 Archive.dll 时是 nullptr

std::string Json;
Archive->SerializeJson(Material, Json);                        // 人类 / AI 可读
Maho::FMaterialAsset FromJson;
Archive->DeserializeJson(FromJson, Json);

std::vector<std::byte> Binary;
Archive->Serialize(Material, Maho::EArchiveFormatType::Binary, Binary);   // 紧凑
```

JSON 长这样（2 空格缩进、`$type` / `$version`、枚举写名字、guid 写 32 hex）：

```json
{
  "$type": "FMaterialAsset",
  "$version": 1,
  "Name": "M_B2",
  "BaseColor": [0.25, 0.5, 0.75, 1],
  "Metallic": 0.5,
  "AlbedoTextureGuid": "11111111111111112222222222222222"
}
```

### 12.2 Schema 演进（这就是版本化的全部意义）

二进制每个字段都是 `{字段名, 类型, 字节长度, 值}`，JSON 每个 key 就是字段名 —— 于是：

| 场景 | 行为 |
| --- | --- |
| 老文件 + 新代码（**加了字段**） | 流里没有该字段 → 目标结构体的 C++ 默认值原样保留 |
| 老文件 + 新代码（**删了字段**） | 流里多出来的字段按名字匹配不到 → 二进制 `Offset += ValueByteSize` 零成本跳过，JSON 整棵子树跳过，`FieldsSkipped++` |
| 字段**顺序变了** | 按名字匹配，值精确落位，与顺序无关 |
| `bTransient = true` 的字段 | 两个方向都跳过：不写进文件，也不覆盖目标内存 |
| 版本号 | `FArchiveResult::SourceVersion` 报的是**从文件里读出来的**版本，不是当前代码的版本 |

### 12.3 三条必须记住的规则

1. **`StandardAssets` / `GameWorld` 不声明 `"Reflect"` 依赖** —— 它们只在 `Startup` 里探测
   `GetReflectRegistry()`，探测不到就什么都不注册，所以「没有反射插件的纯 CLI 测试」照常工作；
2. **注册了就必须注销**：描述符里的 `ArrayOps` 是指向**注册方 DLL 代码段**的函数指针
   （例如 `FPrefabAsset::Nodes` 的那一份在 `StandardAssets.dll` 里），`Shutdown` 必须反序
   `UnregisterType`，否则卸载后就是调用已卸载镜像；
3. **`EReflectFieldType` 的数值顺序是线上协议**：只能往后追加；改语义要提 `"MARC"` 的 `FormatVersion`。

验收（`MahoSandbox` 的 `TestReflectAndArchivePlugin()`，81 条断言：全字段类型双格式往返 /
`bTransient` / **V1→V2 与 V2→V1 的 schema 演进各跑 Binary 与 JSON** / 7 种畸形输入 /
并发值拷贝查询 / **`StandardAssets` 自动注册 + VFS 内存挂载 JSON 与二进制联测 + 卸载无残留**）、
全 5 矩阵与 35 次真机运行的实测数据见 [docs/M5_FOUNDATION_HANDOFF.md](docs/M5_FOUNDATION_HANDOFF.md)。

---

## 13. 确定性内存底座：`FMemory` + `FFrameArena` + `FPoolAllocator`（B3 底座）

零三方、零递归分配、静态初始化绝对安全。**两层**：底层一个进程级 `FMemory`，上层两种专用策略分配器：

| 层 | 是什么 | 谁用 |
| --- | --- | --- |
| `Maho::FMemory`（`MahoCore.dll`） | **进程唯一**的对齐分配入口：可插拔 `IMalloc` 后端 + 线程本地 Tag 记账 + 每 Tag 原子字节/峰值/计数 | 全进程的 `new` / `delete`，以及所有需要"一块裸内存"的地方 |
| `Maho::FFrameArena` | **每帧归零**的线性分配器（多页、任意对齐、`Reset()` 真的 O(1)）+ `TFrameAllocator<T>` | 一帧内用完就扔的临时数组 / 命令表 / 快照拷贝 |
| `Maho::FPoolAllocator` | 定长对象池（O(1) 侵入式自由链表、按 Chunk 扩容、100% 复用）+ `TPoolAllocator<T>` | 高频创建/销毁且尺寸固定的对象（节点、句柄、小结构） |

### 13.1 为什么 `delete` 不需要 size / alignment / tag

每次分配都在**用户指针正前方**放一个 `FAllocHeader`（48 B：魔数 / `RawBlock` / `IMalloc* Owner` /
请求字节 / 整块字节 / 对齐 / Tag）。于是 `FMemory::Free(void*)` 只做三件事：校验魔数、按**当初记下的
Tag** 扣账、把 `RawBlock` 还给**当初那个** `Owner`。这带来两条硬保证：

```cpp
void* A = Maho::FMemory::Malloc(512, 64);          // 走默认后端
Maho::IMalloc* Prev = Maho::FMemory::SetAllocator(&MyPool);  // 运行期热切换后端
int*  B = new int(7);                              // B 属于 MyPool
Maho::FMemory::SetAllocator(Prev);                 // 切回默认后端
delete B;                                          // 依然精准还给 MyPool，不会误释放
Maho::FMemory::Free(A);                            // 依然精准还给默认后端
```

### 13.2 全进程统一 `operator new`（Windows 多 DLL 堆安全）

`Engine/Core/Private/Memory/GlobalNewOverride.cpp` 实现 C++17/20 **全套** `operator new` /
`new[]` / `delete` / `delete[]`（普通、`nothrow`、sized delete、`std::align_val_t` 对齐族），全部转发到
`FMemory`：`new(0)` 返回非空、`delete(nullptr)` 是 no-op、非 `nothrow` 失败抛 `std::bad_alloc`。
**它被编进每一个自研 DLL 和 EXE**（`maho_add_plugin` 自动附加、`maho_attach_global_new(<exe>)` 显式附加、
STATIC 库自动跳过），所以：

- 静态链接进 DLL 的三方代码（`shaderc` 在 `Render.dll`、`assimp` 在 `AssimpImporter.dll`）用的是**同一个**
  `FMemory` 堆 —— 不会出现"一侧 CRT 堆、一侧 `FMemory` 堆"的跨模块错配；
- **C 的 `malloc` / `free` 一行没动**：只重载 C++ 的 `new` / `delete`，三方库自己成对使用 `malloc`/`free`
  的路径完全不受影响。

### 13.3 每帧自动归零的 `GetFrameArena()`

`FEngineRuntime::Run()` 在**每次回调之前**调用 `FrameArena.Reset()`，`GetFrameArena()` 把它交给宿主：

```cpp
void Tick(Maho::FEngineRuntime& Host)
{
    Maho::FFrameArena& Arena = Host.GetFrameArena();   // 进入回调时已经是 0（上一帧全部作废）
    auto* Scratch = static_cast<float*>(Arena.Allocate(4096, 64));
    // …本帧用完即弃，不需要 free，也不会有一次新的系统分配（页块复用）
}
```

### 13.4 三条必须记住的规则

1. **`Shipping` 没有统计开销**：`MAHO_WITH_STATS == 0` 时记账分支整体编译掉（`CaptureSnapshot()` 返回全零），
   `Malloc` / `Free` / `GetAllocSize` 行为一字不变；需要账本就用 `Debug` / `Release`。
2. **Arena / Pool 都不是线程安全的**，它们是"一个所有者"的栈式/池式结构 —— 每个线程（每个帧驱动者）
   自己的那一份自己持有，别共享。
3. **Arena 的指针只活到下一次 `Reset()`**；`TFrameAllocator::deallocate` 是 no-op，所以"容器比帧活得久"
   是 bug，不是优化。

验收（`MahoSandbox` 的 `TestMemoryFoundation()`，606 条断言：多对齐 `malloc`/`realloc`/`free` /
全局 `new`+`std::vector`+`alignas(64)` 真接管与 Tag 精确回落 / **跨 DLL 双向 alloc-free** /
自定义 `IMalloc` 热切换永不误释放 / `FFrameArena`+`TFrameAllocator<T>` 稳态零扩容 /
`FPoolAllocator`+`TPoolAllocator<T>` 100% 复用 / **8 线程 × 5,000 次并发 new/delete 净字节归零**；
沙盒断言总数 **672 → 1279**）、全 5 矩阵与真机运行的实测数据见
[docs/M5_FOUNDATION_HANDOFF.md](docs/M5_FOUNDATION_HANDOFF.md)。

---

## 14. RHI / Render 工业上限：几何池 + Compute + GPU Timestamp（B4 底座）

B4 没有新增 DLL，它把 `RHI` / `Render` 的最后三块工业能力补齐，且 **Desktop（Vulkan 1.3 + Sync2 +
DynamicRendering）与 Mobile（Vulkan 1.1 legacy 屏障 + `VkRenderPass`）两档同步**：

| 能力 | 用起来的写法 |
| --- | --- |
| **可释放几何池** | `Render->DestroyMeshGeometry(MeshId)` → 顶点/索引缓冲真释放、`MeshId` 归还空闲表、`GetMeshGeometry(id)` 立刻返回空几何；`Render->GetLiveMeshGeometryCount()` 是显存账本。`RenderKit::ReleaseAssetMirror` 在资产 `Unloading` 时自动调用它 |
| **Compute / SSBO / StorageImage** | `CreateComputePipeline({ ComputeSpirv, ..., StorageBufferBindingCount = 2 })` → `BindComputePipeline` → `BindStorageBuffer(0/1, ...)` / `BindStorageTexture(0, T)`（图必须先 `TransitionTexture(..., StorageWrite)`）→ `PushComputeConstants` → `Dispatch(x,y,z)`；读回走 `BufferBarrier(StorageReadWrite → TransferSrc)` + `CopyBuffer` + `ReadbackBuffer` |
| **GPU Timestamp 剖析** | RDG 每个 Pass 自动写一对 Start/End（End 用 `bottomOfPipe`），下一轮同 Ring Slot 等完 Fence 后读回 —— `Render->GetLastFrameGpuTimings(Timings)` 给出 `{ PassName, DurationMs }` 列表，零 `vkDeviceWaitIdle` |

Set 0 是**一张**描述符布局，图形管线与计算管线共用（编译期隔离靠独立的 `FRHIComputePipelineHandle`）：

| binding | 用途 | 上限 |
| --- | --- | --- |
| `0 .. 3` | Uniform Buffer | `KMaxUniformBindings = 4` |
| `4 .. 7` | Combined Image Sampler | `KMaxSampledTextureBindings = 4` |
| `8 .. 11` | Storage Buffer (SSBO) | `KMaxStorageBufferBindings = 4` |
| `12 .. 15` | Storage Image | `KMaxStorageImageBindings = 4` |

### 14.1 三条必须记住的规则

1. **Storage Image 必须先转 `ERHITextureState::StorageWrite`**（`VK_IMAGE_LAYOUT_GENERAL`）才能绑定；
   `Storage` usage 要在创建时就要有，事后不能补。
2. **Buffer 屏障不是可选的**：Compute 写完 SSBO 与随后的 `CopyBuffer` 之间必须 `BufferBarrier`
   （buffer 没有 layout，但有 stage/access 依赖），两档由同一张 `FVulkanBufferStateMapping` 生成。
3. **几何 `MeshId` 不是永久句柄**：`DestroyMeshGeometry` 之后 id 可被下一次 `UploadMeshGeometry` 复用，
   所以跨帧缓存 `MeshId` 时必须每次重新 `GetMeshGeometry(id)` 判空。

验收：`MahoRHIDemo` 把一段真实 GLSL Compute Shader（64 宽工作组、2 SSBO + StorageImage + PushConstant）
跑完 `Dispatch → BufferBarrier → CopyBuffer → ReadbackBuffer`，**256 个 float 与 CPU 期望值逐位相等**，
并读回该 dispatch 的真实 GPU 毫秒；`MahoAgentHost` 断言几何池计数在包释放后**真实下降**、每 Pass GPU
耗时列表含 `MeshFeature.DrawMeshes` / `UIFeature.DrawUI`。完整数据见
[docs/M5_FOUNDATION_HANDOFF.md](docs/M5_FOUNDATION_HANDOFF.md) §30–§38。

---

## 15. 事务撤销 + 目录文件监视：`Transaction` + `FileWatch`（B5 底座，M5 收官）

两个插件、零三方、零 `Delegate`、零跨插件 `.lib`：

| 插件 | 做什么 |
| --- | --- |
| `Plugins/Common/Transaction/` → `Transaction.dll` | **纯机制事务/撤销**：通用命令 `FTransactionAction{DoFn, UndoFn}` + **任意已反射结构体的 Before/After 差量**（`Archive` 二进制快照）+ 嵌套合并 / 逆序回滚 / `FScopedTransaction`（RAII）/ 最大历史深度 / `ExportHistoryJson()` |
| `Plugins/Common/FileWatch/` → `FileWatch.dll` | **Win32 原生异步目录监视**：`ReadDirectoryChangesW` + `OVERLAPPED` 独立轻量线程（零轮询）+ 按路径防抖 + 多消费者独立游标 + UTF-8 中文路径；公开头**零 `<Windows.h>`** |

### 15.1 三行接入撤销（通用命令）

```cpp
Maho::ITransactionService* Transaction = Maho::GetTransactionService();   // 没装就是 nullptr

Maho::FTransactionAction Action;
Action.Description = "Rename object";
Action.DoFn        = [&Object, NewName]() { Object.Name = NewName; };
Action.UndoFn      = [&Object, OldName]() { Object.Name = OldName; };
Object.Name = NewName;
Transaction->RecordAction(std::move(Action));   // 不在事务中 → 自动成为一条「一条动作的事务」
Transaction->Undo();                            // 名字回到 OldName
```

### 15.2 已反射结构体：一行捕获差量，自动获得多步撤销

```cpp
std::vector<std::byte> Before;
Transaction->CaptureReflectedBefore(Transform, Before);        // Archive 二进制快照

Transform.Position = NewPosition;
Transaction->BeginTransaction("Move");
Transaction->RecordReflectedChange(Transform, Before, "Position");   // Before == After 时自动忽略
Transaction->CommitTransaction();                                  // 入 Undo 栈并清空 Redo 栈

Transaction->Undo();   // 反序列化 Before 回活对象（std::string / std::vector 也正确）
Transaction->Redo();   // 反序列化 After
```

语义一览（全部由沙盒断言覆盖）：

| 场景 | 行为 |
| --- | --- |
| 嵌套 `BeginTransaction` | 全部动作合并进**同一条**历史，只有最外层 `Commit` 入栈 |
| `CancelTransaction` | 只回滚**当前层**，按**逆序**执行撤销；外层动作保留 |
| `FScopedTransaction` 未 `Commit` 就离开作用域 | 析构时自动 `CancelTransaction()`（逆序回滚，不留历史条目） |
| `Undo` 后提交新事务 | **Redo 栈被清空**（典型的分支历史） |
| `SetMaxHistory(N)` | 只保留最新 N 条（`0` = 不限制），提交时裁剪 |
| 修改前后字节相同 | **自动忽略**，不污染历史 |
| `ExportHistoryJson()` | `maxHistory / nestingDepth / inTransaction / undoCount / redoCount / undoStack[{id,label,actions}] / redoStack` |

### 15.3 目录热重载闭环（端到端）

```cpp
Maho::IFileWatchService* Watch = Maho::GetFileWatchService();

const Maho::FFileWatchHandle Handle =
    Watch->WatchDirectory("Saved/HotReload", /*recursive=*/true, /*DebounceMs=*/30);

std::uint64_t Cursor = 0;                       // 每个消费者自己持有一个游标
std::vector<Maho::FFileWatchEvent> Events;
Watch->ReadEvents(Cursor, Events);              // 只返回比游标新的事件，谁也不抢谁的

for (const Maho::FFileWatchEvent& Event : Events)
{
    if (Event.Type != Maho::EFileWatchEventType::Modified) continue;
    if (Event.Path.ends_with(".lua"))    Script->ReloadModule(Module, Event.Path);
    if (Event.Path.ends_with(".masset")) Asset->ReloadAssetAsync(AssetHandle);
}

Watch->Unwatch(Handle);                         // 实测 0.13–0.21 ms 返回，绝不挂起
```

沙盒真机验证的正是这条闭环：监听 `Saved/SandboxTest/B5Watch/书架/WatchTest`（中文目录）→ 覆盖磁盘上的
`.lua`（返回值 100 → 200）与 `.masset`（`leaf-v1` → `leaf-v2`）→ `FileWatch` 捕获 `Modified` →
**按捕获到的路径**调用 `Script->ReloadModule` 与 `Asset->ReloadAssetAsync` → 脚本立刻返回 200、资产载荷
更新且收到 `Reloaded` 生命周期事件。

### 15.4 三条必须记住的规则

1. **`Transaction` 的反射差量要求 `Reflect` + `Archive` 在装**：记录时就会检查（否则会留下一条永远撤销
   不了的记录）；`Transaction` 自身只声明 `Log` 为模块依赖，两者都是运行期探测。
2. **`FileWatch` 的事件是值，不是回调**：没有注册步骤、没有 `Delegate`；两个子系统各持一个
   `std::uint64_t` 游标即可同时看到同一批变更。事件路径是 **UTF-8 绝对路径、`/` 分隔**，可直接喂给
   `ReloadModule` / `ReloadAssetAsync`。
3. **防抖是「按路径 + `Modified` 最弱」**：一次「创建 + 首写」只报一条 `Added`；窗口内的连续写只报一条
   `Modified`。需要更细的粒度就把 `DebounceMs` 调小（`0` = 关闭）。

验收（`MahoSandbox` 的 `TestTransactionAndFileWatchPlugin()`，**133 条断言**：通用命令多步 Do/Undo/Redo +
Redo 清空 + `MaxHistory(3)` 裁剪 / 嵌套合并 + RAII 自动回滚 / 反射差量逐字段 Undo/Redo + 无变化忽略 +
JSON 导出 / **中文目录 → `.lua` + `.masset` → `Modified` → 自动热重载闭环** → `Removed` →
`Unwatch < 20 ms`；沙盒断言总数 **1279 → 1412**）、全 5 矩阵与 48 用例 × 2 轮共 96 次真机运行的实测数据见
[docs/M5_FOUNDATION_HANDOFF.md](docs/M5_FOUNDATION_HANDOFF.md) §39–§48。

---

## 16. AI-Native：引擎内置标准 MCP 服务端 `MahoMCP`（M6-M2 → M3 收官）

`Projects/DefaultGame/Plugins/Editor/MahoMCP/` → **`MahoMCP.dll`（`TYPE Editor`）**：把整个引擎变成一个
**标准 MCP（Model Context Protocol，JSON-RPC 2.0）服务端**，让 DSH / Claude / Cursor 这类 agent 直接
**看画面、改场景、跑脚本、试玩、撤销**。它不是"另一个编辑器"——它是**引擎自己的 agent 接口**。

> **为什么它必须住在引擎里**：`inspect.capture_frame` 要读回的是**真正呈现的那一帧**（`RenderKit` 的
> ring slot），`scene.*` 要写的是**正在被帧图驱动的 ECS**，`history.undo` 要撤销的是 `Transaction` 里
> 真正的反射差量。这四件事都没有"进程外"的等价物。
> **M3 之后它还是一个可以被任意客户端挂载的子进程**：`MahoAgentHost.exe --mcp-stdio` 的 `stdout` 里
> **只有**协议帧 —— 这一条由 `Log` 插件的 `SetConsoleStream` + `MAHO_LOG_STDERR` 环境变量从进程第一毫秒起保证。

### 16.1 三种传输，一个协议

| 传输 | 启动 | 用途 |
|---|---|---|
| `stdio` | `MCP->StartStdio()` | agent 把引擎当**子进程**挂载（换行分隔 JSON-RPC；stdout 只允许协议帧，日志级别自动抬到 `Error`） |
| `127.0.0.1` TCP | `MCP->StartTcp(Port = 19800)`，**`Port == 0` 由 OS 分配空闲端口**（`GetBoundTcpPort()` 报告） | 自动化 / 远程 agent / 本机多客户端；永不监听公网 |
| 同进程直调 | `MCP->ProcessJsonRpc(json, Control)` | 嵌入式调用与单测，零 socket 开销；notification 返回空串 |

**帧安全点**是整套设计的核心：传输线程**只把完整的一行投进队列**（`FRequestQueue`，一个 mutex + 一个
deque），宿主每帧在 `FTaskSystem::Wait` 之后调一次 `PumpRequests(Control)`，**所有工具体都在帧线程执行**。
因此工具里可以随便建/删实体、进出试玩、读盘、读回画面——**不需要给任何引擎对象加锁**，也天然 0 校验错误。

```cpp
Maho::IMCPService* Mcp = Maho::GetMCPService();      // 没装 MahoMCP.dll 时是 nullptr
Maho::FMCPFrameControl Control;

if (Mcp->StartTcp(0)) { /* ... 宿主主循环里：*/ }
// 帧尾（任务系统已 Wait）：槽位 = 刚渲染完的那一帧
Control.LastRenderedSlot = Adv.Slot % Render->GetFramesInFlight();
// ★ M3：给 `inspect.capture_frame` 装一个"当场渲染一帧"的钩子（纯函数指针，结构体仍是值语义）
Control.RenderOneFrameFn       = &RenderOneFrameForCapture;
Control.RenderOneFrameUserData = &RenderContext;
Mcp->PumpRequests(Control);                           // ← 所有 MCP 调用在这里执行
if (Control.bExitRequested) { Runtime.RequestExit(); } // ← engine.shutdown / stdio EOF
Mcp->StopServer();                                    // 关监听 + 关客户端 socket + join，实测 < 12 ms
```

### 16.2 三种传输怎么开（M3 之后，宿主侧就三个开关）

| 开关 | 宿主做什么 | 契约 |
|---|---|---|
| `--mcp-stdio` | `_putenv_s("MAHO_LOG_STDERR","1")` **在 `Runtime.Initialize` 之前**，然后 `Log->SetConsoleStream(Stderr)` + `Mcp->StartStdio()`；所有诊断摘要改打 `stderr` | `stdout` **只**有换行 JSON-RPC 2.0；`stdin` EOF → `bExitRequested`（不孤儿驻留） |
| `--mcp-port=<N>` | `Mcp->StartTcp(N)`；`N=0` 由 OS 分配，绑定成功后**立刻**在 `stderr` 打印 `[AgentHost] MCP_TCP_READY port=<P>` | 严格 `127.0.0.1`；`engine.shutdown` 或 `ESC` 都能优雅退出 |
| （无开关） | 只要 `--test-mcp` 才在进程内起一个临时端口跑自动化矩阵 | 与上面同一条协议、同一套断言 |

为了让最后一条回答一定能被客户端读到，`FMCPFrameControl::bExitRequested` 之后宿主还会再服务 **2 帧**
（`KMcpExitGraceFrames`），且 `StopServer()` 在 `shutdown(SD_BOTH)` 之前先把每个连接里排队中的应答 `send` 出去 ——
"客户端读到了 `engine.shutdown` 的回答，然后进程才退出"因此是结构性的，而不是时序运气。

### 16.3 6 组工具（26 个）与 6 个只读资源

| 组 | 工具 | 说明 |
|---|---|---|
| `scene.*` (8) | `list_entities` / `get_entity` / `create_entity` / `patch_component` / `destroy_entity` / `spawn_prefab` / `save` / `load` | **所有写操作自动包 `Transaction`**：`create`/`destroy` 记录「Do 重建 / Undo 销毁」命令，`patch_component` 走 `Archive` 二进制 Before/After + `RecordReflectedChangeRaw`（**逐字段 Undo/Redo**） |
| `asset.*` (5) | `import_dcc` / `import_image` / `scan_content` / `list_registry` / `reload` | DCC → `.masset` 全链；`scene.spawn_prefab` 会自动 `RequestLoadAsync` + `WaitForAll` 把依赖闭包拉全 |
| `script.*` / `sim.*` (5) | `exec_lua` / `reload_file` / `enter_play` / `exit_play` / `step_frames` | 脚本走语言无关的 `IScriptService`；`sim.*` 用 `"PlayWorld"` 隔离容器，退出后编辑态毫无损伤 |
| `inspect.*` (4) | `capture_frame` / `gpu_timings` / `memory_snapshot` / `recent_logs` | **AI 的眼睛**：真 PNG（IHDR 回读校验宽高字节数）+ RDG per-pass GPU ms + `FMemory` 分 Tag + 日志尾部。★ M3：传 `cameraPosition`/`cameraTarget` 时**当场渲染那个机位再截图**（`renderedNow:true`），拍完还原机位 |
| `history.*` (3) | `undo` / `redo` / `list` | 撤销/重做/审计（`ExportHistoryJson()` 原样返回） |
| `engine.*` (1) | `shutdown` | ★ M3：置 `FMCPFrameControl::bExitRequested`，宿主在**回答写出去之后**优雅 `exit 0`（`stdio` 下关 `stdin` 等价） |

| 资源 URI | 内容 |
|---|---|
| `maho://scene/summary` | 实体数 + 试玩态 + 每个实体的 `{index, generation}` |
| `maho://scene/document` | 活动容器的 `.mscene` 全文 |
| `maho://assets/registry` | 全部 `.masset` 的 guid / 类型名 / 物理·虚拟路径 / 依赖边 |
| `maho://profiler/gpu_timings` | 上一完成帧的 per-RDG-pass GPU 毫秒 |
| `maho://memory/snapshot` | `FMemory::CaptureSnapshot()` 分 Tag 当前/峰值字节 |
| `maho://history/transactions` | `Transaction->ExportHistoryJson()` |

标准信封（`initialize` / `notifications/initialized` / `ping` / `tools/list` / `tools/call` /
`resources/list` / `resources/read`）与错误码完全按 MCP 规范：`-32700` 解析失败、`-32601` 方法不存在、
`-32602` 参数非法、`-32002` 资源不存在；**工具内部失败**走 MCP 约定（`isError: true` + `content[0].text`）。

### 16.4 零三方、零跨插件链接（可复审的证据）

- `Public/MahoMCP/IMCP.h` 里**零 `<Windows.h>`、零 `<winsock2.h>`、零三方头、零 `Delegate`、零 `Kind`**；
- JSON 是手写 RFC-8259 DOM（`Private/MiniJson.h`，含 `\uXXXX` 代理对、深度上限、严格拒绝尾随字节），
  **没有 `nlohmann/json`**；socket 只链 OS 的 `ws2_32`；
- `dumpbin /DEPENDENTS MahoMCP.dll` = **`WS2_32.dll + MahoCore.dll + KERNEL32.dll + CRT`**（Debug 与
  Release 均实测），零跨插件 `.lib`；
- 插件是 `TYPE Editor`：`cmake --preset runtime` 只打印一行 `[Maho] Skipping Editor-only plugin: MahoMCP`，
  `build/runtime/bin` 下 **0 个** `*MCP*`；
- **模块边界**：`MahoMCP` 最后安装、最先卸载，所以它在 `ITransactionService` 里记录的闭包（代码在本 DLL）
  必须在 `Shutdown()` 里 `ClearHistory()` 掉，否则 `Transaction.dll` 之后析构时会调用已卸载镜像里的
  deleting destructor（静默 `0xC0000005`）——这条坑 M2 已经踩过并修死在 `FMCPModule::Shutdown()`。
- ★ **M3**：`FMCPFrameControl` 依然是**平凡可拷贝的值聚合**（"渲染一帧"是 `bool(*)(void*)` 函数指针 + 一个
  `void*`，不是 `std::function`），`IMCP.h` 因此仍然零三方头、零跨模块所有权问题。

### 16.5 外部真进程实战验收（M3 收官）

两条链路都由**独立的 PowerShell 进程**驱动，客户端只认识"一行 JSON-RPC"，不认识任何引擎类型：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1                 # Debug
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release  # Release
```

| 模式 | 启动 | 断言（全部硬断言） |
|---|---|---|
| **A：`stdio` 管道** | `MahoAgentHost.exe --mcp-stdio --headless --empty-scene` | `stdout` **每一行**都是合法 JSON-RPC 2.0 且 `id` 对得上（0 杂音）；`tools/list == 26`、`resources/list == 6`；从零建场景（地面 + 3 个不同颜色/坐标的物体）→ `patch_component` → `history.undo/redo`（位置精确回到原值/新值）→ `script.exec_lua`（`6*7==42` + `Game.GetEntityCount()` 桥）→ **两个不同机位各截一张真 PNG**（`renderedNow:true`、不同 ring slot、解出来的像素哈希不同、最大亮度 > 16、非黑像素 > 500、颜色数 > 8）→ `scene.save`（真 `.mscene`，含 `FSceneDocument`）→ `engine.shutdown` → **子进程 `exit 0`** |
| **B：真窗口 + TCP** | `MahoAgentHost.exe --mcp-port=0 --empty-scene` | 解析 `stderr` 的 `MCP_TCP_READY port=<P>` → 真 `TcpClient` 连 `127.0.0.1:<P>` → 同一套场景闭环 + `inspect.gpu_timings` / `memory_snapshot` / `recent_logs` → `engine.shutdown` → **窗口宿主 `exit 0`**（实测 0.26 s） |

两条链路都还会核对**宿主自己的** `failures=0 / validationErrors=0 / validationWarnings=0` 摘要行
（模式 A 从 `stderr` 读、模式 B 从 `stdout` 读 —— 这本身就是"日志流切换生效"的证明）。

实测（2026-12-03，本机，`--clean-first` 从零编译 + 每条命令都真跑）：

| 项 | Debug | Release |
|---|---|---|
| 矩阵编译（`runtime` D/R/S + `editor` D/R） | 0 error / 0 warning（111 / 123 / 117 s） | 0 error / 0 warning（150 / 163 s） |
| `McpClientSmokeTest.ps1`（模式 A + B，221 条断言） | **PASS，0 failures** | **PASS，0 failures** |
| `RunRegressionMatrix.ps1`（14 行） | **PASS**（0 failures / 0 validation E+W） | **PASS** |
| `MahoAgentHost` 全开关（真窗口 Desktop / Mobile、headless 各一） | 344 / 329 / 336 / 321 checks，0 failures | 同左 |
| `MahoSandbox`（runtime D/R/S + editor D/R） | 1485 / 1485 / 1484 / 1485 / 1485 checks，0 failures | — |
| 红线（`Engine/Core` + `Engine/Runtime` 45 文件 SHA256） | **0 差异** | — |
| `build/runtime/bin` 的 `*MCP*`/`*Editor*`/`*Assimp*`/`*AgentHost*` | **0 个**（D/R/S 三档） | — |

接入方法（Claude / Cursor / DSH 的 JSON 配置、26 工具速查表、6 资源、排查清单）见
**[docs/MCP_CLIENT_GUIDE.md](docs/MCP_CLIENT_GUIDE.md)**；完整交付数据与踩坑记录见
[docs/M6_MCP_HANDOFF.md](docs/M6_MCP_HANDOFF.md) 的 **M3** 章节。
