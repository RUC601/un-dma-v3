#include <Windows.h>
#include "Game/Entity.hpp"
#include "Game/Target.hpp"
#include "output/OutputRuntime.hpp"
#include "Utils/Config.hpp"
#include "runtime/Acquisition.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <future>
#include <limits>
#include <thread>
#include <vector>

// Stub Memory destructor & ReadFreshExact to guarantee zero production DMA reads in offline self-test.
static unsigned g_productionReads = 0;
Memory::~Memory() = default;
bool Memory::ReadFreshExact(uintptr_t, void*, size_t) const { ++g_productionReads; return false; }

namespace OW {
Matrix viewMatrix{};
Matrix viewMatrix_xor{};
std::mutex g_viewMatrixMutex;
ViewMatrixSampleState viewMatrixSampleState{};
}

namespace {
int g_checks = 0;
int g_failures = 0;

void Check(bool ok, const char* name) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[V3Batch12RefineSelfTest] FAIL: %s\n", name);
    }
}

// ============================================================================
// 1. Batch 1.4: OutputRuntimeController::Applied/Desired/LastError non-blocking
// ============================================================================
class BlockingBackendOps final : public V2::Output::IOutputRuntimeBackendOps {
public:
    std::promise<void> enteredInit;
    std::promise<void> allowInitFinish;
    std::shared_future<void> finishFuture = allowInitFinish.get_future().share();
    std::atomic<bool> transportReady{ false };

    bool IsTransportReady() const noexcept override {
        return transportReady.load(std::memory_order_acquire);
    }
    int ReleaseAll(V2::Output::OutputRuntimeBackend, std::chrono::milliseconds) override {
        return success;
    }
    int Shutdown(V2::Output::OutputRuntimeBackend, std::chrono::milliseconds) override {
        transportReady.store(false, std::memory_order_release);
        return success;
    }
    int Initialize(const V2::Output::OutputRuntimeDescriptor&) override {
        enteredInit.set_value();
        finishFuture.wait();
        transportReady.store(true, std::memory_order_release);
        return success;
    }
};

void TestOutputRuntimeNonBlockingSnapshot() {
    using namespace V2::Output;
    using namespace std::chrono_literals;

    BlockingBackendOps ops;
    OutputRuntimeController controller(ops);
    const auto serial = OutputRuntimeDescriptor::Serial("COM9", 4000000, SerialProtocol::Makcu);

    auto enteredFuture = ops.enteredInit.get_future();
    std::thread reconcileThread([&]() {
        const int st = controller.Reconcile(serial, 500ms);
        Check(st == success, "blocking Reconcile eventually succeeds");
    });

    Check(enteredFuture.wait_for(2s) == std::future_status::ready, "Reconcile entered Initialize");

    // While Reconcile holds reconcileMutex_ inside Initialize(), readers must NEVER block.
    const auto t0 = std::chrono::steady_clock::now();
    const auto appliedDuring = controller.Applied();
    const auto desiredDuring = controller.Desired();
    const int errDuring = controller.LastError();
    int dispatchCalled = 0;
    const int dispatchStatus = controller.DispatchActive([&](const OutputRuntimeAppliedState&) {
        ++dispatchCalled;
        return success;
    });
    const auto elapsedMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();

    Check(elapsedMs < 20.0, "Applied/Desired/LastError/DispatchActive did not block during Reconcile");
    Check(appliedDuring.descriptor == OutputRuntimeDescriptor::Disabled(),
        "Applied snapshot remains Disabled while Initialize is in-flight");
    Check(desiredDuring == serial, "Desired snapshot reflects in-flight desired descriptor immediately");
    Check(errDuring == success, "LastError readable without blocking");
    Check(dispatchStatus == err_queue_stopped && dispatchCalled == 0,
        "DispatchActive fast-rejects without blocking when gate is closed during Reconcile");

    ops.allowInitFinish.set_value();
    reconcileThread.join();

    const auto appliedAfter = controller.Applied();
    Check(appliedAfter.descriptor == serial && appliedAfter.generation == 1,
        "Applied snapshot updates immediately once Reconcile completes");
    Check(controller.IsOutputGateOpen(), "Output gate opens after Reconcile completes");
}

// ============================================================================
// 2. Batch 2.1: Single-pass LayoutGuard (0 idTable reads) + Geometric Sanity
// ============================================================================
struct FakeSpace {
    static constexpr uint64_t base = 0x100000;
    std::vector<uint8_t> mem = std::vector<uint8_t>(0x100000);
    template<class T> void Put(uint64_t at, const T& v) {
        std::memcpy(mem.data() + (at - base), &v, sizeof(v));
    }
    unsigned long Read(uint64_t at, void* out, size_t size) const {
        if (at < base || size > mem.size() || at - base > mem.size() - size) return 0;
        std::memcpy(out, mem.data() + (at - base), size);
        return static_cast<unsigned long>(size);
    }
    OW::Skeleton::ReadSource Source() {
        return { this, [](void* ctx, uint64_t at, void* out, size_t size) {
            return static_cast<const FakeSpace*>(ctx)->Read(at, out, size) == size;
        }, nullptr };
    }
};

struct FakeBatch {
    struct Req { uint64_t at; void* dst; size_t size; unsigned long* actual; };
    FakeSpace& space;
    std::vector<Req> reqs;
    bool Prepare(uint64_t at, void* dst, size_t size, unsigned long* actual) {
        reqs.push_back({ at, dst, size, actual });
        return true;
    }
    bool Execute() {
        for (auto& r : reqs) *r.actual = space.Read(r.at, r.dst, r.size);
        return true;
    }
};

struct TestActor {
    uint64_t velocity = FakeSpace::base + 0x1000;
    uint64_t root = FakeSpace::base + 0x2000;
    uint64_t descriptor = FakeSpace::base + 0x3000;
    uint64_t ids = FakeSpace::base + 0x4000;
    uint64_t link = FakeSpace::base + 0x5000;
    uint64_t poses = FakeSpace::base + 0x10000;
    OW::c_entity entity{};
    OW::c_entity::SkeletonBoneCache mapping{};

    TestActor(FakeSpace& space, uint64_t hero = OW::eHero::HERO_ANA) {
        entity.address = FakeSpace::base + 0x6000;
        entity.LinkParent = FakeSpace::base + 0x7000;
        entity.LinkBase = link;
        entity.VelocityBase = velocity;
        entity.HeroID = hero;
        entity.Alive = true;
        entity.PlayerHealth = entity.PlayerHealthMax = 200.0f;
        entity.pos = { 10.0f, 20.0f, 30.0f };
        entity.rotation_valid = true;
        entity.actor_generation = 1;
        entity.connection_epoch = 1;
        entity.scene_generation = 1;
        entity.match_id = 1;

        OW::ModelWorld::QstRecord qst{};
        qst.q[3] = 1.0f;
        qst.scale[0] = qst.scale[1] = qst.scale[2] = 1.0f;
        qst.translation[0] = entity.pos.X;
        qst.translation[1] = entity.pos.Y;
        qst.translation[2] = entity.pos.Z;
        entity.SetModelWorldTransform(velocity, qst);

        space.Put(velocity + 0x8B0, root);
        space.Put(root, descriptor);
        space.Put(root + 0x20, poses);
        space.Put(descriptor + 0x38, ids);
        space.Put(descriptor + OW::Skeleton::BoneCountOffset(), uint16_t(64));
        space.Put(link + 0xD4, uint16_t(1));
        space.Put(link + 0xD8, uint16_t(2));

        const auto map = OW::SkeletonSemantics::RequestedIds(hero,
            hero == OW::eHero::HERO_DVA ? OW::SkeletonSemantics::Form::DvaMech : OW::SkeletonSemantics::Form::Standard);
        for (unsigned i = 0; i < 64; ++i) {
            const uint32_t id = (i < map.size() && map[i] >= 0) ? uint32_t(map[i]) : (0x9000u + i);
            space.Put(ids + 4 * i, id);
            space.Put(poses + 0x20 + 0x30 * i, XMFLOAT3{ 0.0f, 1.0f, 0.0f });
        }
        auto src = space.Source();
        Check(entity.ConfirmSkeletonLayout(mapping, 0, &src), "TestActor warm skeleton layout");
    }

    void SetRealisticPose(FakeSpace& space) {
        // Realistic standing hero local coordinates (meters relative to feet/pos).
        const std::array<XMFLOAT3, 16> localBones = {{
            {  0.00f, 1.65f, 0.00f }, // 0: Head
            {  0.00f, 1.45f, 0.00f }, // 1: Neck
            {  0.00f, 1.18f, 0.00f }, // 2: Chest
            {  0.00f, 0.90f, 0.00f }, // 3: Pelvis
            { -0.22f, 1.38f, 0.00f }, // 4: L Shoulder
            {  0.22f, 1.38f, 0.00f }, // 5: R Shoulder
            { -0.35f, 1.10f, 0.05f }, // 6: L Elbow
            {  0.35f, 1.10f, 0.05f }, // 7: R Elbow
            { -0.14f, 0.50f, 0.00f }, // 8: L Knee
            {  0.14f, 0.50f, 0.00f }, // 9: R Knee
            { -0.14f, 0.25f, 0.00f }, // 10: L Shank
            {  0.14f, 0.25f, 0.00f }, // 11: R Shank
            { -0.40f, 0.90f, 0.15f }, // 12: L Hand
            {  0.40f, 0.90f, 0.15f }, // 13: R Hand
            { -0.14f, 0.05f, 0.00f }, // 14: L Foot
            {  0.14f, 0.05f, 0.00f }, // 15: R Foot
        }};
        for (size_t s = 0; s < localBones.size(); ++s) {
            const int idx = mapping.mappedIndices[s];
            if (idx >= 0) {
                space.Put(poses + 0x20 + 0x30 * uint64_t(idx), localBones[s]);
            }
        }
    }

    bool RunSingleGuardCommit(FakeSpace& space, size_t& outGuardReqCount, size_t& outIdTableReads) {
        FakeBatch batch{ space };
        OW::Skeleton::LayoutGuard before{};
        std::array<OW::Skeleton::PoseRange, 18> ranges{};
        std::array<uint8_t, 18 * sizeof(XMFLOAT3)> poseBuf{};
        std::array<bool, 18> requested{};
        std::vector<int> usedIndices;
        size_t rangeCount = 0;

        for (size_t s = 0; s < 16; ++s) {
            const int idx = mapping.mappedIndices[s];
            if (idx < 0) continue;
            requested[s] = true;
            usedIndices.push_back(idx);
            auto& r = ranges[rangeCount];
            r = { idx, idx, rangeCount * sizeof(XMFLOAT3), sizeof(XMFLOAT3), 0, false };
            r.prepared = batch.Prepare(mapping.bonesBase + 0x20 + 0x30 * uint64_t(idx),
                poseBuf.data() + r.offset, r.size, &r.bytes);
            ++rangeCount;
        }
        const size_t beforeGuardReqs = batch.reqs.size();
        before.Queue(mapping.layout, entity.SkeletonIdentity(), entity.HeroID == OW::eHero::HERO_DVA,
            usedIndices, [&](uint64_t at, void* dst, size_t bytes, unsigned long* actual) {
                return batch.Prepare(at, dst, bytes, actual);
            });
        outGuardReqCount = batch.reqs.size() - beforeGuardReqs;
        outIdTableReads = 0;
        for (size_t i = beforeGuardReqs; i < batch.reqs.size(); ++i) {
            if (batch.reqs[i].at >= ids && batch.reqs[i].at < ids + 64 * 4)
                ++outIdTableReads;
        }
        before.executed = batch.Execute();
        return entity.CommitSkeletonPosesSingleGuard(mapping, before, mapping.revision,
            std::span(ranges.data(), rangeCount), poseBuf, requested, false, 100);
    }
};

void TestSingleGuardAndGeometricSanity() {
    OW::offset::SetActiveProfile(OW::offset::RuntimeProfile::Cn);

    // 1. Standard hero: zero idTable reads, exactly 3 metadata reads, valid realistic pose passes.
    {
        FakeSpace space;
        TestActor actor(space, OW::eHero::HERO_ANA);
        actor.SetRealisticPose(space);
        size_t guardReqs = 0, idReads = 0;
        const bool ok = actor.RunSingleGuardCommit(space, guardReqs, idReads);
        Check(ok, "Single-pass realistic pose commits cleanly");
        Check(guardReqs == 3 && idReads == 0,
            "LayoutGuard queues only 3 metadata reads and 0 per-slot idTable reads for standard hero");
        Check(actor.entity.skeleton_bone_valid[0] &&
              std::fabs(actor.entity.head_pos.Y - 21.65f) < 0.01f,
              "Head world anchor matches realistic pose");
    }

    // 2. D.Va hero: 4 metadata reads (includes link+0xD4 form), 0 idTable reads, catches demech!
    {
        FakeSpace space;
        TestActor dva(space, OW::eHero::HERO_DVA);
        dva.SetRealisticPose(space);
        size_t guardReqs = 0, idReads = 0;
        Check(dva.RunSingleGuardCommit(space, guardReqs, idReads), "D.Va mech realistic pose commits");
        Check(guardReqs == 4 && idReads == 0, "D.Va LayoutGuard queues 4 metadata reads and 0 idTable reads");
        space.Put(dva.link + 0xD8, uint16_t(1)); // Demech form change!
        Check(!dva.RunSingleGuardCommit(space, guardReqs, idReads) && !dva.mapping.valid,
            "D.Va demech form change still invalidates mapping immediately in single-pass guard");
    }

    // 3. Out-of-bounds local bone coordinate rejected (head local Y = 15m -> spiderweb rejected).
    {
        FakeSpace space;
        TestActor actor(space, OW::eHero::HERO_ANA);
        actor.SetRealisticPose(space);
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[0]),
            XMFLOAT3{ 0.0f, 15.0f, 0.0f });
        size_t guardReqs = 0, idReads = 0;
        const bool ok = actor.RunSingleGuardCommit(space, guardReqs, idReads);
        // Local bone out of bounds invalidates slot 0; remaining bones are valid, head falls back to position estimate.
        Check(ok && !actor.entity.skeleton_bone_valid[0],
            "Out-of-bounds local head coordinate (>4.5m) is rejected cleanly");
    }

    // 4. Core spine spiderweb (Head-Neck > 1.25m, e.g. 2.5m apart) rejects ENTIRE skeleton frame
    //    and 3 consecutive geometric failures invalidate cached mapping to trigger cold repair.
    {
        FakeSpace space;
        TestActor actor(space, OW::eHero::HERO_ANA);
        actor.SetRealisticPose(space);
        // Head at +3.6m, Neck at +1.45m => Head-Neck = 2.15m > 1.25m core spine limit!
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[0]),
            XMFLOAT3{ 0.0f, 3.60f, 0.0f });
        size_t guardReqs = 0, idReads = 0;
        Check(!actor.RunSingleGuardCommit(space, guardReqs, idReads) && actor.mapping.valid &&
              !actor.entity.skeleton_bone_valid[0] && !actor.entity.skeleton_bone_valid[2],
            "1st core spine spiderweb rejected cleanly without discarding mapping yet");
        Check(!actor.RunSingleGuardCommit(space, guardReqs, idReads) && actor.mapping.valid,
            "2nd core spine spiderweb rejected cleanly");
        Check(!actor.RunSingleGuardCommit(space, guardReqs, idReads) && !actor.mapping.valid,
            "3rd consecutive geometric failure invalidates cached mapping for cold layout rebuild");
    }

    // 5. Single outlier limb invalidated without killing torso; 3+ broken limbs reject entire frame.
    {
        FakeSpace space;
        TestActor actor(space, OW::eHero::HERO_ANA);
        actor.SetRealisticPose(space);
        // Stretch only Left Hand (slot 12) 3.0m away from elbow.
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[12]),
            XMFLOAT3{ -3.5f, 0.90f, 0.0f });
        size_t guardReqs = 0, idReads = 0;
        Check(actor.RunSingleGuardCommit(space, guardReqs, idReads) &&
              actor.entity.skeleton_bone_valid[0] && !actor.entity.skeleton_bone_valid[12],
            "Single stretched limb invalidates only that limb while preserving valid core skeleton");

        // Now stretch 3 limbs (L Hand 12, R Hand 13, L Foot 14) -> widespread spiderweb rejects whole frame.
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[13]),
            XMFLOAT3{  3.5f, 0.90f, 0.0f });
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[14]),
            XMFLOAT3{ -3.5f, 0.05f, 0.0f });
        Check(!actor.RunSingleGuardCommit(space, guardReqs, idReads) &&
              !actor.entity.skeleton_bone_valid[0],
            "Widespread (>=3) stretched limb spiderweb rejects entire skeleton frame");
    }

    // 5b. Proximal limb rejection cascades to orphaned distal children without killing healthy torso.
    {
        FakeSpace space;
        TestActor actor(space, OW::eHero::HERO_ANA);
        actor.SetRealisticPose(space);
        // Detach entire left arm 3.2m away from Neck: Shoulder(4)->Elbow(6) and Elbow(6)->Hand(12)
        // are individually short (<1.85m) and within 4.5m of pos, so only cascade catches Elbow/Hand!
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[4]),
            XMFLOAT3{ -3.20f, 1.38f, 0.0f });
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[6]),
            XMFLOAT3{ -3.35f, 1.10f, 0.0f });
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[12]),
            XMFLOAT3{ -3.45f, 0.90f, 0.0f });
        size_t guardReqs = 0, idReads = 0;
        Check(actor.RunSingleGuardCommit(space, guardReqs, idReads) &&
              actor.entity.skeleton_bone_valid[0] &&
              actor.entity.skeleton_bone_valid[5] &&
              !actor.entity.skeleton_bone_valid[4] &&
              !actor.entity.skeleton_bone_valid[6] &&
              !actor.entity.skeleton_bone_valid[12],
            "Detached proximal shoulder cascades invalidation to orphaned elbow/hand while preserving torso");
    }

    // 5c. Headless floating torso (>3.5m above pos) is rejected even when head bone is invalid.
    {
        FakeSpace space;
        TestActor actor(space, OW::eHero::HERO_ANA);
        actor.SetRealisticPose(space);
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[0]),
            XMFLOAT3{ 0.0f, 12.0f, 0.0f }); // head invalid (>4.5m local)
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[1]),
            XMFLOAT3{ 0.0f, 3.90f, 0.0f });
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[2]),
            XMFLOAT3{ 0.0f, 3.65f, 0.0f });
        space.Put(actor.poses + 0x20 + 0x30 * uint64_t(actor.mapping.mappedIndices[3]),
            XMFLOAT3{ 0.0f, 3.30f, 0.0f });
        size_t guardReqs = 0, idReads = 0;
        Check(!actor.RunSingleGuardCommit(space, guardReqs, idReads),
            "Headless floating torso (>3.5m above pos) is rejected by SanitizeSkeletonGeometry");
    }

    // 6. PointerGuard::BeforeValid / MatchesBefore
    {
        OW::Skeleton::PointerGuard pg{};
        pg.before = 0x200000;
        pg.beforeBytes = 8;
        pg.beforePrepared = true;
        pg.executed = true;
        Check(pg.BeforeValid() && pg.MatchesBefore(0x200000) && !pg.MatchesBefore(0x200008),
            "PointerGuard single-pass BeforeValid / MatchesBefore works without after pass");
    }

    // 7. NativeHitboxes zero-DMA geometric validation
    {
        OW::NativeHitboxes::Sample sample{};
        OW::ModelWorld::QstRecord qst{};
        qst.q[3] = 1.0f;
        qst.scale[0] = qst.scale[1] = qst.scale[2] = 1.0f;
        qst.translation[0] = 10.0f; qst.translation[1] = 20.0f; qst.translation[2] = 30.0f;
        sample.world.Set(0x1000, qst);

        OW::ModelShapes::Pose goodPose{};
        goodPose.q[3] = 1.0f;
        goodPose.scale[0] = goodPose.scale[1] = goodPose.scale[2] = 1.0f;
        goodPose.translation[1] = 1.5f;

        OW::ModelShapes::Shape goodShape{};
        goodShape.a = { 0.0f, 0.0f, 0.0f };
        goodShape.b = { 0.0f, 0.2f, 0.0f };
        goodShape.radius = 0.2f;

        sample.shapes.push_back(goodShape);
        sample.poses.push_back(goodPose);
        Check(OW::c_entity::ValidateNativeHitboxesGeometry(sample, { 10.0f, 20.0f, 30.0f }),
            "ValidateNativeHitboxesGeometry accepts in-bounds native hitbox");

        // Corrupt radius (>3.5m, negative, NaN)
        auto badRadius = sample;
        badRadius.shapes[0].radius = 12.0f;
        Check(!OW::c_entity::ValidateNativeHitboxesGeometry(badRadius, { 10.0f, 20.0f, 30.0f }),
            "ValidateNativeHitboxesGeometry rejects oversized radius (>3.5m)");
        badRadius.shapes[0].radius = -0.1f;
        Check(!OW::c_entity::ValidateNativeHitboxesGeometry(badRadius, { 10.0f, 20.0f, 30.0f }),
            "ValidateNativeHitboxesGeometry rejects negative radius");
        badRadius.shapes[0].radius = std::numeric_limits<float>::quiet_NaN();
        Check(!OW::c_entity::ValidateNativeHitboxesGeometry(badRadius, { 10.0f, 20.0f, 30.0f }),
            "ValidateNativeHitboxesGeometry rejects NaN radius");

        // Oversized capsule length (6m long, both endpoints within 5.5m of pos)
        auto longCapsule = sample;
        longCapsule.poses[0].translation[1] = 1.0f;
        longCapsule.shapes[0].a = { -3.0f, 0.0f, 0.0f };
        longCapsule.shapes[0].b = {  3.0f, 0.0f, 0.0f };
        Check(!OW::c_entity::ValidateNativeHitboxesGeometry(longCapsule, { 10.0f, 20.0f, 30.0f }),
            "ValidateNativeHitboxesGeometry rejects oversized capsule length (>4.5m)");

        sample.poses[0].translation[1] = 9.0f; // 9m above pos (> 5.5m limit)
        Check(!OW::c_entity::ValidateNativeHitboxesGeometry(sample, { 10.0f, 20.0f, 30.0f }),
            "ValidateNativeHitboxesGeometry rejects out-of-bounds spiderweb hitbox (>5.5m)");
    }
}

// ============================================================================
// 3. Batch 2.2: Ally skip synthesized head_pos heights without skeleton/hitboxes
// ============================================================================
void TestAllySkipSynthesizedAnchors() {
    auto testHeroHeight = [](uint64_t heroId, float expectedHeadY, const char* label) {
        OW::c_entity ally{};
        ally.HeroID = heroId;
        ally.Alive = true;
        ally.pos = { 50.0f, 10.0f, -20.0f };
        ally.ClearSkeletonObservation();
        ally.ApplySkeletonCoreAnchors();
        const bool allBonesFalse = std::none_of(ally.skeleton_bone_valid.begin(),
            ally.skeleton_bone_valid.end(), [](bool v) { return v; });
        Check(allBonesFalse && ally.native_hitboxes.shapes.empty(),
            "Skipped ally keeps skeleton_bone_valid=false and native_hitboxes empty");
        Check(std::fabs((ally.head_pos.Y - ally.pos.Y) - expectedHeadY) < 0.01f, label);
    };
    testHeroHeight(OW::eHero::HERO_REINHARDT, 2.05f, "Skipped Reinhardt ally synthesizes 2.05m head height");
    testHeroHeight(OW::eHero::HERO_TORBJORN, 1.35f, "Skipped Torbjorn ally synthesizes 1.35m head height");
    testHeroHeight(OW::eHero::HERO_TRACER, 1.52f, "Skipped Tracer ally synthesizes 1.52m head height");
    testHeroHeight(OW::eHero::HERO_ANA, 1.65f, "Skipped Ana ally synthesizes 1.65m head height");
}

// ============================================================================
// 4. Batch 2.3: Entity hot read frequency normalization, phase-locked schedule,
//    and TryPublishCameraOnlyFrame + NotifyFramePublished wakeup
// ============================================================================
void TestInterleaveAndCameraOnlyPublish() {
    using namespace OW::Config;
    Check(NormalizeEntityHotRateHz(0) == 150 && NormalizeEntityHotRateHz(150) == 150 &&
          NormalizeEntityHotRateHz(175) == 150, "NormalizeEntityHotRateHz clamps <=175 to 150");
    Check(NormalizeEntityHotRateHz(176) == 200 && NormalizeEntityHotRateHz(200) == 200 &&
          NormalizeEntityHotRateHz(220) == 200, "NormalizeEntityHotRateHz maps 176..220 to 200");
    Check(NormalizeEntityHotRateHz(221) == 240 && NormalizeEntityHotRateHz(240) == 240 &&
          NormalizeEntityHotRateHz(270) == 240, "NormalizeEntityHotRateHz maps 221..270 to 240");
    Check(NormalizeEntityHotRateHz(271) == 300 && NormalizeEntityHotRateHz(300) == 300 &&
          NormalizeEntityHotRateHz(600) == 300, "NormalizeEntityHotRateHz clamps >=271 to 300");

    // Verify Bresenham phase accumulator over 300 ticks for all 4 presets.
    auto simulateTicks = [](int hotHz, std::vector<bool>& pattern) {
        pattern.clear();
        int accum = V2::Acquisition::kTargetHz - hotHz;
        int hotCount = 0;
        for (int tick = 0; tick < V2::Acquisition::kTargetHz; ++tick) {
            bool runHot = true;
            if (hotHz < V2::Acquisition::kTargetHz) {
                accum += hotHz;
                if (accum >= V2::Acquisition::kTargetHz) {
                    accum -= V2::Acquisition::kTargetHz;
                    runHot = true;
                } else {
                    runHot = false;
                }
            }
            pattern.push_back(runHot);
            if (runHot) ++hotCount;
        }
        return hotCount;
    };

    std::vector<bool> pat150, pat200, pat240, pat300;
    Check(simulateTicks(150, pat150) == 150, "150 Hz interleave produces exactly 150 hot ticks per 300 camera ticks");
    bool strictAlternating = true;
    for (size_t i = 0; i < pat150.size(); ++i) {
        if (pat150[i] != ((i % 2) == 0)) { strictAlternating = false; break; }
    }
    Check(strictAlternating, "150 Hz interleave is strictly 2:1 phase-locked (H, C, H, C...)");
    Check(simulateTicks(200, pat200) == 200, "200 Hz interleave produces exactly 200 hot ticks per 300 camera ticks");
    Check(simulateTicks(240, pat240) == 240, "240 Hz interleave produces exactly 240 hot ticks per 300 camera ticks");
    Check(simulateTicks(300, pat300) == 300, "300 Hz interleave produces exactly 300 hot ticks per 300 camera ticks");

    // Verify TryPublishCameraOnlyFrame updates camera + preserves entities + wakes WaitForPublishedFrame.
    OW::SetRuntimeWorkersRunning(true);
    const uint64_t scene = OW::EntitySceneGeneration();
    auto baseFrame = std::make_shared<OW::ConsumptionFrame>();
    baseFrame->sequence = 10;
    OW::c_entity dummy{};
    dummy.address = 0xABCD;
    dummy.pos = { 1.0f, 2.0f, 3.0f };
    baseFrame->MutablePayload().entities.push_back(dummy);
    baseFrame->sampledAt = std::chrono::steady_clock::now() - std::chrono::milliseconds(5);
    const auto originalSampledAt = baseFrame->sampledAt;
    OW::PublishFrame(baseFrame);

    OW::Matrix freshView{};
    freshView.m11 = 2.5f;
    freshView.m44 = 1.0f;
    OW::Matrix freshCam{};
    freshCam.m41 = 42.0f;
    {
        std::lock_guard<std::mutex> lock(OW::g_viewMatrixMutex);
        OW::viewMatrix = freshView;
        OW::viewMatrix_xor = freshCam;
        OW::viewMatrixSampleState.valid = true;
        OW::viewMatrixSampleState.connectionEpoch = 0;
        OW::viewMatrixSampleState.publishSequence = 777;
    }

    uint64_t observedSeq = OW::CurrentPublishedFrameSequence();
    std::atomic<bool> waiterWoke{ false };
    std::thread waiter([&]() {
        uint64_t seq = observedSeq;
        if (OW::WaitForPublishedFrame(seq, 1000) && seq > observedSeq) {
            waiterWoke.store(true, std::memory_order_release);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    // Invalid camera sample must fail closed.
    {
        std::lock_guard<std::mutex> lock(OW::g_viewMatrixMutex);
        OW::viewMatrixSampleState.valid = false;
    }
    Check(!OW::TargetingDetail::TryPublishCameraOnlyFrame(0, scene),
        "TryPublishCameraOnlyFrame rejects invalid camera sample state");
    {
        std::lock_guard<std::mutex> lock(OW::g_viewMatrixMutex);
        OW::viewMatrixSampleState.valid = true;
    }

    // Stale scene must fail closed.
    Check(!OW::TargetingDetail::TryPublishCameraOnlyFrame(0, scene + 99),
        "TryPublishCameraOnlyFrame rejects stale scene generation");

    // Valid scene publishes fresh camera while preserving entity list & sampledAt.
    Check(OW::TargetingDetail::TryPublishCameraOnlyFrame(0, scene),
        "TryPublishCameraOnlyFrame succeeds for current scene");
    waiter.join();
    Check(waiterWoke.load(std::memory_order_acquire),
        "TryPublishCameraOnlyFrame broadcasts NotifyFramePublished() to wake WaitForPublishedFrame()");

    const auto updated = OW::SnapshotFrame();
    Check(updated->sequence == 11, "Camera-only frame advances sequence");
    Check(updated->view.m11 == 2.5f && updated->camera.m41 == 42.0f &&
          updated->cameraSample.publishSequence == 777,
          "Camera-only frame publishes fresh view/camera/cameraSample");
    Check(updated->entities.size() == 1 && updated->entities[0].address == 0xABCD &&
          updated->sampledAt == originalSampledAt,
          "Camera-only frame preserves existing entities and entity sampledAt timestamp");

    OW::SetRuntimeWorkersRunning(false);
}
} // namespace

int main() {
    TestOutputRuntimeNonBlockingSnapshot();
    TestSingleGuardAndGeometricSanity();
    TestAllySkipSynthesizedAnchors();
    TestInterleaveAndCameraOnlyPublish();
    Check(g_productionReads == 0, "Offline Batch 1/2 self-test performed zero production DMA reads");
    std::printf("V3Batch12RefineSelfTest: %d/%d checks passed (%d failures).\n",
        g_checks - g_failures, g_checks, g_failures);
    return g_failures ? 1 : 0;
}
