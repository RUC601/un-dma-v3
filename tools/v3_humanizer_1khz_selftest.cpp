#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "Features/humanizer/AbCurvesAbi.hpp"
#include "Features/humanizer/AbCurvesFullBackend.hpp"
#include "Features/humanizer/AbCurvesLoader.hpp"
#include "Features/humanizer/HumanizerConfig.hpp"
#include "Features/humanizer/HumanizerRuntime.hpp"
#include "Features/humanizer/RawInputTextureCalibrator.hpp"
#include "Features/aim/tactical/PostKillInertiaController.hpp"
#include "config/HumanizerTacticalConfig.hpp"
#include "Game/AimStartLimiter.hpp"
#include "Utils/Config.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_passCount = 0;
int g_failCount = 0;

void Check(bool cond, const char* expr, int line)
{
    if (cond) {
        ++g_passCount;
    } else {
        ++g_failCount;
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
    }
}

#define CHECK(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

void TestAbiAndMissingDllFallback()
{
    using namespace OW::Humanizer;

    CHECK(Abi::kRendererProfileSampleCount == 256u);
    CHECK(Abi::kRawHistorySampleCount == 164u);
    CHECK(Abi::kPreparedHistorySampleCount == 160u);
    CHECK(std::fabs(Abi::kCommonRadiansPerCount - 0.0003509487083280618) < 1e-15);

    AbCurvesFullBackend backend;
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    settings.commitmentMs = Abi::kCommitment16Ms;
    settings.dllPathOverride = "Z:\\definitely_missing_dir_12345\\abcurves.dll";
    settings.profilesDirectory = "Z:\\definitely_missing_dir_12345\\profiles";

    const bool ready = backend.Initialize(settings);
    CHECK(!ready);
    CHECK(!backend.IsDllLoaded());
    CHECK(backend.IsFallbackToTraditional());
    CHECK(!backend.IsReadyForExecution());

    int dx = 99, dy = 99;
    bool emit = true;
    const bool stepped = backend.StepMicroTick(dx, dy, emit);
    CHECK(!stepped);
    CHECK(dx == 0 && dy == 0 && !emit);

    const auto status = backend.GetStatus();
    CHECK(!status.dllLoaded);
    CHECK(status.fallbackToTraditional);
    CHECK(!status.statusMessage.empty());

    // Lazy init guard: SyncFromConfig(false) while Traditional mode (0) is selected MUST NOT eagerly load DLL
    {
        HumanizerRuntime lazyRt;
        OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionOff);
        CHECK(!lazyRt.SyncFromConfig(false));
        CHECK(!lazyRt.Backend().IsDllLoaded());
        CHECK(OW::Config::humanizerFallbackToTraditional.load(std::memory_order_acquire));
    }

    // Runtime facade fallback sync with OW::Config
    OW::Config::humanizerDllPathOverride = settings.dllPathOverride;
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionAbCurvesContinuous);
    auto& rt = ActiveHumanizerRuntime();
    rt.Backend().SetMockModeForTesting(false);
    const bool rtReady = rt.SyncFromConfig(true);
    CHECK(!rtReady);
    CHECK(OW::Config::IsHumanizerSelected());
    CHECK(OW::Config::humanizerFallbackToTraditional.load(std::memory_order_acquire));
    CHECK(!OW::Config::IsHumanizerMotionActive());

    // Reset global override
    OW::Config::humanizerDllPathOverride.clear();
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionOff);
}

void TestLockFreeMacroToMicroHandoff()
{
    using namespace OW::Humanizer;

    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    CHECK(backend.Initialize(settings));
    CHECK(backend.IsMockModeActive());
    CHECK(!backend.IsFallbackToTraditional());

    constexpr std::uint64_t kProducerUpdates = 600u;
    constexpr std::uint64_t kConsumerTicks = 2000u;
    std::atomic<bool> start{ false };
    std::atomic<bool> firstPublished{ false };
    std::atomic<bool> boundsOk{ true };
    std::atomic<std::uint64_t> emittedCount{ 0u };

    std::thread producer([&]() {
        while (!start.load(std::memory_order_acquire)) {}
        for (std::uint64_t seq = 1u; seq <= kProducerUpdates; ++seq) {
            HumanizerMacroCommand cmd{};
            cmd.commandSeq = seq;
            cmd.targetKey = 0x1001u;
            cmd.hasTarget = true;
            cmd.insideHitboxStop = false;
            cmd.targetDeltaCountsX = 40.0f + static_cast<float>(seq % 15u);
            cmd.targetDeltaCountsY = -12.0f + static_cast<float>(seq % 7u);
            cmd.yawCountsPerRadian = 1200.0f;
            cmd.pitchCountsPerRadian = 1200.0f;
            cmd.intentGain = 1.0f;
            cmd.reversalEaseScale = 1.0f;
            cmd.taskMode = HumanizerTaskMode::Continuous;
            backend.UpdateMacroCommand(cmd);
            if (seq == 1u)
                firstPublished.store(true, std::memory_order_release);
            if ((seq % 20u) == 0u)
                std::this_thread::yield();
        }
    });

    std::thread consumer([&]() {
        while (!firstPublished.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (std::uint64_t t = 0u; t < kConsumerTicks; ++t) {
            int dx = 0, dy = 0;
            bool emit = false;
            if (backend.StepMicroTick(dx, dy, emit)) {
                if (std::abs(dx) > 127 || std::abs(dy) > 127)
                    boundsOk.store(false, std::memory_order_relaxed);
                if (emit)
                    emittedCount.fetch_add(1u, std::memory_order_relaxed);
            }
            if ((t % 64u) == 0u)
                std::this_thread::yield();
        }
    });

    start.store(true, std::memory_order_release);
    producer.join();
    consumer.join();

    const auto status = backend.GetStatus();
    CHECK(boundsOk.load());
    CHECK(status.macroUpdatesReceived == kProducerUpdates);
    CHECK(status.microTicksExecuted == kConsumerTicks);
    CHECK(emittedCount.load() > 0u);
    CHECK(status.packetsEmitted == emittedCount.load());
}

void TestSoftFadeVsHardReset()
{
    using namespace OW::Humanizer;

    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    CHECK(backend.Initialize(settings));

    // Phase 1: Build real GRU momentum toward target (180, -90).
    HumanizerMacroCommand moveCmd{};
    moveCmd.commandSeq = 1u;
    moveCmd.targetKey = 0x2002u;
    moveCmd.hasTarget = true;
    moveCmd.insideHitboxStop = false;
    moveCmd.targetDeltaCountsX = 180.0f;
    moveCmd.targetDeltaCountsY = -90.0f;
    moveCmd.yawCountsPerRadian = 1200.0f;
    moveCmd.pitchCountsPerRadian = 1200.0f;
    moveCmd.intentGain = 1.0f;
    moveCmd.reversalEaseScale = 1.0f;
    backend.UpdateMacroCommand(moveCmd);

    int totalMoveX = 0;
    for (int i = 0; i < 25; ++i) {
        int dx = 0, dy = 0;
        bool emit = false;
        CHECK(backend.StepMicroTick(dx, dy, emit));
        totalMoveX += dx;
    }
    const auto beforeStop = backend.GetMockDiagnostics();
    const double velBeforeStop = std::hypot(beforeStop.hiddenVelX, beforeStop.hiddenVelY);
    CHECK(totalMoveX > 20);
    CHECK(velBeforeStop > 1.0);
    CHECK(beforeStop.hardResetCount == 0u);

    // Phase 2: Enter inside-hitbox stop (zero target error) -> MUST SoftFade, NEVER HardReset GRU!
    HumanizerMacroCommand stopCmd = moveCmd;
    stopCmd.commandSeq = 2u;
    stopCmd.insideHitboxStop = true;
    stopCmd.microFollowCountsX = 0.0f;
    stopCmd.microFollowCountsY = 0.0f;
    backend.UpdateMacroCommand(stopCmd);

    double prevVel = velBeforeStop;
    bool monotonicDecay = true;
    for (int i = 0; i < 60; ++i) {
        int dx = 0, dy = 0;
        bool emit = false;
        CHECK(backend.StepMicroTick(dx, dy, emit));
        const auto diag = backend.GetMockDiagnostics();
        const double curVel = std::hypot(diag.hiddenVelX, diag.hiddenVelY);
        if (i == 0) {
            // Immediately after entering hitbox, GRU hidden state MUST still be alive (> 0), not snapped to 0!
            CHECK(curVel > 0.25);
            CHECK(curVel < velBeforeStop);
            CHECK(diag.hardResetCount == 0u);
            CHECK(diag.softFadeCount == 1u);
        }
        if (curVel > prevVel + 1e-6)
            monotonicDecay = false;
        prevVel = curVel;
    }
    const auto afterSoftFade = backend.GetMockDiagnostics();
    CHECK(monotonicDecay);
    CHECK(afterSoftFade.hardResetCount == 0u);
    CHECK(std::hypot(afterSoftFade.hiddenVelX, afterSoftFade.hiddenVelY) < 0.05);

    // Confirm emitted output has decayed cleanly to (0, 0).
    int settleDx = 1, settleDy = 1;
    bool settleEmit = true;
    for (int i = 0; i < 20; ++i)
        backend.StepMicroTick(settleDx, settleDy, settleEmit);
    CHECK(settleDx == 0 && settleDy == 0 && !settleEmit);

    // Phase 3: Build momentum again, then issue explicit HardReset -> immediate zeroing.
    moveCmd.commandSeq = 3u;
    moveCmd.targetDeltaCountsX = 160.0f;
    moveCmd.targetDeltaCountsY = 60.0f;
    backend.UpdateMacroCommand(moveCmd);
    for (int i = 0; i < 20; ++i) {
        int dx = 0, dy = 0;
        bool emit = false;
        backend.StepMicroTick(dx, dy, emit);
    }
    CHECK(std::hypot(backend.GetMockDiagnostics().hiddenVelX, backend.GetMockDiagnostics().hiddenVelY) > 1.0);

    HumanizerMacroCommand idleCmd{};
    idleCmd.commandSeq = 4u;
    idleCmd.hasTarget = false;
    backend.UpdateMacroCommand(idleCmd);
    backend.OnTransition(HumanizerTransition::HardReset);

    int resetDx = 9, resetDy = 9;
    bool resetEmit = true;
    CHECK(backend.StepMicroTick(resetDx, resetDy, resetEmit));
    const auto afterHardReset = backend.GetMockDiagnostics();
    CHECK(afterHardReset.hardResetCount == 1u);
    CHECK(std::fabs(afterHardReset.hiddenVelX) < 1e-9);
    CHECK(std::fabs(afterHardReset.hiddenVelY) < 1e-9);
    CHECK(std::fabs(afterHardReset.residualAccX) < 1e-9);
    CHECK(std::fabs(afterHardReset.residualAccY) < 1e-9);
    CHECK(resetDx == 0 && resetDy == 0 && !resetEmit);
}

void TestStaticTakeoverGate()
{
    using namespace OW::Humanizer;

    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesStatic);
    CHECK(backend.Initialize(settings));

    auto makeBaseCmd = [](std::uint64_t seq, std::uint64_t key, float targetDx, float targetDy) {
        HumanizerMacroCommand cmd{};
        cmd.commandSeq = seq;
        cmd.targetKey = key;
        cmd.hasTarget = true;
        cmd.taskMode = HumanizerTaskMode::StaticTakeover;
        cmd.yawCountsPerRadian = 1200.0f;
        cmd.pitchCountsPerRadian = 1200.0f;
        cmd.targetDeltaCountsX = targetDx;
        cmd.targetDeltaCountsY = targetDy;
        cmd.staticTakeover.minSpeedDegPerSec = 20.0f;
        cmd.staticTakeover.alignmentThreshold = 0.70f;
        cmd.staticTakeover.takeoverFovDeg = 12.0f;
        cmd.staticTakeover.microAdjustHandsOff = true;
        cmd.staticTakeover.microAdjustThresholdDeg = 0.75f;
        return cmd;
    };

    // Case A: Slow hand speed -> gate closed.
    auto slowCmd = makeBaseCmd(1u, 100u, 100.0f, 0.0f); // ~4.77 deg
    slowCmd.initiationSampleCount = 60u;
    for (int i = 0; i < 60; ++i)
        slowCmd.initiationSamples[i] = HumanizerPlayerSample{ 0.05f, 0.0f, 1000u, static_cast<std::uint64_t>(i * 1000) };
    CHECK(!AbCurvesFullBackend::EvaluateStaticTakeoverGate(slowCmd));

    // Case B: Fast hand speed but moving away from target -> gate closed.
    auto wrongDirCmd = makeBaseCmd(2u, 101u, 100.0f, 0.0f);
    wrongDirCmd.initiationSampleCount = 60u;
    for (int i = 0; i < 60; ++i)
        wrongDirCmd.initiationSamples[i] = HumanizerPlayerSample{ -2.0f, 0.0f, 1000u, static_cast<std::uint64_t>(i * 1000) };
    CHECK(!AbCurvesFullBackend::EvaluateStaticTakeoverGate(wrongDirCmd));

    // Case C: Fast aligned hand, but tiny remaining error -> microAdjustHandsOff suppresses takeover.
    auto microCmd = makeBaseCmd(3u, 102u, 6.0f, 0.0f); // ~0.29 deg < 0.75 deg
    microCmd.initiationSampleCount = 60u;
    for (int i = 0; i < 60; ++i)
        microCmd.initiationSamples[i] = HumanizerPlayerSample{ 2.0f, 0.0f, 1000u, static_cast<std::uint64_t>(i * 1000) };
    CHECK(!AbCurvesFullBackend::EvaluateStaticTakeoverGate(microCmd));

    // Case D: Fast aligned A->B gesture within takeoverFovDeg -> gate opens & emits continuation.
    auto goodCmd = makeBaseCmd(4u, 103u, 120.0f, 20.0f); // ~5.8 deg
    goodCmd.initiationSampleCount = 80u;
    for (int i = 0; i < 80; ++i)
        goodCmd.initiationSamples[i] = HumanizerPlayerSample{ 2.5f, 0.4f, 1000u, static_cast<std::uint64_t>(i * 1000) };
    CHECK(AbCurvesFullBackend::EvaluateStaticTakeoverGate(goodCmd));

    backend.UpdateMacroCommand(goodCmd);
    int totalDx = 0;
    for (int i = 0; i < 30; ++i) {
        int dx = 0, dy = 0;
        bool emit = false;
        CHECK(backend.StepMicroTick(dx, dy, emit));
        totalDx += dx;
    }
    CHECK(backend.GetMockDiagnostics().staticTakeoverEngaged);
    CHECK(totalDx > 15);
}

void TestTextureExtractionAndAtomicJsonPersistence()
{
    using namespace OW::Humanizer;

    // Synthesize a 3000ms 1kHz local raw-mouse recording:
    //   [0 .. 800ms): stationary
    //   [800 .. 1700ms): active 1kHz sweep with natural bursts & micro-pauses
    //   [1700 .. 3000ms): stationary
    std::vector<RawMousePacket> packets;
    packets.reserve(1000u);
    const std::uint64_t baseUs = 5000000ull;
    for (std::uint32_t ms = 800u; ms < 1700u; ++ms) {
        // Leave realistic ~20% zero gaps in the 1kHz stream.
        if ((ms % 5u) == 0u)
            continue;
        RawMousePacket pkt{};
        pkt.timestampUs = baseUs + static_cast<std::uint64_t>(ms) * 1000ull;
        pkt.dx = ((ms % 19u) == 0u) ? -1 : static_cast<std::int32_t>(2 + (ms % 4u));
        pkt.dy = ((ms % 7u) == 0u) ? -1 : 1;
        packets.push_back(pkt);
    }

    MouseTextureProfile extracted{};
    std::string err;
    CHECK(RawInputTextureCalibrator::ExtractTextureProfile(packets, "SelfTest Hand!", extracted, &err));
    CHECK(extracted.name == "selftest_hand");
    CHECK(extracted.loaded);
    CHECK(extracted.stats.valid);
    CHECK(extracted.stats.activeWindowSamples == 256u);
    CHECK(extracted.stats.totalRawPackets == packets.size());
    CHECK(extracted.stats.measuredHz >= 800.0 && extracted.stats.measuredHz <= 1200.0);
    CHECK(extracted.stats.zeroPacketRatio > 0.05 && extracted.stats.zeroPacketRatio < 0.50);
    CHECK(extracted.stats.meanStepSize > 1.0);
    CHECK(extracted.stats.p95StepSize >= extracted.stats.meanStepSize);
    CHECK(extracted.stats.signFlipRate > 0.0);

    // Save atomically into an isolated temporary directory, enumerate, and reload.
    const std::filesystem::path tempRoot =
        std::filesystem::temp_directory_path() /
        ("v3_humanizer_1khz_selftest_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string profilesDir = (tempRoot / "profiles").string();

    std::string savedPath;
    CHECK(RawInputTextureCalibrator::SaveProfileAtomic(extracted, profilesDir, &savedPath, &err));
    CHECK(!savedPath.empty());
    CHECK(std::filesystem::is_regular_file(savedPath));

    const auto listed = RawInputTextureCalibrator::EnumerateProfiles(profilesDir);
    CHECK(listed.size() == 1u);
    CHECK(listed[0] == "selftest_hand");

    MouseTextureProfile reloaded{};
    CHECK(RawInputTextureCalibrator::LoadProfile("selftest_hand", profilesDir, reloaded, &err));
    CHECK(reloaded.loaded);
    CHECK(reloaded.name == extracted.name);
    CHECK(reloaded.stats.activeWindowSamples == 256u);
    CHECK(std::fabs(reloaded.stats.measuredHz - extracted.stats.measuredHz) < 1e-6);

    bool samplesMatch = true;
    for (std::size_t i = 0; i < Abi::kRendererProfileSampleCount; ++i) {
        if (reloaded.samples[i].dx != extracted.samples[i].dx ||
            reloaded.samples[i].dy != extracted.samples[i].dy) {
            samplesMatch = false;
            break;
        }
    }
    CHECK(samplesMatch);

    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
}

void TestAntiFightingBypassGuards()
{
    OW::AimStartLimiterProfile limiterProfile{};
    limiterProfile.enabled = true;
    limiterProfile.initialCapDegPerSec = 30.0f;
    limiterProfile.capRiseDegPerSec2 = 100.0f;
    limiterProfile.restartOnTargetChange = true;

    OW::AimStartLimiterState limiterState{};
    const OW::Vector3 currentAngle(0.0f, 0.0f, 0.0f);
    const OW::Vector3 requestedAngle(0.0f, 0.10f, 0.0f); // ~5.73 deg in 10ms = ~573 deg/s

    // 0. Before DLL loads (fallback default=true), selecting Humanizer must NOT activate bypasses.
    OW::Config::SetHumanizerRuntimeState(false, true);
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionAbCurvesContinuous);
    CHECK(OW::Config::IsHumanizerSelected());
    CHECK(!OW::Config::IsHumanizerMotionActive());
    CHECK(!OW::IsAimStartLimiterBypassedForHumanizer());

    // 1. Humanizer OFF -> AimStartLimiter actively limits, Overshoot & AiAimNoise NOT bypassed.
    OW::Config::SetHumanizerRuntimeState(false, true);
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionOff);
    CHECK(!OW::Config::IsHumanizerMotionActive());
    CHECK(!OW::Config::ShouldBypassOvershootCurve());
    CHECK(!OW::Config::ShouldBypassAiAimNoise());
    CHECK(!OW::IsAimStartLimiterBypassedForHumanizer());

    const auto limitedRes = OW::ApplyAimStartLimiter(
        limiterProfile, limiterState, 1u, 1u, 42u, currentAngle, requestedAngle, 0.010f);
    CHECK(limitedRes.limited);
    CHECK(limitedRes.outputAngle.Y < requestedAngle.Y);

    // 2. Humanizer ACTIVE (Continuous + ready) -> AimStartLimiter, OvershootCurve, AiAimNoise strictly bypassed!
    OW::Config::SetHumanizerRuntimeState(true, false);
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionAbCurvesContinuous);
    CHECK(OW::Config::IsHumanizerMotionActive());
    CHECK(OW::Config::ShouldBypassOvershootCurve());
    CHECK(OW::Config::ShouldBypassAiAimNoise());
    CHECK(OW::IsAimStartLimiterBypassedForHumanizer());

    const auto bypassedRes = OW::ApplyAimStartLimiter(
        limiterProfile, limiterState, 1u, 1u, 42u, currentAngle, requestedAngle, 0.010f);
    CHECK(!bypassedRes.limited);
    CHECK(bypassedRes.resetReason == OW::AimStartLimiterResetReason::HumanizerBypass);
    CHECK(std::fabs(bypassedRes.outputAngle.Y - requestedAngle.Y) < 1e-6f);

    // 3. Humanizer selected, but DLL missing (fallback active) -> Traditional smoothers & limiter re-enabled cleanly.
    OW::Config::SetHumanizerRuntimeState(false, true);
    CHECK(OW::Config::IsHumanizerSelected());
    CHECK(!OW::Config::IsHumanizerMotionActive());
    CHECK(!OW::Config::ShouldBypassOvershootCurve());
    CHECK(!OW::Config::ShouldBypassAiAimNoise());
    CHECK(!OW::IsAimStartLimiterBypassedForHumanizer());

    const auto fallbackRes = OW::ApplyAimStartLimiter(
        limiterProfile, limiterState, 2u, 1u, 42u, currentAngle, requestedAngle, 0.010f);
    CHECK(fallbackRes.limited);

    // Restore clean defaults
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionOff);
    OW::Config::SetHumanizerRuntimeState(false, true);
}

void TestTacticalPolicyConfigDefaultsAndClamping()
{
    using namespace OW::Config;

    // 1. Default values match Wave 2C specification
    ApplyTacticalPolicyConfig(TacticalPolicyConfig{});
    const TacticalPolicyConfig def = ReadTacticalPolicyConfig();
    CHECK(def.tacticalEnabled);
    CHECK(def.tacticalInitiationTakeover);
    CHECK(def.tacticalEmbreePeekHold);
    CHECK(std::fabs(def.tacticalShoulderPeekMaxExposure - 0.28f) < 1e-5f);
    CHECK(std::fabs(def.tacticalShoulderPeekMaxMs - 90.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalDynamicParkMarginM - 0.25f) < 1e-5f);
    CHECK(def.tacticalAirborneMixedPolicy);
    CHECK(std::fabs(def.tacticalAirborneHoldProb - 0.80f) < 1e-5f);
    CHECK(def.tacticalPostKillInertia);
    CHECK(std::fabs(def.tacticalPostKillLagMinMs - 90.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalPostKillLagMaxMs - 160.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalPostKillDecayTauMs - 55.0f) < 1e-5f);
    CHECK(def.tacticalRandomizedReaction);
    CHECK(std::fabs(def.tacticalReactionStdMeanMs - 155.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalReactionStdSigmaMs - 28.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalReactionHiMobMeanMs - 210.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalReactionHiMobSigmaMs - 35.0f) < 1e-5f);
    CHECK(std::fabs(def.tacticalReactionPreparedMeanMs - 50.0f) < 1e-5f);
    CHECK(def.tacticalTargetMicroOffset);
    CHECK(def.tacticalTelemetryGuard);

    // 2. Out-of-range, inverted, and NaN inputs clamp cleanly
    TacticalPolicyConfig bad{};
    bad.tacticalShoulderPeekMaxExposure = -1.0f;
    bad.tacticalShoulderPeekMaxMs = 9999.0f;
    bad.tacticalDynamicParkMarginM = std::numeric_limits<float>::quiet_NaN();
    bad.tacticalAirborneHoldProb = 2.5f;
    bad.tacticalPostKillLagMinMs = 200.0f;
    bad.tacticalPostKillLagMaxMs = 50.0f; // inverted (< min)
    bad.tacticalPostKillDecayTauMs = 0.0f;
    bad.tacticalReactionStdMeanMs = std::numeric_limits<float>::infinity();
    bad.tacticalReactionStdSigmaMs = -10.0f;
    bad.tacticalReactionHiMobMeanMs = 10.0f;
    bad.tacticalReactionHiMobSigmaMs = 999.0f;
    bad.tacticalReactionPreparedMeanMs = 0.0f;

    ApplyTacticalPolicyConfig(bad);
    const TacticalPolicyConfig clamped = ReadTacticalPolicyConfig();
    CHECK(std::fabs(clamped.tacticalShoulderPeekMaxExposure - 0.05f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalShoulderPeekMaxMs - 300.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalDynamicParkMarginM - 0.25f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalAirborneHoldProb - 1.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalPostKillLagMinMs - 200.0f) < 1e-5f);
    CHECK(clamped.tacticalPostKillLagMaxMs >= clamped.tacticalPostKillLagMinMs);
    CHECK(std::fabs(clamped.tacticalPostKillDecayTauMs - 10.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalReactionStdMeanMs - 155.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalReactionStdSigmaMs - 0.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalReactionHiMobMeanMs - 60.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalReactionHiMobSigmaMs - 180.0f) < 1e-5f);
    CHECK(std::fabs(clamped.tacticalReactionPreparedMeanMs - 10.0f) < 1e-5f);

    // 3. Telemetry readout atomic publish/read round-trip
    TacticalTelemetryReadout pub{};
    pub.sampleCount = 42u;
    pub.rollingReactionMeanMs = 162.5f;
    pub.rollingLockToHeadRatio = 0.41f;
    pub.rollingHeadshotRatio = 0.34f;
    pub.maxBaselineDriftPercent = 6.2f;
    pub.abruptJumpFlagged = true;
    pub.shoulderPeekSuppressedCount = 7u;
    pub.airborneHoldCount = 24u;
    pub.airborneApexFlickCount = 6u;
    PublishTacticalTelemetryReadout(pub);

    const TacticalTelemetryReadout got = ReadTacticalTelemetryReadout();
    CHECK(got.sampleCount == 42u);
    CHECK(std::fabs(got.rollingReactionMeanMs - 162.5f) < 1e-4f);
    CHECK(std::fabs(got.rollingLockToHeadRatio - 0.41f) < 1e-4f);
    CHECK(std::fabs(got.rollingHeadshotRatio - 0.34f) < 1e-4f);
    CHECK(std::fabs(got.maxBaselineDriftPercent - 6.2f) < 1e-4f);
    CHECK(got.abruptJumpFlagged);
    CHECK(got.shoulderPeekSuppressedCount == 7u);
    CHECK(got.airborneHoldCount == 24u);
    CHECK(got.airborneApexFlickCount == 6u);

    // Restore clean defaults
    ApplyTacticalPolicyConfig(TacticalPolicyConfig{});
    PublishTacticalTelemetryReadout(TacticalTelemetryReadout{});
}

void TestResampleHistoryAndMicroFollowAndIniRoundTrip()
{
    using namespace OW::Humanizer;
    // 1. 300Hz variable-dt initiation history resampling onto exact 1kHz grid with Y-inversion
    HumanizerMacroCommand cmd{};
    cmd.yawCountsPerRadian = 1000.0f;
    cmd.pitchCountsPerRadian = 1000.0f;
    cmd.initiationSampleCount = 2u;
    cmd.initiationSamples[0] = { 9.0f, -6.0f, 3000u, 1000000ULL }; // 3ms bucket -> (3, +2) counts/ms in ABC Y-up
    cmd.initiationSamples[1] = { 4.0f,  8.0f, 2000u, 1003000ULL }; // 2ms bucket -> (2, -4) counts/ms in ABC Y-up

    std::array<Abi::abc_vec2, Abi::kRawHistorySampleCount> resampled{};
    const std::size_t filled = AbCurvesFullBackend::ResampleInitiationHistoryTo1kHz(cmd, resampled);
    CHECK(filled == 5u);
    double sumRadX = 0.0, sumRadY = 0.0;
    for (std::size_t i = Abi::kRawHistorySampleCount - filled; i < Abi::kRawHistorySampleCount; ++i) {
        sumRadX += resampled[i].x * Abi::kCommonRadiansPerCount;
        sumRadY += resampled[i].y * Abi::kCommonRadiansPerCount;
    }
    // Total integrated angular displacement must equal raw sum: X=(9+4)/1000=0.013, Y=(-(-6+8))/1000=-0.002
    CHECK(std::fabs(sumRadX - 0.013) < 1e-6);
    CHECK(std::fabs(sumRadY - (-0.002)) < 1e-6);
    // Earlier buckets remain zero-padded
    CHECK(std::fabs(resampled[0].x) < 1e-12 && std::fabs(resampled[0].y) < 1e-12);

    // 2. Micro-follow inside hitbox: bounded 1ms slice consumption without 3x multi-tick overshoot
    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = OW::Config::kHumanizerMotionAbCurvesContinuous;
    settings.dllPathOverride = "C:\\nonexistent\\abcurves_mock_only.dll";
    backend.Initialize(settings);

    HumanizerMacroCommand followCmd{};
    followCmd.commandSeq = 1u;
    followCmd.hasTarget = true;
    followCmd.insideHitboxStop = true;
    followCmd.microFollowCountsX = 12.0f;
    followCmd.microFollowCountsY = -8.0f;
    followCmd.intentGain = 1.0f;
    followCmd.reversalEaseScale = 1.0f;
    backend.UpdateMacroCommand(followCmd);

    int totalDx = 0, totalDy = 0;
    for (int i = 0; i < 40; ++i) {
        int dx = 0, dy = 0;
        bool emit = false;
        CHECK(backend.StepMicroTick(dx, dy, emit));
        totalDx += dx;
        totalDy += dy;
    }
    // Total emitted micro-follow must converge cleanly around (12, -8) and NEVER overshoot by 3x (~36)!
    CHECK(totalDx >= 6 && totalDx <= 16);
    CHECK(totalDy <= -4 && totalDy >= -12);

    // 2b. NaN / Inf command inputs must NOT poison GRU velocity or Delta-Sigma accumulators.
    HumanizerMacroCommand nanCmd{};
    nanCmd.commandSeq = 2u;
    nanCmd.hasTarget = true;
    nanCmd.insideHitboxStop = false;
    nanCmd.targetDeltaCountsX = std::numeric_limits<float>::quiet_NaN();
    nanCmd.targetDeltaCountsY = std::numeric_limits<float>::infinity();
    nanCmd.intentGain = 1.0f;
    nanCmd.reversalEaseScale = 1.0f;
    backend.UpdateMacroCommand(nanCmd);
    for (int i = 0; i < 5; ++i) {
        int dx = 0, dy = 0;
        bool emit = false;
        CHECK(backend.StepMicroTick(dx, dy, emit));
        CHECK(std::abs(dx) <= 127 && std::abs(dy) <= 127);
    }
    const auto afterNan = backend.GetMockDiagnostics();
    CHECK(std::isfinite(afterNan.hiddenVelX) && std::isfinite(afterNan.hiddenVelY));
    CHECK(std::isfinite(afterNan.residualAccX) && std::isfinite(afterNan.residualAccY));

    // 3. HumanizerTacticalIni persistence round-trip (including all 5 linked static* knobs)
    //    + rollingLockToHeadMs telemetry field
    std::map<std::string, std::string> iniStore;
    auto keyOf = [](const char* sec, const char* key) {
        return std::string(sec) + "." + std::string(key);
    };
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionAbCurvesStatic);
    OW::Config::humanizerCommitmentMs = 32u;
    OW::Config::humanizerUseGlobalRenderer = false;
    OW::Config::humanizerTextureProfile = "custom_1k";
    OW::Config::humanizerProfilesDir = "custom_profiles";
    OW::Config::humanizerRngSeed = 987654321ULL;
    OW::Config::TacticalPolicyConfig customTac{};
    customTac.tacticalEnabled = true;
    customTac.tacticalDynamicParkMarginM = 0.65f;
    customTac.tacticalPostKillDecayTauMs = 115.0f;
    customTac.tacticalReactionStdMeanMs = 225.0f;
    customTac.staticMinSpeedDegPerSec = 34.5f;
    customTac.staticAlignmentThreshold = 0.82f;
    customTac.staticTakeoverFovDeg = 19.0f;
    customTac.staticMicroAdjustHandsOff = false;
    customTac.staticMicroAdjustThresholdDeg = 1.45f;
    OW::Config::ApplyTacticalPolicyConfig(customTac);

    CHECK(std::fabs(OW::Config::humanizerStaticMinSpeedDegPerSec - 34.5f) < 1e-4f);
    CHECK(std::fabs(OW::Config::humanizerStaticAlignmentThreshold - 0.82f) < 1e-4f);
    CHECK(std::fabs(OW::Config::humanizerStaticTakeoverFovDeg - 19.0f) < 1e-4f);
    CHECK(!OW::Config::humanizerStaticMicroAdjustHandsOff);
    CHECK(std::fabs(OW::Config::humanizerStaticMicroAdjustThresholdDeg - 1.45f) < 1e-4f);

    OW::Config::HumanizerTacticalIni::SaveUnlocked(
        [&](const char* s, const char* k, int v) { iniStore[keyOf(s, k)] = std::to_string(v); },
        [&](const char* s, const char* k, bool v) { iniStore[keyOf(s, k)] = v ? "1" : "0"; },
        [&](const char* s, const char* k, float v) { iniStore[keyOf(s, k)] = std::to_string(v); },
        [&](const char* s, const char* k, const char* v) { iniStore[keyOf(s, k)] = v ? v : ""; });

    // Clobber globals back to defaults before loading
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionOff);
    OW::Config::humanizerCommitmentMs = 16u;
    OW::Config::humanizerUseGlobalRenderer = true;
    OW::Config::humanizerTextureProfile = "default";
    OW::Config::humanizerProfilesDir = "profiles";
    OW::Config::humanizerRngSeed = 7ULL;
    OW::Config::ApplyTacticalPolicyConfig(OW::Config::TacticalPolicyConfig{});
    CHECK(std::fabs(OW::Config::humanizerStaticMinSpeedDegPerSec - 18.0f) < 1e-4f);
    CHECK(OW::Config::humanizerStaticMicroAdjustHandsOff);

    OW::Config::HumanizerTacticalIni::LoadUnlocked(
        [&](const char* s, const char* k, int def) {
            auto it = iniStore.find(keyOf(s, k));
            return it != iniStore.end() ? std::stoi(it->second) : def;
        },
        [&](const char* s, const char* k, bool def) {
            auto it = iniStore.find(keyOf(s, k));
            return it != iniStore.end() ? (it->second == "1") : def;
        },
        [&](const char* s, const char* k, float def) {
            auto it = iniStore.find(keyOf(s, k));
            return it != iniStore.end() ? std::stof(it->second) : def;
        },
        [&](const char* s, const char* k, const char* def) {
            auto it = iniStore.find(keyOf(s, k));
            return it != iniStore.end() ? it->second : std::string(def ? def : "");
        });

    CHECK(OW::Config::humanizerMotionMode == OW::Config::kHumanizerMotionAbCurvesStatic);
    CHECK(OW::Config::humanizerCommitmentMs == 32u);
    CHECK(!OW::Config::humanizerUseGlobalRenderer);
    CHECK(OW::Config::humanizerTextureProfile == "custom_1k");
    CHECK(OW::Config::humanizerProfilesDir == "custom_profiles");
    CHECK(OW::Config::humanizerRngSeed == 987654321ULL);
    const auto reloadedTac = OW::Config::ReadTacticalPolicyConfig();
    CHECK(std::fabs(reloadedTac.tacticalDynamicParkMarginM - 0.65f) < 1e-4f);
    CHECK(std::fabs(reloadedTac.tacticalPostKillDecayTauMs - 115.0f) < 1e-4f);
    CHECK(std::fabs(reloadedTac.tacticalReactionStdMeanMs - 225.0f) < 1e-4f);
    CHECK(std::fabs(reloadedTac.staticMinSpeedDegPerSec - 34.5f) < 1e-4f);
    CHECK(std::fabs(reloadedTac.staticAlignmentThreshold - 0.82f) < 1e-4f);
    CHECK(std::fabs(reloadedTac.staticTakeoverFovDeg - 19.0f) < 1e-4f);
    CHECK(!reloadedTac.staticMicroAdjustHandsOff);
    CHECK(std::fabs(reloadedTac.staticMicroAdjustThresholdDeg - 1.45f) < 1e-4f);

    OW::Config::TacticalTelemetryReadout lockMsPub{};
    lockMsPub.sampleCount = 5u;
    lockMsPub.rollingLockToHeadMs = 142.5f;
    OW::Config::PublishTacticalTelemetryReadout(lockMsPub);
    CHECK(std::fabs(OW::Config::ReadTacticalTelemetryReadout().rollingLockToHeadMs - 142.5f) < 1e-4f);

    // Restore clean defaults
    OW::Config::SetHumanizerMotionMode(OW::Config::kHumanizerMotionOff);
    OW::Config::humanizerCommitmentMs = 16u;
    OW::Config::humanizerUseGlobalRenderer = true;
    OW::Config::humanizerTextureProfile = "default";
    OW::Config::humanizerProfilesDir = "profiles";
    OW::Config::humanizerRngSeed = 7ULL;
    OW::Config::ApplyTacticalPolicyConfig(OW::Config::TacticalPolicyConfig{});
    OW::Config::PublishTacticalTelemetryReadout(OW::Config::TacticalTelemetryReadout{});
}

void TestPostKillInertiaHumanizerGlide()
{
    using namespace OW::Humanizer;
    using namespace OW::Tactical;

    AbCurvesFullBackend backend;
    backend.SetMockModeForTesting(true);
    HumanizerSettings settings{};
    settings.motionMode = static_cast<int>(HumanizerMotionMode::AbCurvesContinuous);
    CHECK(backend.Initialize(settings));

    PostKillInertiaController inertia(0x12345678ULL);
    PostKillInertiaConfig cfg{};
    cfg.enabled = true;
    cfg.lagMinMs = 110.0f;
    cfg.lagMaxMs = 130.0f;
    cfg.decayTauMs = 55.0f;

    // 1. Seed steady rightward tracking velocity (negative yaw rad => positive mouse X counts)
    //    and spin up the persistent 1kHz mock GRU hidden state.
    constexpr float yawCpr = 1200.0f;
    constexpr float pitchCpr = 1200.0f;
    std::uint64_t seq = 1u;
    for (int f = 0; f < 10; ++f) {
        // -0.005 rad yaw per 3.3ms tick => ~+6 counts per 3.3ms (~1.8 counts/ms)
        inertia.ObserveActiveTrackingStep(OW::Vector3(0.0f, -0.005f, 0.0f), 0.0033f);
        HumanizerMacroCommand trackCmd{};
        trackCmd.commandSeq = seq++;
        trackCmd.hasTarget = true;
        trackCmd.insideHitboxStop = false;
        trackCmd.targetDeltaCountsX = 40.0f;
        trackCmd.targetDeltaCountsY = 0.0f;
        trackCmd.yawCountsPerRadian = yawCpr;
        trackCmd.pitchCountsPerRadian = pitchCpr;
        trackCmd.intentGain = 1.0f;
        trackCmd.reversalEaseScale = 1.0f;
        backend.UpdateMacroCommand(trackCmd);
        for (int ms = 0; ms < 3; ++ms) {
            int dx = 0, dy = 0;
            bool emit = false;
            CHECK(backend.StepMicroTick(dx, dy, emit));
        }
    }

    // 2. Target dies -> BeginDropout -> stream inertiaStep through 1kHz micro-follow channel
    //    (matching HoldTrackingTargetDropout + DispatchHumanizerPostKillGlide).
    std::uint64_t nowMs = 5000u;
    CHECK(inertia.BeginDropout(nowMs, cfg));
    CHECK(inertia.Active());

    int earlyGlideDx = 0;   // [0..30ms]
    int midGlideDx = 0;     // [30..90ms]
    int lateGlideDx = 0;    // [90..150ms]
    for (int frame = 0; frame < 45; ++frame) {
        nowMs += 3u;
        const auto step = inertia.Step(nowMs, 0.003f, false);
        if (step.active && step.angularDeltaRad.Size() > 1e-6f) {
            HumanizerMacroCommand glideCmd{};
            glideCmd.commandSeq = seq++;
            glideCmd.hasTarget = false;
            glideCmd.insideHitboxStop = true;
            glideCmd.microFollowCountsX = -step.angularDeltaRad.Y * yawCpr;
            glideCmd.microFollowCountsY =  step.angularDeltaRad.X * pitchCpr;
            glideCmd.yawCountsPerRadian = yawCpr;
            glideCmd.pitchCountsPerRadian = pitchCpr;
            glideCmd.intentGain = 1.0f;
            glideCmd.reversalEaseScale = 1.0f;
            backend.UpdateMacroCommand(glideCmd);
        } else if (!step.active) {
            HumanizerMacroCommand fadeCmd{};
            fadeCmd.commandSeq = seq++;
            fadeCmd.hasTarget = false;
            fadeCmd.insideHitboxStop = true;
            fadeCmd.intentGain = 0.0f;
            fadeCmd.transition = HumanizerTransition::SoftFade;
            backend.UpdateMacroCommand(fadeCmd);
        }
        for (int ms = 0; ms < 3; ++ms) {
            int dx = 0, dy = 0;
            bool emit = false;
            CHECK(backend.StepMicroTick(dx, dy, emit));
            const int elapsedMs = frame * 3 + ms;
            if (elapsedMs < 30) earlyGlideDx += dx;
            else if (elapsedMs < 90) midGlideDx += dx;
            else lateGlideDx += dx;
        }
    }
    // Must glide smoothly past the initial 30ms GRU decay window (unlike bare SoftFade!)
    // and monotonically decelerate toward zero.
    CHECK(earlyGlideDx > 5);
    CHECK(midGlideDx > 5);
    CHECK(midGlideDx <= earlyGlideDx * 2); // bounded, no blowup
    CHECK(lateGlideDx < midGlideDx);       // exponential decay

    // 3. Reverse player intent during active glide -> MUST immediately HardReset & emit 0.
    inertia.Reset();
    for (int f = 0; f < 5; ++f) {
        inertia.ObserveActiveTrackingStep(OW::Vector3(0.0f, -0.008f, 0.0f), 0.0033f);
    }
    CHECK(inertia.BeginDropout(9000u, cfg));
    const auto yieldStep = inertia.Step(9006u, 0.006f, /*reverseIntentBroken=*/true);
    CHECK(yieldStep.yieldedToReverseIntent);
    CHECK(!yieldStep.active);
    backend.OnTransition(HumanizerTransition::HardReset);
    int revDx = 99, revDy = 99;
    bool revEmit = true;
    CHECK(backend.StepMicroTick(revDx, revDy, revEmit));
    CHECK(revDx == 0 && revDy == 0 && !revEmit);
}

} // namespace

int main()
{
    TestAbiAndMissingDllFallback();
    TestLockFreeMacroToMicroHandoff();
    TestSoftFadeVsHardReset();
    TestStaticTakeoverGate();
    TestTextureExtractionAndAtomicJsonPersistence();
    TestAntiFightingBypassGuards();
    TestTacticalPolicyConfigDefaultsAndClamping();
    TestResampleHistoryAndMicroFollowAndIniRoundTrip();
    TestPostKillInertiaHumanizerGlide();

    std::cout << "V3Humanizer1kHzSelfTest: passed=" << g_passCount
              << " failed=" << g_failCount << "\n";
    return (g_failCount == 0) ? 0 : 1;
}
