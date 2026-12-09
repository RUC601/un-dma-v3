<div align="center">
  <img src="./assets/unleashed-logo.png" width="96" alt="Unleashed V3 logo" />
  <h1>UNDMA V3 · UniCore</h1>
  <p><strong>Unleashed DMA V3 · Dual-Thread Acquisition, Four-Mode Visibility, 1 kHz Humanized Aim &amp; Modular Output Runtime</strong></p>
  <p>Independently evolved V3 runtime: hot/cold dual-thread DMA acquisition, four orthogonal visibility modes (Lite / Vision / UniCore / HybridEmbree), read-only kinematic extrapolation with a fused SimulationClock, six L2 tactical controllers, and 1 kHz humanized output.</p>
  <p>
    <a href="./README.md">简体中文</a>
    ·
    <a href="../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md">Development Guide &amp; Architecture Index</a>
    ·
    <a href="../docs/un-dma-v3/V3_PROGRESS.zh-CN.md">Progress</a>
    ·
    <a href="../docs/un-dma-v3/V3_TARGET_BEHAVIOR_ARCHITECTURE_20261126.zh-CN.md">Target &amp; Behavior Architecture</a>
    ·
    <a href="../docs/un-dma-v3/RAYCAST_EVOLUTION.zh-CN.md">Raycast Evolution</a>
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

> A public-interest research runtime. `01_PRODUCTS/un-dma-v3` is an independently maintained repository **permanently pinned to `main`** (earlier `v3/unicore` and `experiment/v3-extrapolation` lines are merged into `main`). The canonical native entry point is `build/Release/UNDMA_V3.exe` (CMake target `UnleashedV3`). The isolated SimDMA regression worktree lives at `01_PRODUCTS/_worktrees/un-dma-v3-simdma-mainline` (`experiment/v3-simdma-mainline`), and V2 serves strictly as a read-only reference baseline.

Supports `2.25.1.0.155284` (`CN 155284N`, `Nexon 155284KB`, `World 155284`) tri-class native sphere/capsule hitboxes, CASC `154905` full 322-map identification, DX11/DX12 camera matrix backend layouts, and a pure static raycast scene chain.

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

For the complete thread/lock/RCU matrix, ten-module source map, and retired legacy feature index, see [V3_DEVELOPMENT_GUIDE.zh-CN.md](../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md). Core architectural capabilities include:

- **Dual-Thread Hot/Cold Acquisition &amp; Priority Admission**: `entity_thread` (target 300 Hz hot reads + camera sync) and `entity_cold_thread` (discovery, components, identity, and outline maintenance) communicate lock-free via `ColdWorkerBridge` RCU handoffs, governed by `DmaAdmissionController` (`Hot > Control > Cold > Ray`) and `ExecuteDrained` fences. All consumer threads perform strictly zero DMA and read immutable `ConsumptionFrame` snapshots.
- **Four Orthogonal Visibility Modes &amp; Analytic Barriers**:
  - `Lite (0)`: entity `Vis` + native sphere/capsule hitboxes (zero raycast / zero capture card);
  - `Vision (1)`: SSE2 capture-card contour exposure supplement (`ContourService`) plus Ashe/Zarya HUD ammo recognition;
  - `Ray (2)`: 6-engine concurrent `VisionProbe` (vendored Unicorn SDK + shared page store) with non-blocking `RayQueryBroker` `TraceCache`;
  - `HybridEmbree (3)`: Intel Embree 4 CPU SIMD8 (`rtcIntersect8`) static OWTR `.tri` BVH fused with UniCore dynamic collisions, multi-chord parabolic over-wall checks, and zero-allocation per-frame `PreparedEnemyBarriers`.
- **Read-Only Kinematic Extrapolation &amp; Fused `SimulationClock`**: reads 62.5 Hz `interpContext` (`current_tick` / `subtick_us`) inside the hot scatter batch for tick-boundary deduplication, driving a 10-regime kinematic extrapolator with reversal/strafe cubic damping, OW2 gravity, Embree wall/floor clipping, online MAE telemetry, and explicit deconfliction contracts with `LeadPrediction`, `HitboxMotionAssist`, `PreAim`, and `Triggerbot`.
- **Dynamic FOV, L2 Tactical Controllers &amp; 1 kHz Humanization**: supports 2–5 point smooth/linear distance-FOV curves and `worldDiameterM > 0` constant world-width presets; integrates Embree corner pre-aim, airborne landing policy, post-kill inertia glide, randomized reaction gate, target micro-offset, session telemetry guard, and 1 kHz QPC `MicroTickOutputPacer` with `ABCurves-Lib` and lock-free SPSC `IntentEngine` feedback.
- **Multi-Backend Output, Multi-Monitor Transparent Overlay, DX11/DX12 Backend Detection &amp; Lock-Free Persistence**: supports 8 output backends (`KMBox Net`, `KMBox Serial`, `MAKCU`, `Ferrum`, `CatBox`, `DHZ Box`, `Mock`, `MemoryActions`) with auto-discovery; opaque or DirectComposition per-pixel transparent overlay with multi-monitor canvas selection (`MonitorSelection.hpp`, EDID names, disconnected fallback, move-menu action); DX11/DX12 render backend auto-detect, non-invasive manual override, and async re-read; cross-build `KeyState` resolution and host DMA `RemoteMenuCursor`; `DisplayWakeLock`, global `allowMemoryWrite` read-only gate, offline `sherpa-onnx` voice alerts, and off-main-thread `AsyncConfigPersistenceWorker`.

## Four-Layer Algorithm &amp; Count Models

| Layer | Responsibility | V3 Capabilities |
| --- | --- | --- |
| **L1 Target &amp; Ballistics** | Who to target, where to aim, lead solving | Stage 0–3 pipeline, utility/commitment/Intent scoring, Dynamic FOV, analytic barriers &amp; 4-mode visibility, kinematic extrapolation + continuous ballistics &amp; native hit windows |
| **L2 Behavior &amp; Tactical** | When to engage, hold, fire, and withhold | `Tracking`, `Flick`, `Flick2nd`, `Reacquire`, `Magnetic Trigger` + six Embree tactical controllers &amp; 7 `FirePolicy` modes |
| **L3 Motion &amp; Humanizer** | Turning error into controlled motion | 10 smoothing controllers (`Linear` / `PID` / `Bezier` / `Piecewise` / `Accel` / `Constant` / `Hybrid PID` / `Shuwu` / `Response Curve` / `Koi`) + 1 kHz `ABCurves-Lib` humanizer &amp; 3-second texture calibration |
| **L4 Count &amp; Output** | Converting motion and driving hardware safely | `UN` / `ED` / `PURE` quantization, 1 kHz `MicroTickOutputPacer`, `OutputOwnership` leases, `PhysicalMask`, and 8-backend device matrix |

## Key Entry Points

```text
src/main.cpp                              Entry point, CLI probes/diagnostics & main message loop
src/runtime/ProcessSession.cpp            DMA session, region & DX11/DX12 backend probing, WorkerGroup & recovery
src/Game/profiles/ProfileState.hpp        Region & DX11/DX12 render backend state machine, manual override & async re-read
src/Game/entities/EntityReader.cpp        Hot/cold dual-thread acquisition, SimulationClock & RCU snapshot publish
include/Game/Target.hpp                   Stage 0-3 target selection, Dynamic FOV, extrapolation & AimPlan overrides
include/Game/visibility/                  Four orthogonal visibility providers (Lite / Vision / UniCore / HybridEmbree)
include/Game/Extrapolation.hpp            Read-only kinematic extrapolation, Embree clipping & deconfliction
src/Features/aim/BehaviorController.cpp   L2 behavior state machines, fire gating & tactical/humanizer bridge
src/output/core/MicroTickOutputPacer.cpp  1 kHz QPC pacer, ownership/epoch gates & IntentEngine SPSC feedback
src/Game/HeroSkills.cpp                   Hero skill automation, perks & projectile threat response
src/vision/ & src/Features/alerts/        Capture-card contour/HUD ammo vision & sherpa-onnx offline voice alerts
src/Renderer/ & include/Renderer/         DX11 + DirectComposition overlay, multi-monitor selection & 3D hitbox fill
src/output/                               8 output backends, auto-discovery, scheduling & ownership
src/Utils/Config.cpp                      Config authority & off-main-thread AsyncConfigPersistenceWorker
launcher/                                 Tauri v2 Acrylic launcher & updater shell
```

## Run Locally

```powershell
# 1. Build native Release (build/Release/UNDMA_V3.exe)
./build-release.ps1

# 2. Build launcher + native runtime (pass -SkipNative to reuse native output)
./build-launcher.ps1

# 3. Start V3 (supports -Native / -TestServer)
./start-v3.ps1

# 4. Config check & 19 V3/TraceBench/Phase A+ offline self-tests (full -Tests is currently blocked by 3 external 04_SCENARIO MutablePayload() fixtures; see Guide §5.2)
./build/Release/UNDMA_V3.exe --config-check
cmake --preset selftests
cmake --build build/selftests --config Release --target V3RaycastSelfTest V3TargetPipelineSelfTest V3UiPreferencesSelfTest V3AcquisitionPhaseAPlusSelfTest V3HitboxFillSelfTest V3EmbreeHybridSelfTest V3TargetMode3EndToEndSelfTest V3Transport1kHzSelfTest V3Humanizer1kHzSelfTest V3Stage2RefactorSelfTest V3TacticalEmbreeSelfTest V3Batch12RefineSelfTest V3Batch3PerfRefineSelfTest V3Batch4PerfRefineSelfTest V3ConfigPersistenceStallSelfTest V3ExtrapolationSelfTest V3P0P1RegressionSelfTest TraceBench AcquisitionPhaseAPlusSelfTest --parallel
ctest --test-dir build/selftests -C Release -R "^(V3|TraceBench|AcquisitionPhaseAPlusSelfTest)" --output-on-failure
```

---

**SenseZen Research · UNDMA V3 (UniCore)**<br>
For the isolated SimDMA regression worktree, see `01_PRODUCTS/_worktrees/un-dma-v3-simdma-mainline` (`experiment/v3-simdma-mainline`); for the complete development guide and self-test index, see [V3_DEVELOPMENT_GUIDE.zh-CN.md](../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md).
