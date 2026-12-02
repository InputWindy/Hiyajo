# MahoV2 — 阶段① S1.1 执行计划（RHI / Render / Platform 现代渲染与 FPS 输入能力补完）

> **执行器**：`leihuo / deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **总目标上下文**：将《几猫国产3A大作》（全程序化雨夜港区 3A FPS）拆解并落地到 MahoV2 的 PC 原生 Shipping 版本。本切片 **S1.1** 聚焦阶段①前半段：补齐 `Plugins/RHI`、`Plugins/Render`、`Plugins/Platform` 的核心缺失能力，使其足以承接后续的 Compute PBR 烘焙、ShadowMap/PCSS、HDR 后处理、软粒子/枪口焰、多流蒙皮/实例化与 FPS 第一人称操控。

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `MahoV2/Engine/Core/` 与 `MahoV2/Engine/Runtime/`** 下的任何文件。
2. **零第三方头泄露**：`Plugins/RHI/Public/RHI/IRHI.h`、`Plugins/Render/Public/Render/IRender.h`、`Plugins/Platform/Public/Platform/IPlatform.h` 绝对不能包含 `<vulkan/vulkan.h>`、`<Windows.h>` 或任何第三方类型。
3. **Desktop 1.3 + Mobile 1.1 双档严格同步**：所有新增格式、混合模式、采样器、Mipmap 生成、depth-only / SSBO-in-Graphics 管线必须同时在 Desktop（DynamicRendering + Sync2）与 Mobile（Legacy `VkRenderPass` + `vkCmdPipelineBarrier`）两档跑通且 **0 Validation Error / 0 Validation Warning**。
4. **完全向后兼容**：现有 `Sandbox` / `WindowDemo` / `RHIDemo` / `Scene3DDemo` / `AgentHost` 全部零破坏、零降级、全 5 矩阵（`runtime` Debug/Release/Shipping + `editor` Debug/Release）**0 Error / 0 Warning**。
5. **命名规范**：所有类别枚举/字段使用 **`Type`**，禁用 `Kind`。
6. **零跨插件 `.lib` 静态导入**：保持 `dumpbin /DEPENDENTS` 审计通过。

---

## 1. 精确改动范围

### 1.1 `MahoV2/Plugins/RHI/`（`Public/RHI/IRHI.h` 及 `Private/*`）

1. **格式扩展（`ERHIFormat`）**：
   - 追加：
     - `R8_UNorm`（单通道 AO/掩码）
     - `R16_SFloat`（半分辨率线性深度 / SSAO）
     - `R32_SFloat`（高精度线性深度 / 曝光）
     - `R16G16_SFloat`（运动矢量 / 法线 XY）
   - 在 `VulkanTypes.h`（`ToVkFormat` / `FromVkFormat`）和 `VulkanResources.cpp`（`GetFormatBytesPerPixel`：`R8_UNorm=1`、`R16_SFloat=2`、`R32_SFloat=4`、`R16G16_SFloat=4`）同步映射。
   - **注意**：`ReadbackTexture` 仍然只接受 4 字节 RGBA8/BGRA8 格式（用显式枚举判断 `R8G8B8A8_UNorm / R8G8B8A8_SRGB / B8G8R8A8_UNorm / B8G8R8A8_SRGB`，不要仅用 `GetFormatBytesPerPixel == 4`，防止误放行 `R32_SFloat` / `R16G16_SFloat`）。

2. **多混合模式（`ERHIBlendModeType`）**：
   - 在 `IRHI.h` 新增：
     ```cpp
     enum class ERHIBlendModeType : std::uint8_t
     {
         Opaque             = 0, ///< One / Zero (blend disabled)
         AlphaBlend         = 1, ///< SrcAlpha / OneMinusSrcAlpha (alpha: One / OneMinusSrcAlpha)
         Additive           = 2, ///< One / One (emissive fire, muzzle flash, rain, streaks)
         PremultipliedAlpha = 3, ///< One / OneMinusSrcAlpha (premultiplied smoke/lit particles)
     };
     ```
   - 在 `FRHIGraphicsPipelineDesc` 中：
     - 新增 `ERHIBlendModeType BlendMode = ERHIBlendModeType::Opaque;`
     - **保留** `bool bAlphaBlend = false;`（兼容所有现有调用方）：当 `BlendMode == ERHIBlendModeType::Opaque && bAlphaBlend` 时按 `AlphaBlend` 生效；否则以 `BlendMode` 为准。
     - 新增 `std::uint32_t StorageBufferBindingCount = 0;`（让 Graphics 管线也能声明 Set 0 的 SSBO 槽位，用于骨骼蒙皮矩阵、粒子/实例化数据，之前 `CreateGraphicsPipeline` 把 SSBO 写死为 `0`！）。
     - 新增 `bool bDepthBias = false;`、`float DepthBiasConstant = 0.0f;`、`float DepthBiasSlope = 0.0f;`（ShadowMap 防阴影痤疮 & 贴花防 Z-fighting）。
     - 支持 **Depth-Only Graphics Pipeline**：允许 `ColorFormat == ERHIFormat::Unknown && DepthFormat != ERHIFormat::Unknown`（同时允许 `FragmentSpirv` 为空或有效，用于 ShadowMap / DepthPrepass）。
       - Desktop（DynamicRendering）：`colorAttachmentCount = 0`，`pColorAttachmentFormats = nullptr`，`ColorBlend.attachmentCount = 0`。
       - Mobile（`FVulkanRenderPassCache::GetOrCreateCompatibleRenderPass`）：支持 `ColorFormat == VK_FORMAT_UNDEFINED`（此时 `Key.ColorCount = 0`，仅 1 个 depth attachment）。

3. **Set 0 采样纹理槽位扩容（4 → 8）**：
   - 在 `IRHI.h` 调整 Set 0 槽位布局常量（保持算术连续、总计 20 个 binding，全部在 Vulkan 1.1 `maxPerStageDescriptorSamplers >= 16` 安全界内）：
     - `KMaxUniformBindings        = 4`  （`binding 0..3`）
     - `KMaxSampledTextureBindings = 8`  （`binding 4..11`）
     - `KMaxStorageBufferBindings  = 4`  （`binding 12..15`，`KStorageBufferBindingBase = 12`）
     - `KMaxStorageImageBindings   = 4`  （`binding 16..19`，`KStorageImageBindingBase = 16`）
   - **必须同步检查整个 `MahoV2` 仓库中所有硬编码 `binding = 8` / `binding = 12` 的 Compute Shader（如 `Samples/RHIDemo` 等）**，将其更新为新的 `binding = 12`（SSBO）与 `binding = 16`（StorageImage）！

4. **采样器扩展（`ERHISamplerType`）**：
   - 现有 4 种保持原值和语义不变：
     - `LinearRepeat = 0`, `LinearClamp = 1`, `NearestRepeat = 2`, `NearestClamp = 3`
   - 新增：
     - `LinearRepeatAniso = 4`（启用各向异性过滤，若设备 `samplerAnisotropy` 可用则开启 `min(8.0f, maxSamplerAnisotropy)`，并在 `VulkanContext.cpp` 的 `CreateLogicalDevice` 中探测并按需启用 `PhysicalDeviceFeatures.samplerAnisotropy = VK_TRUE`；若不支持则安全回退 `anisotropyEnable = VK_FALSE`）
     - `LinearClampAniso = 5`（同上，Clamp-to-Edge）
   - 同步扩大 `VulkanResources.h` 中 `Samplers` 数组至 6 个。

5. **Mipmap 生成与纹理 Blit（`IRHICommandList` + `IRHI`）**：
   - `IRHICommandList` 新增：
     ```cpp
     /// @brief Generates mip levels 1..MipLevels-1 from mip 0 using linear vkCmdBlitImage chain.
     /// @note Texture must have been created with TransferSrc | TransferDst and MipLevels > 1.
     ///       Expects mip 0..N in `CurrentState`; transitions all mips to `FinalState` upon completion.
     virtual void GenerateMipmaps(FRHITextureHandle Texture,
         ERHITextureState CurrentState = ERHITextureState::TransferDst,
         ERHITextureState FinalState   = ERHITextureState::ShaderRead) = 0;

     /// @brief Linearly blits full mip 0 of Src into full mip 0 of Dst (supports different extents).
     /// @note Caller owns the TransferSrc / TransferDst states on Src and Dst.
     virtual void BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter = true) = 0;
     ```
   - `IRHI` 新增一次性同步封装（供初始化期上传/烘焙后直接生成 mip）：
     ```cpp
     virtual bool GenerateTextureMipmaps(FRHITextureHandle Texture,
         ERHITextureState CurrentState = ERHITextureState::ShaderRead,
         ERHITextureState FinalState   = ERHITextureState::ShaderRead) = 0;
     ```
   - 实现要求：
     - **严守每级 mip 的子资源 Barrier**（不能用 `VK_REMAINING_MIP_LEVELS` 整图转，否则 mip i-1 为 `TRANSFER_SRC`、mip i 为 `TRANSFER_DST` 会触发 Validation Error！）。
     - 入口先把 `baseMipLevel = 0, levelCount = 1` 从 `CurrentState` 转 `TransferDst`（若不同），把 `1..MipLevels-1` 从 `Undefined` 转 `TransferDst`（安全起见）；逐级 blit `i-1 -> i` 后把 `i-1` 转 `FinalState`，循环结束把最后一级 `MipLevels-1` 转 `FinalState`。
     - 同时实现 Desktop（Sync2 `VkImageMemoryBarrier2`）与 Mobile（Legacy `VkImageMemoryBarrier`）双路径！
     - 若纹理 `MipLevels <= 1`：仅做一次 `CurrentState -> FinalState`（若不同）并直接返回成功。

6. **每级 Mip StorageImage 绑定（供 Compute 降采样/升采样/模糊链使用）**：
   - 在 `VulkanResources.h/.cpp` 中，当纹理带 `ERHITextureUsage::Storage` 且 `MipLevels > 1` 时，按需缓存/创建单级 mip 的 `VkImageView`（`levelCount = 1`，因为 Vulkan 规定 `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` 不能绑定 `levelCount > 1` 的 view！注意：如果带 `Storage` 且 `MipLevels > 1`，主 `View` 仍用于采样全 mip，而 `BindStorageTexture` 默认绑 mip 0 的单 mip view，并新增 `BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture, std::uint32_t MipLevel)`）。
   - 同时在 `IRHI.h` 的 `IRHICommandList` 新增：
     ```cpp
     virtual void BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture, std::uint32_t MipLevel) = 0;
     ```
     默认 `BindStorageTexture(Binding, Texture)` 等价于 `BindStorageTextureMip(Binding, Texture, 0)`。

7. **Depth-Sampled 正确性**：
   - 检查 `VulkanTypes.h` 的 `MapTextureState(ERHITextureState::ShaderRead)`：确保包含 `VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT`（`VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT`），因为 Compute 后处理（SSAO、体积光、半分辨率线性深度）需要采样 `Scene3DDepth` 和 `ShadowMap`！
   - 核查 `CreateTexture` 为 `D32_SFloat` 创建 `VkImageView` 时，`aspectMask` 为 `VK_IMAGE_ASPECT_DEPTH_BIT`，且对 `D24_UNorm_S8_UInt` 如果带 `Sampled` 用途，用于采样/深度附件视图的 `aspectMask` 应正确处理（`D32_SFloat` 只有 depth aspect，采样最干净，无 validation 隐患）。

---

### 1.2 `MahoV2/Plugins/Render/`（`Public/Render/IRender.h` 及 `Private/*`）

1. **PSO 缓存键更新**（`RenderModule.cpp`）：
   - `HashPipelineDesc` 与 `FPipelineCacheEntry` 补充新字段：`BlendMode`、`StorageBufferBindingCount`、`bDepthBias`、`DepthBiasConstant`、`DepthBiasSlope`，并允许 `ColorFormat == ERHIFormat::Unknown && DepthFormat != ERHIFormat::Unknown` 的深度管线缓存。
2. **RDG 预算扩容**（`RDGBuilder.h`）：
   - `KMaxRDGNamedTexturesPerSlot`: `16 -> 32`
   - `KMaxRDGTransientTexturesPerSlot`: `16 -> 32`（后处理链需要 depthHalf + aoA/B + volA/B + 6 级 Bloom down + 5 级 Bloom up + streakA/B + motion + ldr ≈ 20 张 transient texture）
   - `KMaxRDGBarriersPerPass`: `16 -> 24`
3. **RDG 持久纹理支持 `ImportExternalTexture`**（可选轻量增强）：
   - 在 `IRDGBuilder` 新增：
     ```cpp
     /// @brief Imports an externally owned RHI texture (e.g. a baked PCG texture or cross-frame history)
     ///        into this frame's graph with its known entry state, returning a frame-local RDG handle.
     [[nodiscard]] virtual FRDGTextureHandle ImportExternalTexture(std::string_view Name,
         FRHITextureHandle Texture, const FRHITextureDesc& Desc,
         ERHITextureState InitialState = ERHITextureState::ShaderRead) = 0;
     ```
   - 这样跨帧历史缓冲（如 1×1 自动曝光乒乓纹理、静态烘焙纹理）也能直接纳入 RDG 自动 Barrier 与 `FMemoryAccessLedger` 排序。

---

### 1.3 `MahoV2/Plugins/Platform/`（`Public/Platform/IPlatform.h` 及 `Private/PlatformModule.cpp`）

补齐 FPS 第一人称操控必需的**鼠标锁定与相对位移（Raw Input）**：

1. **`FInputFrame` 扩展**（`IPlatform.h`）：
   - 新增字段：
     ```cpp
     float MouseDeltaX = 0.0f; ///< Frame-accumulated relative mouse delta X (Raw Input when locked, else move delta)
     float MouseDeltaY = 0.0f; ///< Frame-accumulated relative mouse delta Y
     bool  bCursorLocked = false;
     ```
2. **`IPlatform` 新增接口**（`IPlatform.h`）：
   ```cpp
   /// @brief Locks/unlocks the OS cursor inside the client area, hides it and enables raw relative
   ///        mouse deltas (FPS camera mode). Safe to call from any thread (marshalled to pump thread).
   virtual void SetCursorLocked(bool bLocked) = 0;
   [[nodiscard]] virtual bool IsCursorLocked() const noexcept = 0;
   ```
3. **Win32 实现要点**（`PlatformModule.cpp`）：
   - 在窗口创建后注册 `RAWINPUTDEVICE`（`usUsagePage = 0x01`, `usUsage = 0x02`, `dwFlags = 0`, `hwndTarget = Hwnd`）。
   - 处理 `WM_INPUT`：读取 `RAWINPUT` 的 `data.mouse.lLastX / lLastY`（仅当 `(data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0`），累加到帧内 `PendingMouseDeltaX / PendingMouseDeltaY`（在 `PollEvents` 时原子/锁内读出并归零，写入 `FInputFrame`）。
   - `SetCursorLocked(true)` 在 Platform 专属线程执行：`ShowCursor(FALSE)`（严格计数防止重复隐藏）、`ClipCursor(&ClientScreenRect)`、将光标居中到客户区中心；失焦（`WM_ACTIVATE` deactivated / `WM_KILLFOCUS`）时自动临时释放 `ClipCursor` 并恢复可见，重新聚焦且仍处于 `bCursorLocked` 时自动重新锁定；`DestroyWindow` / `Shutdown` 时务必确保 `ClipCursor(nullptr)` 和光标恢复可见，绝不能把用户鼠标锁死在屏幕上！
   - Headless 模式：`SetCursorLocked` 仅记录原子标志，不碰任何 Win32 API。

---

### 1.4 端到端测试验收增量（`Samples/RHIDemo/Private/Main.cpp` 与 `Samples/Sandbox/Private/Main.cpp`）

1. **`Samples/RHIDemo/Private/Main.cpp`**：
   - 更新已有 Compute Shader 的 SSBO / StorageImage binding 编号（`binding = 12` / `binding = 16`）。
   - 新增真实 GPU 验证项（Desktop 1.3 & Mobile 1.1 双档）：
     - **Mipmap 生成验证**：创建 `64x64, MipLevels = 4, R8G8B8A8_UNorm, Sampled | TransferSrc | TransferDst` 纹理，上传纯色/分块图案，调用 `GenerateTextureMipmaps`，再通过 Graphics Pass 以 `ERHISamplerType::LinearRepeatAniso` 采样，并测试 `R16_SFloat` / `R32_SFloat` 纹理创建与 Compute 写入。
     - **Depth-Only Pipeline + Additive / PremultipliedAlpha 混合管线验证**：真实创建并绑定 `ColorFormat = Unknown, DepthFormat = D32_SFloat` 管线以及 `Additive`、`PremultipliedAlpha`、`StorageBufferBindingCount = 1` 的图形管线，在一次真实的渲染 Pass 中执行 `Draw`，断言 0 Validation Error / 0 Validation Warning！
     - **StorageImage 多 Mip 写入验证**：创建 `MipLevels = 2, Storage | Sampled` 纹理，通过 `BindStorageTextureMip(0, Tex, 1)` 让 Compute Shader 写入 mip 1，断言 0 Validation Error。
2. **`Samples/Sandbox/Private/Main.cpp`**：
   - 补充 headless `Platform::SetCursorLocked(true/false)` 与 `FInputFrame::MouseDeltaX/Y` 基础状态断言。

---

## 2. 本机验收命令（执行器必须亲跑全部）

```powershell
cd C:\Users\luchunyi01\Desktop\书架\Hiyajo\MahoV2

# 1. 全 5 矩阵编译（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping
cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 2. 真机双档回归（Desktop 1.3 + Mobile 1.1 + Headless，全部 0 Failures / 0 Validation Error / 0 Validation Warning）
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --feature-level=desktop
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --feature-level=mobile
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --headless --feature-level=desktop
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --headless --feature-level=mobile
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=20 --test-hotreload --test-resize --feature-level=desktop
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=20 --test-hotreload --test-resize --feature-level=mobile
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --frames=20 --headless
.\build\editor\bin\Debug\MahoAgentHost.exe --frames=15 --test-capture --test-scene --test-playmode --headless --feature-level=desktop
.\build\editor\bin\Debug\MahoAgentHost.exe --frames=15 --test-capture --test-scene --test-playmode --headless --feature-level=mobile
```
