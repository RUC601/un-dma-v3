#include "CameraWorker.hpp"
#include "Game/Overwatch.hpp"
#include "runtime/Acquisition.hpp"

namespace {
struct CameraState {
    VMMDLL_SCATTER_HANDLE scatter = mem.CreateScatterHandle();
    uint64_t camera=0, projection=0, epoch=0, scene=0;
    uint64_t lastSampleUs=0;
    DWORD resolvedAt=0, lastLog=0;
    uint32_t resolveFailStreak=0;
    DWORD nextResolveAllowedAt=0;
    bool hasStatus=false, lastValid=false;
    OW::ViewMatrixPublishState publication{};
    ~CameraState() { if(scatter) mem.CloseScatterHandle(scatter); }
};

CameraState& ThreadCameraState() {
    thread_local CameraState state;
    return state;
}

DWORD CameraResolveBackoffMs(uint32_t failStreak) {
    if (failStreak == 0) return 0;
    const uint32_t shift = failStreak > 5 ? 4u : (failStreak - 1u);
    const DWORD ms = 100u << shift;
    return ms > 1000u ? 1000u : ms;
}
}

bool PrepareAcquisitionCameraPointers(uint64_t& cameraAddr, uint64_t& projectionAddr) {
    auto& state = ThreadCameraState();
    Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::ViewMatrix);
    const auto epoch=OW::ProcessConnection::ConnectionEpoch();
    const auto scene=OW::EntitySceneGeneration();
    const DWORD now=GetTickCount();
    const auto& offsets=OW::offset::Active();
    const bool contextChanged = epoch != state.epoch || scene != state.scene;
    if (contextChanged) {
        state.camera = 0;
        state.projection = 0;
        state.publication = {};
        state.lastSampleUs = 0;
        state.resolveFailStreak = 0;
        state.nextResolveAllowedAt = 0;
        state.epoch = epoch;
        state.scene = scene;
        OW::ClearCriticalMatrixReadPlan();
    }
    const bool unresolved = !state.camera || !state.projection;
    if (unresolved && state.nextResolveAllowedAt != 0 &&
        static_cast<int32_t>(now - state.nextResolveAllowedAt) < 0) {
        cameraAddr = 0;
        projectionAddr = 0;
        return false;
    }
    if (contextChanged || unresolved || now - state.resolvedAt >= 500) {
        const uint64_t prevCamera = state.camera;
        const uint64_t prevProjection = state.projection;
        const uint64_t root=OW::SDK->RPM<uint64_t>(OW::SDK->dwGameBase+offsets.Address_viewmatrix_base);
        const uint64_t decoded=OW::offset::DecodeCameraRoot(offsets, root);
        const uint64_t p1=root ? OW::SDK->RPM<uint64_t>(decoded+offsets.VM_P1) : 0;
        const uint64_t p2=p1 ? OW::SDK->RPM<uint64_t>(p1+offsets.VM_P2) : 0;
        uint64_t projection=p2 ? p2+offsets.VM_ProjMatrix : 0;
        if(p2 && offsets.projectionFromRender) {
            const uint64_t parent=OW::SDK->RPM<uint64_t>(p2+offsets.VM_ViewProjectionParent);
            const uint64_t render=parent ? OW::SDK->RPM<uint64_t>(parent+offsets.VM_ViewProjectionPtr) : 0;
            projection=render ? render+offsets.VM_ProjMatrix : 0;
        }
        state.camera=p2 ? p2+offsets.VM_ViewMatrix : 0;
        state.projection=projection;
        state.resolvedAt=now;
        if (state.camera != 0 && state.projection != 0) {
            state.nextResolveAllowedAt = 0;
            if (contextChanged || state.camera != prevCamera || state.projection != prevProjection) {
                OW::SetCriticalMatrixReadPlan(state.camera, state.projection, epoch);
            }
        } else {
            if (state.resolveFailStreak < 16) ++state.resolveFailStreak;
            state.nextResolveAllowedAt = now + CameraResolveBackoffMs(state.resolveFailStreak);
            if (prevCamera != 0 || prevProjection != 0) {
                OW::ClearCriticalMatrixReadPlan();
            }
        }
    }
    cameraAddr = state.camera;
    projectionAddr = state.projection;
    return state.camera != 0 && state.projection != 0;
}

bool CommitAcquisitionCameraSample(const OW::Matrix& camera, const OW::Matrix& projection,
                                   uint64_t startedMs, uint64_t completedMs, bool readOk) {
    auto& state = ThreadCameraState();
    Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::ViewMatrix);
    if(!readOk) {
        state.camera=0;
        state.projection=0;
        OW::ClearCriticalMatrixReadPlan();
        if (state.resolveFailStreak < 16) ++state.resolveFailStreak;
        // First failure retries immediately on next cycle for fast relocation recovery;
        // repeated failures back off exponentially up to 1000ms.
        state.nextResolveAllowedAt = state.resolveFailStreak <= 1
            ? 0
            : GetTickCount() + CameraResolveBackoffMs(state.resolveFailStreak - 1);
        return false;
    }
    const auto epoch=OW::ProcessConnection::ConnectionEpoch();
    const auto combined=OW::ComposeCameraProjection(camera,projection);
    OW::Matrix publishedCamera{};
    const char* reason=nullptr;
    const bool published=OW::TryPublishViewMatrices(combined,camera,true,true,epoch,
        state.publication,publishedCamera,reason,startedMs,completedMs);
    if(!published) {
        const uint64_t rejectedProjection = state.projection;
        const uint64_t rejectedCamera = state.camera;
        state.camera=0;
        state.projection=0;
        OW::ClearCriticalMatrixReadPlan();
        if (state.resolveFailStreak < 16) ++state.resolveFailStreak;
        state.nextResolveAllowedAt = state.resolveFailStreak <= 1
            ? 0
            : GetTickCount() + CameraResolveBackoffMs(state.resolveFailStreak - 1);
        OW::RecordViewMatrixRejected(reason,rejectedProjection,rejectedCamera,state.hasStatus,state.lastValid,state.lastLog);
        return false;
    }
    state.resolveFailStreak = 0;
    state.nextResolveAllowedAt = 0;
    state.lastSampleUs = RuntimeTrace::NowUs();
    RuntimeTrace::Emit(RuntimeTrace::CameraRead,startedMs,completedMs,1,epoch,&camera.m11,16);
    OW::RecordViewMatrixResolved(state.projection,state.camera,true,state.hasStatus,state.lastValid,state.lastLog);
    return true;
}

uint64_t LastAcquisitionCameraSampleUs() {
    return ThreadCameraState().lastSampleUs;
}

bool SampleAcquisitionCamera() {
    auto& state = ThreadCameraState();
    uint64_t cameraAddr = 0, projectionAddr = 0;
    if(!PrepareAcquisitionCameraPointers(cameraAddr, projectionAddr) || !state.scatter) return false;
    Diagnostics::ScopedDmaCallsite tag(Diagnostics::DmaCallsite::ViewMatrix);
    OW::Matrix camera{}, projection{};
    DWORD cameraBytes=0, projectionBytes=0;
    const uint64_t started=GetTickCount64();
    const bool cameraPrepared=mem.AddScatterReadRequest(state.scatter,cameraAddr,&camera,sizeof(camera),&cameraBytes);
    const bool projectionPrepared=mem.AddScatterReadRequest(state.scatter,projectionAddr,&projection,sizeof(projection),&projectionBytes);
    const bool executed=mem.ExecuteReadScatter(state.scatter);
    const uint64_t completed=GetTickCount64();
    return CommitAcquisitionCameraSample(camera, projection, started, completed,
        cameraPrepared && projectionPrepared && executed && cameraBytes==sizeof(camera) && projectionBytes==sizeof(projection));
}
