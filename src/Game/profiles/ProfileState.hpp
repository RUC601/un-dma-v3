#pragma once
#include "LayoutProbe.hpp"
#include <mutex>
#include <atomic>

namespace V2::Profiles {
inline std::atomic<int> requestedProfile{-1}; // -1 Auto; otherwise index into profiles.
inline const Profile* MatchedProfile(const Detection& detection) {
    if (detection.status != DetectionStatus::Matched || detection.selected < 0 ||
        size_t(detection.selected) >= profiles.size())
        return nullptr;
    return &profiles[detection.selected];
}
struct State {
    Detection detection{};
    uint64_t module = 0;
    uint32_t pid = 0;
};
inline std::mutex stateMutex;
inline State state;
inline State Snapshot() { std::lock_guard lock(stateMutex); return state; }
inline void Publish(State value) { std::lock_guard lock(stateMutex); state = std::move(value); }
inline const char* StatusText(DetectionStatus value) {
    switch (value) {
    case DetectionStatus::Matched: return "布局匹配";
    case DetectionStatus::NotReady: return "等待匹配区服布局";
    case DetectionStatus::Ambiguous: return "多个布局匹配，请手选区服";
    case DetectionStatus::Stale: return "会话已改变";
    default: return "等待匹配区服布局";
    }
}

enum class RenderBackendActionKind : uint8_t {
    None = 0,
    AutoReprobe = 1,
    ApplyManual = 2,
};

struct RenderBackendAction {
    RenderBackendActionKind kind = RenderBackendActionKind::None;
    OW::offset::RenderBackend manualBackend = OW::offset::RenderBackend::Unknown;
    uint64_t sequence = 0;
};

struct RenderBackendState {
    OW::offset::RenderBackend effective = OW::offset::RenderBackend::Unknown;
    OW::offset::RenderBackend detected = OW::offset::RenderBackend::Unknown;
    OW::offset::RenderBackend manualOverride = OW::offset::RenderBackend::Unknown;
    RenderBackendProbeStatus status = RenderBackendProbeStatus::NotConnected;
    uint32_t rawValue = 0;
    bool rawValueValid = false;
    bool reprobeInProgress = false;
    uint64_t devicePtr = 0;
    uint64_t viewPtr = 0;
    uint64_t connectionEpoch = 0;
    uint32_t pid = 0;
    uint64_t module = 0;
    uint64_t generation = 0;
};

inline std::mutex renderBackendMutex;
inline RenderBackendState renderBackendState{};
inline RenderBackendAction pendingRenderBackendAction{};
inline std::atomic<bool> renderBackendActionPending{false};
inline uint64_t renderBackendActionSeq = 0;

inline RenderBackendState SnapshotRenderBackend() {
    std::lock_guard lock(renderBackendMutex);
    return renderBackendState;
}

inline void ResetRenderBackendForDisconnect(bool clearManualSelection = true) {
    std::lock_guard lock(renderBackendMutex);
    const auto savedManual = renderBackendState.manualOverride;
    const uint32_t savedPid = renderBackendState.pid;
    const uint64_t savedModule = renderBackendState.module;
    const uint64_t nextGen = renderBackendState.generation + 1;
    renderBackendState = {};
    renderBackendState.status = RenderBackendProbeStatus::NotConnected;
    renderBackendState.generation = nextGen;
    if (!clearManualSelection) {
        renderBackendState.manualOverride = savedManual;
        renderBackendState.pid = savedPid;
        renderBackendState.module = savedModule;
    } else {
        pendingRenderBackendAction = {};
        renderBackendActionPending.store(false, std::memory_order_release);
    }
    OW::offset::SetActiveRenderBackend(OW::offset::RenderBackend::Unknown);
}

inline OW::offset::RenderBackend ManualRenderBackendForProcess(uint32_t pid, uint64_t module) {
    std::lock_guard lock(renderBackendMutex);
    if (renderBackendState.manualOverride == OW::offset::RenderBackend::Unknown)
        return OW::offset::RenderBackend::Unknown;
    if (pid == 0 || module == 0 || renderBackendState.pid == 0 ||
        renderBackendState.pid != pid || renderBackendState.module != module) {
        renderBackendState.manualOverride = OW::offset::RenderBackend::Unknown;
        return OW::offset::RenderBackend::Unknown;
    }
    return renderBackendState.manualOverride;
}

inline void PublishRenderBackendProbe(const Probe& probe, uint32_t pid, uint64_t module,
                                      uint64_t connectionEpoch, bool isManual,
                                      bool clearManualOnAutoSuccess = true) {
    std::lock_guard lock(renderBackendMutex);
    renderBackendState.pid = pid;
    renderBackendState.module = module;
    renderBackendState.connectionEpoch = connectionEpoch;
    renderBackendState.devicePtr = probe.p2;
    renderBackendState.viewPtr = probe.p3;
    renderBackendState.rawValue = probe.rawBackendValue;
    renderBackendState.rawValueValid = probe.rawBackendRead;
    renderBackendState.reprobeInProgress = false;
    ++renderBackendState.generation;

    if (probe.status == ProbeStatus::Match && probe.backend != OW::offset::RenderBackend::Unknown) {
        renderBackendState.effective = probe.backend;
        if (isManual) {
            renderBackendState.manualOverride = probe.backend;
            renderBackendState.status = RenderBackendProbeStatus::ManualApplied;
        } else {
            renderBackendState.detected = probe.backend;
            if (clearManualOnAutoSuccess)
                renderBackendState.manualOverride = OW::offset::RenderBackend::Unknown;
            renderBackendState.status = RenderBackendProbeStatus::Detected;
        }
        OW::offset::SetActiveRenderBackend(probe.backend);
    } else {
        renderBackendState.effective = OW::offset::RenderBackend::Unknown;
        if (!isManual && clearManualOnAutoSuccess)
            renderBackendState.manualOverride = OW::offset::RenderBackend::Unknown;
        renderBackendState.status = probe.backendStatus;
        OW::offset::SetActiveRenderBackend(OW::offset::RenderBackend::Unknown);
    }
}

inline void RequestManualRenderBackend(OW::offset::RenderBackend backend) {
    if (backend == OW::offset::RenderBackend::Unknown)
        return;
    std::lock_guard lock(renderBackendMutex);
    renderBackendState.manualOverride = backend;
    renderBackendState.effective = OW::offset::RenderBackend::Unknown;
    renderBackendState.reprobeInProgress = true;
    renderBackendState.status = RenderBackendProbeStatus::Reading;
    ++renderBackendState.generation;
    pendingRenderBackendAction = {
        RenderBackendActionKind::ApplyManual,
        backend,
        ++renderBackendActionSeq,
    };
    renderBackendActionPending.store(true, std::memory_order_release);
    // Immediately invalidate active backend so acquisition stops publishing old-layout frames.
    OW::offset::SetActiveRenderBackend(OW::offset::RenderBackend::Unknown);
}

inline bool RequestRenderBackendReprobe() {
    std::lock_guard lock(renderBackendMutex);
    if (renderBackendState.reprobeInProgress &&
        pendingRenderBackendAction.kind == RenderBackendActionKind::AutoReprobe) {
        return false;
    }
    if (renderBackendState.reprobeInProgress &&
        !renderBackendActionPending.load(std::memory_order_acquire)) {
        // An active probe is already running on the worker thread; avoid duplicate concurrent requests.
        return false;
    }
    renderBackendState.effective = OW::offset::RenderBackend::Unknown;
    renderBackendState.reprobeInProgress = true;
    renderBackendState.status = RenderBackendProbeStatus::Reading;
    ++renderBackendState.generation;
    pendingRenderBackendAction = {
        RenderBackendActionKind::AutoReprobe,
        OW::offset::RenderBackend::Unknown,
        ++renderBackendActionSeq,
    };
    renderBackendActionPending.store(true, std::memory_order_release);
    // Immediately invalidate active backend so acquisition cannot publish stale-layout frames
    // while a device replacement or user Re-read is waiting for the connection thread.
    OW::offset::SetActiveRenderBackend(OW::offset::RenderBackend::Unknown);
    return true;
}

inline bool HasPendingRenderBackendAction() {
    return renderBackendActionPending.load(std::memory_order_acquire);
}

inline bool ConsumeRenderBackendAction(RenderBackendAction& out) {
    if (!renderBackendActionPending.load(std::memory_order_acquire))
        return false;
    std::lock_guard lock(renderBackendMutex);
    if (pendingRenderBackendAction.kind == RenderBackendActionKind::None) {
        renderBackendActionPending.store(false, std::memory_order_release);
        return false;
    }
    out = pendingRenderBackendAction;
    pendingRenderBackendAction = {};
    renderBackendActionPending.store(false, std::memory_order_release);
    renderBackendState.reprobeInProgress = true;
    renderBackendState.status = RenderBackendProbeStatus::Reading;
    return true;
}

inline void CompleteRenderBackendNotConnected() {
    std::lock_guard lock(renderBackendMutex);
    renderBackendState.effective = OW::offset::RenderBackend::Unknown;
    renderBackendState.manualOverride = OW::offset::RenderBackend::Unknown;
    renderBackendState.pid = 0;
    renderBackendState.module = 0;
    renderBackendState.reprobeInProgress = false;
    renderBackendState.status = RenderBackendProbeStatus::NotConnected;
    ++renderBackendState.generation;
    OW::offset::SetActiveRenderBackend(OW::offset::RenderBackend::Unknown);
}

inline const char* RenderBackendStatusText(RenderBackendProbeStatus status, bool zh) {
    switch (status) {
    case RenderBackendProbeStatus::NotConnected:
        return zh ? "未连接游戏" : "Game not connected";
    case RenderBackendProbeStatus::Reading:
        return zh ? "正在读取..." : "Reading...";
    case RenderBackendProbeStatus::DeviceNotReady:
        return zh ? "渲染设备未就绪" : "Render device not ready";
    case RenderBackendProbeStatus::ReadFailed:
        return zh ? "读取失败" : "Read failed";
    case RenderBackendProbeStatus::UnknownValue:
        return zh ? "未识别" : "Unrecognized";
    case RenderBackendProbeStatus::MatrixMismatch:
        return zh ? "未识别（矩阵校验未通过）" : "Unrecognized (matrix validation failed)";
    case RenderBackendProbeStatus::IdentityChanged:
        return zh ? "设备身份变化，请重试" : "Device identity changed; retry";
    case RenderBackendProbeStatus::Detected:
        return zh ? "已自动识别" : "Auto-detected";
    case RenderBackendProbeStatus::ManualApplied:
        return zh ? "手动选择" : "Manual override";
    }
    return zh ? "未识别" : "Unrecognized";
}

inline const char* RenderBackendComboPreview(const RenderBackendState& state, bool connected, bool zh) {
    if (state.reprobeInProgress || state.status == RenderBackendProbeStatus::Reading)
        return zh ? "读取中..." : "Reading...";
    if (state.effective == OW::offset::RenderBackend::DirectX11)
        return "DirectX 11";
    if (state.effective == OW::offset::RenderBackend::DirectX12)
        return "DirectX 12";
    if (!connected && state.status == RenderBackendProbeStatus::NotConnected)
        return zh ? "未连接" : "Not connected";
    if (state.status == RenderBackendProbeStatus::DeviceNotReady)
        return zh ? "设备未就绪" : "Device not ready";
    if (state.status == RenderBackendProbeStatus::ReadFailed)
        return zh ? "读取失败" : "Read failed";
    return zh ? "未识别" : "Unrecognized";
}
}
