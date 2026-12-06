# UNDMA V3 Agent Context

`01_PRODUCTS/un-dma-v3` 是 UniCore（UNDMA V3）的独立产品 Git 工作区，**始终固定在主干分支 `main`**（早期 `v3/unicore` 与 `experiment/v3-extrapolation` 均已收口归并于 `main`）；禁止在此主目录切换或滞留在实验分支。独立仿真回归支线 `experiment/v3-simdma-mainline` 固定位于 `01_PRODUCTS/_worktrees/un-dma-v3-simdma-mainline`，不将 SimDMA 适配层合入 `main`。正式 CMake 目标为 `UnleashedV3`，原生入口固定为 `build/Release/UNDMA_V3.exe`，离线自测按需通过 `./build-release.ps1 -Tests` 构建至 `build/selftests`。V2 位于 `01_PRODUCTS/un-dma-v2`，仅作为来源提交和只读对照。V3 自己维护入口、配置、构建、运行库、版本和验证记录，不从 V2 自动继承运行时状态或发布身份。吸收 V2 代码时必须记录来源提交和 V3 侧的适配结论。

V3 必读文档（按推荐顺序）：
- 权威架构手册、线程/模块地图、`42da2f3` 退役特性清单与自测索引：[V3 开发手册](../docs/un-dma-v3/V3_DEVELOPMENT_GUIDE.zh-CN.md)
- 状态、提交记录、实验资料与恢复入口：[V3 进度](../docs/un-dma-v3/V3_PROGRESS.zh-CN.md)
- 目标选择与行为模式设计契约：[V3 目标与行为架构](../docs/un-dma-v3/V3_TARGET_BEHAVIOR_ARCHITECTURE_20261126.zh-CN.md)

产品文档统一位于 `../docs/un-dma-v3`（仓库内仅保留 `README.md`、`README.en.md` 与 `AGENTS.md`），研究位于 `../../02_RESEARCH/un-dma-research/v3-product-research`，验证和运行证据位于 `../../04_SCENARIO/un-dma-v3`。各产品的配置、构建和运行产物各自维护。

## 用户指定保留的直接 CD 读取研究（2026-11-05）

`include/Game/DirectCooldownResearch.hpp` 是用户明确要求长期保留、便于分享的完整注释代码档案，记录已跑通的 CN154905N 非本地技能 CD 读取实现、映射及证据。正式版采用 active 状态计时器；该档案不参与编译或运行。禁止 AI 以死代码、实验已退役、清理或精简为由自行删除、缩写或迁出。只有用户明确要求删除此研究成果时才能删除；维护工具或后续重构必须保留注释正文与溯源说明。

## 版本切换 profile 清单

更新 V3 或其支线的版本、地区、offset 或 profile 前，先读 `../docs/VERSION_PROFILE_UPDATE_CHECKLIST.zh-CN.md`。V3 只更新自己的 profile、构建和验证记录，同时记录吸收 V2 的来源提交。游戏分辨率、直接 Viewport、Overlay Canvas、相机投影链、输入缩放、实体发现、context-map/UID 桶和身份守卫必须分别核对，CN、World、Nexon 证据不得互相替代。
