#pragma once
#include "Game/Entity.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include "Game/RuntimeState.hpp"
#include "Utils/ProcessConnection.hpp"
extern std::mutex g_mutex;
namespace OW {
// 发布端持有互斥锁写入；消费端取值，不返回可变引用。
// 这里集中身体 100 ms / scene 与矩阵 connection-epoch 新鲜度门槛。
    extern Matrix viewMatrix;
    extern Matrix viewMatrix_xor;
    extern std::mutex g_viewMatrixMutex;
    extern ViewMatrixSampleState viewMatrixSampleState;
    extern std::vector<c_entity> entities;
    extern c_entity local_entity;
    extern std::vector<hpanddy> hp_dy_entities;

    struct ConsumptionFramePayload {
        c_entity local{};
        std::vector<c_entity> entities;
        std::vector<hpanddy> dynamic;
    };

    struct ConsumptionFrame {
    private:
        struct SharedPayloadTag { explicit SharedPayloadTag() = default; };
        std::shared_ptr<ConsumptionFramePayload> ownedPayload_;
        std::shared_ptr<const ConsumptionFramePayload> payload_;

    public:
        uint64_t sequence=0;
        Matrix view{}, camera{};
        ViewMatrixSampleState cameraSample{};
        const c_entity& local;
        const std::vector<c_entity>& entities;
        const std::vector<hpanddy>& dynamic;
        std::chrono::steady_clock::time_point sampledAt{};

        ConsumptionFrame()
            : ownedPayload_(std::make_shared<ConsumptionFramePayload>())
            , payload_(ownedPayload_)
            , local(payload_->local)
            , entities(payload_->entities)
            , dynamic(payload_->dynamic)
        {}

        ConsumptionFrame(SharedPayloadTag,
                         std::shared_ptr<const ConsumptionFramePayload> sharedPayload,
                         uint64_t nextSequence,
                         const Matrix& nextView,
                         const Matrix& nextCamera,
                         const ViewMatrixSampleState& nextCameraSample,
                         std::chrono::steady_clock::time_point nextSampledAt)
            : ownedPayload_(nullptr)
            , payload_(sharedPayload ? std::move(sharedPayload) : std::make_shared<const ConsumptionFramePayload>())
            , sequence(nextSequence)
            , view(nextView)
            , camera(nextCamera)
            , cameraSample(nextCameraSample)
            , local(payload_->local)
            , entities(payload_->entities)
            , dynamic(payload_->dynamic)
            , sampledAt(nextSampledAt)
        {}

        ConsumptionFrame(const ConsumptionFrame& other)
            : ownedPayload_(other.payload_
                ? std::make_shared<ConsumptionFramePayload>(*other.payload_)
                : std::make_shared<ConsumptionFramePayload>())
            , payload_(ownedPayload_)
            , sequence(other.sequence)
            , view(other.view)
            , camera(other.camera)
            , cameraSample(other.cameraSample)
            , local(payload_->local)
            , entities(payload_->entities)
            , dynamic(payload_->dynamic)
            , sampledAt(other.sampledAt)
        {}

        ConsumptionFrame& operator=(const ConsumptionFrame&) = delete;
        ConsumptionFrame(ConsumptionFrame&&) = delete;
        ConsumptionFrame& operator=(ConsumptionFrame&&) = delete;

        bool HasMutablePayload() const noexcept {
            return ownedPayload_ != nullptr && payload_.use_count() <= 2;
        }

        // Mutable access is permitted ONLY on an exclusively-owned, unpublished frame.
        // Shared camera-only frames and any base frame whose payload has already been
        // shared via WithUpdatedCamera() reject mutation fail-closed.
        ConsumptionFramePayload& MutablePayload() {
            if (!HasMutablePayload())
                throw std::logic_error("ConsumptionFrame payload is shared/read-only");
            return *ownedPayload_;
        }

        const ConsumptionFramePayload* SharedPayloadPtr() const noexcept {
            return payload_.get();
        }

        // Zero-copy camera-only frame update: shares the immutable published entity/local/dynamic
        // payload via refcount increment instead of deep-copying vectors/hitboxes/strings under lock.
        static std::shared_ptr<const ConsumptionFrame> WithUpdatedCamera(
            const ConsumptionFrame& base,
            const Matrix& nextView,
            const Matrix& nextCamera,
            const ViewMatrixSampleState& nextCameraSample,
            uint64_t nextSequence)
        {
            return std::make_shared<ConsumptionFrame>(
                SharedPayloadTag{},
                base.payload_,
                nextSequence,
                nextView,
                nextCamera,
                nextCameraSample,
                base.sampledAt);
        }
    };
    inline std::mutex consumptionFrameWaitMutex;
    inline std::condition_variable consumptionFrameWaitCondition;
    inline std::atomic<uint64_t> consumptionFramePublishSeq{0};
    inline std::atomic<std::shared_ptr<const ConsumptionFrame>> consumptionFrame{
        std::make_shared<ConsumptionFrame>()};
    inline thread_local std::shared_ptr<const ConsumptionFrame> consumerFrame;

    inline uint64_t CurrentPublishedFrameSequence() noexcept {
        return consumptionFramePublishSeq.load(std::memory_order_acquire);
    }

    inline void NotifyFrameWaiters() noexcept {
        consumptionFrameWaitCondition.notify_all();
    }

    // Lock-free reader snapshot of the latest immutable ConsumptionFrame.
    inline std::shared_ptr<const ConsumptionFrame> SnapshotFrame() {
        auto frame = consumptionFrame.load(std::memory_order_acquire);
        return frame ? frame : std::make_shared<ConsumptionFrame>();
    }

    // Loads publishSeq BEFORE loading consumptionFrame (both acquire) so that if the
    // producer stores consumptionFrame (release) before incrementing publishSeq (release),
    // the returned frame is guaranteed to be at least as new as outPublishSeq and
    // WaitForPublishedFrame(outPublishSeq, ...) can never sleep past a newer frame.
    inline std::shared_ptr<const ConsumptionFrame> SnapshotFrameWithSeq(uint64_t& outPublishSeq) {
        outPublishSeq = consumptionFramePublishSeq.load(std::memory_order_acquire);
        auto frame = consumptionFrame.load(std::memory_order_acquire);
        return frame ? frame : std::make_shared<ConsumptionFrame>();
    }

    // Stage-2 commit: atomically swaps the immutable frame pointer without touching any
    // condition-variable mutex or waking waiters under caller authority locks.
    inline void StorePublishedFrame(std::shared_ptr<const ConsumptionFrame> frame) {
        if (!frame)
            frame = std::make_shared<ConsumptionFrame>();
        consumptionFrame.store(std::move(frame), std::memory_order_release);
    }

    // Stage-3 post-unlock broadcast: advances consumptionFramePublishSeq and wakes all
    // waiters. Must be called AFTER releasing all producer authority locks.
    inline void NotifyFramePublished() {
        {
            std::lock_guard<std::mutex> lock(consumptionFrameWaitMutex);
            consumptionFramePublishSeq.fetch_add(1, std::memory_order_release);
        }
        consumptionFrameWaitCondition.notify_all();
    }

    inline void PublishFrame(std::shared_ptr<const ConsumptionFrame> frame) {
        StorePublishedFrame(std::move(frame));
        NotifyFramePublished();
    }

    // Multi-waiter safe frame publication wait.
    // Wakes all waiting consumers whenever NotifyFramePublished advances consumptionFramePublishSeq,
    // avoiding the auto-reset Win32 event wakeup loss with multiple waiters.
    inline bool WaitForPublishedFrame(uint64_t& lastObservedSeq, uint32_t timeoutMs) {
        if (!RuntimeWorkersRunning())
            return false;
        const uint64_t current = consumptionFramePublishSeq.load(std::memory_order_acquire);
        if (current != lastObservedSeq) {
            lastObservedSeq = current;
            return true;
        }
        if (timeoutMs == 0)
            return RuntimeWorkersRunning();

        constexpr auto kStopPollSlice = std::chrono::milliseconds(5);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        std::unique_lock<std::mutex> lock(consumptionFrameWaitMutex);
        while (RuntimeWorkersRunning()) {
            const uint64_t seq = consumptionFramePublishSeq.load(std::memory_order_acquire);
            if (seq != lastObservedSeq) {
                lastObservedSeq = seq;
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            const auto remaining = deadline - now;
            const auto slice = remaining < kStopPollSlice ? remaining : kStopPollSlice;
            consumptionFrameWaitCondition.wait_for(lock, slice, [&] {
                return !RuntimeWorkersRunning() ||
                    consumptionFramePublishSeq.load(std::memory_order_acquire) != lastObservedSeq;
            });
        }
        lastObservedSeq = consumptionFramePublishSeq.load(std::memory_order_acquire);
        return RuntimeWorkersRunning();
    }

    inline bool TryReadCachedLocalReloading(const c_entity& local, bool& outReloading) noexcept {
        const auto& sig = local.hero_skill_signals;
        if (!sig.reloadingKnown || sig.reloadingTick == 0)
            return false;
        if (static_cast<uint32_t>(GetTickCount() - sig.reloadingTick) > 500u)
            return false;
        outReloading = sig.reloading;
        return true;
    }

    struct ScopedConsumptionFrame {
        std::shared_ptr<const ConsumptionFrame> previous=consumerFrame;
        uint64_t publishSequence=0;
        ScopedConsumptionFrame() { consumerFrame=SnapshotFrameWithSeq(publishSequence); }
        ~ScopedConsumptionFrame() { consumerFrame=std::move(previous); }
        void Refresh() { consumerFrame=SnapshotFrameWithSeq(publishSequence); }
        const ConsumptionFrame& Get() const { return *consumerFrame; }
    };

    inline bool TrySnapshotViewMatrices(Matrix& view, Matrix& viewXor, uint64_t* sequence=nullptr) {
        if(consumerFrame) {
            const auto& frame=*consumerFrame;
            const bool fresh=RuntimeWorkersRunning() && IsViewMatrixSampleFresh(frame.cameraSample,GetTickCount64(),
                ProcessConnection::ConnectionEpoch(),ProcessConnection::IsConnected());
            view=fresh?frame.view:Matrix{};viewXor=fresh?frame.camera:Matrix{};
            if(sequence)*sequence=frame.cameraSample.publishSequence;
            return fresh;
        }
        std::lock_guard<std::mutex> lock(g_viewMatrixMutex);
        if (!RuntimeWorkersRunning() ||
            !IsViewMatrixSampleFresh(viewMatrixSampleState, GetTickCount64(),
                                     ProcessConnection::ConnectionEpoch(),
                                     ProcessConnection::IsConnected())) {
            view = {};
            viewXor = {};
            return false;
        }
        if(sequence)*sequence=viewMatrixSampleState.publishSequence;
        view = viewMatrix;
        viewXor = viewMatrix_xor;
        return true;
    }

    inline void SnapshotViewMatrices(Matrix& view, Matrix& viewXor) {
        TrySnapshotViewMatrices(view, viewXor);
    }

    inline bool TrySnapshotLiveViewMatrices(Matrix& view, Matrix& viewXor, uint64_t* sequence=nullptr) {
        {
            std::lock_guard<std::mutex> lock(g_viewMatrixMutex);
            if (RuntimeWorkersRunning() &&
                IsViewMatrixSampleFresh(viewMatrixSampleState, GetTickCount64(),
                                        ProcessConnection::ConnectionEpoch(),
                                        ProcessConnection::IsConnected())) {
                if (sequence) *sequence = viewMatrixSampleState.publishSequence;
                view = viewMatrix;
                viewXor = viewMatrix_xor;
                return true;
            }
        }
        return TrySnapshotViewMatrices(view, viewXor, sequence);
    }

    inline bool HasFreshViewMatrices() {
        if(consumerFrame)return RuntimeWorkersRunning() && IsViewMatrixSampleFresh(consumerFrame->cameraSample,
            GetTickCount64(),ProcessConnection::ConnectionEpoch(),ProcessConnection::IsConnected());
        std::lock_guard<std::mutex> lock(g_viewMatrixMutex);
        return RuntimeWorkersRunning() &&
            IsViewMatrixSampleFresh(viewMatrixSampleState, GetTickCount64(),
                                      ProcessConnection::ConnectionEpoch(),
                                      ProcessConnection::IsConnected());
    }

    inline bool HasFreshLiveViewMatrices() {
        {
            std::lock_guard<std::mutex> lock(g_viewMatrixMutex);
            if (RuntimeWorkersRunning() &&
                IsViewMatrixSampleFresh(viewMatrixSampleState, GetTickCount64(),
                                        ProcessConnection::ConnectionEpoch(),
                                        ProcessConnection::IsConnected()))
                return true;
        }
        return HasFreshViewMatrices();
    }

    inline Matrix SnapshotViewMatrix() {
        Matrix view{}, viewXor{};
        SnapshotViewMatrices(view, viewXor);
        return view;
    }

    inline Vector3 SnapshotCameraPosition() {
        Matrix view{}, viewXor{};
        SnapshotViewMatrices(view, viewXor);
        const auto camera = viewXor.get_location();
        return Vector3(camera.x, camera.y, camera.z);
    }

    inline c_entity SnapshotLocalEntity() {
        const auto frame=consumerFrame?consumerFrame:SnapshotFrame();
        return frame->local.HasUsableBody(GetTickCount(),EntitySceneGeneration())?frame->local:c_entity{};
    }

    inline bool TryCommitLocalEntity(const c_entity& entity,uint32_t now) {
        const bool observedDeath=entity.death_known && entity.is_dead && !entity.Alive && !entity.body_valid &&
            entity.roster_state==EntityRosterState::Dead && entity.death_sample_tick_ms &&
            uint32_t(now-entity.death_sample_tick_ms)<=100;
        if(!entity.address || !entity.actor_generation || !entity.body_authority_revision ||
            !GameData::IsKnownHeroId(entity.HeroID))return false;
        if(!observedDeath && (!entity.AngleBase || !entity.HasFreshLifeState(now) ||
            !c_entity::IsPlausibleSpatialAnchor(entity.pos) ||
            !EntityRosterPolicy::BodyUsable(entity.body_valid,entity.Alive,
                entity.roster_state==EntityRosterState::Fresh,entity.anchor_sample_tick_ms,now,
                entity.scene_generation,EntitySceneGeneration())))return false;
        std::lock_guard<std::mutex> lock(::g_mutex);
        // Death can update only the already verified local lifetime; it cannot select a player.
        if(observedDeath && (local_entity.address!=entity.address || local_entity.LinkParent!=entity.LinkParent ||
            local_entity.match_id!=entity.match_id || local_entity.actor_generation!=entity.actor_generation ||
            local_entity.connection_epoch!=entity.connection_epoch || local_entity.scene_generation!=entity.scene_generation))return false;
        std::lock_guard<std::mutex> registryLock(entityRegistryMonitor.mutex);
        std::lock_guard<std::mutex> bodyLock(entityBodyValidityMutex);
        const auto authority=entityBodyAuthorities.find(entity.address);
        if(!RuntimeWorkersRunning() || !ProcessConnection::IsConnected() ||
            ProcessConnection::ConnectionEpoch()!=entity.connection_epoch ||
            entity.scene_generation!=EntitySceneGeneration() || !entityRegistryMonitor.state.available ||
            authority==entityBodyAuthorities.end() || authority->second.alive!=entity.Alive ||
            authority->second.registry!=entityRegistryMonitor.state.snapshot.generation ||
            !EntityBodyEvidenceCurrentLocked({entity.address,entity.LinkParent,entity.HeroID,entity.match_id,entity.last_discovered_tick_ms},
                entity.scene_generation,now,entity.body_absence_revision) ||
            !EntityBodyAuthorityMatchesLocked({entity.address,entity.LinkParent,entity.HeroID,entity.match_id,entity.last_discovered_tick_ms},
                entity.actor_generation,entity.body_authority_revision,entity.connection_epoch,
                entity.scene_generation,entity.body_absence_revision))return false;
        const bool retainTeam=observedDeath && !entity.team_known && local_entity.team_known;
        const auto confirmedTeam=local_entity.team_key;
        local_entity=entity;
        if(retainTeam) { local_entity.team_known=true;local_entity.team_key=confirmedTeam; }
        if(!observedDeath)SDK->g_player_controller=entity.AngleBase;
        return true;
    }

    inline uint64_t SnapshotLocalHeroIdForStatus() {
        std::lock_guard<std::mutex> lock(::g_mutex);
        if (!RuntimeWorkersRunning() || !ProcessConnection::IsConnected())
            return 0;
        return local_entity.HeroIdForStatus(
            ProcessConnection::ConnectionEpoch(), EntitySceneGeneration());
    }

    inline uint64_t SnapshotLocalSkillBase() {
        return SnapshotLocalEntity().SkillBase;
    }

}
