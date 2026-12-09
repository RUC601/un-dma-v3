<div align="center">
  <img src="./assets/unleashed-logo.png" width="96" alt="Unleashed V3 logo" />
  <h1>UNDMA V3 · UniCore</h1>
  <p><strong>Unleashed DMA V3 · Dual-Thread Acquisition, Four-Mode Visibility, 1 kHz Humanized Aim &amp; Modular Output Runtime</strong></p>
  <p>独立演进的 V3 架构：热/冷双线程 DMA 采集、四档正交可见性管线（Lite / Vision / UniCore / HybridEmbree）、只读运动学外推与融合仿真时钟、L2 六大战术控制器与 1 kHz 拟人化输出。</p>
  <p>
    <a href="./README.en.md">English</a>
    ·
    <a href="../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md">开发手册与架构索引</a>
    ·
    <a href="../docs/un-dma-v3/V3_PROGRESS.zh-CN.md">研发进度</a>
    ·
    <a href="../docs/un-dma-v3/V3_TARGET_BEHAVIOR_ARCHITECTURE_20261126.zh-CN.md">目标与行为架构</a>
    ·
    <a href="../docs/un-dma-v3/RAYCAST_EVOLUTION.zh-CN.md">射线迭代文档</a>
  </p>
  <p>
    <img src="https://img.shields.io/badge/C%2B%2B-20-111827?style=flat-square&logo=c%2B%2B&logoColor=white" alt="C++20" />
    <img src="https://img.shields.io/badge/Visibility-Lite%20%7C%20Vision%20%7C%20UniCore%20%7C%20Embree4-E41143?style=flat-square" alt="Visibility Modes" />
    <img src="https://img.shields.io/badge/Windows-DX11%20%2B%20DirectComposition%20%2B%20Tauri-111827?style=flat-square&logo=windows&logoColor=white" alt="Windows DX11 + DirectComposition + Tauri" />
    <img src="https://img.shields.io/badge/Regions-CN%20%7C%20World%20%7C%20Nexon-22D3EE?style=flat-square" alt="Regions" />
  </p>
</div>

<p align="center">
  <img src="./assets/readme/undma-hero.gif" alt="UNDMA V3 animated banner" width="100%" />
</p>

> 公益研究项目。`01_PRODUCTS/un-dma-v3` 是独立演进的 V3 仓库，**始终固定在主干分支 `main`**（早期 `v3/unicore` 与 `experiment/v3-extrapolation` 均已收口归并于 `main`）；正式原生入口固定为 `build/Release/UNDMA_V3.exe`（CMake target `UnleashedV3`）；独立 SimDMA 仿真回归工作树固定位于 `01_PRODUCTS/_worktrees/un-dma-v3-simdma-mainline`（`experiment/v3-simdma-mainline`），V2 仅作为只读对照基线。

支持三服 `2.25.1.0.155284`（`CN 155284N`、`Nexon 155284KB`、`World 155284`）原生球体/胶囊碰撞体三态分类着色、CASC `154905` 全量 322 张地图识别、DX11/DX12 相机矩阵后端布局与纯静态射线场景链。

## Preview

<p align="center">
  <img src="./assets/readme/undma-box.png" alt="Unleashed packaging visual" width="300" />
</p>

<p align="center">
  <img src="./assets/readme/ui-runtime-aim.png" alt="UNDMA Aim Console" width="49%" />
  <img src="./assets/readme/ui-runtime-display.png" alt="UNDMA Display & Hitbox Console" width="49%" />
</p>

## Architecture

<p align="center">
  <a href="./assets/readme/v3-pipeline.svg"><img src="./assets/readme/v3-pipeline.svg" alt="UNDMA V3 UniCore architecture pipeline" width="100%" /></a>
</p>

完整线程/锁/RCU 交接矩阵、十大模块源码地图与退役特性对照见 [V3 开发手册与架构索引](../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md)。核心架构能力如下：

- **热/冷双线程采集与优先级准入**：`entity_thread`（目标 300 Hz 热读取 + 相机同步）与 `entity_cold_thread`（冷发现/组件/身份/轮廓维护）经 `ColdWorkerBridge` 无锁 RCU 交接，配合 `DmaAdmissionController` 四级优先级仲裁（`Hot > Control > Cold > Ray`）与 `ExecuteDrained` 排空栅栏；所有消费线程严格零 DMA，仅消费不可变 `ConsumptionFrame`。
- **四档正交可见性管线与解析屏障几何**：
  - `Lite (0)`：实体 `Vis` + 本地原生球/胶囊 Hitbox（零射线/零采集卡）；
  - `Vision (1)`：采集卡 SSE2 轮廓露出补漏（`ContourService`）与艾什/查莉娅 HUD 弹药识别；
  - `Ray (2)`：6 引擎并发 `VisionProbe`（内嵌 Unicorn SDK + 共享页缓存）+ 非阻塞 `RayQueryBroker` 异步 `TraceCache`；
  - `HybridEmbree (3)`：Intel Embree 4 CPU SIMD8（`rtcIntersect8`）静态世界 OWTR `.tri` BVH 与 UniCore 动态碰撞体合流，支持抛物线多弦过墙检测与 `PreparedEnemyBarriers` 每帧零堆分配解析屏障求交。
- **只读运动学外推与融合 `SimulationClock`**：热散读融合读取 62.5 Hz `interpContext`（`current_tick` / `subtick_us`）用于 tick 边界去重，结合 10 状态机运动学外推、变向/急停立方衰减、OW2 人物重力与 Embree 墙/地裁剪、在线 MAE 校验及与 `LeadPrediction`/`HitboxMotionAssist`/`PreAim`/`Triggerbot` 的去冲突契约。
- **动态视野（Dynamic FOV）、L2 六大战术控制器与 1 kHz 拟人化**：支持 2–5 点平滑/线性曲线与 `worldDiameterM > 0` 恒定世界宽度预设；集成 Embree 墙角预架、空中落点混合策略、击杀惯性滑行、随机反应门、目标微偏移、会话遥测护栏，以及由 `MicroTickOutputPacer`（1 kHz QPC）驱动的 `ABCurves-Lib` 拟人化与无锁 SPSC `IntentEngine` 闭环。
- **多硬件输出、多屏透明叠加、DX11/DX12 后端探测与无锁异步持久化**：支持 8 种输出后端（`KMBox Net`、`KMBox Serial`、`MAKCU`、`Ferrum`、`CatBox`、`DHZ Box`、`Mock`、`MemoryActions`）与自动设备发现；支持不透明黑底或 DirectComposition 逐像素透明叠加、多显示器覆盖层画布选屏（EDID 友好名、断连回退主屏、菜单跟随移屏）、DX11/DX12 渲染后端自动探测 / 非侵入手动覆写 / 异步重读、跨 Windows Build `KeyState` 解析与主机 DMA `RemoteMenuCursor` 隔空操作副机菜单、`DisplayWakeLock` 防息屏、`allowMemoryWrite` 全局写保护门禁、离线 `sherpa-onnx` 语音预警与锁外 `AsyncConfigPersistenceWorker` 异步落盘。

## Four-Layer Algorithm & Count Models

| 层级 | 核心职责 | V3 能力 |
| --- | --- | --- |
| **L1 Target &amp; Ballistics** | 选谁、瞄哪里、算提前量 | Stage 0–3 四阶段管线、连续效用/承诺/Intent 评分、Dynamic FOV、解析屏障与四档可见性、只读运动学外推 + 连续弹道与原生 Hitbox 命中窗 |
| **L2 Behavior &amp; Tactical** | 何时启动、保持、开火、压火 | `Tracking`、`Flick`、`Flick2nd`、`Reacquire`、`Magnetic Trigger` + 六大 Embree 战术控制器与 7 档 `FirePolicy` |
| **L3 Motion &amp; Humanizer** | 误差如何转为运动步长 | 10 种平滑算法（`Linear` / `PID` / `Bezier` / `Piecewise` / `Accel` / `Constant` / `Hybrid PID` / `Shuwu` / `Response Curve` / `Koi`）+ 1 kHz `ABCurves-Lib` 拟人化与 3 秒纹理标定 |
| **L4 Count &amp; Output** | 运动如何换算并安全送达设备 | `UN` / `ED` / `PURE` 换算、1 kHz `MicroTickOutputPacer`、`OutputOwnership` 独占租约、`PhysicalMask` 物理屏蔽与 8 后端设备矩阵 |

## Key Entry Points

```text
src/main.cpp                              入口、CLI 探针/诊断与主消息循环
src/runtime/ProcessSession.cpp            DMA 会话管理、区服与 DX11/DX12 渲染后端探测、WorkerGroup 启停与 DeviceRecovery
src/Game/profiles/ProfileState.hpp        区服布局与 DX11/DX12 渲染后端状态机、手动覆写与异步重读队列
src/Game/entities/EntityReader.cpp        热/冷双线程采集、SimulationClock 融合读与 RCU 快照发布
include/Game/Target.hpp                   Stage 0-3 目标选择、Dynamic FOV、外推与 AimPlan 例外
include/Game/visibility/                  四档可见性 Provider（Lite / Vision / UniCore / HybridEmbree）
include/Game/Extrapolation.hpp            只读运动学外推引擎、Embree 裁剪与去冲突契约
src/Features/aim/BehaviorController.cpp   L2 行为状态机、开火门控与六大战术/拟人化桥接
src/output/core/MicroTickOutputPacer.cpp  1 kHz QPC 节拍器、门控校验与 IntentEngine SPSC 反馈
src/Game/HeroSkills.cpp                   英雄技能自动化、威能与投射物威胁响应
src/vision/ & src/Features/alerts/        采集卡轮廓/HUD 弹药视觉与 sherpa-onnx 离线语音预警
src/Renderer/ & include/Renderer/         DX11 + DirectComposition 透明叠加、多屏选屏（MonitorSelection.hpp）与 3D 碰撞体填色
src/output/                               8 后端设备实现、自动发现、调度与所有权管理
src/Utils/Config.cpp                      配置权威、AsyncConfigPersistenceWorker 无锁异步持久化
launcher/                                 Tauri v2 Acrylic 登录器与更新外壳
```

## Run Locally

```powershell
# 1. 构建原生 Release 生产版（build/Release/UNDMA_V3.exe）
./build-release.ps1

# 2. 构建登录器 + 原生程序（加 -SkipNative 复用原生产物）
./build-launcher.ps1

# 3. 正常入口启动 V3（支持 -Native / -TestServer）
./start-v3.ps1

# 4. 配置检查与 19 项 V3 专属 / TraceBench / Phase A+ 离线自测（完整 -Tests 当前受 3 份待适配的 04_SCENARIO 夹具影响，详见开发手册第 5.2 节）
./build/Release/UNDMA_V3.exe --config-check
cmake --preset selftests
cmake --build build/selftests --config Release --target V3RaycastSelfTest V3TargetPipelineSelfTest V3UiPreferencesSelfTest V3AcquisitionPhaseAPlusSelfTest V3HitboxFillSelfTest V3EmbreeHybridSelfTest V3TargetMode3EndToEndSelfTest V3Transport1kHzSelfTest V3Humanizer1kHzSelfTest V3Stage2RefactorSelfTest V3TacticalEmbreeSelfTest V3Batch12RefineSelfTest V3Batch3PerfRefineSelfTest V3Batch4PerfRefineSelfTest V3ConfigPersistenceStallSelfTest V3ExtrapolationSelfTest V3P0P1RegressionSelfTest TraceBench AcquisitionPhaseAPlusSelfTest --parallel
ctest --test-dir build/selftests -C Release -R "^(V3|TraceBench|AcquisitionPhaseAPlusSelfTest)" --output-on-failure
```

---

**SenseZen Research · UNDMA V3 (UniCore)**<br>
独立 SimDMA 仿真回归工作树见 `01_PRODUCTS/_worktrees/un-dma-v3-simdma-mainline`（`experiment/v3-simdma-mainline`），完整开发手册与自测索引见 [V3_DEVELOPMENT_GUIDE.zh-CN.md](../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md)。
