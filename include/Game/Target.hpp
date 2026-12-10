#pragma once
#include <cstdint>
#include "Game/PresentationTiming.hpp"
#include <cmath>
#include <algorithm>
#include <complex>
#include <vector>
#include <string>
#include <ctime>
#include <limits>
#include <mutex>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <atomic>
#include <functional>
#include <map>
#include <unordered_map>
#include <windows.h>
#include <chrono>
#include <optional>
#include <thread>
#include <utility>

#include "Game/Decrypt.hpp"
#include "Game/AimFirePhase.hpp"
#include "Game/AimHybridController.hpp"
#include "Game/AimSmoothingTiming.hpp"
#include "Game/BarrierGeometry.hpp"
#include "Game/CalibrationPolicy.hpp"
#include "Game/Entity.hpp"
#include "Game/IntentEngine.hpp"
#include "Game/snapshots/SnapshotAccess.hpp"
#include "Game/FovGeometry.hpp"
#include "Game/HeroGeometrySpec.hpp"
#include "Game/TargetHitWindow.hpp"
#include "Game/TargetMathHelpers.hpp"
#include "Game/TargetPipeline.hpp"
#include "Game/RoleUtilityPlugin.hpp"
#include "Game/PreAimState.hpp"
#include "Game/TrajectoryRayPlanner.hpp"
#include "Game/WeaponCharge.hpp"
#include "output/InputOrchestrator.hpp"
#include "Game/LeadPrediction.hpp"
#include "Game/Motion.hpp"
#include "Game/Extrapolation.hpp"
#include "Game/ExtrapolationRuntime.hpp"
#include "Game/RuntimeState.hpp"
#include "Game/TrackingContinuityPolicy.hpp"
#include "Game/TriggerBoneSelection.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/HybridRayConfluence.hpp"
#include "Game/visibility/VisibilityProviderFactory.hpp"
#include "Game/V3Raycast.hpp"
#include "config/UiPreferences.hpp"
#include "Game/WeaponSpec.hpp"
#include "output/OutputRuntime.hpp"
#include "output/Actions.hpp"
#include "output/PhysicalMask.hpp"
#include "features/aim/Smoothing.hpp"
#include "Utils/Config.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/InputLabels.hpp"
#include "Utils/ProcessConnection.hpp"
#include "vision/ContourService.hpp"

extern std::mutex g_mutex;

namespace OW {

    inline uint64_t PlayerControllerViewDirectionOffset() {
        return offset::Active().playerControllerViewDirectionOffset;
    }

    inline Vector3 ReadPlayerControllerViewDirection(uint64_t playerControllerBase) {
        if (!playerControllerBase || !RuntimeWorkersRunning() ||
            !ProcessConnection::IsConnected())
            return Vector3{};
        const auto frame = consumerFrame ? consumerFrame : SnapshotFrame();
        if (!frame)
            return Vector3{};
        if (frame->local.AngleBase == playerControllerBase) {
            const Vector3& dir = frame->local.view_direction;
            const float lenSq = dir.X * dir.X + dir.Y * dir.Y + dir.Z * dir.Z;
            if (std::isfinite(dir.X) && std::isfinite(dir.Y) && std::isfinite(dir.Z) &&
                lenSq > 0.25f && lenSq < 2.25f) {
                return dir;
            }
        }
        if (IsViewMatrixSampleFresh(frame->cameraSample, GetTickCount64(),
                ProcessConnection::ConnectionEpoch(), ProcessConnection::IsConnected())) {
            const XMFLOAT3 forward = frame->camera.get_rotation();
            const float lenSq = forward.x * forward.x + forward.y * forward.y + forward.z * forward.z;
            if (std::isfinite(forward.x) && std::isfinite(forward.y) && std::isfinite(forward.z) &&
                lenSq > 0.25f && lenSq < 2.25f) {
                return Vector3(forward.x, forward.y, forward.z);
            }
        }
        return Vector3{};
    }

    // =========================================================================
    // Global extern declarations (defined in Overwatch.hpp)
    // =========================================================================

    inline int ReadPresentEnvFlagState(const char* name, int defaultValue)
    {
        char buffer[32]{};
        const DWORD length = GetEnvironmentVariableA(name, buffer, static_cast<DWORD>(sizeof(buffer)));
        if (length == 0)
            return defaultValue;
        if (length >= sizeof(buffer))
            return defaultValue;

        std::string value(buffer, buffer + (std::min<DWORD>)(length, sizeof(buffer) - 1));
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });

        if (value == "1" || value == "true" || value == "yes" || value == "on")
            return 1;
        if (value == "0" || value == "false" || value == "no" || value == "off")
            return 0;
        return defaultValue;
    }

    // Sample visibility on every hot scatter batch (8B/entity, zero extra round trips)
    // so triggerbot/aimbot do not sit behind a 16-31ms corner-peek visibility blind spot.
    inline bool HotVisibilityEveryCycleEnabled()
    {
        static const bool enabled =
            ReadPresentEnvFlagState("UN_DMA_HOT_VISIBILITY_EVERY_CYCLE", 1) == 1;
        return enabled;
    }

    inline Extrapolation::Config ReadRuntimeExtrapolationConfig() noexcept
    {
        const Config::ExtrapolationSettings s = Config::ReadExtrapolationSettings();
        Extrapolation::Config cfg{};
        cfg.enabled = s.enabled;
        cfg.mode = Extrapolation::ClampMode(s.mode);
        cfg.pipelineLatencyMs = s.pipelineLatencyMs;
        cfg.maxHorizonMs = s.maxHorizonMs;
        cfg.maxDisplacementMeters = s.maxDisplacementM;
        cfg.accelWeight = s.accelWeight;
        cfg.reversalDampMs = s.reversalDampMs;
        cfg.stationaryDeadbandMps = s.stationaryDeadbandMps;
        cfg.useBallisticGravity = s.ballisticGravity;
        cfg.useEmbreeWorldClip = s.embreeWorldClip;
        cfg.useSimClockSync = s.simClockSync;
        cfg.applyToTriggerbot = s.applyToTriggerbot;
        cfg.visualDebugOverlay = s.visualDebugOverlay;
        return Extrapolation::NormalizeConfig(cfg);
    }

    inline ExtrapolationCandidateState ToCandidateExtrapolationState(const Extrapolation::Result& res) noexcept
    {
        ExtrapolationCandidateState out{};
        out.active = res.active;
        out.regime = static_cast<uint8_t>(res.regime);
        out.displacement = res.displacement;
        out.sampleAgeMs = res.sampleAgeMs;
        out.pipelineLeadMs = res.pipelineLeadMs;
        out.appliedHorizonMs = res.appliedHorizonMs;
        out.confidence = res.confidence;
        out.reversalScale = res.reversalScale;
        out.usedSimClock = res.usedSimClock;
        out.clippedByWorld = res.clippedByWorld;
        out.reversalDetected = res.reversalDetected;
        return out;
    }

    // Compensate triggerbot hit tests for short DMA-to-consume sample age using live velocity.
    inline bool TriggerSampleCompensationEnabled()
    {
        static const bool enabled =
            ReadPresentEnvFlagState("UN_DMA_TRIGGER_SAMPLE_COMP", 1) == 1;
        return enabled;
    }

    inline Vector3 TriggerSampleAgeDisplacement(const c_entity& entity,
                                                uint64_t nowUs,
                                                const Vector3& localVelocity = {},
                                                bool applyRelativeLocalVelocity = false) noexcept
    {
        if (!TriggerSampleCompensationEnabled() || entity.sample_time_us == 0 || nowUs <= entity.sample_time_us)
            return {};
        Vector3 velocity = entity.velocity;
        if (!std::isfinite(velocity.X) || !std::isfinite(velocity.Y) || !std::isfinite(velocity.Z))
            velocity = {};
        if (applyRelativeLocalVelocity &&
            std::isfinite(localVelocity.X) && std::isfinite(localVelocity.Y) && std::isfinite(localVelocity.Z)) {
            const float localSpeed = localVelocity.Size();
            if (std::isfinite(localSpeed) && localSpeed > 0.05f && localSpeed <= 35.0f) {
                velocity = velocity - localVelocity;
            }
        }
        const float speed = velocity.Size();
        if (!std::isfinite(speed) || speed <= 0.05f || speed > 45.0f)
            return {};
        float leadSeconds = static_cast<float>(nowUs - entity.sample_time_us) / 1000000.0f;
        leadSeconds = std::clamp(leadSeconds, 0.0f, 0.025f);
        if (leadSeconds <= 0.0f)
            return {};
        Vector3 offset = velocity * leadSeconds;
        constexpr float kMaxTriggerSampleOffsetMeters = 0.20f;
        const float offsetLength = offset.Size();
        if (!std::isfinite(offsetLength) || offsetLength <= 0.0001f)
            return {};
        if (offsetLength > kMaxTriggerSampleOffsetMeters)
            offset = offset * (kMaxTriggerSampleOffsetMeters / offsetLength);
        return offset;
    }

    // =========================================================================
    // Color4 = ImVec4 (Config uses ImVec4 directly)

    // =========================================================================
    // Config variables are in Utils/Config.hpp
    // =========================================================================

    // =========================================================================
    // Keyboard / input helpers
    // =========================================================================

    // =========================================================================
    // Sensitivity auto-calibration
    // =========================================================================

    inline float ResolveCalibrationReferenceGameSensitivity(float referenceOverride = 0.0f) {
        const auto snapshot = Config::ReadOutputConversionSnapshot();
        return ResolveCalibrationReferenceSensitivity(
            referenceOverride,
            snapshot.effectiveGameSensitivity,
            snapshot.manualGameSensitivity,
            snapshot.referenceGameSensitivity);
    }

    struct CalibrationOutputCleanup {
        bool enabled;
        ~CalibrationOutputCleanup() {
            if (enabled && V2::Output::ReleaseActiveRuntime() != success)
                Diagnostics::Warn("[CALIBRATE] Output cleanup failed; device output gate remains closed.");
        }
    };

    inline float CalibrateSensitivity(bool calibrateBothAxes = true,
                                      float referenceGameSensitivityOverride = 0.0f,
                                      CalibrationMeasurement* measurement = nullptr) {
        if (measurement)
            *measurement = {};
        CalibrationRunGuard calibrationRun(Config::calibrationInProgress);
        if (!calibrationRun || ShouldSuppressOutput("calibration_move") ||
            !SDK || !ProcessConnection::IsConnected()) {
            Diagnostics::Aim("output.calibration skipped reason=busy_or_output_suppressed");
            return 0.0f;
        }
        CalibrationOutputCleanup cleanup{calibrationRun.IsRoot()};
        if (calibrationRun.IsRoot() && V2::Output::ReleaseActiveRuntime() != success)
            return 0.0f;
        const OutputRuntimeState outputRuntime = CurrentOutputRuntimeState();
        const uint64_t connectionEpoch = ProcessConnection::ConnectionEpoch();
        if (!SDK || connectionEpoch == 0 || !ProcessConnection::IsConnected() ||
            !outputRuntime.outputGateOpen || outputRuntime.backendGeneration == 0 ||
            Config::calibrationMovePixels <= 0 || Config::calibrationStabilityWaitMs < 0)
            return 0.0f;
        const uint64_t controller = SDK->g_player_controller;
        if (!controller)
            return 0.0f;
        const float referenceSensitivity =
            ResolveCalibrationReferenceGameSensitivity(referenceGameSensitivityOverride);
        if (!std::isfinite(referenceSensitivity) || referenceSensitivity <= 0.0f)
            return 0.0f;

        const auto sessionCurrent = [&] {
            const auto current = CurrentOutputRuntimeState();
            return RuntimeWorkersRunning() && ProcessConnection::IsConnected() &&
                ProcessConnection::ConnectionEpoch() == connectionEpoch &&
                SDK && SDK->IsInitialized() && SDK->g_player_controller.load() == controller &&
                current.outputGateOpen &&
                current.backendGeneration == outputRuntime.backendGeneration &&
                !ShouldSuppressOutput("calibration_move");
        };
        const auto readAngle = [&](bool pitch, float& angle) {
            if (!sessionCurrent())
                return false;
            Vector3 direction{};
            if (!SDK->read_range(controller + PlayerControllerViewDirectionOffset(),
                                 &direction, sizeof(direction)))
                return false;
            const double lengthSquared = double(direction.X) * direction.X +
                double(direction.Y) * direction.Y + double(direction.Z) * direction.Z;
            if (!std::isfinite(lengthSquared) || lengthSquared < 0.90 || lengthSquared > 1.10 ||
                !std::isfinite(direction.Y) || std::fabs(direction.Y) > 1.0f)
                return false;
            const Vector3 euler = DirectionToAimEuler(direction);
            angle = pitch ? euler.X : euler.Y;
            return std::isfinite(angle) && sessionCurrent();
        };
        const auto waitStable = [&] {
            return RuntimeWorkerSleep(static_cast<uint32_t>(Config::calibrationStabilityWaitMs)) &&
                sessionCurrent();
        };
        const auto measure = [&](bool pitch) {
            float before = 0.0f, after = 0.0f;
            if (!waitStable() || !readAngle(pitch, before))
                return 0.0f;
            const int counts = Config::calibrationMovePixels;
            if (EnqueueOutputCountMoveForGeneration(pitch ? 0 : counts, pitch ? counts : 0,
                    0, outputRuntime.backendGeneration, connectionEpoch) != success ||
                !waitStable() || !readAngle(pitch, after))
                return 0.0f;
            return CalibrationCountsPerRadian(counts, before, after);
        };
        const float yaw = measure(false);
        const float pitch = calibrateBothAxes && yaw > 0.0f ? measure(true) : 0.0f;
        if (!CalibrationAxesReady(yaw, pitch, calibrateBothAxes) || !sessionCurrent()) {
            Diagnostics::Warn("[CALIBRATE] Incomplete sample or changed session; previous calibration retained.");
            return 0.0f;
        }
        // Commit only a complete measurement from the same device and game session.
        if (measurement)
            *measurement = {yaw, calibrateBothAxes ? pitch : yaw, referenceSensitivity};
        else {
            Config::CommitCalibratedCountsPerRadian(yaw, pitch, referenceSensitivity, calibrateBothAxes);
        }
        std::printf("[CALIBRATE] Result: yaw=%.1f pitch=%.1f counts/rad refGameSens=%.3f\n",
            yaw, calibrateBothAxes ? pitch : yaw, referenceSensitivity);
        return yaw;
    }

    inline float RunCalibrationSamples(float referenceGameSensitivityOverride = 0.0f) {
        CalibrationRunGuard calibrationRun(Config::calibrationInProgress);
        if (!calibrationRun || Config::calibrationStabilityWaitMs < 0 ||
            ShouldSuppressOutput("calibration_move") || !SDK || !ProcessConnection::IsConnected())
            return 0.0f;
        CalibrationOutputCleanup cleanup{calibrationRun.IsRoot()};
        if (calibrationRun.IsRoot() && V2::Output::ReleaseActiveRuntime() != success)
            return 0.0f;
        const uint64_t connectionEpoch = ProcessConnection::ConnectionEpoch();
        const auto device = CurrentOutputRuntimeState();
        const uint64_t controller = SDK ? SDK->g_player_controller.load() : 0;
        const float referenceSensitivity =
            ResolveCalibrationReferenceGameSensitivity(referenceGameSensitivityOverride);
        const auto batchCurrent = [&] {
            const auto current = CurrentOutputRuntimeState();
            return RuntimeWorkersRunning() && ProcessConnection::IsConnected() &&
                connectionEpoch != 0 && ProcessConnection::ConnectionEpoch() == connectionEpoch &&
                SDK && SDK->IsInitialized() && controller != 0 &&
                SDK->g_player_controller.load() == controller && device.outputGateOpen &&
                current.outputGateOpen && current.backendGeneration == device.backendGeneration &&
                !ShouldSuppressOutput("calibration_move");
        };
        if (!batchCurrent() || !std::isfinite(referenceSensitivity) || referenceSensitivity <= 0.0f)
            return 0.0f;
        double yawTotal = 0.0, pitchTotal = 0.0;
        int validSamples = 0;
        const int numSamples = (std::max)(Config::calibrationSampleCount, 1);
        for (int i = 0; i < numSamples; ++i) {
            if (!batchCurrent())
                return 0.0f;
            CalibrationMeasurement sample;
            std::printf("[CALIBRATE] Sample %d/%d starting...\n", i + 1, numSamples);
            const float result = CalibrateSensitivity(true, referenceSensitivity, &sample);
            if (!batchCurrent())
                return 0.0f;
            if (result > 0.0f && CalibrationAxesReady(sample.yaw, sample.pitch, true)) {
                yawTotal += sample.yaw;
                pitchTotal += sample.pitch;
                ++validSamples;
            }
            if (i < numSamples - 1) {
                const uint64_t pause = uint64_t(Config::calibrationStabilityWaitMs) * 2;
                if (pause > UINT32_MAX || !RuntimeWorkerSleep(static_cast<uint32_t>(pause)) || !batchCurrent())
                    return 0.0f;
            }
        }
        const auto result = CalibrationMean(yawTotal, pitchTotal, validSamples, referenceSensitivity);
        if (!CalibrationAxesReady(result.yaw, result.pitch, true) || !batchCurrent()) {
            Diagnostics::Warn("[CALIBRATE] Batch failed; previous calibration retained.");
            return 0.0f;
        }
        // No intermediate sample changed persistent settings; publish the paired mean once.
        Config::CommitCalibratedCountsPerRadian(result.yaw, result.pitch, result.referenceSensitivity, true);
        std::printf("[CALIBRATE] Averaged %d valid paired samples: yaw=%.1f pitch=%.1f counts/rad refGameSens=%.3f\n",
            validSamples, result.yaw, result.pitch, result.referenceSensitivity);
        return result.yaw;
    }

    inline int get_bind_id(int setting) {
        return Labels::AimActivationKeyVk(setting);
    }

    inline unsigned int convertToHex(const ImVec4& color) {
        unsigned int red   = static_cast<unsigned int>(color.x * 255.f);
        unsigned int green = static_cast<unsigned int>(color.y * 255.f);
        unsigned int blue  = static_cast<unsigned int>(color.z * 255.f);
        unsigned int alpha = static_cast<unsigned int>(color.w * 255.f);
        return (alpha << 24) | (blue << 16) | (green << 8) | red;
    }

    // =========================================================================
    // Simple math helpers
    // =========================================================================

    inline std::pair<double, double> dd(double a, double b, double c, double d, double m, double n) {
        return std::pair<double, double>(
            (m * d - c * n) / (a * d - c * b),
            (a * n - b * m) / (a * d - c * b)
        );
    }

    // =========================================================================
    // Aim smoothing
    // =========================================================================

    // =========================================================================
    // Target selection and shared projectile prediction
    // =========================================================================

    namespace TargetingDetail {

        inline std::atomic<size_t> published_entity_count{0};

        struct VelocitySample {
            Vector3 velocity{}, filteredVelocity{}, acceleration{};
            uint64_t tick = 0;
            bool initialized = false;
        };

        inline std::mutex velocity_history_mutex;
        inline std::unordered_map<uint64_t, VelocitySample> velocity_history;

        inline std::mutex target_lock_mutex;
        inline TargetLockRuntime target_lock_runtime;

        inline bool IsZeroVector(const Vector3& value) {
            return value == Vector3(0, 0, 0);
        }

        inline Vector2 CrosshairCenter() {
            float width = static_cast<float>(GetSystemMetrics(SM_CXSCREEN));
            float height = static_cast<float>(GetSystemMetrics(SM_CYSCREEN));
            if (ScreenWidth() > 0.0f && ScreenHeight() > 0.0f) {
                width = ScreenWidth();
                height = ScreenHeight();
            } else if (Config::manualScreenWidth > 0 && Config::manualScreenHeight > 0) {
                width = static_cast<float>(Config::manualScreenWidth);
                height = static_cast<float>(Config::manualScreenHeight);
            }
            return Vector2(
                width * 0.5f,
                height * 0.5f
            );
        }

        inline Vector3 CameraPosition() {
            return OW::SnapshotCameraPosition();
        }

        inline Vector3 SnapshotLaunchPoint() {
            const Vector3 sampledPoint = CameraPosition();
            if (!FovGeometry::IsFiniteVector(sampledPoint))
                return sampledPoint;
            uint64_t sampledAtMs = 0;
            if (consumerFrame)
                sampledAtMs = consumerFrame->cameraSample.lastSuccessfulSampleMs;
            else {
                std::lock_guard<std::mutex> lock(g_viewMatrixMutex);
                sampledAtMs = viewMatrixSampleState.lastSuccessfulSampleMs;
            }
            const uint64_t nowMs = GetTickCount64();
            if (!sampledAtMs || nowMs < sampledAtMs)
                return sampledPoint;
            const c_entity local = OW::SnapshotLocalEntity();
            return ExtrapolateLaunchPoint(sampledPoint, local.velocity,
                static_cast<float>(nowMs - sampledAtMs));
        }

        using FovRuntimeContext = FovGeometry::RuntimeContext;

        inline bool IsFiniteVector(const Vector3& value) {
            return FovGeometry::IsFiniteVector(value);
        }

        inline Vector3 NormalizeVector(const Vector3& value) {
            return FovGeometry::NormalizeVector(value);
        }

        inline FovRuntimeContext SnapshotFovRuntimeContext() {
            Matrix view{}, viewXor{};
            SnapshotViewMatrices(view, viewXor);

            const auto camera = viewXor.get_location();
            const auto forward = viewXor.get_rotation();

            FovRuntimeContext context{};
            context.camera = Vector3(camera.x, camera.y, camera.z);
            context.forward = NormalizeVector(Vector3(forward.x, forward.y, forward.z));
            context.valid = IsFiniteVector(context.camera) &&
                            !IsZeroVector(context.camera) &&
                            !IsZeroVector(context.forward);
            return context;
        }

        inline float FovAngleLimitDeg(float fovDeg) {
            return Config::ClampFovDeg(fovDeg);
        }

        inline float AngularSeparationDegFromCamera(const Vector3& camera,
                                                    const Vector3& a,
                                                    const Vector3& b) {
            return FovGeometry::AngularSeparationDegFromCamera(camera, a, b);
        }

        inline float FovScoreDeg(const FovRuntimeContext& context, const Vector3& position) {
            return FovGeometry::FovScoreDeg(context, position);
        }

        inline bool IsWithinFovDeg(const FovRuntimeContext& context,
                                   const Vector3& position,
                                   float fovDeg,
                                   float* outScoreDeg = nullptr) {
            return FovGeometry::IsWithinFovDeg(
                context,
                position,
                FovAngleLimitDeg(fovDeg),
                outScoreDeg);
        }

        using CandidateFovEvaluation = FovGeometry::CandidateFovEvaluation;

        inline bool EvaluateCandidateFov(const FovRuntimeContext& context,
                                         const Vector3& rawAimPoint,
                                         const Vector3& finalAimPoint,
                                         float fixedFovDeg,
                                         FovGeometry::ResolveFovForDistanceFn resolveFov,
                                         CandidateFovEvaluation& outEvaluation) {
            return FovGeometry::EvaluateCandidateFov(
                context,
                rawAimPoint,
                finalAimPoint,
                fixedFovDeg,
                resolveFov,
                outEvaluation);
        }

        inline bool IsTrainingBot(uint64_t heroId) {
            return GameData::IsTrainingBotHeroId(heroId);
        }

        inline bool IsSpecialAimEntity(uint64_t heroId) {
            return heroId == 0x16dd || heroId == 0x16ee;
        }

        inline void SetPublishedEntityCount(size_t count) {
            published_entity_count.store(count, std::memory_order_release);
            Diagnostics::RecordEntityPublish(count);
        }

        inline size_t PublishedEntityCount() {
            return published_entity_count.load(std::memory_order_acquire);
        }

        inline bool HasPublishedEntities() {
            return PublishedEntityCount() > 0;
        }

        template<class Tick = decltype(&::GetTickCount)>
        inline bool TryPublishEntitySnapshots(
            std::vector<c_entity>&& nextEntities,
            std::vector<hpanddy>&& nextDynamicEntities,
            uint64_t expectedConnectionEpoch,
            size_t& publishedCount,
            const EntityRegistry::Snapshot* registry=nullptr,
            uint64_t expectedScene=0, Tick tick = &::GetTickCount)
        {
            // Stage 1: Construct the immutable ConsumptionFrame completely OUTSIDE authority locks.
            if (expectedScene && expectedScene != EntitySceneGeneration()) {
                ++rejectedEntitySceneResults;
                return false;
            }
            if (expectedConnectionEpoch != 0 &&
                (!RuntimeWorkersRunning() || !ProcessConnection::IsConnected() ||
                 ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch)) {
                return false;
            }

            const size_t count = nextEntities.size();
            auto frame = std::make_shared<ConsumptionFrame>();
            auto& payload = frame->MutablePayload();
            uint64_t sampleUs = 0;
            for (const auto& entity : nextEntities)
                sampleUs = (std::max)(sampleUs, entity.sample_time_us);
            frame->sampledAt = sampleUs
                ? std::chrono::steady_clock::time_point(std::chrono::microseconds(sampleUs))
                : std::chrono::steady_clock::now();
            payload.entities = std::move(nextEntities);
            payload.dynamic = std::move(nextDynamicEntities);

            // Standalone leaf snapshots (never nested with authority locks).
            // Capture sceneBeforeLeaf beforehand so Stage 2 rejects any ClearEntityScene()
            // transition that interleaved with Stage 1 (even when expectedScene == 0).
            const uint64_t sceneBeforeLeaf = EntitySceneGeneration();
            {
                std::lock_guard<std::mutex> localLock(::g_mutex);
                payload.local = local_entity;
            }
            {
                std::lock_guard<std::mutex> cameraLock(g_viewMatrixMutex);
                frame->view = viewMatrix;
                frame->camera = viewMatrix_xor;
                frame->cameraSample = viewMatrixSampleState;
            }
            if (expectedConnectionEpoch != 0 &&
                frame->cameraSample.connectionEpoch != expectedConnectionEpoch) {
                frame->view = {};
                frame->camera = {};
                frame->cameraSample = {};
            }

            // Stage 2: Short authority validation & lock-free ConsumptionFrame pointer swap
            // (holds ONLY registryLock -> bodyLock; no g_mutex, g_viewMatrixMutex,
            // consumptionFrameWaitMutex, or CV notify_all under lock).
            {
                std::unique_lock<std::mutex> registryLock(entityRegistryMonitor.mutex);
                if (expectedScene && expectedScene != EntitySceneGeneration()) {
                    ++rejectedEntitySceneResults;
                    return false;
                }
                if (registry && registry->generation) {
                    // Invalidation must publish even when the source is unreadable.
                    if (!entityRegistryMonitor.state.Accept(*registry) &&
                        (!frame->dynamic.empty() || std::any_of(frame->entities.begin(), frame->entities.end(),
                            [](const auto& value) { return value.body_valid; }))) {
                        return false;
                    }
                }
                if (expectedConnectionEpoch != 0 &&
                    (!RuntimeWorkersRunning() || !ProcessConnection::IsConnected() ||
                     ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch)) {
                    return false;
                }

                std::lock_guard<std::mutex> bodyLock(entityBodyValidityMutex);
                const uint64_t currentScene = EntitySceneGeneration();
                if (expectedScene && expectedScene != currentScene)
                    return false;
                if (currentScene != sceneBeforeLeaf)
                    return false;

                const auto previousFrame = SnapshotFrame();
                const auto& previousEntities = previousFrame->entities;
                for (const auto& value : frame->entities) {
                    const auto current = std::find_if(previousEntities.begin(), previousEntities.end(), [&](const auto& old) {
                        return old.address == value.address &&
                            old.connection_epoch == value.connection_epoch &&
                            old.scene_generation == value.scene_generation;
                    });
                    if (current != previousEntities.end() &&
                        int32_t(value.anchor_sample_tick_ms - current->anchor_sample_tick_ms) < 0) {
                        return false;
                    }
                    const auto authority = entityBodyAuthorities.find(value.address);
                    if (value.body_valid && (authority == entityBodyAuthorities.end() || !authority->second.alive))
                        return false;
                    // Revoked seats may publish unavailable metadata; they cannot displace an admitted successor.
                    const bool invalidation = !value.body_valid && (authority == entityBodyAuthorities.end() ||
                        (value.body_authority_revision && !authority->second.admitted &&
                         authority->second.generation == value.actor_generation &&
                         authority->second.epoch == value.connection_epoch &&
                         authority->second.scene == value.scene_generation));
                    if ((value.body_authority_revision || value.body_valid || authority != entityBodyAuthorities.end()) &&
                        !invalidation &&
                        !EntityBodyAuthorityMatchesLocked(
                            {value.address, value.LinkParent, value.HeroID, value.match_id, value.last_discovered_tick_ms},
                            value.actor_generation, value.body_authority_revision, value.connection_epoch,
                            value.scene_generation, value.body_absence_revision)) {
                        return false;
                    }
                    if (authority != entityBodyAuthorities.end() && registry &&
                        authority->second.registry != registry->generation) {
                        return false;
                    }
                }

                activeEntityBodies.clear();
                for (auto& value : payload.entities) {
                    if (value.body_valid && value.roster_state == EntityRosterState::Fresh &&
                        value.Alive && value.HasFreshLifeState(tick()) && value.scene_generation == currentScene &&
                        PresentationTiming::Fresh(value.anchor_sample_tick_ms, tick())) {
                        value.body_valid = TryActivateEntityBodyLocked(
                            {value.address, value.LinkParent, value.HeroID, value.match_id, value.last_discovered_tick_ms},
                            value.actor_generation, value.scene_generation, tick(), value.body_absence_revision,
                            value.body_authority_revision, value.connection_epoch);
                    } else {
                        value.body_valid = false;
                    }
                    if (!value.body_valid && value.roster_state == EntityRosterState::Fresh) {
                        value.roster_state = EntityRosterState::Missing;
                        value.Alive = false;
                        value.Vis = false;
                    }
                }

                // Only verified local observations populate local_entity. Its confirmed affiliation
                // belongs to this scene, not to the current body's life/death authority revision.
                const bool localTeamKnown = payload.local.team_known && payload.local.address &&
                    payload.local.actor_generation &&
                    payload.local.connection_epoch == ProcessConnection::ConnectionEpoch() &&
                    payload.local.scene_generation == currentScene;
                payload.local.team_known = localTeamKnown;
                for (auto& value : payload.entities) {
                    value.team_known = value.team_known && localTeamKnown;
                    value.Team = value.team_known && value.address != payload.local.address &&
                        (c_entity::IsDeathmatchTeamKey(value.team_key) ||
                         c_entity::IsDeathmatchTeamKey(payload.local.team_key) ||
                         value.team_key != payload.local.team_key);
                    if (GameData::IsFriendlyTrainingBotHeroId(value.HeroID))
                        value.Team = false;
                }

                frame->sequence = previousFrame->sequence + 1;
                StorePublishedFrame(frame);
            }

            // Stage 3: ALL locks released — broadcast frameSeq wakeup & record publish telemetry.
            NotifyFramePublished();
#ifdef UNLEASHED_SELF_TESTS
            {
                std::lock_guard<std::mutex> lock(::g_mutex);
                entities = frame->entities;
                hp_dy_entities = frame->dynamic;
            }
#endif
            SetPublishedEntityCount(count);
            Diagnostics::SetEntityCount(count);
            publishedCount = count;
            return true;
        }

        // Publishes a camera-only tick (300 Hz ViewMatrix interleaved with lower-rate entity hot reads)
        // by cloning the latest immutable ConsumptionFrame with fresh camera matrices and broadcasting
        // NotifyFramePublished() strictly outside authority locks so aimbot / 1kHz humanizer keep 300 Hz feedback.
        inline bool TryPublishCameraOnlyFrame(
            uint64_t expectedConnectionEpoch,
            uint64_t expectedScene)
        {
            if (expectedScene && expectedScene != EntitySceneGeneration())
                return false;
            if (expectedConnectionEpoch != 0 &&
                (!RuntimeWorkersRunning() || !ProcessConnection::IsConnected() ||
                 ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch)) {
                return false;
            }

            // Capture sceneBeforeLeaf before reading the standalone camera leaf so Stage 2
            // rejects any interleaved ClearEntityScene() even when expectedScene == 0.
            const uint64_t sceneBeforeLeaf = EntitySceneGeneration();
            Matrix nextView{};
            Matrix nextCamera{};
            ViewMatrixSampleState nextSample{};
            {
                std::lock_guard<std::mutex> cameraLock(g_viewMatrixMutex);
                nextView = viewMatrix;
                nextCamera = viewMatrix_xor;
                nextSample = viewMatrixSampleState;
            }
            if (!nextSample.valid)
                return false;
            if (expectedConnectionEpoch != 0 &&
                nextSample.connectionEpoch != expectedConnectionEpoch) {
                return false;
            }

            {
                std::lock_guard<std::mutex> registryLock(entityRegistryMonitor.mutex);
                const uint64_t currentScene = EntitySceneGeneration();
                if (expectedScene && expectedScene != currentScene)
                    return false;
                if (currentScene != sceneBeforeLeaf)
                    return false;
                if (expectedConnectionEpoch != 0 &&
                    (!RuntimeWorkersRunning() || !ProcessConnection::IsConnected() ||
                     ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch)) {
                    return false;
                }
                const auto previousFrame = SnapshotFrame();
                auto frame = ConsumptionFrame::WithUpdatedCamera(
                    *previousFrame,
                    nextView,
                    nextCamera,
                    nextSample,
                    previousFrame->sequence + 1);
                StorePublishedFrame(std::move(frame));
            }

            NotifyFramePublished();
            return true;
        }

        inline size_t PublishEntitySnapshots(std::vector<c_entity>&& nextEntities,
                                             std::vector<hpanddy>&& nextDynamicEntities) {
            size_t publishedCount = 0;
            TryPublishEntitySnapshots(
                std::move(nextEntities),
                std::move(nextDynamicEntities),
                0,
                publishedCount);
            return publishedCount;
        }

        inline std::vector<c_entity> SnapshotEntities() {
            const auto frame=consumerFrame?consumerFrame:SnapshotFrame();
            return frame->entities;
        }

        inline std::vector<hpanddy> SnapshotDynamicEntities() {
            const auto frame=consumerFrame?consumerFrame:SnapshotFrame();
            return frame->dynamic;
        }

        inline c_entity SnapshotLocalEntity() {
            return OW::SnapshotLocalEntity();
        }

        inline bool IsValidIndex(int index, size_t size) {
            return index >= 0 && static_cast<size_t>(index) < size;
        }

        inline Contour::Identity ContourIdentity(const c_entity& entity) {
            return {entity.roster_key ? entity.roster_key : entity.address,
                entity.actor_generation,entity.scene_generation,entity.connection_epoch};
        }
        inline thread_local std::vector<std::pair<Contour::Identity,bool>> contourVisibility;
        inline thread_local Contour::Observation lastContourObservation;
        inline bool SelectionVisible(const c_entity& entity) {
            // Preserve the native UN visibility result. Contour is only a
            // fallback in global Vision mode for candidates rejected by native Vis.
            if (entity.Vis) return true;
            if (UI::Preferences::ActiveVisibilityMode() !=
                static_cast<int>(UI::Preferences::VisibilityMode::Vision))
                return entity.Vis;
            const auto identity=ContourIdentity(entity);
            for(const auto& entry:contourVisibility) if(entry.first==identity) return entry.second;
            return false;
        }
        inline void ResetContourSelection() { contourVisibility.clear();lastContourObservation={}; }

        inline bool IsRuntimeTargetValidStage0(const c_entity& entity) {
            if (!entity.team_known) return false;
            if (!entity.HasUsableBody(GetTickCount(),EntitySceneGeneration())) return false;
            if (entity.roster_state != EntityRosterState::Fresh) return false;
            if (!PresentationTiming::Fresh(entity.anchor_sample_tick_ms, GetTickCount())) return false;
            if (!entity.address || !entity.Alive) return false;
            if(Config::targetAimPlanEnabled) {
                const auto& plan=Config::View_aimPlan();
                if(!AimPlan::EligiblePreGeometryStage0(plan.selection,AimPlan::Resolve(plan,entity.HeroID),
                    entity.HeroID,entity.PlayerHealth,entity.PlayerHealthMax)) return false;
            }
            return true;
        }

        inline bool IsRuntimeTargetValid(const c_entity& entity, bool requireVisible = true) {
            if (!entity.team_known) return false;
            if (!entity.HasUsableBody(GetTickCount(),EntitySceneGeneration())) return false;
            if (entity.roster_state != EntityRosterState::Fresh) return false;
            if (!PresentationTiming::Fresh(entity.anchor_sample_tick_ms, GetTickCount())) return false;
            if (!entity.address || !entity.Alive) return false;
            if (requireVisible && !SelectionVisible(entity)) return false;
            if(Config::targetAimPlanEnabled) {
                const auto& plan=Config::View_aimPlan();
                if(!AimPlan::Eligible(plan.selection,AimPlan::Resolve(plan,entity.HeroID),
                    entity.HeroID,entity.PlayerHealth,entity.PlayerHealthMax,SelectionVisible(entity))) return false;
            }
            return true;
        }

        // Protection Filter is a slot-owned hard gate.  Keep the freshness
        // boundary in one helper so target selection and behavior consumers do
        // not accidentally reject protected targets when the filter is off.
        inline bool ProtectionFilterPasses(const c_entity& entity,
                                           bool requireTargetable) {
            bool staleHealth = false;
            const bool allowed = TargetPipeline::ProtectionFilterPasses(
                entity.Team,
                requireTargetable,
                entity.imort,
                entity.barrprot,
                entity.health_sample_tick_ms,
                GetTickCount(),
                &staleHealth);
            if (staleHealth) {
                Diagnostics::Aim("target.protection rejected reason=stale_health_sample");
            }
            return allowed;
        }

        inline bool ProtectionFilterPasses(const c_entity& entity) {
            return ProtectionFilterPasses(
                entity,
                Config::slotTargetRules.active &&
                    Config::slotTargetRules.requireTargetable);
        }

        inline bool TryEntityAtStage0(int index, c_entity& entity) {
            const auto snapshot = SnapshotEntities();
            if (!IsValidIndex(index, snapshot.size())) return false;
            entity = snapshot[static_cast<size_t>(index)];
            return IsRuntimeTargetValidStage0(entity);
        }

        inline bool TryEntityAt(int index, c_entity& entity, bool requireVisible = false) {
            const auto snapshot = SnapshotEntities();
            if (!IsValidIndex(index, snapshot.size())) return false;
            entity = snapshot[static_cast<size_t>(index)];
            return IsRuntimeTargetValid(entity, requireVisible);
        }

        inline bool TargetTeamMatches(const c_entity& entity,
                                      int teamMode,
                                      const c_entity& local,
                                      const Config::SlotTargetRules* rulesOverride = nullptr) {
            if (!entity.team_known || !local.team_known) return false;
            if (entity.address == local.address)
                return false;

            const auto& rules = rulesOverride ? *rulesOverride : Config::slotTargetRules;
            if(rules.active) {
                if (rules.maxTargetSpeedMps > 0.0f) {
                    const Vector3 velocity = entity.velocity;
                    const float speed = std::sqrt(
                        velocity.X * velocity.X +
                        velocity.Y * velocity.Y +
                        velocity.Z * velocity.Z);
                    if (std::isfinite(speed) && speed > rules.maxTargetSpeedMps)
                        return false;
                }
                if (rules.requireTargetable) {
                    if (!ProtectionFilterPasses(entity, true))
                        return false;
                }
                if(!entity.Team) {
                    if(!std::isfinite(entity.PlayerHealthMax)||entity.PlayerHealthMax<=0 ||
                       entity.PlayerHealth/entity.PlayerHealthMax*100.f>rules.allyHealthMaxPercent) return false;
                } else {
                    if(rules.ignoreSombraStealth && entity.HeroID==eHero::HERO_SOMBRA &&
                       (!entity.sombraStealthKnown || entity.sombraStealth))return false;
                }
            }
            switch (teamMode) {
            case 0:  return entity.Team;  // Enemies
            case 1:  return !entity.Team; // Allies
            case 2:  return true;         // All
            default: return entity.Team;
            }
        }

        inline bool IsSelectableCandidate(const c_entity& entity, int teamMode, const c_entity& local) {
            return IsRuntimeTargetValid(entity, false) && TargetTeamMatches(entity, teamMode, local);
        }

        inline Vector3 SemanticSkeletonRawPosition(const c_entity& entity, SkeletonSemantics::Slot semantic) {
            const size_t slot = SkeletonSemantics::SlotIndex(semantic);
            Vector3 point{};
            if (!entity.TrySkeletonPoint(slot, point))
                return {};
            return point != entity.pos ? point : Vector3{};
        }

        inline Vector3 CachedSkeletonBoneRawPosition(const c_entity& entity,int boneId) {
            const auto ids=entity.GetRenderSkel();
            for(size_t slot=0;slot<ids.size();++slot) {
                if(ids[slot] != boneId)
                    continue;
                const auto point = SemanticSkeletonRawPosition(entity, static_cast<SkeletonSemantics::Slot>(slot));
                if (!IsZeroVector(point))
                    return point;
            }
            return {};
        }

        inline Vector3 CoreBoneRawPosition(const c_entity& entity, int boneId) {
            const size_t slot = boneId == BONE_HEAD ? 0 : boneId == BONE_NECK ? 1 : 2;
            const auto source = entity.core_anchor_source[slot];
            if (source == SkeletonSemantics::CoreAnchorSource::Unavailable)
                return {};
            if (source == SkeletonSemantics::CoreAnchorSource::ObservedBone) {
                const bool observedBotChest = slot == 2 && GameData::IsTrainingBotHeroId(entity.HeroID) &&
                    entity.rotation_valid && entity.skeleton_form != SkeletonSemantics::Form::Unknown && entity.skeleton_revision != 0 &&
                    entity.cached_bot_chest_bone_valid && IsFiniteVector(entity.cached_bot_chest_bone) &&
                    !IsZeroVector(entity.cached_bot_chest_bone);
                if (!observedBotChest &&
                    IsZeroVector(SemanticSkeletonRawPosition(entity, static_cast<SkeletonSemantics::Slot>(slot))))
                    return {};
            }
            const Vector3 point = slot == 0 ? entity.head_pos : slot == 1 ? entity.neck_pos : entity.chest_pos;
            return IsFiniteVector(point) && !IsZeroVector(point) && point != entity.pos ? point : Vector3{};
        }

        inline Vector3 CoreBoneHitboxCenter(const c_entity& entity, int boneId) {
            Vector3 nativeCenter{};
            if (TryResolveNativeHitboxCenter(entity, boneId, nativeCenter))
                return nativeCenter;
            const Vector3 point = CoreBoneRawPosition(entity, boneId);
            return IsZeroVector(point) || !entity.rotation_valid ? point : ResolveBoneHitboxCenter(entity, boneId, point);
        }

        inline bool TryResolveSkeletonBonePoint(const c_entity& entity,
                                                std::size_t renderSlot,
                                                int& outBoneId,
                                                Vector3& outPoint,
                                                SkeletonSemantics::CoreAnchorSource* outSource = nullptr) {
            if (outSource)
                *outSource = SkeletonSemantics::CoreAnchorSource::Unavailable;
            if (renderSlot >= entity.skeleton_bones.size() ||
                renderSlot >= entity.skeleton_bone_valid.size()) {
                return false;
            }

            const int boneId = Plexies20260609::HitboxBoneIdForRenderSlot(renderSlot);
            if (boneId == Plexies20260609::kUnusedRenderSkeletonBone)
                return false;

            Vector3 hitboxCenter{};
            if (TryResolveNativeHitboxCenter(entity, boneId, hitboxCenter)) {
                outBoneId = boneId;
                outPoint = hitboxCenter;
                if (outSource)
                    *outSource = SkeletonSemantics::CoreAnchorSource::ObservedBone;
                return true;
            }

            Vector3 rawPoint{};
            SkeletonSemantics::CoreAnchorSource source = SkeletonSemantics::CoreAnchorSource::ObservedBone;
            if (renderSlot < 3) {
                rawPoint = CoreBoneRawPosition(entity, boneId);
                source = entity.core_anchor_source[renderSlot];
            } else {
                rawPoint = SemanticSkeletonRawPosition(entity, static_cast<SkeletonSemantics::Slot>(renderSlot));
            }

            if (IsZeroVector(rawPoint) || rawPoint == entity.pos || !IsFiniteVector(rawPoint))
                return false;

            hitboxCenter = entity.rotation_valid
                ? ResolveBoneHitboxCenter(entity, boneId, rawPoint) : rawPoint;
            if (IsZeroVector(hitboxCenter) || !IsFiniteVector(hitboxCenter))
                return false;

            outBoneId = boneId;
            outPoint = hitboxCenter;
            if (outSource)
                *outSource = source;
            return true;
        }

        struct OrderedSkeletonPoint {
            int boneId = Plexies20260609::kUnusedRenderSkeletonBone;
            Vector3 point{};
            float score = (std::numeric_limits<float>::max)();
        };

        // Collects all valid skeleton bone points inside rawMask ordered closest-first (deduplicated
        // by boneId) so Ray mode NearestHitbox can fall back cleanly to exposed bones when the
        // nearest bone is occluded behind cover.
        inline std::size_t CollectOrderedSelectedSkeletonPoints(
            const c_entity& entity,
            SkeletonBoneMask rawMask,
            const FovRuntimeContext& fovContext,
            const Matrix& view,
            const Vector2& crosshair,
            std::array<OrderedSkeletonPoint, 8>& outPoints,
            int preferredBoneId = Plexies20260609::kUnusedRenderSkeletonBone,
            int selectionMode = 2,
            int retainedBoneId = Plexies20260609::kUnusedRenderSkeletonBone) {
            const SkeletonBoneMask mask = NormalizeSkeletonBoneMask(rawMask);
            std::array<OrderedSkeletonPoint, Plexies20260609::kSkeletonSlotCount> all{};
            std::size_t allCount = 0;

            for (std::size_t renderSlot = 0;
                 renderSlot < kSkeletonBoneGroupForRenderSlot.size();
                 ++renderSlot) {
                if (!SkeletonBoneMaskIncludesRenderSlot(mask, renderSlot))
                    continue;

                int boneId = Plexies20260609::kUnusedRenderSkeletonBone;
                Vector3 point{};
                if (!TryResolveSkeletonBonePoint(entity, renderSlot, boneId, point))
                    continue;

                float score = fovContext.valid
                    ? TargetingDetail::FovScoreDeg(fovContext, point)
                    : crosshair.Distance(view.WorldToScreen(point));
                if (!std::isfinite(score))
                    continue;

                if (selectionMode == 1 && boneId == preferredBoneId)
                    score *= 0.35f;
                else if (boneId == BONE_CHEST || boneId == BONE_PELVIS)
                    score *= 0.90f;
                if (boneId == retainedBoneId)
                    score *= 0.72f;

                bool updated = false;
                for (std::size_t k = 0; k < allCount; ++k) {
                    if (all[k].boneId == boneId) {
                        if (score < all[k].score) {
                            all[k].point = point;
                            all[k].score = score;
                        }
                        updated = true;
                        break;
                    }
                }
                if (!updated && allCount < all.size()) {
                    all[allCount++] = OrderedSkeletonPoint{boneId, point, score};
                }
            }

            std::stable_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(allCount),
                [](const OrderedSkeletonPoint& a, const OrderedSkeletonPoint& b) {
                    return a.score < b.score;
                });
            const std::size_t outCount = (std::min)(allCount, outPoints.size());
            for (std::size_t i = 0; i < outCount; ++i)
                outPoints[i] = all[i];
            return outCount;
        }

        inline bool TrySelectClosestSelectedSkeletonPoint(
            const c_entity& entity,
            SkeletonBoneMask rawMask,
            const FovRuntimeContext& fovContext,
            const Matrix& view,
            const Vector2& crosshair,
            int& outBoneId,
            Vector3& outPoint,
            int preferredBoneId = Plexies20260609::kUnusedRenderSkeletonBone,
            int selectionMode = 2,
            float* outScore = nullptr,
            int retainedBoneId = Plexies20260609::kUnusedRenderSkeletonBone) {
            std::array<OrderedSkeletonPoint, 8> ordered{};
            if (CollectOrderedSelectedSkeletonPoints(
                    entity, rawMask, fovContext, view, crosshair, ordered,
                    preferredBoneId, selectionMode, retainedBoneId) == 0) {
                return false;
            }
            outBoneId = ordered[0].boneId;
            outPoint = ordered[0].point;
            if (outScore) *outScore = ordered[0].score;
            return true;
        }

        inline bool ComputeAngularErrorDeg(const FovRuntimeContext& fovContext,
                                           const Vector3& targetPoint,
                                           float& outYawDeg,
                                           float& outPitchDeg) {
            outYawDeg = 0.0f;
            outPitchDeg = 0.0f;
            if (!fovContext.valid || !IsFiniteVector(targetPoint))
                return false;
            const Vector3 unitDelta = NormalizeVector(targetPoint - fovContext.camera);
            const Vector3 unitForward = NormalizeVector(fovContext.forward);
            if (IsZeroVector(unitDelta) || IsZeroVector(unitForward))
                return false;
            const Vector3 camEuler = DirectionToAimEuler(unitForward);
            const Vector3 tgtEuler = DirectionToAimEuler(unitDelta);
            outYawDeg = WrapDegrees180(RAD2DEG(tgtEuler.Y - camEuler.Y));
            outPitchDeg = RAD2DEG(tgtEuler.X - camEuler.X);
            return std::isfinite(outYawDeg) && std::isfinite(outPitchDeg);
        }

        // Prefers explicit native CriticalState::Critical shapes for HeadOnly/HeadThenBody (§7.2).
        // Never fabricates critical from CriticalState::Unknown.
        inline bool TryResolveExplicitCriticalHitboxPoint(const c_entity& entity,
                                                          const FovRuntimeContext& fovContext,
                                                          const Matrix& view,
                                                          const Vector2& crosshair,
                                                          int& outBoneId,
                                                          Vector3& outPoint) {
            if (!NativeHitboxSampleUsable(entity, GetTickCount()))
                return false;
            const auto& sample = entity.native_hitboxes;
            const float worldScale = (std::min)({
                sample.world.record.scale[0],
                sample.world.record.scale[1],
                sample.world.record.scale[2]});
            const Vector3 shapeShift = entity.pos - sample.world.sampleAnchor;
            if (!std::isfinite(worldScale) || worldScale <= 0.0f || !IsFiniteVector(shapeShift))
                return false;

            bool found = false;
            float bestScore = (std::numeric_limits<float>::max)();
            for (size_t i = 0; i < sample.shapes.size() && i < sample.poses.size(); ++i) {
                const auto& source = sample.shapes[i];
                const auto& pose = sample.poses[i];
                if (source.critical != ModelShapes::CriticalState::Critical ||
                    !pose.Valid() || !std::isfinite(source.radius) || source.radius <= 0.0f) {
                    continue;
                }
                const Vector3 a = sample.world.TransformPoint(ModelShapes::Transform(source.a, pose)) + shapeShift;
                const Vector3 b = sample.world.TransformPoint(ModelShapes::Transform(source.b, pose)) + shapeShift;
                const Vector3 center = (a + b) * 0.5f;
                if (!IsFiniteVector(center) || IsZeroVector(center))
                    continue;
                const float score = fovContext.valid
                    ? TargetingDetail::FovScoreDeg(fovContext, center)
                    : crosshair.Distance(view.WorldToScreen(center));
                if (!std::isfinite(score))
                    continue;
                if (!found || score < bestScore) {
                    found = true;
                    bestScore = score;
                    outBoneId = source.boneId >= 0 ? source.boneId : BONE_HEAD;
                    outPoint = center;
                }
            }
            return found;
        }

        // Resolves the best point belonging to a single SkeletonBoneMask group bit.
        inline bool TryResolveBoneGroupPoint(const c_entity& entity,
                                             SkeletonBoneMask groupMask,
                                             bool preferExplicitCritical,
                                             const FovRuntimeContext& fovContext,
                                             const Matrix& view,
                                             const Vector2& crosshair,
                                             int& outBoneId,
                                             Vector3& outPoint,
                                             int retainedBoneId = Plexies20260609::kUnusedRenderSkeletonBone,
                                             bool* outUsedExplicitCritical = nullptr) {
            if (outUsedExplicitCritical)
                *outUsedExplicitCritical = false;
            if (preferExplicitCritical && groupMask == kSkeletonBoneHead) {
                if (TryResolveExplicitCriticalHitboxPoint(
                        entity, fovContext, view, crosshair, outBoneId, outPoint)) {
                    if (outUsedExplicitCritical)
                        *outUsedExplicitCritical = true;
                    return true;
                }
            }
            bool found = false;
            float bestScore = (std::numeric_limits<float>::max)();
            for (std::size_t renderSlot = 0;
                 renderSlot < kSkeletonBoneGroupForRenderSlot.size();
                 ++renderSlot) {
                if ((kSkeletonBoneGroupForRenderSlot[renderSlot] & groupMask) == 0)
                    continue;
                int boneId = Plexies20260609::kUnusedRenderSkeletonBone;
                Vector3 point{};
                if (!TryResolveSkeletonBonePoint(entity, renderSlot, boneId, point))
                    continue;
                float score = fovContext.valid
                    ? TargetingDetail::FovScoreDeg(fovContext, point)
                    : crosshair.Distance(view.WorldToScreen(point));
                if (!std::isfinite(score))
                    continue;
                if (boneId == retainedBoneId)
                    score *= 0.85f;
                if (!found || score < bestScore) {
                    found = true;
                    bestScore = score;
                    outBoneId = boneId;
                    outPoint = point;
                }
            }
            return found;
        }

        struct ContourProjectionCache {
            std::uint64_t gameSequence=0,sequence=0,epoch=0,revision=0,scene=0,connection=0;
            Matrix view{};
            std::vector<Contour::ProjectedActor> actors;
            std::map<std::pair<std::size_t,std::uint16_t>,Contour::Observation> observations;
        };
        inline thread_local ContourProjectionCache contourProjectionCache;
        inline thread_local std::optional<V2::Vision::Settings> lastContourSettings;

        struct ContourEvaluation {
            bool enabled=false;
            const ConsumptionFrame& game;
            V2::Vision::Settings settings{};
            std::shared_ptr<const V2::Vision::Frame> image;
            std::vector<Contour::ProjectedActor> actors;
            double now=0;
            explicit ContourEvaluation(const ConsumptionFrame& frame,bool active) : enabled(active),game(frame) {
                if(!enabled) return;
                image=V2::Vision::GetService().Snapshot(settings);now=V2::Vision::MonotonicMs();
                if(!lastContourSettings || *lastContourSettings!=settings) {
                    lastContourObservation={};contourProjectionCache={};lastContourSettings=settings;
                }
                contourVisibility.clear();
                if(image && (image->epoch!=lastContourObservation.evidence.epoch ||
                    image->settingsRevision!=lastContourObservation.evidence.revision)) lastContourObservation={};
                // Both clocks are local steady-clock receipt/publication times.
                // This bounds local skew; it does not measure HDMI latency.
                const double sampled=std::chrono::duration<double,std::milli>(frame.sampledAt.time_since_epoch()).count();
                if(image && (!std::isfinite(sampled)||std::fabs(sampled-image->arrivalMs)>settings.maxFrameAgeMs)) image.reset();
                auto& cache=contourProjectionCache;
                const bool cached=image && game.sequence && cache.gameSequence==game.sequence &&
                    cache.sequence==image->sequence && cache.epoch==image->epoch && cache.revision==image->settingsRevision &&
                    cache.scene==game.local.scene_generation && cache.connection==game.local.connection_epoch &&
                    std::memcmp(&cache.view,&game.view,sizeof(Matrix))==0;
                if(cached) actors=cache.actors;
                else {
                cache={};
                actors.resize(game.entities.size());
                for(std::size_t i=0;i<game.entities.size();++i) {
                    const auto& entity=game.entities[i];auto& actor=actors[i];actor.identity=ContourIdentity(entity);
                    if(!image || !entity.team_known || !entity.Alive || !entity.address ||
                        entity.roster_state!=EntityRosterState::Fresh ||
                        !entity.HasUsableBody(GetTickCount(),EntitySceneGeneration()) ||
                        !PresentationTiming::Fresh(entity.anchor_sample_tick_ms,GetTickCount())) continue;
                    Vector2 rootScreen{};
                    if(entity.pos!=Vector3{} && Contour::Project(game.view,entity.pos,image->width,image->height,rootScreen))
                        actor.root=rootScreen;
                    for(std::size_t slot=0;slot<kSkeletonBoneGroupForRenderSlot.size();++slot) {
                        int id=0;Vector3 world{};Vector2 screen{};
                        if(TryResolveSkeletonBonePoint(entity,slot,id,world) &&
                            Contour::Project(game.view,world,image->width,image->height,screen)) {
                            const float radius=ResolveBoneHitboxRadius(entity.HeroID,id,0.0f);
                            float supportRadius=0;
                            if(radius>0) for(const auto& delta:std::array<Vector3,6>{Vector3(radius,0,0),Vector3(-radius,0,0),
                                Vector3(0,radius,0),Vector3(0,-radius,0),Vector3(0,0,radius),Vector3(0,0,-radius)}) {
                                Vector2 extent{};
                                if(Contour::Project(game.view,world+delta,image->width,image->height,extent))
                                    supportRadius=(std::max)(supportRadius,screen.Distance(extent));
                            }
                            if(supportRadius>0) supportRadius=(std::min)(settings.associationRadiusPx,supportRadius*1.5f+2.f);
                            actor.bones.push_back({id,slot,world,screen,supportRadius});
                        }
                    }
                }
                if(image) {
                    cache.gameSequence=game.sequence;cache.sequence=image->sequence;cache.epoch=image->epoch;
                    cache.revision=image->settingsRevision;cache.scene=game.local.scene_generation;
                    cache.connection=game.local.connection_epoch;cache.view=game.view;cache.actors=actors;
                }
                }
                for(std::size_t i=0;i<actors.size();++i) {
                    const auto observation=Resolve(i,0xffffu);
                    // Retention preserves identity for diagnostics only. It is
                    // not a current screen observation and cannot make a
                    // hidden actor selectable.
                    contourVisibility.push_back({actors[i].identity,
                        observation.evidence.exposed && observation.evidence.fresh});
                }
            }
            Contour::Observation Resolve(std::size_t index,std::uint16_t slots) const {
                Contour::Observation observation{};
                if(!enabled || index>=actors.size()) return observation;
                observation.evidence.identity=actors[index].identity;
                if(image) {
                    auto& cache=contourProjectionCache.observations;
                    const auto key=std::make_pair(index,slots);
                    const auto found=cache.find(key);
                    if(found!=cache.end()) observation=found->second;
                    else {
                        observation=Contour::Associate(*image,settings,game.view,actors,index,slots,now);
                        cache.emplace(key,observation);
                    }
                }
                if(observation.evidence.exposed) return observation;
                const auto& prior=lastContourObservation;
                const double continuityMs=image ? image->arrivalMs : now;
                bool priorBoneAllowed=false;
                for(std::size_t slot=0;slot<16;++slot)
                    if((slots&(std::uint16_t(1u)<<slot)) && Plexies20260609::HitboxBoneIdForRenderSlot(slot)==prior.boneId)
                        priorBoneAllowed=true;
                if(settings.enabled && priorBoneAllowed && prior.evidence.identity==actors[index].identity && prior.evidence.fresh &&
                    prior.evidence.sequence && continuityMs>=prior.evidence.capturedMs &&
                    continuityMs-prior.evidence.capturedMs<=settings.lostGraceMs &&
                    (!image || (image->epoch==prior.evidence.epoch && image->settingsRevision==prior.evidence.revision))) {
                    observation=prior;observation.retained=true;observation.evidence.fresh=false;
                    observation.evidence.exposed=false;observation.evidence.touching=false;observation.evidence.inside=false;
                    if(image) {
                        observation.evidence.fresh=V2::Vision::IsFresh(*image,settings,now);
                        observation.evidence.sequence=image->sequence;observation.evidence.capturedMs=image->arrivalMs;
                    }
                }
                return observation;
            }
            Contour::Observation ResolveMask(std::size_t index,SkeletonBoneMask mask) const {
                return Resolve(index,Contour::RenderSlotsForMask(mask));
            }
            bool Visible(std::size_t index) const {
                return index<contourVisibility.size() && contourVisibility[index].second;
            }
        };

        inline Vector3 ConfiguredBonePosition(const c_entity& entity, int boneSetting) {
            const int normalized = Config::NormalizeAimBone(boneSetting);
            const int boneId = AimBoneToSkeletonBoneId(normalized);
            return CoreBoneHitboxCenter(entity, boneId);
        }

        inline bool TrySelectClosestCoreAimPoint(const c_entity& entity,
                                                 const FovRuntimeContext& fovContext,
                                                 const Matrix& view,
                                                 const Vector2& crosshair,
                                                 int& outBoneId,
                                                 Vector3& outPoint,
                                                 float* outScore = nullptr) {
            static constexpr std::array<int, 3> kCoreBones{
                BONE_HEAD,
                BONE_NECK,
                BONE_CHEST,
            };

            bool found = false;
            float bestScore = (std::numeric_limits<float>::max)();
            for (int boneId : kCoreBones) {
                const Vector3 point = CoreBoneHitboxCenter(entity, boneId);
                if (IsZeroVector(point) || point == entity.pos || !IsFiniteVector(point))
                    continue;

                const float score = fovContext.valid
                    ? TargetingDetail::FovScoreDeg(fovContext, point)
                    : crosshair.Distance(view.WorldToScreen(point));
                if (!std::isfinite(score))
                    continue;

                if (!found || score < bestScore) {
                    found = true;
                    bestScore = score;
                    outBoneId = boneId;
                    outPoint = point;
                }
            }

            if (found && outScore)
                *outScore = bestScore;
            return found;
        }

        inline bool DistancePassesAimFilter(float distance,
                                            bool currentTarget = false) {
            if (!std::isfinite(distance) || distance < 0.0f)
                return false;
            const float rawMin = Config::View_aimbotMinDist();
            const float rawMax = Config::View_aimbotMaxDist();
            const float minDistance = std::isfinite(rawMin) ? std::clamp(rawMin, 0.0f, 500.0f) : 0.0f;
            const float maxDistance = std::isfinite(rawMax) ? std::clamp(rawMax, 0.0f, 500.0f) : 0.0f;
            if (minDistance > 0.0f && distance < minDistance)
                return false;
            const float effectiveMaxDistance =
                TrackingContinuityPolicy::EffectiveMaxDistance(
                    maxDistance,
                    currentTarget);
            if (effectiveMaxDistance > 0.0f && distance > effectiveMaxDistance)
                return false;
            return true;
        }

        inline uint64_t StableTargetKey(const c_entity& entity) {
            if (entity.roster_key != 0)
                return entity.roster_key;
            return entity.address ? entity.address : entity.LinkBase;
        }

        inline DWORD ResolveAimSessionTimeoutMs() {
            const float raw = Config::View_aimbotMaxAim();
            if (!std::isfinite(raw))
                return 0;
            const float value = std::clamp(raw, 0.0f, 100.0f);
            if (value <= 0.0f || value >= 100.0f)
                return 0;
            return static_cast<DWORD>(value * 20.0f);
        }

        inline TargetLockPolicy ResolveTargetLockPolicy() {
            TargetLockPolicy policy{};
            policy.traceMode = ClampTraceMode(Config::View_aimbotTrace());
            policy.unlockMode = ClampUnlockMode(Config::View_aimbotUnlock());
            policy.minLockMs = static_cast<float>(ResolvePolicySliderMs(Config::View_aimbotLockTime()));
            policy.maxLockMs = static_cast<float>(ResolveAimSessionTimeoutMs());
            policy.retargetHysteresis = std::clamp(Config::View_aimbotStickiness(), 0.0f, 100.0f);
            return policy;
        }

        inline TargetLockRuntime SnapshotTargetLockRuntime() {
            std::lock_guard<std::mutex> lock(target_lock_mutex);
            return target_lock_runtime;
        }

        inline std::mutex& LastTargetCandidateMutex() {
            static std::mutex mutex;
            return mutex;
        }

        inline TargetCandidate& LastTargetCandidateStorage() {
            static TargetCandidate candidate{};
            return candidate;
        }

        inline TargetSolution& LastTargetSolutionStorage() {
            static TargetSolution solution{};
            return solution;
        }

        inline void StoreLastTargetCandidate(const TargetCandidate& candidate) {
            std::lock_guard<std::mutex> lock(LastTargetCandidateMutex());
            LastTargetCandidateStorage() = candidate;
            LastTargetSolutionStorage() = TargetSolution::FromCandidate(candidate);
        }

        inline void StoreLastTargetSolution(const TargetSolution& solution) {
            std::lock_guard<std::mutex> lock(LastTargetCandidateMutex());
            LastTargetSolutionStorage() = solution;
            LastTargetCandidateStorage() = solution.ToCandidate();
        }

        inline TargetCandidate SnapshotLastTargetCandidate() {
            std::lock_guard<std::mutex> lock(LastTargetCandidateMutex());
            return LastTargetCandidateStorage();
        }

        inline TargetSolution SnapshotLastTargetSolution() {
            std::lock_guard<std::mutex> lock(LastTargetCandidateMutex());
            return LastTargetSolutionStorage();
        }

        inline std::mutex& RuntimeIntentEngineMutex() {
            static std::mutex mutex;
            return mutex;
        }

        inline IntentEngine& RuntimeIntentEngineStorage() {
            static IntentEngine engine{};
            return engine;
        }

        inline uint64_t MonotonicNowUs() {
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now).count());
        }

        inline void ResetIntentEngine() {
            std::lock_guard<std::mutex> lock(RuntimeIntentEngineMutex());
            RuntimeIntentEngineStorage().Reset();
        }

        inline void RecordIntentProgramSent(const Vector3& acceptedAngularCommandRad,
                                            uint64_t nowUs = 0) {
            if (!std::isfinite(acceptedAngularCommandRad.X) ||
                !std::isfinite(acceptedAngularCommandRad.Y)) {
                return;
            }
            const float deltaPitchDeg = RAD2DEG(acceptedAngularCommandRad.X);
            const float deltaYawDeg = RAD2DEG(acceptedAngularCommandRad.Y);
            if (std::fabs(deltaYawDeg) <= 1e-5f && std::fabs(deltaPitchDeg) <= 1e-5f)
                return;
            std::lock_guard<std::mutex> lock(RuntimeIntentEngineMutex());
            RuntimeIntentEngineStorage().RecordProgramSent(
                nowUs != 0 ? nowUs : MonotonicNowUs(), deltaYawDeg, deltaPitchDeg);
        }

        inline IntentFrameSnapshot ObserveIntentCamera(const FovRuntimeContext& fovContext,
                                                       uint64_t connectionEpoch,
                                                       bool hasCommittedTarget,
                                                       uint64_t nowUs = 0,
                                                       uint64_t cameraSequenceOverride = 0) {
            uint64_t cameraSeq = cameraSequenceOverride;
            uint64_t sampleTimeUs = nowUs;
            if (cameraSeq == 0 || sampleTimeUs == 0) {
                if (consumerFrame) {
                    if (cameraSeq == 0)
                        cameraSeq = consumerFrame->cameraSample.publishSequence;
                    // R1 fix: always pair camera orientation with its own steady-clock capture
                    // timestamp (NOT consumerFrame->sampledAt which comes from entity samples).
                    if (sampleTimeUs == 0 && consumerFrame->cameraSample.steadyCaptureUs != 0)
                        sampleTimeUs = consumerFrame->cameraSample.steadyCaptureUs;
                } else {
                    std::lock_guard<std::mutex> vmLock(g_viewMatrixMutex);
                    if (cameraSeq == 0)
                        cameraSeq = viewMatrixSampleState.publishSequence;
                    if (sampleTimeUs == 0 && viewMatrixSampleState.steadyCaptureUs != 0)
                        sampleTimeUs = viewMatrixSampleState.steadyCaptureUs;
                }
            }
            if (sampleTimeUs == 0)
                sampleTimeUs = MonotonicNowUs();

            std::lock_guard<std::mutex> lock(RuntimeIntentEngineMutex());
            if (!fovContext.valid)
                return RuntimeIntentEngineStorage().Snapshot();
            const Vector3 euler = DirectionToAimEuler(fovContext.forward);
            const float camPitchDeg = RAD2DEG(euler.X);
            const float camYawDeg = RAD2DEG(euler.Y);
            return RuntimeIntentEngineStorage().ObserveCamera(
                sampleTimeUs,
                camYawDeg,
                camPitchDeg,
                connectionEpoch,
                hasCommittedTarget,
                cameraSeq);
        }

        inline IntentFrameSnapshot SnapshotIntentState() {
            std::lock_guard<std::mutex> lock(RuntimeIntentEngineMutex());
            return RuntimeIntentEngineStorage().Snapshot();
        }

        struct ActiveFirePhaseState {
            AimFirePhase::Phase phase{};
            bool active = false;
        };

        inline thread_local ActiveFirePhaseState activeFirePhaseState{};

        inline void SetActiveFirePhase(const AimFirePhase::Phase& phase, bool active) {
            activeFirePhaseState.phase = phase;
            activeFirePhaseState.active = active;
        }

        inline void ClearActiveFirePhase() {
            activeFirePhaseState = ActiveFirePhaseState{};
        }

        inline std::mutex& RuntimePreAimMutex() {
            static std::mutex mutex;
            return mutex;
        }

        inline PreAim::PreAimTracker& RuntimePreAimTrackerStorage() {
            static PreAim::PreAimTracker tracker{};
            return tracker;
        }

        inline PreAim::ReactionDelayGate& RuntimeReactionDelayGateStorage() {
            static PreAim::ReactionDelayGate gate{};
            return gate;
        }

        inline PreAim::VacuumGraceTracker& RuntimeVacuumGraceTrackerStorage() {
            static PreAim::VacuumGraceTracker tracker{};
            return tracker;
        }

        inline TargetPipeline::CrossoverRejectionTracker& RuntimeCrossoverRejectionTrackerStorage() {
            static TargetPipeline::CrossoverRejectionTracker tracker{};
            return tracker;
        }

        inline TargetPipeline::PostKillSwitchWindow& RuntimePostKillSwitchWindowStorage() {
            static TargetPipeline::PostKillSwitchWindow window{};
            return window;
        }

        inline std::mutex& RuntimeActorMotionMutex() {
            static std::mutex mutex;
            return mutex;
        }

        inline TrajectoryRay::ActorVerticalMotionTracker& RuntimeActorVerticalMotionTrackerStorage() {
            static TrajectoryRay::ActorVerticalMotionTracker tracker{};
            return tracker;
        }

        inline void ResetPhase2RuntimeState() {
            {
                std::lock_guard<std::mutex> lock(RuntimePreAimMutex());
                RuntimePreAimTrackerStorage().ResetAll();
                RuntimeReactionDelayGateStorage().Reset();
                RuntimeVacuumGraceTrackerStorage().Reset();
                RuntimeCrossoverRejectionTrackerStorage().Reset();
                RuntimePostKillSwitchWindowStorage().Reset();
            }
            std::lock_guard<std::mutex> motionLock(RuntimeActorMotionMutex());
            RuntimeActorVerticalMotionTrackerStorage().Reset();
        }

        inline void ResetTargetLockRuntime() {
            {
                std::lock_guard<std::mutex> lock(target_lock_mutex);
                target_lock_runtime = TargetLockRuntime{};
            }
            std::lock_guard<std::mutex> preAimLock(RuntimePreAimMutex());
            RuntimePreAimTrackerStorage().ResetAll();
        }

        inline void InvalidateTargetBody(uint64_t address,uint64_t rosterKey,uint64_t generation) {
            {
                std::lock_guard<std::mutex> lock(target_lock_mutex);
                if(target_lock_runtime.active && target_lock_runtime.actorGeneration==generation &&
                   (target_lock_runtime.entityKey==address || target_lock_runtime.entityKey==rosterKey ||
                    target_lock_runtime.entityKey==PresentationTiming::ActorControlKey(address,generation)))
                    target_lock_runtime=TargetLockRuntime{};
            }
            std::lock_guard<std::mutex> preAimLock(RuntimePreAimMutex());
            auto& preAim = RuntimePreAimTrackerStorage();
            if (preAim.IsTrackingEntity(address, generation) ||
                preAim.IsTrackingEntity(rosterKey, generation)) {
                preAim.Reset();
            }
            preAim.ClearSuppressionForEntity(address, generation);
            if (rosterKey != 0 && rosterKey != address)
                preAim.ClearSuppressionForEntity(rosterKey, generation);
            auto& reaction = RuntimeReactionDelayGateStorage();
            reaction.InvalidateEntity(address, generation);
            if (rosterKey != 0 && rosterKey != address)
                reaction.InvalidateEntity(rosterKey, generation);
            auto& vacuum = RuntimeVacuumGraceTrackerStorage();
            vacuum.ClearEntity(address, generation);
            if (rosterKey != 0 && rosterKey != address)
                vacuum.ClearEntity(rosterKey, generation);
            std::lock_guard<std::mutex> motionLock(RuntimeActorMotionMutex());
            auto& actorMotion = RuntimeActorVerticalMotionTrackerStorage();
            actorMotion.ClearEntity(address, generation);
            if (rosterKey != 0 && rosterKey != address)
                actorMotion.ClearEntity(rosterKey, generation);
        }

        inline void CommitTargetLockRuntime(const TargetCandidate& candidate,
                                            float selectedScore,
                                            const TargetLockPolicy& policy,
                                            DWORD now,
                                            DWORD missingTargetGraceMs = 0,
                                            bool forceUnlock = false,
                                            DWORD reversalStartedTick = 0,
                                            DWORD reversalLatchedUntilTick = 0,
                                            const Vector3& reversalReferenceVelocity = {}) {
            std::lock_guard<std::mutex> lock(target_lock_mutex);
            if (!candidate.valid || candidate.entityKey == 0) {
                const bool expired = target_lock_runtime.active &&
                    TargetLockExpired(target_lock_runtime, policy, now);
                const bool withinMissingGrace = !forceUnlock && target_lock_runtime.active &&
                    TrackingContinuityPolicy::IsWithinTargetDropoutGrace(
                        now,
                        target_lock_runtime.lastSeenTick,
                        missingTargetGraceMs);
                if (forceUnlock || expired ||
                    (policy.unlockMode == UnlockMode::Anytime &&
                     !withinMissingGrace)) {
                    target_lock_runtime = TargetLockRuntime{};
                }
                return;
            }

            const bool switchedActor = !target_lock_runtime.active ||
                target_lock_runtime.entityKey != candidate.entityKey ||
                target_lock_runtime.actorGeneration != candidate.entitySnapshot.actor_generation ||
                TargetLockExpired(target_lock_runtime, policy, now);
            if (switchedActor) {
                target_lock_runtime.entityKey = candidate.entityKey;
                target_lock_runtime.actorGeneration = candidate.entitySnapshot.actor_generation;
                target_lock_runtime.entityIndex = candidate.entityIndex;
                target_lock_runtime.lockStartedTick = now;
                target_lock_runtime.boneId = candidate.boneId;
                target_lock_runtime.boneStartedTick = now;
                target_lock_runtime.reversalStartedTick = 0;
                target_lock_runtime.reversalLatchedUntilTick = 0;
                target_lock_runtime.reversalReferenceVelocity = {};
                target_lock_runtime.active = true;
            } else if (reversalLatchedUntilTick != 0 &&
                       static_cast<int32_t>(reversalLatchedUntilTick - now) > 0) {
                target_lock_runtime.reversalStartedTick = reversalStartedTick;
                target_lock_runtime.reversalLatchedUntilTick = reversalLatchedUntilTick;
                target_lock_runtime.reversalReferenceVelocity = reversalReferenceVelocity;
            }

            if (target_lock_runtime.entityKey == candidate.entityKey &&
                candidate.boneId != Plexies20260609::kUnusedRenderSkeletonBone &&
                candidate.boneId != target_lock_runtime.boneId) {
                target_lock_runtime.boneId = candidate.boneId;
                target_lock_runtime.boneStartedTick = now;
            }

            target_lock_runtime.lastSeenTick = now;
            target_lock_runtime.lastScore = selectedScore;
            target_lock_runtime.entityIndex = candidate.entityIndex;
            target_lock_runtime.lastVelocity = candidate.motion.worldVelocity;
            target_lock_runtime.hasLastVelocity = true;
        }

        inline EntityMotionState EstimateMotionState(const c_entity& entity, const Vector2& screenPoint) {
            (void)screenPoint;

            const Motion::EntityMotionEstimate motion = Motion::EstimateEntityMotion(entity);
            const Vector3 velocity = motion.valid ? motion.effectiveVelocity : entity.velocity;

            EntityMotionState state{};
            state.worldVelocity = velocity;
            state.verticalVelocity = velocity.Y;

            const float horizontalSpeed = sqrtf(
                velocity.X * velocity.X +
                velocity.Z * velocity.Z);
            const float verticalSpeed = velocity.Y;

            if (!std::isfinite(horizontalSpeed) || !std::isfinite(verticalSpeed) ||
                horizontalSpeed > 250.0f || fabsf(verticalSpeed) > 250.0f) {
                state.worldVelocity = {};
                state.verticalVelocity = 0.0f;
                state.kind = EntityMotionState::Kind::TeleportOrInvalid;
                state.confidence = 0.25f;
                return state;
            }

            const uint64_t entityKey = StableTargetKey(entity);
            const uint64_t sampleTimeUs = entity.sample_time_us != 0
                ? entity.sample_time_us
                : static_cast<uint64_t>(GetTickCount64()) * 1000ULL;
            const float prevStableHorizSpeed = motion.hasPreviousStableVelocity
                ? std::hypot(motion.previousStableVelocity.X, motion.previousStableVelocity.Z)
                : 0.0f;
            TrajectoryRay::ActorVerticalMotionObservation vertObs{};
            {
                std::lock_guard<std::mutex> motionLock(RuntimeActorMotionMutex());
                vertObs = RuntimeActorVerticalMotionTrackerStorage().Observe(
                    entityKey,
                    entity.actor_generation,
                    sampleTimeUs,
                    velocity,
                    motion.reportedAcceleration.Y,
                    motion.sampleSeconds > 0.0f,
                    prevStableHorizSpeed);
            }
            state.verticalAcceleration = vertObs.hasMeasuredAccel ? vertObs.measuredAccelY : 0.0f;
            state.isBallistic = vertObs.isBallistic;
            state.doubleJumpConsumed = vertObs.doubleJumpConsumed;

            if (vertObs.isAirborneApex) {
                state.kind = EntityMotionState::Kind::AirborneApex;
                state.confidence = vertObs.isBallistic ? 0.70f : 0.55f;
            } else if (verticalSpeed > 1.0f) {
                state.kind = EntityMotionState::Kind::AirborneRising;
                state.confidence = vertObs.isBallistic ? 0.70f : 0.55f;
            } else if (verticalSpeed < -1.0f) {
                state.kind = EntityMotionState::Kind::AirborneFalling;
                state.confidence = vertObs.isBallistic ? 0.70f : 0.55f;
            } else if (vertObs.isSuddenStop) {
                state.kind = EntityMotionState::Kind::SuddenStop;
                state.confidence = 0.60f;
            } else if (horizontalSpeed > 2.0f) {
                state.kind = EntityMotionState::Kind::Strafing;
                state.confidence = motion.usedWorldDeltaFallback ? 0.50f : 0.45f;
            } else {
                state.kind = EntityMotionState::Kind::Grounded;
                state.confidence = 0.35f;
            }

            return state;
        }

        #include "Game/TargetPredictionPipeline.inl"
    }

    inline bool TryGetTargetEntity(int index, c_entity& entity, bool requireVisible = false) {
        return TargetingDetail::TryEntityAt(index, entity, requireVisible);
    }

    inline bool TryGetTargetEntityStage0(int index, c_entity& entity) {
        return TargetingDetail::TryEntityAtStage0(index, entity);
    }

    // =========================================================================
    // Main target selection (GetVector3) (Angle helpers in TargetMathHelpers.hpp)
    // =========================================================================

    inline constexpr AimPriority DeriveAimPriorityForBoneMaskOverride(SkeletonBoneMask rawMask) noexcept {
        const SkeletonBoneMask mask = NormalizeSkeletonBoneMask(rawMask);
        if (mask == kSkeletonBoneHead)
            return AimPriority::HeadOnly;
        if (mask == kSkeletonBoneNeck || mask == (kSkeletonBoneNeck | kSkeletonBoneChest))
            return AimPriority::NeckSpread;
        if ((mask & ~(kSkeletonBoneChest | kSkeletonBonePelvis)) == 0)
            return AimPriority::BodyCenter;
        return AimPriority::NearestHitbox;
    }

    // Candidate evaluation changes only a bounded set of worker-local scalar views.
    // No controller state, global config, or per-candidate configuration copy is involved.
    struct AimCandidateConfig {
        AimPlan::Effective value{};
        bool active = Config::targetAimPlanEnabled;
        float fov=Config::View_Fov(), lo=Config::View_aimbotMinDist(), hi=Config::View_aimbotMaxDist();
        int mode=Config::View_aimbotFovMode(), prediction=Config::View_aimbotPredictionMode();
        bool legacyPrediction=Config::View_Prediction();
        SkeletonBoneMask mask=Config::View_aimbotBoneMask();
        bool savedSlotRulesActive = Config::slotTargetRules.active;
        int savedSlotAimPriority = Config::slotTargetRules.aimPriority;
        std::optional<AimPriority> aimPriorityOverride{};
        explicit AimCandidateConfig(uint64_t hero) {
            if(!active) return;
            value=AimPlan::Resolve(Config::View_aimPlan(),hero);
            if(value.overrideLimits) {
                Config::View_Fov()=value.limits.fov; Config::View_aimbotFovMode()=0;
                Config::View_aimbotMinDist()=value.limits.minDistance; Config::View_aimbotMaxDist()=value.limits.maxDistance;
            }
            if(value.overrideAimPoint) {
                const SkeletonBoneMask overrideMask = NormalizeSkeletonBoneMask(value.point.boneMask);
                Config::View_aimbotBoneMask()=overrideMask; Config::View_aimbotPredictionMode()=value.point.predictionMode;
                aimPriorityOverride = DeriveAimPriorityForBoneMaskOverride(overrideMask);
                if (savedSlotRulesActive) {
                    Config::slotTargetRules.aimPriority = static_cast<int>(*aimPriorityOverride);
                }
                const auto local=TargetingDetail::SnapshotLocalEntity();
                Config::View_Prediction()=ResolvePredictionEnabled(ClampPredictionOverride(value.point.predictionMode),
                    ResolveWeaponSpec(local.HeroID,Config::View_aimbotAttack()),legacyPrediction);
            }
        }
        ~AimCandidateConfig() {
            if(!active) return;
            Config::View_Fov()=fov; Config::View_aimbotMinDist()=lo; Config::View_aimbotMaxDist()=hi;
            Config::View_aimbotFovMode()=mode; Config::View_aimbotPredictionMode()=prediction; Config::View_aimbotBoneMask()=mask; Config::View_Prediction()=legacyPrediction;
            if (savedSlotRulesActive) {
                Config::slotTargetRules.aimPriority = savedSlotAimPriority;
            }
        }
        AimPriority ResolveAimPriority(AimPriority fallback) const noexcept {
            return aimPriorityOverride.value_or(fallback);
        }
        bool PassesStage0(const c_entity& e) const {
            if(!active) return true;
            const auto& p=Config::View_aimPlan().selection;
            return AimPlan::EligiblePreGeometryStage0(p,value,e.HeroID,e.PlayerHealth,e.PlayerHealthMax);
        }
        bool Passes(const c_entity& e) const {
            if(!active) return true;
            const auto& p=Config::View_aimPlan().selection;
            return AimPlan::EligiblePreGeometry(p,value,e.HeroID,e.PlayerHealth,e.PlayerHealthMax,TargetingDetail::SelectionVisible(e));
        }
        bool Passes(const c_entity& e, float distance, float angleDeg,
                    std::optional<bool> stage2VisibleOverride = std::nullopt) const {
            if(!active) return true;
            const auto& p=Config::View_aimPlan().selection;
            const bool vis = stage2VisibleOverride.has_value()
                ? *stage2VisibleOverride
                : TargetingDetail::SelectionVisible(e);
            const AimPlan::RuleObservation obs{
                e.HeroID, e.PlayerHealth, e.PlayerHealthMax,
                vis, distance, angleDeg};
            return AimPlan::Eligible(p, value, obs);
        }
        bool Preferred(const c_entity& e,
                       float distance = std::numeric_limits<float>::quiet_NaN(),
                       float angleDeg = std::numeric_limits<float>::quiet_NaN()) const {
            if (!active) return false;
            const auto& p=Config::View_aimPlan().selection;
            const AimPlan::RuleObservation obs{
                e.HeroID, e.PlayerHealth, e.PlayerHealthMax,
                TargetingDetail::SelectionVisible(e), distance, angleDeg};
            return AimPlan::Preferred(p, obs);
        }
    };
    inline void PublishSelectedAimPlan(const TargetCandidate& candidate) {
        Config::selectedAimFovDeg=candidate.valid?candidate.effectiveFovDeg:0;
        Config::selectedAimPlan=Config::targetAimPlanEnabled && candidate.valid ? candidate.plan : AimPlan::Effective{};
        Config::selectedAimPlanTarget=candidate.valid?candidate.entityKey:0;
        Config::selectedAimHero=candidate.valid?candidate.entitySnapshot.HeroID:0;
        Config::selectedAimActor=candidate.valid?candidate.entitySnapshot.actor_generation:0;
        Config::selectedAimEpoch=candidate.valid?candidate.entitySnapshot.connection_epoch:0;
        Config::selectedAimScene=candidate.valid?candidate.entitySnapshot.scene_generation:0;
        Config::selectedAimSample=candidate.valid?(candidate.entitySnapshot.sample_time_us?candidate.entitySnapshot.sample_time_us:uint64_t(candidate.entitySnapshot.anchor_sample_tick_ms)*1000):0;
    }

    // Evaluates local native actor-capsule intersection for a single bone (shared by
    // MakeNativeRayDecision and Stage 2 visibility providers). Uses zero-alloc BuildBoneWorldShapes.
    inline RayDecision EvaluateNativeActorDecision(const c_entity& entity,
                                                   int boneId,
                                                   const Vector3& origin,
                                                   const Vector3& rayDirection,
                                                   const NativeHitWindowInput& input,
                                                   uint64_t frame,
                                                   bool requireExplicitCritical = false) {
        RayDecision decision{};
        decision.frame = frame;
        decision.connectionEpoch = entity.connection_epoch;
        decision.sceneEpoch = RayRuntime::SceneEpoch();
        decision.entityKey = TargetingDetail::StableTargetKey(entity);
        decision.actorGeneration = entity.actor_generation;
        decision.bodyAuthorityRevision = entity.body_authority_revision;
        decision.sampleTick = entity.native_hitboxes.tick;
        const uint32_t now = GetTickCount();
        decision.actor = RayDecisionStatus::Unknown;
        if (NativeHitboxSampleUsable(entity, now) && input.projectileRadius >= 0.0f) {
            const BoneWorldShapeBuffer shapes = BuildBoneWorldShapes(
                entity, boneId, input.displacement, 1.0f, requireExplicitCritical);
            if (!shapes.Empty()) {
                const float clampedScale = Config::ClampHitboxScalePercent(input.hitboxScalePercent);
                if (input.projectileSpeed > 0.0f) {
                    const auto score = NativeHitWindowScore(
                        entity, boneId, now, origin, rayDirection, input, {},
                        requireExplicitCritical);
                    decision.actor = (score && std::isfinite(*score) && *score <= 1.0f)
                        ? RayDecisionStatus::Hit
                        : RayDecisionStatus::Miss;
                } else {
                    const float rayLen = rayDirection.Size();
                    const Vector3 unitRayDir = (std::isfinite(rayLen) && rayLen > 0.0001f)
                        ? (rayDirection / rayLen)
                        : rayDirection;
                    const Vector3 launchDirection = unitRayDir + Vector3(0.0f, input.launchUpBias, 0.0f);
                    const float distance = (std::isfinite(rayLen) && rayLen > 0.0001f)
                        ? rayLen
                        : launchDirection.Size();
                    const float safeProjectileRadius = std::isfinite(input.projectileRadius)
                        ? (std::max)(0.0f, input.projectileRadius)
                        : 0.0f;
                    const float maxEffectiveRadius =
                        (shapes.maxRadius + safeProjectileRadius) * (clampedScale / 100.0f);
                    const float maxDistance = distance + maxEffectiveRadius + 0.5f;
                    V3Raycast::Query rayQuery{origin, launchDirection, maxDistance,
                                              safeProjectileRadius, clampedScale};
                    const auto hit = V3Raycast::TraceNative(rayQuery, shapes.Span());
                    decision.actor = hit.status == V3Raycast::Status::Hit
                        ? RayDecisionStatus::Hit
                        : hit.status == V3Raycast::Status::Miss ? RayDecisionStatus::Miss
                                                                : RayDecisionStatus::Unknown;
                }
            }
        }
        return decision;
    }

    inline RayDecision MakeNativeRayDecision(const c_entity& entity, int boneId,
                                             const Vector3& origin,
                                             const Vector3& rayDirection,
                                             const Vector3& worldTargetPoint,
                                             const NativeHitWindowInput& input,
                                             uint64_t frame,
                                             bool requireExplicitCritical = false,
                                             const TrajectoryRay::ParabolicChordPlan* chordPlan = nullptr,
                                             bool submitBrokerQuery = true,
                                             uint32_t maxAgeMs = RayDecision::kDefaultMaxAgeMs,
                                             bool* outStaticWorldOccluded = nullptr,
                                             TraceHitKind* outHybridHitKind = nullptr) {
        if (outStaticWorldOccluded) *outStaticWorldOccluded = false;
        if (outHybridHitKind) *outHybridHitKind = TraceHitKind::Unknown;
        RayDecision decision = EvaluateNativeActorDecision(
            entity, boneId, origin, rayDirection, input, frame, requireExplicitCritical);
        // Only skip world occlusion on a definitive actor Miss; Unknown falls back to
        // skeleton geometry for the actor part and still requires UniCore WorldClear in Hybrid.
        if (decision.actor == RayDecisionStatus::Miss)
            return decision;
        if (UI::Preferences::ActiveRayBackend() == static_cast<int>(RayDecisionPolicy::NativeOnly)) {
            decision.world = RayDecisionStatus::Clear;
            return decision;
        }
        // Mode 3 (HybridEmbree): synchronous Embree 4 CPU static world trace first, then
        // confluence with UniCore dynamic world colliders (doors/payloads/Mei walls).
        // When static map .tri is missing, falls through cleanly to pure UniCore (Mode 2).
        const uint64_t rayScene = RayRuntime::SceneEpoch();
        if (UI::Preferences::ActiveUsesEmbree()) {
            const auto embreeSnap = RayRuntime::SnapshotEmbreeScene();
            if (embreeSnap && embreeSnap->Valid()) {
                const uint8_t segCount = (chordPlan != nullptr && chordPlan->segmentCount >= 1)
                    ? std::clamp<uint8_t>(chordPlan->segmentCount, 1u,
                                          static_cast<uint8_t>(TrajectoryRay::kMaxParabolicSegments))
                    : static_cast<uint8_t>(1u);
                const RaySegmentKind segKind = (segCount > 1)
                    ? RaySegmentKind::ParabolicChord
                    : RaySegmentKind::Direct;

                EmbreeWorld::StaticRayHit staticAgg{};
                staticAgg.valid = true;
                staticAgg.hit = false;
                staticAgg.fraction = 1.0f;
                uint8_t blockedSegIndex = 0;
                uint32_t totalLatencyUs = 0;
                if (segCount == 1 || chordPlan == nullptr) {
                    const Vector3 segStart = (chordPlan != nullptr) ? chordPlan->segments[0].first : origin;
                    const Vector3 segEnd = (chordPlan != nullptr) ? chordPlan->segments[0].second : worldTargetPoint;
                    const auto segHit = embreeSnap->TraceSegment(segStart, segEnd);
                    totalLatencyUs = segHit.latencyUs;
                    if (!segHit.valid) {
                        staticAgg.valid = false;
                    } else if (segHit.hit) {
                        staticAgg = segHit;
                        staticAgg.latencyUs = totalLatencyUs;
                        blockedSegIndex = 0;
                    }
                } else {
                    std::array<EmbreeWorld::StaticRayHit, TrajectoryRay::kMaxParabolicSegments> segHits{};
                    embreeSnap->TraceBatch(
                        std::span<const std::pair<Vector3, Vector3>>(chordPlan->segments.data(), segCount),
                        std::span<EmbreeWorld::StaticRayHit>(segHits.data(), segCount),
                        1e-4f,
                        /*coherent=*/false);
                    for (uint8_t s = 0; s < segCount; ++s) {
                        totalLatencyUs = (std::max)(totalLatencyUs, segHits[s].latencyUs);
                    }
                    for (uint8_t s = 0; s < segCount; ++s) {
                        if (!segHits[s].valid) {
                            staticAgg.valid = false;
                            break;
                        }
                        if (segHits[s].hit) {
                            staticAgg = segHits[s];
                            staticAgg.latencyUs = totalLatencyUs;
                            blockedSegIndex = s;
                            break;
                        }
                    }
                }
                if (staticAgg.valid) {
                    staticAgg.latencyUs = totalLatencyUs;
                    HybridRay::HybridConfluenceInput confIn{};
                    confIn.embreeMapLoaded = true;
                    confIn.embreeStaticHit = staticAgg;
                    confIn.unicornAttached = RayRuntime::HasAttachedService();
                    confIn.unicornSceneBound = rayScene != 0;
                    confIn.entityVis = entity.Vis;
                    confIn.maxAgeMs = maxAgeMs;
                    confIn.allowEmbreeOnlyWhenUnicornDetached = true;

                    // Only touch Unicorn cache/broker if Embree reports StaticClear (zero Unicorn
                    // cycles wasted on targets occluded by static map walls).
                    if (!staticAgg.hit && confIn.unicornAttached && confIn.unicornSceneBound) {
                        const RayDecision dynVerdict = TrajectoryRay::EvaluateParabolicBrokerDecision(
                            RayRuntime::Broker(),
                            chordPlan,
                            origin,
                            worldTargetPoint,
                            frame,
                            entity.connection_epoch,
                            rayScene,
                            decision.entityKey,
                            decision.actorGeneration,
                            boneId,
                            decision.sampleTick,
                            RayRuntime::WorldRayMask(),
                            maxAgeMs,
                            submitBrokerQuery,
                            entity.body_authority_revision);
                        confIn.hasUnicornVerdict = true;
                        confIn.unicornDecision = dynVerdict;
                    }

                    const auto confOut = HybridRay::ResolveHybridConfluence(confIn);
                    if (outStaticWorldOccluded) *outStaticWorldOccluded = confOut.staticWorldBlocked;
                    if (outHybridHitKind) *outHybridHitKind = confOut.hitKind;
                    decision.sceneEpoch = rayScene != 0 ? rayScene : embreeSnap->Metadata().sceneGeneration;
                    decision.bodyAuthorityRevision = entity.body_authority_revision;
                    decision.world = confOut.decision.world;
                    decision.ageMs = confOut.decision.ageMs;
                    decision.latencyUs = confOut.decision.latencyUs;
                    decision.completedAtUs = confOut.decision.completedAtUs;
                    decision.fraction = confOut.decision.fraction;
                    decision.hitPosX = confOut.decision.hitPosX;
                    decision.hitPosY = confOut.decision.hitPosY;
                    decision.hitPosZ = confOut.decision.hitPosZ;
                    decision.hasHitPosition = confOut.decision.hasHitPosition;
                    decision.hitNormalX = confOut.decision.hitNormalX;
                    decision.hitNormalY = confOut.decision.hitNormalY;
                    decision.hitNormalZ = confOut.decision.hitNormalZ;
                    decision.hasHitNormal = confOut.decision.hasHitNormal;
                    decision.hitFlags = confOut.decision.hitFlags;
                    decision.hitbox = confOut.decision.hitbox;
                    decision.hitEntityId = confOut.decision.hitEntityId;
                    decision.staleReason = confOut.decision.staleReason;
                    decision.segmentKind = segKind;
                    decision.segmentIndex = staticAgg.hit ? blockedSegIndex : confOut.decision.segmentIndex;
                    return decision;
                }
            }
        }
        // The live ray scene is owned by the probe runtime: it advances only when the
        // product-resolved level context changes or dies. The entity pipeline's
        // scene_generation was measured not to change on a map switch and must not be
        // used as the world-query scene key.
        if (rayScene == 0) {
            decision.world = RayDecisionStatus::Invalid;
            return decision;
        }
        decision.sceneEpoch = rayScene;
        decision.bodyAuthorityRevision = entity.body_authority_revision;

        const RayDecision worldVerdict = TrajectoryRay::EvaluateParabolicBrokerDecision(
            RayRuntime::Broker(),
            chordPlan,
            origin,
            worldTargetPoint,
            frame,
            entity.connection_epoch,
            rayScene,
            decision.entityKey,
            decision.actorGeneration,
            boneId,
            decision.sampleTick,
            RayRuntime::WorldRayMask(),
            maxAgeMs,
            submitBrokerQuery,
            entity.body_authority_revision);
        decision.world = worldVerdict.world;
        decision.ageMs = worldVerdict.ageMs;
        decision.latencyUs = worldVerdict.latencyUs;
        decision.completedAtUs = worldVerdict.completedAtUs;
        decision.fraction = worldVerdict.fraction;
        decision.hitPosX = worldVerdict.hitPosX;
        decision.hitPosY = worldVerdict.hitPosY;
        decision.hitPosZ = worldVerdict.hitPosZ;
        decision.hasHitPosition = worldVerdict.hasHitPosition;
        decision.hitNormalX = worldVerdict.hitNormalX;
        decision.hitNormalY = worldVerdict.hitNormalY;
        decision.hitNormalZ = worldVerdict.hitNormalZ;
        decision.hasHitNormal = worldVerdict.hasHitNormal;
        decision.hitFlags = worldVerdict.hitFlags;
        decision.hitbox = worldVerdict.hitbox;
        decision.hitEntityId = worldVerdict.hitEntityId;
        decision.staleReason = worldVerdict.staleReason;
        decision.segmentKind = worldVerdict.segmentKind;
        decision.segmentIndex = worldVerdict.segmentIndex;
        return decision;
    }

    inline void EnsureHitWindowEmbreeHookRegistered() noexcept {
        static std::once_flag once;
        std::call_once(once, []() {
            RegisterHitWindowStaticOccludedHook([](const Vector3& start, const Vector3& end) noexcept -> bool {
                if (!UI::Preferences::ActiveUsesEmbree())
                    return false;
                const auto snap = RayRuntime::SnapshotEmbreeScene();
                return snap && snap->Valid() && snap->IsSegmentOccluded(start, end);
            });
        });
    }

    inline void WarnIfHybridServiceUnbound(int activeRayBackend, DWORD now) {
        if (activeRayBackend != static_cast<int>(RayDecisionPolicy::Hybrid) ||
            RayRuntime::HasAttachedService() ||
            (UI::Preferences::ActiveUsesEmbree() && RayRuntime::HasLoadedEmbreeMap()))
            return;
        static std::atomic<DWORD> lastWarnTick{0};
        DWORD previous = lastWarnTick.load(std::memory_order_relaxed);
        if (previous != 0 && (now - previous) < 5000) return;
        if (lastWarnTick.compare_exchange_strong(previous, now, std::memory_order_relaxed)) {
            Diagnostics::Warn(
                "[RAY] Hybrid policy active without an attached live UniCore EngineTrace::Service; "
                "world occlusion is unavailable and non-contour targets are strictly rejected.");
        }
    }

    inline float AimRankingFovScale() {
        Config::ScopedConfigRead configRead;
        float upper = Config::ClampFovDeg(Config::View_Fov());
        if (Config::IsDynamicAimFovActive()) {
            if (const auto* dynamic = Config::FindDynamicFovPreset(Config::View_aimbotDynamicFovPresetId())) {
                const Config::DynamicFovPreset validated = Config::ValidateDynamicFovPresetValue(*dynamic);
                if (validated.worldDiameterM > 0.0f) {
                    const float minDistance = std::isfinite(Config::View_aimbotMinDist())
                        ? (std::max)(0.0f, Config::View_aimbotMinDist())
                        : 0.0f;
                    upper = Config::EvaluateDynamicFovPreset(validated, minDistance, upper);
                } else {
                    float dynamicUpper = 0.0f;
                    for (int i = 0; i < validated.pointCount; ++i)
                        dynamicUpper = (std::max)(dynamicUpper, validated.points[static_cast<size_t>(i)].fovDeg);
                    if (dynamicUpper > 0.0f)
                        upper = dynamicUpper;
                }
            }
        }
        if (Config::targetAimPlanEnabled)
            for (const auto& group : Config::View_aimPlan().groups)
                if (group.overrideLimits) upper = (std::max)(upper, Config::ClampFovDeg(group.limits.fov));
        return upper;
    }

    inline TargetSolution AcquireTargetSolution(
        const ConsumptionFrame& frame,
        bool predit = false,
        bool ignoreInvisible = Config::View_aimbotIgnoreInvisible(),
        DWORD trackingContinuityGraceMs = 0,
        const TargetPipeline::AcquisitionContext* contextOverride = nullptr,
        bool secondary = false) {
        TargetSolution best{};
        Config::ScopedConfigRead configRead;
        const int activeVisibilityMode = UI::Preferences::ActiveVisibilityMode();
        const bool globalVisionMode =
            UI::Preferences::IsVisionVisibilityMode(activeVisibilityMode);
        TargetingDetail::ContourEvaluation contour(frame, globalVisionMode);
        TargetSolution lockedSolution{};
        (void)secondary;
        const float baseFovDeg = Config::View_Fov();
        const float activeHitboxScale = Config::View_hitbox();
        const float commonFov = TrackingContinuityPolicy::EffectiveFovDeg(
            AimRankingFovScale(),
            trackingContinuityGraceMs != 0);
        float commonDistance=Config::View_aimbotMaxDist();
        if(commonDistance<=0) commonDistance=500;
        if(Config::targetAimPlanEnabled) for(const auto& g:Config::View_aimPlan().groups) if(g.overrideLimits) {
            commonDistance=(std::max)(commonDistance,g.limits.maxDistance>0?g.limits.maxDistance:500.0f);
        }
        Vector2 CrossHair = TargetingDetail::CrosshairCenter();
        const Matrix& aimViewMatrix = frame.view;
        const TargetingDetail::FovRuntimeContext fovContext = TargetingDetail::SnapshotFovRuntimeContext();
        const auto& entities = frame.entities;
        const auto& hp_dy_entities = frame.dynamic;
        const auto& local_entity = frame.local;
        const DWORD now = GetTickCount();
        const uint64_t now64 = GetTickCount64();
        const bool localTargetingReady =
            local_entity.Alive &&
            local_entity.roster_state == EntityRosterState::Fresh &&
            local_entity.HasUsableBody(now, EntitySceneGeneration()) &&
            PresentationTiming::Fresh(local_entity.anchor_sample_tick_ms, now);
        if (!localTargetingReady) {
            // A local death or body handoff must not leave the previous enemy
            // highlighted while the renderer continues showing the scene.
            Config::Targetenemyi = -1;
            Config::aimbotEffectiveHitWindow = 0.0f;
            TargetingDetail::ResetTargetLockRuntime();
            TargetingDetail::ResetPhase2RuntimeState();
            TargetingDetail::StoreLastTargetSolution(best);
            PublishSelectedAimPlan(TargetCandidate{});
            return best;
        }

        const auto& activeBehaviorPreset = Config::View_activeResolvedBehaviorPreset();
        const bool continuousAnchorWarmupActive =
            activeBehaviorPreset.behavior == Remake::BehaviorKind::Tracking &&
            activeBehaviorPreset.bonePolicy.continuousAnchorEnabled;
        const uint32_t continuousAnchorWarmupSlotMask = continuousAnchorWarmupActive
            ? (kCoreRenderSlotMask |
               (activeBehaviorPreset.bonePolicy.lowerBodyPassiveCatch ? kLowerLegRenderSlotMask : 0u))
            : 0u;

        TargetPipeline::AcquisitionContext acqCtx{};
        if (contextOverride) {
            acqCtx = *contextOverride;
        } else {
            acqCtx.firePhase = TargetingDetail::activeFirePhaseState.phase;
            acqCtx.firePhaseActive = TargetingDetail::activeFirePhaseState.active;
            acqCtx.useIntentEngine = true;
            acqCtx.stage1TopK = 3;
            acqCtx.switchingFeel = activeBehaviorPreset.switchingFeel;
            acqCtx.useSwitchingFeel = true;
        }

        const WeaponSpec* weaponSpec = ResolveWeaponSpec(local_entity.HeroID, Config::View_aimbotAttack());
        const TargetLockPolicy lockPolicy = TargetingDetail::ResolveTargetLockPolicy();
        TargetingDetail::TargetLockRuntime activeLock = TargetingDetail::SnapshotTargetLockRuntime();
        if (TargetingDetail::TargetLockExpired(activeLock, lockPolicy, now))
            activeLock.active = false;
        // Stage 1 Post-Kill Human-Led Switch detection: if the previously committed target
        // transitioned to Dead, open postKillSwitchWindowMs so we avoid 0ms automatic magnet-snap
        // onto unrelated targets while immediately unlocking toward any candidate the human pulls toward.
        bool committedTargetKilled = false;
        if (activeLock.active && activeLock.entityKey != 0 &&
            acqCtx.useSwitchingFeel && acqCtx.switchingFeel.postKillSwitchWindowMs > 0.0f) {
            for (const auto& ent : entities) {
                if (TargetingDetail::StableTargetKey(ent) != activeLock.entityKey)
                    continue;
                const bool confirmedDead = !ent.Alive || ent.is_dead ||
                    ent.roster_state == EntityRosterState::Dead ||
                    (std::isfinite(ent.PlayerHealth) && std::isfinite(ent.PlayerHealthMax) &&
                     ent.PlayerHealthMax > 0.0f && ent.PlayerHealth <= 0.0f) ||
                    (activeLock.actorGeneration != 0 && ent.actor_generation != 0 &&
                     ent.actor_generation != activeLock.actorGeneration);
                if (confirmedDead) {
                    uint64_t killStampUs = 0;
                    if (acqCtx.useIntentEngine) {
                        std::lock_guard<std::mutex> lock(TargetingDetail::RuntimeIntentEngineMutex());
                        killStampUs = TargetingDetail::RuntimeIntentEngineStorage().Snapshot().sampleTimeUs;
                    }
                    if (killStampUs == 0)
                        killStampUs = TargetingDetail::MonotonicNowUs();
                    {
                        std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                        TargetingDetail::RuntimePostKillSwitchWindowStorage().NotifyTargetKilled(
                            activeLock.entityKey, now64, acqCtx.switchingFeel.postKillSwitchWindowMs, killStampUs);
                    }
                    activeLock.active = false;
                    committedTargetKilled = true;
                }
                break;
            }
        }
        const bool trackingContinuityEnabled = trackingContinuityGraceMs != 0;
        bool activeLockCandidateSelectable = false;
        const bool resolvedPrediction = ResolvePredictionEnabled(
            ClampPredictionOverride(Config::View_aimbotPredictionMode()),
            weaponSpec,
            predit);

        const int activeRayBackend = UI::Preferences::ActiveRayBackend();
        const uint64_t worldRayMask = RayRuntime::WorldRayMask();
        const uint64_t barrierRayMask = RayRuntime::BarrierRayMask();
        const BarrierPolicy slotBarrierPolicy = ClampBarrierPolicy(Config::slotTargetRules.active
            ? Config::slotTargetRules.barrierPolicy : Config::aimBarrierPolicy);
        const RoleUtilityMode slotRoleUtilityMode = ClampRoleUtilityMode(Config::slotTargetRules.active
            ? Config::slotTargetRules.roleUtilityMode : Config::aimRoleUtilityMode);
        const VisibilityPolicy slotVisibilityPolicy = ResolveVisibilityPolicyFromMode(
            activeVisibilityMode, slotBarrierPolicy, barrierRayMask);
        const int activeTeamMode = Config::View_aimbotTeam();
        const float activeAllyHealthMaxPercent = Config::slotTargetRules.active
            ? Config::slotTargetRules.allyHealthMaxPercent : 100.0f;
        const auto evaluateRoleUtility = [&](const c_entity& ent,
                                             float angleDeg,
                                             float effFovDeg,
                                             float dist) noexcept -> float {
            TargetPipeline::RoleUtilityContext rCtx{};
            rCtx.localHeroId = local_entity.HeroID;
            rCtx.teamMode = activeTeamMode;
            rCtx.candidateIsEnemy = ent.Team;
            rCtx.candidateHeroId = ent.HeroID;
            rCtx.hp = ent.PlayerHealth;
            rCtx.maxHp = ent.PlayerHealthMax;
            rCtx.angleDeg = angleDeg;
            rCtx.effectiveFovDeg = effFovDeg;
            rCtx.distance = dist;
            rCtx.allyHealthMaxPercent = activeAllyHealthMaxPercent;
            rCtx.candidateImmortal = ent.imort;
            rCtx.candidateBarrierProtected = ent.barrprot;
            return TargetPipeline::RoleUtilityRegistry::Default().Evaluate(slotRoleUtilityMode, rCtx);
        };
        const bool globalHybridEmbreeMode = UI::Preferences::ActiveUsesEmbree();
        const EmbreeWorld::CompiledScenePtr embreeSnap = globalHybridEmbreeMode
            ? RayRuntime::SnapshotEmbreeScene()
            : EmbreeWorld::CompiledScenePtr{};
        const bool embreeStaticReady = embreeSnap && embreeSnap->Valid();
        if (embreeStaticReady) {
            EnsureHitWindowEmbreeHookRegistered();
        }
        const uint64_t currentRayScene = RayRuntime::SceneEpoch();
        const bool unicornAttached = RayRuntime::HasAttachedService();
        const bool unicornServiceReady = unicornAttached && currentRayScene != 0;

        // Stage 2 decoupled visibility provider & capability contract (4 orthogonal modes).
        const Visibility::IVisibilityProvider& visProvider =
            Visibility::SelectVisibilityProvider(activeVisibilityMode);
        Visibility::FrameContext visCtx{};
        visCtx.visibilityMode = activeVisibilityMode;
        visCtx.policy = slotVisibilityPolicy;
        visCtx.barrierPolicy = slotBarrierPolicy;
        visCtx.frameSequence = frame.sequence;
        visCtx.nowMs = now;
        visCtx.now64Ms = now64;
        visCtx.liveRayScene = currentRayScene;
        visCtx.worldRayMask = worldRayMask;
        visCtx.barrierRayMask = barrierRayMask;
        visCtx.unicornAttached = unicornAttached;
        visCtx.unicornSceneBound = unicornServiceReady;
        visCtx.embreeScene = embreeSnap;
        visCtx.camera = fovContext.camera;
        visCtx.cameraForward = fovContext.forward;
        visCtx.cameraValid = fovContext.valid;
        visCtx.ignoreInvisible = ignoreInvisible;
        visCtx.broker = &RayRuntime::Broker();
        BarrierGeometry::PreparedEnemyBarriers preparedBarriers{};
        if (slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop && !frame.dynamic.empty()) {
            preparedBarriers.Prepare(frame.local, entities, frame.dynamic, now, EntitySceneGeneration());
        }
        if (!preparedBarriers.Empty()) {
            visCtx.analyticBarrierBlockedFn = [&](const Vector3& a, const Vector3& b) {
                return preparedBarriers.IsSegmentBlocked(a, b);
            };
        }
        const VisibilityCapabilities visCaps = visProvider.Capabilities(visCtx);
        const bool hybridLiveWorldGate = visCaps.perBoneOcclusion;
        WarnIfHybridServiceUnbound(activeRayBackend, now);
        size_t selectableCandidates = 0;
        size_t rayRejectedCandidates = 0;
        Diagnostics::Aim("target.primary start secondary=%d provider=%s prediction=%d predictionMode=%d weapon=%s entities=%zu dynamic=%zu local_addr=0x%llX local_hero=0x%llX fovDeg=%.6f bone=%d autobone=%d boneMask=0x%03X teamMode=%d distance=(%.2f,%.2f) lock=(active=%d key=0x%llX minMs=%.0f maxMs=%.0f hysteresis=%.1f trace=%d unlock=%d) crosshair=(%.3f,%.3f)",
            secondary ? 1 : 0,
            visProvider.Name(),
            resolvedPrediction ? 1 : 0,
            Config::View_aimbotPredictionMode(),
            weaponSpec ? weaponSpec->weaponId.data() : "none",
            entities.size(),
            hp_dy_entities.size(),
            static_cast<unsigned long long>(local_entity.address),
            static_cast<unsigned long long>(local_entity.HeroID),
            baseFovDeg,
            Config::View_Bone(),
            Config::View_autobone() ? 1 : 0,
            static_cast<unsigned int>(Config::View_aimbotBoneMask()),
            Config::View_aimbotTeam(),
            Config::View_aimbotMinDist(),
            Config::View_aimbotMaxDist(),
            activeLock.active ? 1 : 0,
            static_cast<unsigned long long>(activeLock.entityKey),
            lockPolicy.minLockMs,
            lockPolicy.maxLockMs,
            lockPolicy.retargetHysteresis,
            static_cast<int>(lockPolicy.traceMode),
            static_cast<int>(lockPolicy.unlockMode),
            CrossHair.X,
            CrossHair.Y);
        const ProjectileRuntimeSpec projectileSpec =
            TargetingDetail::ResolveProjectileRuntimeSpec(weaponSpec, local_entity, secondary);

        // =====================================================================
        // Stage 0: Cheap Entity-Level Hard Filter (NEVER eliminates on entity Vis)
        // =====================================================================
        struct Stage0Entity {
            size_t index = 0;
            uint64_t key = 0;
            bool isLocked = false;
            float coarseDistance = 0.0f;
            float coarseAngleDeg = 0.0f;
            float coarseErrYawDeg = 0.0f;
            float coarseErrPitchDeg = 0.0f;
            Vector3 coarseAnchor{};
            bool hasCoarseAngle = false;
        };
        std::vector<Stage0Entity> stage0;
        stage0.reserve((std::min)(entities.size(), static_cast<size_t>(16)));

        const float entryOutsidePadDeg = Config::View_aimbotPredictFovEntry()
            ? Config::ClampFovEntryMaxOutsideDeg(Config::View_aimbotFovEntryMaxOutsideDeg())
            : 0.0f;

        for (size_t i = 0; i < entities.size(); ++i) {
            const c_entity& entity = entities[i];
            AimCandidateConfig candidateConfig(entity.HeroID);
            if (!candidateConfig.PassesStage0(entity))
                continue;
            if (!TargetingDetail::IsRuntimeTargetValidStage0(entity))
                continue;
            if (!TargetingDetail::TargetTeamMatches(entity, Config::View_aimbotTeam(), local_entity))
                continue;

            const uint64_t candidateKey = TargetingDetail::StableTargetKey(entity);
            const bool isLocked = activeLock.active && candidateKey != 0 && candidateKey == activeLock.entityKey;
            const bool applyTrackingExitMargin = trackingContinuityEnabled && isLocked;

            Vector3 anchor = !TargetingDetail::IsZeroVector(entity.chest_pos) ? entity.chest_pos : entity.pos;
            if (!TargetingDetail::IsFiniteVector(anchor) || TargetingDetail::IsZeroVector(anchor))
                continue;

            const float initialDistance = fovContext.valid
                ? fovContext.camera.DistTo(anchor)
                : TargetingDetail::CameraPosition().DistTo(anchor);
            if (!std::isfinite(initialDistance))
                continue;
            if (!TargetingDetail::DistancePassesAimFilter(initialDistance, applyTrackingExitMargin))
                continue;

            float coarseAngleDeg = 0.0f;
            float errYawDeg = 0.0f;
            float errPitchDeg = 0.0f;
            bool hasCoarseAngle = false;
            if (fovContext.valid) {
                coarseAngleDeg = TargetingDetail::FovScoreDeg(fovContext, anchor);
                hasCoarseAngle = TargetingDetail::ComputeAngularErrorDeg(
                    fovContext, anchor, errYawDeg, errPitchDeg);
                const float activeFovDeg = TrackingContinuityPolicy::EffectiveFovDeg(
                    Config::ResolveDynamicAimFovForDistance(Config::View_Fov(), initialDistance),
                    applyTrackingExitMargin);
                const float peekGateCoarseDeg = PreAim::ComputeDynamicPeekAngleDeg(
                    initialDistance,
                    activeFovDeg,
                    projectileSpec.projectileSpeed,
                    PreAim::DefaultPeekSpeedMps(entity.HeroID));
                const float peekExitCoarseDeg = PreAim::ComputePeekExitAngleDeg(
                    peekGateCoarseDeg, activeFovDeg);
                // Generous +6 deg coarse envelope so Stage 0 never culls a target whose head/limb,
                // predicted entry point, or PreAim corridor peek window sits inside Stage 2 gates.
                const float coarseEnvelopeDeg = (std::min)(
                    180.0f,
                    (std::max)(activeFovDeg + entryOutsidePadDeg, peekExitCoarseDeg) + 6.0f);
                if (std::isfinite(coarseAngleDeg) && coarseAngleDeg > coarseEnvelopeDeg)
                    continue;
            }

            stage0.push_back(Stage0Entity{
                i, candidateKey, isLocked, initialDistance,
                coarseAngleDeg, errYawDeg, errPitchDeg, anchor, hasCoarseAngle
            });
        }

        // =====================================================================
        // Stage 1: Utility Scoring + Commitment + IntentEngine + Top-K Ranking
        // =====================================================================
        IntentFrameSnapshot intentSnapshot{};
        bool reverseLockBroken = false;
        uint64_t reverseBrokenEntityKey = 0;
        uint64_t reverseBrokenActorGeneration = 0;
        bool lockedTargetReversalActive = false;
        DWORD lockedReversalStarted = activeLock.reversalStartedTick;
        DWORD lockedReversalLatchedUntil = activeLock.reversalLatchedUntilTick;
        Vector3 lockedReversalRefVel = activeLock.reversalReferenceVelocity;
        if (acqCtx.useIntentEngine) {
            std::lock_guard<std::mutex> lock(TargetingDetail::RuntimeIntentEngineMutex());
            auto& intentEngine = TargetingDetail::RuntimeIntentEngineStorage();
            const Stage0Entity* lockedStage0 = nullptr;
            for (const auto& entry : stage0) {
                if (entry.isLocked) {
                    lockedStage0 = &entry;
                    break;
                }
            }
            if (lockedStage0 && lockedStage0->hasCoarseAngle) {
                const c_entity& lockedEntity = entities[lockedStage0->index];
                const Motion::EntityMotionEstimate est = Motion::EstimateEntityMotion(lockedEntity);
                const Vector3 currVel = est.valid ? est.effectiveVelocity : lockedEntity.velocity;
                const bool freshReversal = activeLock.hasLastVelocity &&
                    TargetPipeline::DetectTargetVelocityReversal(activeLock.lastVelocity, currVel);
                if (freshReversal) {
                    // Latch reversal protection across prediction-lag recovery (160 ms, Decision #1, R6 fix).
                    // For a complete sudden stop, preserve -previousVelocity as the expected correction direction.
                    constexpr DWORD kReversalLatchMs = 160;
                    lockedReversalStarted = now;
                    lockedReversalLatchedUntil = now + kReversalLatchMs;
                    const float currHorizSpeed = std::hypot(currVel.X, currVel.Z);
                    lockedReversalRefVel = currHorizSpeed >= 1.0f
                        ? currVel
                        : (activeLock.lastVelocity * -1.0f);
                }
                lockedTargetReversalActive = lockedReversalLatchedUntil != 0 &&
                    static_cast<int32_t>(lockedReversalLatchedUntil - now) > 0;
                float velYawRate = 0.0f;
                float velPitchRate = 0.0f;
                if (lockedTargetReversalActive && fovContext.valid) {
                    TargetPipeline::ProjectWorldVelocityToAngularRates(
                        fovContext.camera, lockedStage0->coarseAnchor,
                        lockedReversalRefVel, velYawRate, velPitchRate);
                }
                intentSnapshot = intentEngine.UpdateActiveTargetFeedback(
                    lockedStage0->coarseErrYawDeg,
                    lockedStage0->coarseErrPitchDeg,
                    true,
                    lockedTargetReversalActive,
                    velYawRate,
                    velPitchRate);
                const bool allowReverseLockBreak =
                    !Config::IsFlickBehavior(Config::View_aimBehavior()) ||
                    Config::IsHumanizerMotionActive();
                if (allowReverseLockBreak &&
                    intentSnapshot.reverseBreakTriggered &&
                    !intentSnapshot.reverseExemptByTargetReversal) {
                    reverseBrokenEntityKey = activeLock.entityKey;
                    reverseBrokenActorGeneration = activeLock.actorGeneration;
                    activeLock.active = false;
                    reverseLockBroken = true;
                    lockedTargetReversalActive = false;
                    lockedReversalStarted = 0;
                    lockedReversalLatchedUntil = 0;
                    intentEngine.ClearReverseBreakState();
                    intentSnapshot = intentEngine.Snapshot();
                }
            } else {
                intentSnapshot = intentEngine.UpdateActiveTargetFeedback(0.0f, 0.0f, false);
            }
        }
        const float lockedReversalElapsedMs = (lockedTargetReversalActive && lockedReversalStarted != 0)
            ? static_cast<float>(now - lockedReversalStarted)
            : 0.0f;
        if (reverseLockBroken) {
            // Unconditionally clear persistent shared lock regardless of UnlockMode (Finding #5),
            // and notify PreAimTracker specifically for the broken actor (F1 fix) so a different
            // candidate selected afterward in this tick is never falsely suppressed.
            TargetingDetail::ResetTargetLockRuntime();
            if (reverseBrokenEntityKey != 0) {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                TargetingDetail::RuntimePreAimTrackerStorage()
                    .NotifyReverseIntentBreak(reverseBrokenEntityKey, reverseBrokenActorGeneration);
            }
        }

        struct Stage1Candidate {
            Stage0Entity s0{};
            float effectiveSelectionFovDeg = 15.0f;
            float peekGateDeg = 0.0f;
            bool hasPreAimOrPeek = false;
            float intentAlignment = 0.0f;
            float intentConfidence = 0.0f;
            float dwellCommitment = 0.0f;
            float firePhaseCommitment = 0.0f;
            float visibilityPrior = 0.4f;
            bool unlockedPostKillHumanSwitch = false;
            TargetPipeline::UtilityBreakdown utility{};
        };
        std::vector<Stage1Candidate> stage1;
        stage1.reserve(stage0.size());

        const auto& planSelection = Config::View_aimPlan().selection;
        const int priorityMode = Config::View_aimbotPriority();
        const float fireCommitValue = TargetPipeline::ComputeFirePhaseCommitment(
            acqCtx.firePhase, acqCtx.firePhaseActive);

        // Snapshot post-kill human pull summary once per tick (strictly AFTER killStampUs
        // so pre-kill tracking motion can never bypass postKillSwitchWindowMs at 0ms).
        bool postKillWindowActive = false;
        uint64_t postKillKilledAtUs = 0;
        HumanInitiationSummary recentHumanPull{};
        if (acqCtx.useSwitchingFeel && acqCtx.useIntentEngine) {
            {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                const auto& pkWin = TargetingDetail::RuntimePostKillSwitchWindowStorage();
                postKillWindowActive = pkWin.IsActive(now64);
                postKillKilledAtUs = pkWin.KilledAtUs();
            }
            if (postKillWindowActive) {
                std::lock_guard<std::mutex> lock(TargetingDetail::RuntimeIntentEngineMutex());
                const auto& intentEngine = TargetingDetail::RuntimeIntentEngineStorage();
                const uint64_t refNowUs = intentSnapshot.sampleTimeUs != 0
                    ? intentSnapshot.sampleTimeUs
                    : TargetingDetail::MonotonicNowUs();
                if (postKillKilledAtUs == 0) {
                    recentHumanPull = intentEngine.SummarizeRecentHumanResiduals(100000ULL, refNowUs);
                } else if (refNowUs > postKillKilledAtUs + 1ULL) {
                    const uint64_t windowUs = (std::min<uint64_t>)(100000ULL, refNowUs - postKillKilledAtUs - 1ULL);
                    recentHumanPull = intentEngine.SummarizeRecentHumanResiduals(windowUs, refNowUs);
                }
            }
        }
        bool crossoverRejectedAny = false;

        for (auto& entry : stage0) {
            const c_entity& entity = entities[entry.index];
            if (reverseLockBroken)
                entry.isLocked = false;

            AimCandidateConfig candidateConfig(entity.HeroID);
            const float dynamicFovDeg = Config::ResolveDynamicAimFovForDistance(
                Config::View_Fov(), entry.coarseDistance);
            const float peekGateDeg = PreAim::ComputeDynamicPeekAngleDeg(
                entry.coarseDistance,
                dynamicFovDeg,
                projectileSpec.projectileSpeed,
                PreAim::DefaultPeekSpeedMps(entity.HeroID));
            bool isTrackedPreAim = false;
            bool hasPreAimOrPeek = false;
            {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                isTrackedPreAim = TargetingDetail::RuntimePreAimTrackerStorage()
                    .IsTrackingEntity(entry.key, entity.actor_generation);
                hasPreAimOrPeek = isTrackedPreAim ||
                    TargetingDetail::RuntimeReactionDelayGateStorage()
                        .HasRecentPreAimOrPeek(entry.key, entity.actor_generation, now64);
            }
            float selectionFovDeg = dynamicFovDeg;
            float align = 0.0f;
            float conf = 0.0f;
            if (acqCtx.useIntentEngine) {
                std::lock_guard<std::mutex> lock(TargetingDetail::RuntimeIntentEngineMutex());
                const auto& intentEngine = TargetingDetail::RuntimeIntentEngineStorage();
                selectionFovDeg = intentEngine.EffectiveSelectionFovDeg(
                    dynamicFovDeg, hasPreAimOrPeek, peekGateDeg);
                if (entry.hasCoarseAngle) {
                    align = intentEngine.EvaluateAlignment(
                        entry.coarseErrYawDeg, entry.coarseErrPitchDeg, &conf);
                }
            }
            const bool applyTrackingExitMargin = trackingContinuityEnabled && entry.isLocked;
            selectionFovDeg = TrackingContinuityPolicy::EffectiveFovDeg(
                selectionFovDeg, applyTrackingExitMargin);

            // Stage 1 Cross-over Rejection: prevent high-speed passerby with short dwell
            // and low human intent alignment from stealing lock from the committed target.
            if (acqCtx.useSwitchingFeel &&
                acqCtx.switchingFeel.crossoverRejectionEnabled &&
                activeLock.active && !entry.isLocked && fovContext.valid) {
                const Motion::EntityMotionEstimate candMotion = Motion::EstimateEntityMotion(entity);
                const Vector3 candVel = candMotion.valid ? candMotion.effectiveVelocity : entity.velocity;
                float candYawRate = 0.0f;
                float candPitchRate = 0.0f;
                TargetPipeline::ProjectWorldVelocityToAngularRates(
                    fovContext.camera, entry.coarseAnchor, candVel, candYawRate, candPitchRate);
                const float lateralAngularSpeed = std::hypot(candYawRate, candPitchRate);
                bool rejectedPasserby = false;
                {
                    std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                    rejectedPasserby = TargetingDetail::RuntimeCrossoverRejectionTrackerStorage()
                        .ObserveAndShouldReject(
                            entry.key,
                            entity.actor_generation,
                            now64,
                            entry.isLocked,
                            activeLock.active,
                            lateralAngularSpeed,
                            align,
                            acqCtx.switchingFeel);
                }
                if (rejectedPasserby) {
                    crossoverRejectedAny = true;
                    continue;
                }
            }

            // Stage 1 Post-Kill Human-Led Switch gate: suppress automatic magnet-snap during
            // postKillSwitchWindowMs unless IntentEngine confirms a post-kill human pull toward this candidate.
            bool unlockedPostKillHuman = false;
            if (postKillWindowActive && !entry.isLocked) {
                const bool hasPostKillSummary = recentHumanPull.sampleCount > 0;
                const bool hasPostKillSnapshot = intentSnapshot.residualValid &&
                    (postKillKilledAtUs == 0 || intentSnapshot.sampleTimeUs > postKillKilledAtUs);
                const float pullYaw = hasPostKillSummary
                    ? recentHumanPull.totalYawDeg
                    : (hasPostKillSnapshot ? intentSnapshot.residualYawDeg : 0.0f);
                const float pullPitch = hasPostKillSummary
                    ? recentHumanPull.totalPitchDeg
                    : (hasPostKillSnapshot ? intentSnapshot.residualPitchDeg : 0.0f);
                const float vecNorm = std::hypot(pullYaw, pullPitch);
                const float errNorm = entry.hasCoarseAngle
                    ? std::hypot(entry.coarseErrYawDeg, entry.coarseErrPitchDeg)
                    : 0.0f;
                float pullAlign = 0.0f;
                if (vecNorm > 1e-4f && errNorm > 1e-4f) {
                    pullAlign = std::clamp(
                        (pullYaw * entry.coarseErrYawDeg + pullPitch * entry.coarseErrPitchDeg) /
                        (vecNorm * errNorm),
                        -1.0f, 1.0f);
                }
                const float pullConf = vecNorm >= 0.50f ? 1.0f : (hasPostKillSnapshot ? conf : 0.0f);
                if (TargetPipeline::PostKillSwitchWindow::MatchesHumanPull(vecNorm, pullAlign, pullConf)) {
                    unlockedPostKillHuman = true;
                    align = (std::max)(align, pullAlign);
                    conf = (std::max)(conf, pullConf);
                } else {
                    continue;
                }
            }

            const float dwellMs = entry.isLocked
                ? static_cast<float>(now - activeLock.lockStartedTick)
                : 0.0f;
            const float dwellC = entry.isLocked
                ? TargetPipeline::ComputeDwellCommitment(dwellMs)
                : 0.0f;
            const float fireC = entry.isLocked ? fireCommitValue : 0.0f;

            // Cheap non-blocking visibility prior for Stage 1 ordering.
            float visPrior = isTrackedPreAim ? 0.30f : (entity.Vis ? 0.70f : 0.40f);
            if (hybridLiveWorldGate && fovContext.valid) {
                EngineTrace::Request probeReq{};
                probeReq.start = {fovContext.camera.X, fovContext.camera.Y, fovContext.camera.Z};
                probeReq.end = {entry.coarseAnchor.X, entry.coarseAnchor.Y, entry.coarseAnchor.Z};
                probeReq.mask = worldRayMask;
                probeReq.sceneEpoch = RayRuntime::SceneEpoch();
                const int priorBone = entry.isLocked && activeLock.boneId != Plexies20260609::kUnusedRenderSkeletonBone
                    ? activeLock.boneId : BONE_HEAD;
                if (const auto cached = RayRuntime::Broker().Latest(
                        probeReq, frame.sequence, entity.connection_epoch, probeReq.sceneEpoch,
                        entry.key, entity.actor_generation, priorBone, 100,
                        EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                        RaySegmentKind::Direct, 0, entity.body_authority_revision)) {
                    if (cached->world == RayDecisionStatus::Clear)
                        visPrior = 1.0f;
                    else if (cached->world == RayDecisionStatus::Occluded)
                        visPrior = 0.30f;
                }
            }

            TargetPipeline::UtilityInput uIn{};
            uIn.priorityMode = priorityMode;
            uIn.angleWeight = planSelection.angleWeight;
            uIn.distanceWeight = planSelection.distanceWeight;
            uIn.healthWeight = planSelection.healthWeight;
            uIn.angleDeg = entry.coarseAngleDeg;
            uIn.effectiveFovDeg = (std::max)(selectionFovDeg, commonFov);
            uIn.distance = entry.coarseDistance;
            uIn.maxDistance = commonDistance;
            uIn.hp = entity.PlayerHealth;
            uIn.maxHp = entity.PlayerHealthMax;
            uIn.isCurrentLocked = entry.isLocked;
            uIn.dwellCommitment = dwellC;
            uIn.firePhaseCommitment = fireC;
            uIn.retargetHysteresis = lockPolicy.retargetHysteresis;
            uIn.intentActiveDrag = acqCtx.useIntentEngine && intentSnapshot.activeDrag;
            uIn.intentAlignment = align;
            uIn.intentConfidence = conf;
            uIn.visibilityPrior = visPrior;
            uIn.planPreferred = candidateConfig.Preferred(entity, entry.coarseDistance, entry.coarseAngleDeg);
            uIn.roleUtility = evaluateRoleUtility(
                entity, entry.coarseAngleDeg, uIn.effectiveFovDeg, entry.coarseDistance);

            const TargetPipeline::UtilityBreakdown breakdown =
                TargetPipeline::ComputeCandidateUtility(uIn);
            if (breakdown.hardBlockedByIntent)
                continue;

            stage1.push_back(Stage1Candidate{
                entry, selectionFovDeg, peekGateDeg, hasPreAimOrPeek,
                align, conf, dwellC, fireC, visPrior, unlockedPostKillHuman, breakdown
            });
        }

        std::sort(stage1.begin(), stage1.end(), [](const Stage1Candidate& a, const Stage1Candidate& b) {
            return TargetPipeline::UtilityBetter(a.utility.total, a.s0.key, b.utility.total, b.s0.key);
        });

        // Unconditionally bound Stage 2 work per tick to Top-K non-locked candidates (plus
        // always evaluating the active locked candidate), while rotating a fallback cursor
        // across iterations whenever all evaluated candidates fail so no target is starved
        // and the 4-entry RayQueryBroker pending queue is never thrashed (R5 fix).
        const size_t topK = (std::max)(acqCtx.stage1TopK, static_cast<size_t>(3));
        static std::atomic<size_t> s_stage2FallbackCursor{0};
        std::vector<size_t> stage2Order;
        stage2Order.reserve((std::min)(stage1.size(), topK + 1));
        size_t lockedStage1Pos = stage1.size();
        for (size_t idx = 0; idx < stage1.size(); ++idx) {
            if (stage1[idx].s0.isLocked) {
                lockedStage1Pos = idx;
                stage2Order.push_back(idx);
                break;
            }
        }
        const size_t stage1Count = stage1.size();
        const size_t startCursor = stage1Count > 0 ? (s_stage2FallbackCursor.load(std::memory_order_relaxed) % stage1Count) : 0;
        size_t nonLockedBudgetUsed = 0;
        for (size_t offset = 0; offset < stage1Count && nonLockedBudgetUsed < topK; ++offset) {
            const size_t idx = (startCursor + offset) % stage1Count;
            if (idx == lockedStage1Pos)
                continue;
            stage2Order.push_back(idx);
            ++nonLockedBudgetUsed;
        }

        // =====================================================================
        // Stage 2: Part Solver (AimPriority x HitAcceptance) + Three-Tier
        //          Admission (Engageable / PreAim / Ignored) + 6-Slot Batch Plan
        // =====================================================================
        TargetSolution bestEngageable{};
        TargetSolution bestPreAim{};
        TargetSolution lockedPreAimSolution{};
        bool bestEngageableViaVacuumGrace = false;
        bool lockedViaVacuumGrace = false;
        bool preAimHardReleasedLock = false;
        uint64_t activePreAimKey = 0;
        uint64_t activePreAimGen = 0;
        bool activePreAimSeenInStage2 = false;
        {
            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
            const auto& preTracker = TargetingDetail::RuntimePreAimTrackerStorage();
            if (preTracker.Active()) {
                activePreAimKey = preTracker.EntityKey();
                activePreAimGen = preTracker.ActorGeneration();
            }
        }
        float bestPreAimFovBaseDeg = baseFovDeg;
        float lockedPreAimFovBaseDeg = baseFovDeg;
        TrajectoryRay::RayBatchPlanInput batchInput{};
        batchInput.barrierPolicy = slotBarrierPolicy;
        static std::atomic<uint32_t> s_rayBatchRotationCursor{0};
        batchInput.rotationCursor = s_rayBatchRotationCursor.fetch_add(1, std::memory_order_relaxed);
        bool top1FallbackHasUnresolved = false;
        bool top2FallbackHasUnresolved = false;
        bool top1WorldClearForBatch = false;
        const uint64_t liveRayScene = hybridLiveWorldGate ? RayRuntime::SceneEpoch() : 0;

        auto makeBrokerQuery = [&](const c_entity& ent,
                                   uint64_t entKey,
                                   int bId,
                                   const Vector3& segStart,
                                   const Vector3& segEnd,
                                   RaySegmentKind segKind,
                                   uint8_t segIdx,
                                   uint64_t maskOverride = 0) {
            EngineTrace::RayQueryBroker::Query q{};
            q.request.start = {segStart.X, segStart.Y, segStart.Z};
            q.request.end = {segEnd.X, segEnd.Y, segEnd.Z};
            q.request.mask = maskOverride != 0 ? maskOverride : worldRayMask;
            q.request.sceneEpoch = liveRayScene;
            q.frame = frame.sequence;
            q.connectionEpoch = ent.connection_epoch;
            q.sceneEpoch = liveRayScene;
            q.entityKey = entKey;
            q.actorGeneration = ent.actor_generation;
            q.bodyAuthorityRevision = ent.body_authority_revision;
            q.boneId = bId;
            q.sampleTick = ent.native_hitboxes.tick;
            q.segmentKind = segKind;
            q.segmentIndex = segIdx;
            return q;
        };

        // Fills a RayChordGroup separating urgent (missing/stale) segments from already-fresh
        // refresh segments so PlanRayBatch never starves GroundClip or secondary candidates (F2).
        auto populateChordGroup = [&](TrajectoryRay::RayChordGroup& dst,
                                      const c_entity& ent,
                                      uint64_t entKey,
                                      int bId,
                                      const TrajectoryRay::ParabolicChordPlan& plan,
                                      uint32_t maxAgeMs,
                                      bool includeFreshForRefresh) {
            dst.Clear();
            const uint8_t nSeg = (std::min<uint8_t>)(
                plan.segmentCount,
                static_cast<uint8_t>(TrajectoryRay::kMaxParabolicSegments));
            const RaySegmentKind segKind = nSeg > 1
                ? RaySegmentKind::ParabolicChord : RaySegmentKind::Direct;
            for (uint8_t s = 0; s < nSeg; ++s) {
                const auto& [segStart, segEnd] = plan.segments[s];
                EngineTrace::Request req{};
                req.start = {segStart.X, segStart.Y, segStart.Z};
                req.end = {segEnd.X, segEnd.Y, segEnd.Z};
                req.mask = worldRayMask;
                req.sceneEpoch = liveRayScene;
                const auto cached = RayRuntime::Broker().Latest(
                    req, frame.sequence, ent.connection_epoch, liveRayScene,
                    entKey, ent.actor_generation, bId, maxAgeMs,
                    EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                    segKind, s, ent.body_authority_revision);
                const bool isUnresolved = !cached.has_value() || cached->IsObservationVacuum();
                if (isUnresolved) {
                    dst.PushUrgent(makeBrokerQuery(ent, entKey, bId, segStart, segEnd, segKind, s));
                } else if (includeFreshForRefresh) {
                    dst.PushRefresh(makeBrokerQuery(ent, entKey, bId, segStart, segEnd, segKind, s));
                }
            }
        };

        // Appends unresolved (missing/stale) chord queries into dst without clearing earlier
        // urgent fallback probes in the same tick so multiple occluded-fallback bones can be
        // traced concurrently in a single 6-engine VisionProbe wave.
        auto appendUrgentChordGroup = [&](TrajectoryRay::RayChordGroup& dst,
                                          const c_entity& ent,
                                          uint64_t entKey,
                                          int bId,
                                          const TrajectoryRay::ParabolicChordPlan& plan,
                                          uint32_t maxAgeMs) {
            const uint8_t nSeg = (std::min<uint8_t>)(
                plan.segmentCount,
                static_cast<uint8_t>(TrajectoryRay::kMaxParabolicSegments));
            const RaySegmentKind segKind = nSeg > 1
                ? RaySegmentKind::ParabolicChord : RaySegmentKind::Direct;
            for (uint8_t s = 0; s < nSeg && dst.count < TrajectoryRay::kMaxParabolicSegments; ++s) {
                const auto& [segStart, segEnd] = plan.segments[s];
                EngineTrace::Request req{};
                req.start = {segStart.X, segStart.Y, segStart.Z};
                req.end = {segEnd.X, segEnd.Y, segEnd.Z};
                req.mask = worldRayMask;
                req.sceneEpoch = liveRayScene;
                const auto cached = RayRuntime::Broker().Latest(
                    req, frame.sequence, ent.connection_epoch, liveRayScene,
                    entKey, ent.actor_generation, bId, maxAgeMs,
                    EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                    segKind, s, ent.body_authority_revision);
                if (!cached.has_value() || cached->IsObservationVacuum()) {
                    dst.PushUrgent(makeBrokerQuery(ent, entKey, bId, segStart, segEnd, segKind, s));
                }
            }
        };

        size_t stage2RankIdx = 0;
        for (const size_t stage1Idx : stage2Order) {
            const auto& ranked = stage1[stage1Idx];
            const bool currentLockedCandidate = ranked.s0.isLocked;
            const size_t currentRank = stage2RankIdx++;

            const size_t i = ranked.s0.index;
            const c_entity& entity = entities[i];
            const uint64_t candidateKey = ranked.s0.key;
            if (activePreAimKey != 0 && candidateKey == activePreAimKey &&
                (activePreAimGen == 0 || entity.actor_generation == activePreAimGen)) {
                activePreAimSeenInStage2 = true;
            }
            const bool applyTrackingExitMargin = trackingContinuityEnabled && currentLockedCandidate;
            AimCandidateConfig candidateConfig(entity.HeroID);

            const bool contourFallback = contour.enabled && visProvider.UsesContourFallback(visCtx, entity);
            const bool nativeBlockedVis = !contourFallback && ignoreInvisible && !hybridLiveWorldGate &&
                !entity.Vis && !TargetingDetail::CandidateCanBypassTrace(lockPolicy, activeLock, candidateKey);
            if (contourFallback && !contour.Visible(i)) {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                TargetingDetail::RuntimeReactionDelayGateStorage()
                    .ObserveOccludedOrPreAim(candidateKey, entity.actor_generation, now64, false);
                continue;
            }
            ++selectableCandidates;

            const bool useAllyBoneMask = Config::slotTargetRules.active && !entity.Team &&
                !candidateConfig.aimPriorityOverride.has_value();
            SkeletonBoneMask rawCandidateMask = useAllyBoneMask
                ? Config::slotTargetRules.allyBoneMask
                : Config::View_aimbotBoneMask();
            const int boneSelectionMode = Config::slotTargetRules.active
                ? Config::slotTargetRules.boneSelectionMode : Config::aimBoneSelectionMode;
            const int preferredBone = Config::slotTargetRules.active
                ? Config::slotTargetRules.preferredBone
                : Config::aimPreferredBone;
            AimPriority aimPriority = candidateConfig.ResolveAimPriority(
                ClampAimPriority(Config::slotTargetRules.active
                    ? Config::slotTargetRules.aimPriority : Config::aimPriority));
            const HitAcceptance hitAcceptance = ClampHitAcceptance(Config::slotTargetRules.active
                ? Config::slotTargetRules.hitAcceptance : Config::aimHitAcceptance);
            const float localExecuteBodyDamage = TargetPipeline::EstimateWeaponSingleShotBodyDamage(
                local_entity.HeroID,
                Config::View_aimbotAttack(),
                ReadWeaponChargePercent(local_entity, Config::View_aimbotAttack()));
            const bool targetExecuteEligible = TargetPipeline::IsTargetExecuteEligible(
                entity.Team, entity.PlayerHealth, localExecuteBodyDamage);
            const bool allowLimbExecute = (aimPriority == AimPriority::HeadThenBody) &&
                targetExecuteEligible;
            // Under leak-shot capable providers (Ray / HybridEmbree), user-enabled non-core bones
            // serve as final leak-shot fallbacks strictly after torso core bones are occluded.
            const bool allowRayLimbLeakFallback = visCaps.leakShotMode && !contourFallback &&
                ((aimPriority == AimPriority::HeadThenBody &&
                  (rawCandidateMask & TargetPipeline::kLimbBoneMask) != 0) ||
                 (aimPriority == AimPriority::BodyCenter &&
                  (rawCandidateMask & ~(kSkeletonBoneChest | kSkeletonBonePelvis)) != 0));

            const TargetPipeline::GuidanceBoneLadder ladder = TargetPipeline::BuildGuidanceBoneLadder(
                aimPriority,
                rawCandidateMask,
                ranked.s0.coarseDistance,
                Config::View_aimbotMaxHead(),
                allowLimbExecute || allowRayLimbLeakFallback);
            if (ladder.Empty())
                continue;

            const int retainedBoneId = currentLockedCandidate
                ? activeLock.boneId
                : Plexies20260609::kUnusedRenderSkeletonBone;
            const bool preferExplicitCritical =
                aimPriority == AimPriority::HeadOnly || aimPriority == AimPriority::HeadThenBody;
            std::array<TargetingDetail::OrderedSkeletonPoint, 8> rayNearestBones{};
            size_t rayNearestBoneCount = 0;
            if (ladder.nearestMode && hybridLiveWorldGate && !contourFallback) {
                rayNearestBoneCount = TargetingDetail::CollectOrderedSelectedSkeletonPoints(
                    entity,
                    ladder.nearestMask,
                    fovContext,
                    aimViewMatrix,
                    CrossHair,
                    rayNearestBones,
                    AimBoneToSkeletonBoneId(preferredBone),
                    !candidateConfig.aimPriorityOverride.has_value() && boneSelectionMode == 1 && entity.velocity.Size() > 2.0f ? 1 : 2,
                    retainedBoneId);
                if (rayNearestBoneCount == 0)
                    continue;
            }
            // Enforce the guidance ladder for BOTH standard and contour fallback (Finding #6):
            // BodyCenter and HeadThenBody torso cutoff apply to contour as well.
            // In Ray mode NearestHitbox, iterate ordered bones so occluded nearest bones fall back
            // to exposed bones inside nearestMask (leak-shot support).
            const size_t attemptCount = ladder.nearestMode
                ? (rayNearestBoneCount > 0 ? rayNearestBoneCount : 1)
                : ladder.count;
            // Tighten cache maxAge for fast-moving targets (§6.2: 50-65 ms vs 100 ms default).
            const uint32_t candidateRayMaxAgeMs =
                TargetPipeline::ResolveCandidateRayMaxAgeMs(entity.velocity.Size());

            bool isTrackedPreAimSnapshot = false;
            bool isSuppressedPreAimSnapshot = false;
            {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                const auto& preAim = TargetingDetail::RuntimePreAimTrackerStorage();
                isTrackedPreAimSnapshot = preAim.IsTrackingEntity(candidateKey, entity.actor_generation);
                isSuppressedPreAimSnapshot = preAim.IsSuppressedForEntity(candidateKey, entity.actor_generation);
            }

            bool foundEngageableForCandidate = false;
            bool sawOccludedForCandidate = false;
            bool sawUnresolvedFallbackForCandidate = false;
            bool hasPreAimSeed = false;
            int preAimSeedBoneId = BONE_HEAD;
            Vector3 preAimSeedRoot{};
            Vector3 preAimSeedAim{};
            float preAimSeedDistance = ranked.s0.coarseDistance;
            float preAimSeedAngleDeg = ranked.s0.coarseAngleDeg;
            float preAimSeedFovBaseDeg = ranked.effectiveSelectionFovDeg;
            float preAimSeedPeekGateDeg = ranked.peekGateDeg;
            RayDecision preAimSeedRay{};
            TraceHitKind preAimSeedHitKind = TraceHitKind::World;
            uint8_t preAimSeedSegments = 1;
            const Extrapolation::Config activeExtrapCfg = ReadRuntimeExtrapolationConfig();
            const bool extrapFeatureEnabled =
                activeExtrapCfg.enabled && activeExtrapCfg.mode != Extrapolation::Mode::Off;
            const uint64_t extrapEvalNowUs = extrapFeatureEnabled ? TargetingDetail::MonotonicNowUs() : 0ull;
            const EntityMotionState candidateEntityMotion = extrapFeatureEnabled
                ? TargetingDetail::EstimateMotionState(entity, Vector2{})
                : EntityMotionState{};
            const bool candPredictionEnabled = !contourFallback && ResolvePredictionEnabled(
                ClampPredictionOverride(Config::View_aimbotPredictionMode()),
                weaponSpec, predit);
            const bool candHasLeadSolver = candPredictionEnabled &&
                (projectileSpec.projectileSpeed > 0.0f || projectileSpec.castDelayMs > 0.0f);
            const Vector3 candRootPos = !TargetingDetail::IsZeroVector(entity.pos)
                ? entity.pos
                : (!TargetingDetail::IsZeroVector(entity.chest_pos) ? entity.chest_pos : entity.head_pos);
            Extrapolation::Result candExtrapResult{};
            if (extrapFeatureEnabled && !contourFallback && !TargetingDetail::IsZeroVector(candRootPos)) {
                // Evaluate actor kinematics ONCE per candidate (single lock, single stat update,
                // single online validation sample). Per-bone Embree world-clipping runs lock-free
                // inside the bone ladder via Extrapolation::ApplyWorldClip.
                Extrapolation::Input extIn{};
                extIn.actorKey = candidateKey;
                extIn.actorGeneration = entity.actor_generation;
                extIn.bodyAuthorityRevision = entity.body_authority_revision;
                extIn.nowUs = extrapEvalNowUs;
                extIn.sampleTimeUs = entity.sample_time_us;
                extIn.positionChangedTimeUs = entity.position_changed_time_us;
                extIn.simTick = entity.sim_tick;
                extIn.simSubtickUs = entity.sim_subtick_us;
                extIn.simClockValid = entity.sim_clock_valid;
                extIn.rootPos = candRootPos;
                extIn.aimBonePos = candRootPos;
                extIn.reportedVelocity = entity.velocity;
                extIn.motionState = candidateEntityMotion;
                extIn.horizonKind = candHasLeadSolver
                    ? Extrapolation::WeaponHorizonKind::ProjectilePreFire
                    : Extrapolation::WeaponHorizonKind::HitscanOrBeam;
                extIn.allowWorldClip = false;
                {
                    auto& extHub = ExtrapolationRuntime::Global();
                    std::lock_guard<std::mutex> extLock(extHub.EngineMutex());
                    candExtrapResult = extHub.Engine().Evaluate(extIn, activeExtrapCfg);
                }
            }

            for (size_t step = 0; step < attemptCount; ++step) {
                int candidateBoneId = BONE_HEAD;
                bool usedExplicitCritical = false;
                Vector3 rootPosition{};
                Contour::Observation contourObservation{};

                if (contourFallback) {
                    // Exposure-First within the permitted guidance-ladder group (Finding #6).
                    const SkeletonBoneMask stepMask = ladder.nearestMode
                        ? ladder.nearestMask
                        : ladder.groups[step];
                    contourObservation = contour.ResolveMask(i, stepMask);
                    if (!contourObservation.evidence.exposed || !contourObservation.evidence.fresh)
                        continue;
                    candidateBoneId = contourObservation.boneId;
                    rootPosition = contourObservation.aimWorld;
                } else if (ladder.nearestMode) {
                    if (rayNearestBoneCount > 0) {
                        candidateBoneId = rayNearestBones[step].boneId;
                        rootPosition = rayNearestBones[step].point;
                    } else if (!TargetingDetail::TrySelectClosestSelectedSkeletonPoint(
                            entity,
                            ladder.nearestMask,
                            fovContext,
                            aimViewMatrix,
                            CrossHair,
                            candidateBoneId,
                            rootPosition,
                            AimBoneToSkeletonBoneId(preferredBone),
                            !candidateConfig.aimPriorityOverride.has_value() && boneSelectionMode == 1 && entity.velocity.Size() > 2.0f ? 1 : 2,
                            nullptr,
                            retainedBoneId)) {
                        break;
                    }
                } else {
                    if (!TargetingDetail::TryResolveBoneGroupPoint(
                            entity,
                            ladder.groups[step],
                            preferExplicitCritical,
                            fovContext,
                            aimViewMatrix,
                            CrossHair,
                            candidateBoneId,
                            rootPosition,
                            retainedBoneId,
                            &usedExplicitCritical)) {
                        continue;
                    }
                }

                Extrapolation::Result stepExtrapResult = candExtrapResult;
                Vector3 leadInputPoint = rootPosition;
                if (extrapFeatureEnabled && !contourFallback && stepExtrapResult.active) {
                    if (activeExtrapCfg.useEmbreeWorldClip && embreeStaticReady) {
                        const Vector3 clipRoot = !TargetingDetail::IsZeroVector(entity.pos)
                            ? entity.pos
                            : rootPosition;
                        if (Extrapolation::ApplyWorldClip(
                                clipRoot,
                                rootPosition,
                                stepExtrapResult.displacement,
                                &ExtrapolationRuntime::EmbreeWorldClipTrampoline,
                                embreeSnap.get())) {
                            stepExtrapResult.clippedByWorld = true;
                        }
                    }
                    stepExtrapResult.extrapolatedPoint = rootPosition + stepExtrapResult.displacement;
                    if (candHasLeadSolver) {
                        // Projectile / cast-delay path: pre-shift only by non-overlapping observation
                        // freshness; ResolveLeadPrediction handles outputInputDelayMs + settleMs +
                        // castDelayMs + flight intercept.
                        leadInputPoint = stepExtrapResult.extrapolatedPoint;
                    }
                }

                LeadPredictionResult lead = TargetingDetail::ResolveLeadPrediction(
                    entity,
                    leadInputPoint,
                    projectileSpec,
                    candPredictionEnabled,
                    secondary);
                // Keep rawAimPoint anchored to the observed bone so MakeNativeHitWindowInput
                // derives total displacement (extrap + ballistic pre-fire) coherently.
                lead.rawAimPoint = rootPosition;
                if (!candHasLeadSolver && stepExtrapResult.active) {
                    lead.preFireAimPoint = stepExtrapResult.extrapolatedPoint;
                    lead.finalAimPoint = stepExtrapResult.extrapolatedPoint;
                }
                const float fovEntryHorizonMs =
                    Config::ClampFovEntryPredictionMs(Config::View_aimbotFovEntryPredictionMs());

                // §6.3 Slot 2 & F5/F6 fix: Closed-loop GroundClip + Ballistic Intercept solver.
                // Clips airborne pre-fire point and downward velocity against terrain at the ACTUAL
                // solved flight time BEFORE building chord rays and NativeHitWindowInput.
                if (hybridLiveWorldGate && (visCaps.staticWorldQuery || liveRayScene != 0) && !contourFallback &&
                    lead.predictionEnabled &&
                    std::fabs(lead.targetVelocity.Y) > TrajectoryRay::kAirborneMinVerticalSpeedMps) {
                    const float gravityAccel = projectileSpec.gravity ? projectileSpec.gravityAcceleration : 0.0f;
                    float initialFlightSec = projectileSpec.projectileSpeed > 0.0f
                        ? (fovContext.camera.DistTo(rootPosition) / projectileSpec.projectileSpeed)
                        : 0.0f;
                    if (projectileSpec.projectileSpeed > 0.0f) {
                        const BallisticIntercept initialIntercept = SolveBallisticIntercept(
                            fovContext.camera, lead.preFireAimPoint, lead.targetVelocity,
                            projectileSpec.projectileSpeed, gravityAccel);
                        if (initialIntercept.solved && std::isfinite(initialIntercept.flightSeconds) &&
                            initialIntercept.flightSeconds > 0.0f) {
                            initialFlightSec = initialIntercept.flightSeconds;
                        }
                    }
                    const float airHorizonSec = (lead.timing.targetExtrapolationMs / 1000.0f) + initialFlightSec;
                    Vector3 gcStart{};
                    Vector3 gcEnd{};
                    if (TrajectoryRay::BuildAirborneGroundClipRay(
                            entity.pos, lead.targetVelocity, airHorizonSec, gcStart, gcEnd)) {
                        std::optional<RayDecision> gcCached{};
                        if (!visProvider.ResolveGroundClip(visCtx, gcStart, gcEnd, gcCached) &&
                            liveRayScene != 0) {
                            const auto gcQuery = makeBrokerQuery(
                                entity, candidateKey, candidateBoneId, gcStart, gcEnd,
                                RaySegmentKind::GroundClip, 0);
                            gcCached = RayRuntime::Broker().Latest(
                                gcQuery.request, frame.sequence, entity.connection_epoch, liveRayScene,
                                candidateKey, entity.actor_generation, candidateBoneId, candidateRayMaxAgeMs,
                                EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                                RaySegmentKind::GroundClip, 0, entity.body_authority_revision);
                            if (currentRank == 0 && !batchInput.top1GroundClip.has_value()) {
                                batchInput.top1GroundClip = gcQuery;
                                batchInput.top1GroundClipUrgent =
                                    !gcCached.has_value() || gcCached->IsObservationVacuum();
                            }
                        }
                        if (gcCached.has_value()) {
                            BallisticIntercept clippedIntercept{};
                            if (TrajectoryRay::ApplyAirborneGroundClipAndSolveIntercept(
                                    fovContext.camera, rootPosition, entity.pos, gcStart, gcEnd,
                                    *gcCached, projectileSpec.projectileSpeed, gravityAccel,
                                    lead.preFireAimPoint, lead.targetVelocity, &clippedIntercept)) {
                                if (projectileSpec.projectileSpeed > 0.0f) {
                                    if (!clippedIntercept.solved) {
                                        // F6 fix: clipped motion made the ballistic shot unreachable;
                                        // reject this candidate step rather than using an obsolete
                                        // intercept or straight-ray fallback.
                                        continue;
                                    }
                                    lead.finalAimPoint = CompensateProjectileLaunchBias(
                                        fovContext.camera, clippedIntercept.aimPoint,
                                        projectileSpec.launchDirectionUpBias);
                                } else {
                                    lead.finalAimPoint = lead.preFireAimPoint;
                                }
                            }
                        }
                    }
                }

                Vector3 resolvedAimPoint = contourFallback ? rootPosition : lead.finalAimPoint;

                // §6.4: Parabolic arch-height gate (h_max = 1/8 g T^2 > 0.15m -> 2-3 chord segments
                // along the physical ballistic arc without launchUpBias distortion).
                TrajectoryRay::ParabolicChordPlan chordPlan{};
                if (!contourFallback && projectileSpec.projectileSpeed > 0.0f &&
                    projectileSpec.gravity && projectileSpec.gravityAcceleration > 0.0f) {
                    chordPlan = TrajectoryRay::BuildParabolicChordPlan(
                        fovContext.camera, lead.preFireAimPoint, lead.targetVelocity,
                        projectileSpec.projectileSpeed, projectileSpec.gravityAcceleration,
                        resolvedAimPoint);
                } else {
                    chordPlan.segmentCount = 1;
                    chordPlan.segmentKind = RaySegmentKind::Direct;
                    chordPlan.impactPoint = resolvedAimPoint;
                    chordPlan.segments[0] = {fovContext.camera, resolvedAimPoint};
                }

                const float boneDistance = fovContext.valid
                    ? fovContext.camera.DistTo(rootPosition)
                    : ranked.s0.coarseDistance;
                const float rawDynamicFovDeg = Config::ResolveDynamicAimFovForDistance(
                    Config::View_Fov(), boneDistance);
                const float bonePeekGateDeg = PreAim::ComputeDynamicPeekAngleDeg(
                    boneDistance, rawDynamicFovDeg, projectileSpec.projectileSpeed,
                    PreAim::DefaultPeekSpeedMps(entity.HeroID));
                const float boneExitGateDeg = PreAim::ComputePeekExitAngleDeg(
                    bonePeekGateDeg, rawDynamicFovDeg);
                const float boneAngleDeg = fovContext.valid
                    ? TargetingDetail::FovScoreDeg(fovContext, resolvedAimPoint)
                    : ranked.s0.coarseAngleDeg;

                if (!hasPreAimSeed) {
                    hasPreAimSeed = true;
                    preAimSeedBoneId = candidateBoneId;
                    preAimSeedRoot = rootPosition;
                    // Deconfliction: keep PreAim wall-edge anchor un-extrapolated on hitscan so
                    // moving enemies behind cover never push the parked edge point off the corner.
                    preAimSeedAim = (!candHasLeadSolver && stepExtrapResult.active)
                        ? rootPosition
                        : resolvedAimPoint;
                    preAimSeedDistance = boneDistance;
                    preAimSeedAngleDeg = (fovContext.valid && !candHasLeadSolver && stepExtrapResult.active)
                        ? TargetingDetail::FovScoreDeg(fovContext, preAimSeedAim)
                        : boneAngleDeg;
                    preAimSeedFovBaseDeg = rawDynamicFovDeg;
                    preAimSeedPeekGateDeg = bonePeekGateDeg;
                    preAimSeedSegments = chordPlan.segmentCount;
                }

                // In NativeOnly with ignoreInvisible && !Vis, entity cannot be Engageable;
                // fall through after seeding PreAim so corridor peek hold still functions.
                if (nativeBlockedVis) {
                    sawOccludedForCandidate = true;
                    preAimSeedRay.world = RayDecisionStatus::Occluded;
                    break;
                }

                const Vector3 fovEntryAimPoint = resolvedAimPoint +
                    lead.targetVelocity * (fovEntryHorizonMs / 1000.0f);

                FovGeometry::PredictedEntryEvaluation fovEvaluation{};
                float stanceAdjustedFovDeg = rawDynamicFovDeg;
                if (acqCtx.useIntentEngine) {
                    std::lock_guard<std::mutex> lock(TargetingDetail::RuntimeIntentEngineMutex());
                    stanceAdjustedFovDeg = TargetingDetail::RuntimeIntentEngineStorage()
                        .EffectiveSelectionFovDeg(rawDynamicFovDeg, ranked.hasPreAimOrPeek, bonePeekGateDeg);
                }
                const float candidateFovDeg = TrackingContinuityPolicy::EffectiveFovDeg(
                    stanceAdjustedFovDeg, applyTrackingExitMargin);

                const bool passesEngageFov = FovGeometry::EvaluateCandidateFovWithPredictedEntry(
                    fovContext,
                    rootPosition,
                    resolvedAimPoint,
                    fovEntryAimPoint,
                    candidateFovDeg,
                    nullptr,
                    !contourFallback && Config::View_aimbotPredictFovEntry(),
                    Config::ClampFovEntryMaxOutsideDeg(Config::View_aimbotFovEntryMaxOutsideDeg()),
                    fovEvaluation);

                // Finding #7 fix: even if IdleHold shrunk candidateFovDeg below theta_peek(d),
                // evaluate non-blocking world occlusion when step 0 lies inside PreAim's peek window
                // so first-time Hybrid PreAim admission works during IdleHold!
                const float allowedPreAimWindowDeg = isTrackedPreAimSnapshot
                    ? boneExitGateDeg : bonePeekGateDeg;
                const bool withinPreAimWindow = !contourFallback && ignoreInvisible &&
                    std::isfinite(boneAngleDeg) && boneAngleDeg <= allowedPreAimWindowDeg &&
                    TargetingDetail::DistancePassesAimFilter(boneDistance, applyTrackingExitMargin);

                if (!passesEngageFov && !(step == 0 && withinPreAimWindow)) {
                    // Schedule primary/secondary warmup rays for step 0 if still within active dynamic FOV.
                    // In Mode 3 (HybridEmbree), skip Unicorn warmup if Embree already sees a static wall.
                    if (hybridLiveWorldGate && liveRayScene != 0 && !contourFallback && step == 0 &&
                        std::isfinite(boneAngleDeg) && boneAngleDeg <= rawDynamicFovDeg &&
                        (!embreeStaticReady || !embreeSnap->IsSegmentOccluded(fovContext.camera, chordPlan.impactPoint))) {
                        if (currentRank == 0 && batchInput.top1Primary.count == 0) {
                            populateChordGroup(batchInput.top1Primary,
                                               entity, candidateKey, candidateBoneId, chordPlan,
                                               candidateRayMaxAgeMs, true);
                        } else if (currentRank == 1 && batchInput.top2Primary.count == 0) {
                            populateChordGroup(batchInput.top2Primary,
                                               entity, candidateKey, candidateBoneId, chordPlan,
                                               candidateRayMaxAgeMs, true);
                        } else if (currentRank == 2 && batchInput.top3Primary.count == 0) {
                            populateChordGroup(batchInput.top3Primary,
                                               entity, candidateKey, candidateBoneId, chordPlan,
                                               candidateRayMaxAgeMs, true);
                        }
                    }
                    continue;
                }

                const float distance = passesEngageFov ? fovEvaluation.distance : boneDistance;
                const float effectiveFovDeg = passesEngageFov ? fovEvaluation.effectiveFovDeg : candidateFovDeg;
                const float fovScoreDeg = passesEngageFov
                    ? (fovEvaluation.acceptedByPrediction
                        ? fovEvaluation.projectedScoreDeg
                        : fovEvaluation.currentScoreDeg)
                    : boneAngleDeg;
                if (!TargetingDetail::DistancePassesAimFilter(distance, applyTrackingExitMargin))
                    continue;

                NativeHitWindowInput nativeHitWindow{};
                RayDecision rayDecision{};
                const Vector3 centerPredictedAimPoint = resolvedAimPoint;
                bool stepUsedMultipointEdge = false;
                bool stepExposureRatioMeasured = false;
                float stepMultipointExposure = 0.0f;
                bool stepStaticWorldOccluded = false;
                TraceHitKind stepHybridHitKind = TraceHitKind::Unknown;
                Visibility::BoneVisibilityResult boneVisRes{};
                {
                    Visibility::BoneVisibilityRequest boneReq{};
                    boneReq.entity = &entity;
                    boneReq.entityKey = candidateKey;
                    boneReq.boneId = candidateBoneId;
                    boneReq.requireExplicitCritical = usedExplicitCritical;
                    boneReq.isHeadOrCritical = (candidateBoneId == BONE_HEAD) || usedExplicitCritical;
                    boneReq.isTop1Candidate = (currentRank == 0);
                    boneReq.measureFullExposure = (currentRank == 0);
                    boneReq.submitBrokerQuery = false;
                    boneReq.bypassNativeVis =
                        TargetingDetail::CandidateCanBypassTrace(lockPolicy, activeLock, candidateKey);
                    boneReq.maxAgeMs = candidateRayMaxAgeMs;
                    boneReq.rootPosition = rootPosition;
                    boneReq.resolvedAimPoint = resolvedAimPoint;
                    boneReq.chordPlan = chordPlan;
                    boneReq.contourFallbackActive = contourFallback;
                    boneReq.contourObservation = contourObservation;
                    if (!contourFallback) {
                        if (weaponSpec) {
                            nativeHitWindow = MakeNativeHitWindowInput(
                                lead, weaponSpec->aimClass, activeHitboxScale);
                        }
                        boneReq.hitboxScaleFactor = std::clamp(
                            Config::ClampHitboxScalePercent(nativeHitWindow.hitboxScalePercent) / 100.0f,
                            0.05f, 1.0f);
                        boneReq.shapeExtraDisplacement = nativeHitWindow.displacement;
                        boneReq.baseActorDecision = EvaluateNativeActorDecision(
                            entity, candidateBoneId, fovContext.camera,
                            resolvedAimPoint - fovContext.camera,
                            nativeHitWindow, frame.sequence, usedExplicitCritical);
                    }
                    visProvider.EvaluateBoneVisibility(visCtx, boneReq, boneVisRes);
                    rayDecision = boneVisRes.ray;
                    stepStaticWorldOccluded = boneVisRes.staticWorldOccluded;
                    stepHybridHitKind = boneVisRes.hitKind;
                    stepUsedMultipointEdge = boneVisRes.usedMultipointEdge;
                    stepExposureRatioMeasured = boneVisRes.exposureRatioMeasured;
                    stepMultipointExposure = boneVisRes.multipointExposureRatio;
                    if (boneVisRes.usedMultipointEdge ||
                        (boneVisRes.resolvedAimPoint - resolvedAimPoint).Size() > 1e-4f) {
                        resolvedAimPoint = boneVisRes.resolvedAimPoint;
                        chordPlan = boneVisRes.resolvedChordPlan;
                        fovEvaluation.acceptedAimPoint = boneVisRes.resolvedAimPoint;
                    }
                }

                // F2/F3 fix: schedule 6-slot batch AFTER reading cached verdicts so:
                // - Urgent (missing/stale) vs refresh chords are separated for starvation-free PlanRayBatch;
                // - Unresolved fallback bones (e.g. Chest after Neck is fresh Occluded) take priority
                //   over earlier blocked bones; and if a later fallback wins Engageable below, it
                //   overrides the fallback refresh slot so the winning bone stays continuously fresh.
                // - In Mode 3 (HybridEmbree), static-occluded bones NEVER consume Unicorn slots,
                //   while StaticClear / DynamicWorld-occluded bones keep Unicorn refreshing!
                const bool skipUnicornForStaticOccluded = visCaps.staticWorldQuery && stepStaticWorldOccluded;
                if (visProvider.ShouldScheduleUnicornBatch(visCtx) && !contourFallback && !skipUnicornForStaticOccluded) {
                    const bool stepUnresolved = rayDecision.IsObservationVacuum();
                    if (currentRank == 0) {
                        if (step == 0 && batchInput.top1Primary.count == 0) {
                            populateChordGroup(batchInput.top1Primary,
                                               entity, candidateKey, candidateBoneId, chordPlan,
                                               candidateRayMaxAgeMs, true);
                        } else if (step > 0) {
                            if (stepUnresolved) {
                                if (!top1FallbackHasUnresolved) {
                                    populateChordGroup(batchInput.top1FallbackOrWarmup,
                                                       entity, candidateKey, candidateBoneId, chordPlan,
                                                       candidateRayMaxAgeMs, false);
                                    if (batchInput.top1FallbackOrWarmup.count > 0)
                                        top1FallbackHasUnresolved = true;
                                } else {
                                    appendUrgentChordGroup(batchInput.top1FallbackOrWarmup,
                                                           entity, candidateKey, candidateBoneId, chordPlan,
                                                           candidateRayMaxAgeMs);
                                }
                            } else if (batchInput.top1FallbackOrWarmup.count == 0) {
                                populateChordGroup(batchInput.top1FallbackOrWarmup,
                                                   entity, candidateKey, candidateBoneId, chordPlan,
                                                   candidateRayMaxAgeMs, true);
                            }
                        }
                    } else if (currentRank == 1) {
                        if (step == 0 && batchInput.top2Primary.count == 0) {
                            populateChordGroup(batchInput.top2Primary,
                                               entity, candidateKey, candidateBoneId, chordPlan,
                                               candidateRayMaxAgeMs, true);
                        } else if (step > 0) {
                            if (stepUnresolved) {
                                if (!top2FallbackHasUnresolved) {
                                    populateChordGroup(batchInput.top2Fallback,
                                                       entity, candidateKey, candidateBoneId, chordPlan,
                                                       candidateRayMaxAgeMs, false);
                                    if (batchInput.top2Fallback.count > 0)
                                        top2FallbackHasUnresolved = true;
                                } else {
                                    appendUrgentChordGroup(batchInput.top2Fallback,
                                                           entity, candidateKey, candidateBoneId, chordPlan,
                                                           candidateRayMaxAgeMs);
                                }
                            } else if (batchInput.top2Fallback.count == 0) {
                                populateChordGroup(batchInput.top2Fallback,
                                                   entity, candidateKey, candidateBoneId, chordPlan,
                                                   candidateRayMaxAgeMs, true);
                            }
                        }
                    } else if (currentRank == 2 && step == 0 && batchInput.top3Primary.count == 0) {
                        populateChordGroup(batchInput.top3Primary,
                                           entity, candidateKey, candidateBoneId, chordPlan,
                                           candidateRayMaxAgeMs, true);
                    }
                }

                if (step == 0) {
                    preAimSeedRay = rayDecision;
                    preAimSeedDistance = distance;
                    preAimSeedAngleDeg = fovScoreDeg;
                    preAimSeedPeekGateDeg = PreAim::ComputeDynamicPeekAngleDeg(
                        distance, rawDynamicFovDeg, projectileSpec.projectileSpeed,
                        PreAim::DefaultPeekSpeedMps(entity.HeroID));
                    if (stepHybridHitKind == TraceHitKind::DynamicWorld ||
                        stepHybridHitKind == TraceHitKind::World ||
                        stepHybridHitKind == TraceHitKind::Barrier) {
                        preAimSeedHitKind = stepHybridHitKind;
                    }
                }

                // If step 0 only entered this block via IdleHold PreAim window (failed shrunk Engage FOV),
                // record verified world occlusion for PreAim and do NOT admit as Engageable.
                // Never treat a cold-cache Unknown vacuum as occluded before the ray completes.
                if (!passesEngageFov) {
                    if (rayDecision.world == RayDecisionStatus::Occluded || boneVisRes.barrierOccluded) {
                        sawOccludedForCandidate = true;
                    }
                    break;
                }

                bool allowedAsEngageable = boneVisRes.allowsSelection;
                bool admittedViaVacuumGrace = false;
                TraceHitKind stepHitKind = stepHybridHitKind != TraceHitKind::Unknown
                    ? stepHybridHitKind
                    : (rayDecision.world == RayDecisionStatus::Clear
                        ? TraceHitKind::None
                        : (rayDecision.world == RayDecisionStatus::Occluded ? TraceHitKind::World : TraceHitKind::Unknown));

                if (currentRank == 0 && boneVisRes.slot3BarrierQuery.has_value() &&
                    (!batchInput.top1BarrierQuery.has_value() || boneVisRes.slot3BarrierUrgent)) {
                    batchInput.top1BarrierQuery = boneVisRes.slot3BarrierQuery;
                    batchInput.top1BarrierUrgent = boneVisRes.slot3BarrierUrgent;
                }

                if (boneVisRes.barrierOccluded) {
                    allowedAsEngageable = false;
                    sawOccludedForCandidate = true;
                    stepHitKind = TraceHitKind::Barrier;
                    if (step == 0 || preAimSeedHitKind != TraceHitKind::Barrier) {
                        preAimSeedBoneId = candidateBoneId;
                        preAimSeedRoot = rootPosition;
                        preAimSeedAim = resolvedAimPoint;
                        preAimSeedDistance = distance;
                        preAimSeedAngleDeg = fovScoreDeg;
                        preAimSeedRay = rayDecision;
                        preAimSeedHitKind = TraceHitKind::Barrier;
                    }
                } else if (allowedAsEngageable && hybridLiveWorldGate && !contourFallback) {
                    std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                    TargetingDetail::RuntimeVacuumGraceTrackerStorage()
                        .RecordClear(candidateKey, entity.actor_generation, now64);
                    if (currentRank == 0 && rayDecision.WorldClear()) {
                        top1WorldClearForBatch = true;
                    }
                } else if (!allowedAsEngageable && hybridLiveWorldGate && !contourFallback &&
                           rayDecision.IsObservationVacuum()) {
                    // Decision #7: During 5-15ms ray vacuum after blink/move, if native Vis==true,
                    // allow <= 60ms tracking continuity grace while keeping ray.world in vacuum
                    // so auto-fire stays strictly blocked. If Vis==false, exit Engageable immediately!
                    uint32_t vacElapsedMs = UINT32_MAX;
                    {
                        std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                        vacElapsedMs = TargetingDetail::RuntimeVacuumGraceTrackerStorage()
                            .ObserveVacuum(candidateKey, entity.actor_generation, entity.Vis, now64);
                    }
                    if (RayDecisionAllowsTrackingGrace(
                            rayDecision, entity.Vis, contourFallback, activeRayBackend,
                            vacElapsedMs, RayDecision::kDefaultTrackingVacuumGraceMs, candidateRayMaxAgeMs)) {
                        allowedAsEngageable = true;
                        admittedViaVacuumGrace = true;
                    }
                    if (step > 0 && rayDecision.IsObservationVacuum()) {
                        sawUnresolvedFallbackForCandidate = true;
                    }
                } else if (!allowedAsEngageable && rayDecision.world == RayDecisionStatus::Occluded) {
                    sawOccludedForCandidate = true;
                }

                if (!allowedAsEngageable) {
                    ++rayRejectedCandidates;
                    Diagnostics::Aim(
                        "target.primary.ray_reject index=%zu bone=%d vis=%d policy=%s visPolicy=%s actor=%s world=%s barrier=%s hitKind=%s staleReason=%s frac=%.3f segs=%u ageMs=%u latencyUs=%u",
                        i, candidateBoneId, entity.Vis ? 1 : 0,
                        RayDecisionPolicyName(activeRayBackend),
                        VisibilityPolicyName(slotVisibilityPolicy),
                        RayDecisionStatusName(rayDecision.actor),
                        RayDecisionStatusName(rayDecision.world),
                        RayDecisionStatusName(rayDecision.barrier),
                        TraceHitKindName(stepHitKind),
                        RayStaleReasonName(rayDecision.staleReason),
                        rayDecision.fraction,
                        static_cast<unsigned>(chordPlan.segmentCount),
                        rayDecision.ageMs, rayDecision.latencyUs);
                    // In Ray or Lite mode, if this bone is occluded (world or partial barrier) or still
                    // pending its async ray verdict, continue walking the remaining fallback bones
                    // so exposed leak-shot bones are either engaged immediately (if clear)
                    // or probed concurrently in the same 6-engine VisionProbe wave.
                    if (!contourFallback &&
                        ((hybridLiveWorldGate &&
                          (rayDecision.world == RayDecisionStatus::Occluded ||
                           rayDecision.IsObservationVacuum())) ||
                         rayDecision.BarrierOccluded()) &&
                        step + 1 < attemptCount) {
                        continue;
                    }
                    break;
                }

                const bool stage2Visible = contourFallback
                    ? (contourObservation.evidence.exposed && contourObservation.evidence.fresh)
                    : (hybridLiveWorldGate
                        ? (rayDecision.WorldClear() || (admittedViaVacuumGrace && entity.Vis))
                        : TargetingDetail::SelectionVisible(entity));
                if (!candidateConfig.Passes(entity, distance, fovScoreDeg, stage2Visible))
                    continue;

                const bool preferred = candidateConfig.Preferred(entity, distance, fovScoreDeg);
                float boneErrYawDeg = ranked.s0.coarseErrYawDeg;
                float boneErrPitchDeg = ranked.s0.coarseErrPitchDeg;
                float boneAlign = ranked.intentAlignment;
                float boneConf = ranked.intentConfidence;
                if (acqCtx.useIntentEngine &&
                    TargetingDetail::ComputeAngularErrorDeg(
                        fovContext, fovEvaluation.acceptedAimPoint, boneErrYawDeg, boneErrPitchDeg)) {
                    std::lock_guard<std::mutex> lock(TargetingDetail::RuntimeIntentEngineMutex());
                    boneAlign = TargetingDetail::RuntimeIntentEngineStorage()
                        .EvaluateAlignment(boneErrYawDeg, boneErrPitchDeg, &boneConf);
                }

                TargetPipeline::UtilityInput finalUIn{};
                finalUIn.priorityMode = priorityMode;
                finalUIn.angleWeight = planSelection.angleWeight;
                finalUIn.distanceWeight = planSelection.distanceWeight;
                finalUIn.healthWeight = planSelection.healthWeight;
                finalUIn.angleDeg = fovScoreDeg;
                finalUIn.effectiveFovDeg = (std::max)(effectiveFovDeg, commonFov);
                finalUIn.distance = distance;
                finalUIn.maxDistance = commonDistance;
                finalUIn.hp = entity.PlayerHealth;
                finalUIn.maxHp = entity.PlayerHealthMax;
                finalUIn.isCurrentLocked = currentLockedCandidate;
                finalUIn.dwellCommitment = ranked.dwellCommitment;
                finalUIn.firePhaseCommitment = ranked.firePhaseCommitment;
                finalUIn.retargetHysteresis = lockPolicy.retargetHysteresis;
                finalUIn.intentActiveDrag = acqCtx.useIntentEngine && intentSnapshot.activeDrag;
                finalUIn.intentAlignment = boneAlign;
                finalUIn.intentConfidence = boneConf;
                finalUIn.visibilityPrior = rayDecision.WorldClear()
                    ? 1.0f : (contourFallback ? 0.85f : (entity.Vis ? 0.70f : 0.40f));
                finalUIn.planPreferred = preferred;
                finalUIn.roleUtility = evaluateRoleUtility(
                    entity, fovScoreDeg, finalUIn.effectiveFovDeg, distance);
                finalUIn.predictedFovEntry = fovEvaluation.acceptedByPrediction;

                const TargetPipeline::UtilityBreakdown finalUtility =
                    TargetPipeline::ComputeCandidateUtility(finalUIn);
                if (!std::isfinite(finalUtility.total) || finalUtility.hardBlockedByIntent)
                    break;

                if (currentLockedCandidate)
                    activeLockCandidateSelectable = true;

                Vector2 screenPt = CrossHair;
                aimViewMatrix.WorldToScreen(fovEvaluation.acceptedAimPoint, &screenPt, OW::ScreenSizeSnapshot());

                TargetSolution next{};
                next.valid = true;
                next.tier = VisibilityTier::Engageable;
                next.preAimPhase = PreAimPhase::None;
                next.preAimParkPointValid = false;
                next.targetReversalActive = currentLockedCandidate && lockedTargetReversalActive;
                next.targetReversalElapsedMs = currentLockedCandidate ? lockedReversalElapsedMs : 0.0f;
                next.entityIndex = static_cast<int>(i);
                next.entityKey = candidateKey;
                next.actorGeneration = entity.actor_generation;
                next.entitySnapshot = entity;
                next.aimPriority = aimPriority;
                next.hitAcceptance = hitAcceptance;
                next.guidanceBoneId = candidateBoneId;
                next.requireExplicitCritical = usedExplicitCritical;
                next.rawGuidancePoint = rootPosition;
                next.predictedGuidancePoint = centerPredictedAimPoint;
                next.acceptanceMask = TargetPipeline::ResolveAcceptanceMask(
                    hitAcceptance, rawCandidateMask, distance, Config::View_aimbotMaxHead(), candidateBoneId);
                next.worldClearSlotMask = rayDecision.WorldClear()
                    ? TargetPipeline::RenderSlotBitForBoneId(candidateBoneId)
                    : 0u;
                next.barrierClearSlotMask = rayDecision.BarrierClear(candidateRayMaxAgeMs)
                    ? TargetPipeline::RenderSlotBitForBoneId(candidateBoneId)
                    : 0u;
                // Stage 2 per-part visibility fact population:
                // - Mode 3 (HybridEmbree) is first-class: populate full 16-slot worldClearSlotMask
                //   and barrierClearSlotMask via coherent 8-wide SIMD OccludedBatch so Stage 3
                //   BehaviorBoneResolver receives complete per-part facts for all behaviors.
                // - Mode 2 (Ray) populates fresh cached off-guidance slot verdicts non-blocking.
                // - Lite / Vision keep lightweight safe fallback passing through valid slots.
                if (hybridLiveWorldGate && (embreeStaticReady || liveRayScene != 0) && !contourFallback &&
                    fovContext.valid) {
                    const bool checkOffGuidanceBarrier =
                        slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop;
                    const bool checkOffGuidanceEngineBarrier =
                        IsEngineBarrierPolicy(slotVisibilityPolicy) &&
                        barrierRayMask != 0 && liveRayScene != 0;
                    const bool probeAllRenderSlots = embreeStaticReady ||
                        (hitAcceptance == HitAcceptance::AnyValidHitbox && next.acceptanceMask != 0) ||
                        (continuousAnchorWarmupSlotMask != 0u);

                    if (probeAllRenderSlots) {
                    // Gather all pending off-guidance render slots on the stack and batch static
                    // Embree checks through a single coherent 8-wide SIMD rtcOccluded8 packet
                    // instead of serial rtcOccluded1 calls per candidate.
                    struct OffGuidanceSlotProbe {
                        uint32_t slotBit = 0;
                        int boneId = Plexies20260609::kUnusedRenderSkeletonBone;
                        Vector3 predictedPoint{};
                    };
                    std::array<OffGuidanceSlotProbe, Plexies20260609::kSkeletonSlotCount> slotProbes{};
                    std::array<std::pair<Vector3, Vector3>, Plexies20260609::kSkeletonSlotCount> slotSegments{};
                    std::array<uint8_t, Plexies20260609::kSkeletonSlotCount> slotStaticOccluded{};
                    size_t probeCount = 0;

                    for (std::size_t slot = 0; slot < Plexies20260609::kSkeletonSlotCount; ++slot) {
                        const SkeletonBoneMask grpBit = kSkeletonBoneGroupForRenderSlot[slot];
                        const uint32_t slotBit = slot < 32 ? (1u << static_cast<uint32_t>(slot)) : 0u;
                        const bool wantedByAcceptance =
                            (hitAcceptance == HitAcceptance::AnyValidHitbox) &&
                            ((next.acceptanceMask & grpBit) != 0);
                        const bool wantedByContinuousAnchor =
                            (continuousAnchorWarmupSlotMask & slotBit) != 0u;
                        if (!embreeStaticReady && !wantedByAcceptance && !wantedByContinuousAnchor)
                            continue;
                        if ((next.worldClearSlotMask & slotBit) != 0 &&
                            (!checkOffGuidanceBarrier || (next.barrierClearSlotMask & slotBit) != 0))
                            continue;
                        int slotBoneId = Plexies20260609::kUnusedRenderSkeletonBone;
                        Vector3 slotPoint{};
                        if (!TargetingDetail::TryResolveSkeletonBonePoint(entity, slot, slotBoneId, slotPoint))
                            continue;
                        const Vector3 predictedSlotPoint = TargetPipeline::ComputeAcceptanceRayEndpoint(
                            slotPoint, rootPosition, centerPredictedAimPoint, nativeHitWindow);
                        slotProbes[probeCount] = OffGuidanceSlotProbe{slotBit, slotBoneId, predictedSlotPoint};
                        slotSegments[probeCount] = {fovContext.camera, predictedSlotPoint};
                        slotStaticOccluded[probeCount] = 0u;
                        ++probeCount;
                    }

                    if (embreeStaticReady && probeCount > 0) {
                        embreeSnap->OccludedBatch(
                            std::span<const std::pair<Vector3, Vector3>>(slotSegments.data(), probeCount),
                            std::span<uint8_t>(slotStaticOccluded.data(), probeCount),
                            1e-4f,
                            /*coherent=*/true);
                    }

                    for (size_t p = 0; p < probeCount; ++p) {
                        const uint32_t slotBit = slotProbes[p].slotBit;
                        const int slotBoneId = slotProbes[p].boneId;
                        const Vector3& predictedSlotPoint = slotProbes[p].predictedPoint;
                        bool slotWorldClear = false;
                        EngineTrace::Request slotReq{};
                        slotReq.start = {fovContext.camera.X, fovContext.camera.Y, fovContext.camera.Z};
                        slotReq.end = {predictedSlotPoint.X, predictedSlotPoint.Y, predictedSlotPoint.Z};
                        slotReq.mask = worldRayMask;
                        slotReq.sceneEpoch = liveRayScene;
                        if (embreeStaticReady) {
                            const bool staticBlocked = slotStaticOccluded[p] != 0u;
                            if (!staticBlocked) {
                                // Respect Unicorn dynamic verdict: fresh Occluded blocks (door/payload/Mei wall),
                                // fresh Clear confirms even if native entity.Vis lags behind.
                                bool dynBlocked = false;
                                bool dynConfirmedClear = false;
                                if (liveRayScene != 0) {
                                    if (const auto slotCached = RayRuntime::Broker().Latest(
                                            slotReq, frame.sequence, entity.connection_epoch, liveRayScene,
                                            candidateKey, entity.actor_generation, slotBoneId, candidateRayMaxAgeMs,
                                            EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                                            RaySegmentKind::Direct, 0, entity.body_authority_revision)) {
                                        if (slotCached->Fresh(candidateRayMaxAgeMs)) {
                                            if (slotCached->world == RayDecisionStatus::Occluded) {
                                                dynBlocked = true;
                                            } else if (slotCached->world == RayDecisionStatus::Clear) {
                                                dynConfirmedClear = true;
                                            }
                                        }
                                    }
                                }
                                // Never trust per-entity entity.Vis for off-guidance bones when Unicorn is live:
                                // a head poking above a payload sets entity.Vis == true while pelvis is behind
                                // the dynamic payload. Require Unicorn confirmation (warmed in Slot 1) when live.
                                slotWorldClear = !dynBlocked && (dynConfirmedClear || liveRayScene == 0);
                            }
                        } else if (liveRayScene != 0) {
                            if (const auto slotCached = RayRuntime::Broker().Latest(
                                    slotReq, frame.sequence, entity.connection_epoch, liveRayScene,
                                    candidateKey, entity.actor_generation, slotBoneId, candidateRayMaxAgeMs,
                                    EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                                    RaySegmentKind::Direct, 0, entity.body_authority_revision)) {
                                slotWorldClear = (slotCached->world == RayDecisionStatus::Clear);
                            }
                        }
                        if (slotWorldClear) {
                            next.worldClearSlotMask |= slotBit;
                            if (!checkOffGuidanceBarrier) {
                                next.barrierClearSlotMask |= slotBit;
                            } else {
                                bool slotBarrierClear = true;
                                if (checkOffGuidanceEngineBarrier) {
                                    slotBarrierClear = false;
                                    EngineTrace::Request slotBarReq = slotReq;
                                    slotBarReq.mask = barrierRayMask;
                                    if (const auto slotBarCached = RayRuntime::Broker().Latest(
                                            slotBarReq, frame.sequence, entity.connection_epoch, liveRayScene,
                                            candidateKey, entity.actor_generation, slotBoneId, candidateRayMaxAgeMs,
                                            EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                                            RaySegmentKind::Barrier, 0, entity.body_authority_revision)) {
                                        if (slotBarCached->world == RayDecisionStatus::Clear &&
                                            slotBarCached->Fresh(candidateRayMaxAgeMs)) {
                                            slotBarrierClear = true;
                                        }
                                    }
                                }
                                if (slotBarrierClear &&
                                    !preparedBarriers.IsSegmentBlocked(
                                        fovContext.camera,
                                        predictedSlotPoint)) {
                                    next.barrierClearSlotMask |= slotBit;
                                }
                            }
                        }
                    }
                    }
                } else {
                    // Lite / Vision lightweight safe fallback: pass through valid skeleton slots
                    // (plus guidance bone) without distorting Mode 3's per-part contract.
                    uint32_t fallbackSlots = TargetPipeline::RenderSlotBitForBoneId(candidateBoneId);
                    for (std::size_t slot = 0; slot < Plexies20260609::kSkeletonSlotCount; ++slot) {
                        int slotBoneId = Plexies20260609::kUnusedRenderSkeletonBone;
                        Vector3 slotPoint{};
                        if (!TargetingDetail::TryResolveSkeletonBonePoint(entity, slot, slotBoneId, slotPoint))
                            continue;
                        if (slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop &&
                            fovContext.valid &&
                            preparedBarriers.IsSegmentBlocked(fovContext.camera, slotPoint)) {
                            continue;
                        }
                        fallbackSlots |= (1u << static_cast<uint32_t>(slot));
                    }
                    next.worldClearSlotMask |= fallbackSlots;
                    next.barrierClearSlotMask |= fallbackSlots;
                }
                {
                    const uint32_t effClearMask = next.effectiveClearSlotMask();
                    if (hybridLiveWorldGate && !contourFallback) {
                        next.coreOccluded = effClearMask != 0u
                            ? ((effClearMask & kCoreRenderSlotMask) == 0u)
                            : ((TargetPipeline::BoneGroupMaskForBoneId(candidateBoneId) &
                                TargetPipeline::kTorsoCoreBoneMask) == 0u);
                    } else {
                        next.coreOccluded = false;
                    }
                    next.targetExecuteEligible = targetExecuteEligible;
                    next.humanLedSwitch = ranked.unlockedPostKillHumanSwitch ||
                        (!currentLockedCandidate && acqCtx.useIntentEngine &&
                         intentSnapshot.activeDrag && boneAlign > 0.45f && boneConf >= 0.40f);
                }
                next.effectiveHitWindow = ResolveEffectiveHitWindow(
                    entity,
                    next.guidanceBoneId,
                    weaponSpec,
                    activeHitboxScale,
                    Config::kLegacyDefaultHitboxRadius,
                    projectileSpec.projectileRadius);
                const Vector3 reverseLateralOffset =
                    (!contourFallback && !stepUsedMultipointEdge &&
                     !fovEvaluation.acceptedByPrediction && lead.predictionEnabled)
                        ? ComputeReverseLateralAimOffset(
                              fovContext.camera,
                              rootPosition,
                              resolvedAimPoint,
                              lead.targetVelocity,
                              next.effectiveHitWindow,
                              projectileSpec.projectileRadius,
                              activeHitboxScale)
                        : Vector3{};
                next.guidanceAimPoint = fovEvaluation.acceptedAimPoint + reverseLateralOffset;
                if (reverseLateralOffset.Size() > 0.00001f)
                    aimViewMatrix.WorldToScreen(next.guidanceAimPoint, &screenPt, OW::ScreenSizeSnapshot());
                next.guidanceScreenPoint = screenPt;
                next.nativeHitWindow = nativeHitWindow;
                next.utilityScore = finalUtility.total;
                next.roleUtility = finalUIn.roleUtility;
                next.commitment = finalUtility.effectiveCommitment;
                next.intentAlignment = boneAlign;
                next.intentGain = acqCtx.useIntentEngine ? intentSnapshot.activeTargetGain : 1.0f;
                next.stance = acqCtx.useIntentEngine ? intentSnapshot.stance : InputStance::ActiveDrag;
                next.visibilityPolicy = slotVisibilityPolicy;
                next.visibilityCapabilities = visCaps;
                next.barrierPolicy = slotBarrierPolicy;
                next.distance = distance;
                next.angularErrorDeg = fovScoreDeg;
                next.effectiveFovDeg = effectiveFovDeg;
                next.peekGateDeg = PreAim::ComputeDynamicPeekAngleDeg(
                    distance, rawDynamicFovDeg, projectileSpec.projectileSpeed,
                    PreAim::DefaultPeekSpeedMps(entity.HeroID));
                next.ray = rayDecision;
                next.hitKind = stepHitKind;
                next.trajectorySegments = chordPlan.segmentCount;
                next.usedMultipointEdge = stepUsedMultipointEdge;
                next.exposureRatioMeasured = stepExposureRatioMeasured;
                next.multipointExposureRatio = stepMultipointExposure;
                next.contour = contourObservation;
                next.plan = candidateConfig.value;
                next.planPreferred = preferred;
                next.dynamicFov = Config::IsDynamicAimFovActive();
                next.dynamicFovPresetId = next.dynamicFov ? Config::View_aimbotDynamicFovPresetId() : -1;
                next.predictedFovEntry = fovEvaluation.acceptedByPrediction;
                next.fovEntryHorizonMs = fovEvaluation.acceptedByPrediction ? fovEntryHorizonMs : 0.0f;
                next.currentFovScore = fovEvaluation.currentScoreDeg;
                next.projectedFovScore = fovEvaluation.projectedScoreDeg;
                next.lockPolicy = lockPolicy;
                next.motion = extrapFeatureEnabled
                    ? candidateEntityMotion
                    : TargetingDetail::EstimateMotionState(entity, screenPt);
                next.extrapolation = ToCandidateExtrapolationState(stepExtrapResult);
                next.weaponSpec = weaponSpec;

                // F3 fix: when a later fallback bone (step > 0, e.g. Chest after Head & Neck are
                // fresh Occluded) wins Engageable, always prioritize refreshing the winning fallback
                // bone over earlier rejected fallback bones so its evidence never expires into gaps.
                if (hybridLiveWorldGate && liveRayScene != 0 && !contourFallback && step > 0) {
                    if (currentRank == 0) {
                        populateChordGroup(batchInput.top1FallbackOrWarmup,
                                           entity, candidateKey, candidateBoneId, chordPlan,
                                           candidateRayMaxAgeMs, true);
                    } else if (currentRank == 1) {
                        populateChordGroup(batchInput.top2Fallback,
                                           entity, candidateKey, candidateBoneId, chordPlan,
                                           candidateRayMaxAgeMs, true);
                    }
                }

                foundEngageableForCandidate = true;
                if (currentLockedCandidate) {
                    lockedSolution = next;
                    lockedViaVacuumGrace = admittedViaVacuumGrace;
                }
                if (!bestEngageable.valid ||
                    TargetPipeline::UtilityBetter(next.utilityScore, next.entityKey,
                                                  bestEngageable.utilityScore, bestEngageable.entityKey)) {
                    bestEngageable = std::move(next);
                    bestEngageableViaVacuumGrace = admittedViaVacuumGrace;
                }
                break; // First passing bone in the ladder satisfies this candidate.
            }

            // §5.1-§5.4: Occluded candidate evaluation for PreAim / ReactionDelayGate memory.
            // Note (Decision #4, §8.1): Barrier-blocked WaitBarrierDrop holds PreAim without
            // arming wall-peek ReactionDelayGate so shield drop re-engages immediately.
            // In Ray mode, do not enter a NEW PreAim or arm ReactionDelayGate while fallback
            // leak-shot bones for this candidate are still pending their first 5-6ms ray wave.
            const bool waitingForRayLeakFallback = hybridLiveWorldGate && !contourFallback &&
                !isTrackedPreAimSnapshot && sawUnresolvedFallbackForCandidate;
            if (!foundEngageableForCandidate && sawOccludedForCandidate && !waitingForRayLeakFallback) {
                if (preAimSeedHitKind != TraceHitKind::Barrier) {
                    std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                    TargetingDetail::RuntimeReactionDelayGateStorage()
                        .ObserveOccludedOrPreAim(candidateKey, entity.actor_generation, now64, false);
                }
                const float exitGateDeg = PreAim::ComputePeekExitAngleDeg(
                    preAimSeedPeekGateDeg, preAimSeedFovBaseDeg);
                if (isSuppressedPreAimSnapshot && std::isfinite(preAimSeedAngleDeg) &&
                    preAimSeedAngleDeg > exitGateDeg) {
                    std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                    TargetingDetail::RuntimePreAimTrackerStorage()
                        .ObserveOutsideWindow(candidateKey, entity.actor_generation);
                    isSuppressedPreAimSnapshot = false;
                }
                // F7 fix: evaluate AngularExit for the currently tracked PreAim actor BEFORE
                // rejecting it from PreAim admission so forced lock clearing always propagates.
                if (isTrackedPreAimSnapshot && std::isfinite(preAimSeedAngleDeg) &&
                    preAimSeedAngleDeg > exitGateDeg) {
                    bool releasedAngular = false;
                    {
                        std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                        releasedAngular = TargetingDetail::RuntimePreAimTrackerStorage()
                            .ReleaseAngularExit(candidateKey, entity.actor_generation);
                    }
                    if (releasedAngular && currentLockedCandidate) {
                        preAimHardReleasedLock = true;
                    }
                }
                // Finding #10 fix: enforce deferred spatial Only rules (Distance/Angle/Visible)
                // before admitting PreAim; Finding #8: honor released-episode suppression.
                if (ignoreInvisible && !contourFallback && hasPreAimSeed &&
                    !isSuppressedPreAimSnapshot &&
                    TargetingDetail::DistancePassesAimFilter(preAimSeedDistance, applyTrackingExitMargin) &&
                    candidateConfig.Passes(entity, preAimSeedDistance, preAimSeedAngleDeg, false)) {
                    const float allowedGateDeg = isTrackedPreAimSnapshot ? exitGateDeg : preAimSeedPeekGateDeg;
                    if (std::isfinite(preAimSeedAngleDeg) && preAimSeedAngleDeg <= allowedGateDeg) {
                        TargetPipeline::UtilityInput preUIn{};
                        preUIn.priorityMode = priorityMode;
                        preUIn.angleWeight = planSelection.angleWeight;
                        preUIn.distanceWeight = planSelection.distanceWeight;
                        preUIn.healthWeight = planSelection.healthWeight;
                        preUIn.angleDeg = preAimSeedAngleDeg;
                        preUIn.effectiveFovDeg = (std::max)(preAimSeedFovBaseDeg, commonFov);
                        preUIn.distance = preAimSeedDistance;
                        preUIn.maxDistance = commonDistance;
                        preUIn.hp = entity.PlayerHealth;
                        preUIn.maxHp = entity.PlayerHealthMax;
                        preUIn.isCurrentLocked = currentLockedCandidate;
                        preUIn.dwellCommitment = ranked.dwellCommitment;
                        preUIn.firePhaseCommitment = ranked.firePhaseCommitment;
                        preUIn.retargetHysteresis = lockPolicy.retargetHysteresis;
                        preUIn.intentActiveDrag = acqCtx.useIntentEngine && intentSnapshot.activeDrag;
                        preUIn.intentAlignment = ranked.intentAlignment;
                        preUIn.intentConfidence = ranked.intentConfidence;
                        preUIn.visibilityPrior = 0.30f;  // §4.2 PreAim visibility prior
                        preUIn.planPreferred = candidateConfig.Preferred(entity, preAimSeedDistance, preAimSeedAngleDeg);
                        preUIn.roleUtility = evaluateRoleUtility(
                            entity, preAimSeedAngleDeg, preUIn.effectiveFovDeg, preAimSeedDistance);
                        const auto preUtility = TargetPipeline::ComputeCandidateUtility(preUIn);
                        if (std::isfinite(preUtility.total) && !preUtility.hardBlockedByIntent) {
                            Vector2 screenPt = CrossHair;
                            aimViewMatrix.WorldToScreen(preAimSeedAim, &screenPt, OW::ScreenSizeSnapshot());
                            TargetSolution preSol{};
                            preSol.valid = true;
                            preSol.tier = VisibilityTier::PreAim;
                            preSol.preAimPhase = PreAimPhase::Parked;
                            preSol.preAimParkPointValid = false;
                            preSol.entityIndex = static_cast<int>(i);
                            preSol.entityKey = candidateKey;
                            preSol.actorGeneration = entity.actor_generation;
                            preSol.entitySnapshot = entity;
                            preSol.aimPriority = aimPriority;
                            preSol.hitAcceptance = hitAcceptance;
                            preSol.guidanceBoneId = preAimSeedBoneId;
                            preSol.rawGuidancePoint = preAimSeedRoot;
                            preSol.predictedGuidancePoint = preAimSeedAim;
                            preSol.guidanceAimPoint = preAimSeedAim;
                            preSol.guidanceScreenPoint = screenPt;
                            preSol.utilityScore = preUtility.total;
                            preSol.roleUtility = preUIn.roleUtility;
                            preSol.commitment = preUtility.effectiveCommitment;
                            preSol.intentAlignment = ranked.intentAlignment;
                            preSol.intentGain = acqCtx.useIntentEngine ? intentSnapshot.activeTargetGain : 1.0f;
                            preSol.stance = acqCtx.useIntentEngine ? intentSnapshot.stance : InputStance::ActiveDrag;
                            preSol.visibilityPolicy = slotVisibilityPolicy;
                            preSol.visibilityCapabilities = visCaps;
                            preSol.barrierPolicy = slotBarrierPolicy;
                            preSol.distance = preAimSeedDistance;
                            preSol.angularErrorDeg = preAimSeedAngleDeg;
                            preSol.effectiveFovDeg = preAimSeedFovBaseDeg;
                            preSol.peekGateDeg = preAimSeedPeekGateDeg;
                            preSol.ray = preAimSeedRay;
                            preSol.hitKind = preAimSeedHitKind;
                            preSol.trajectorySegments = preAimSeedSegments;
                            preSol.plan = candidateConfig.value;
                            preSol.planPreferred = preUIn.planPreferred;
                            preSol.lockPolicy = lockPolicy;
                            preSol.motion = TargetingDetail::EstimateMotionState(entity, screenPt);
                            preSol.weaponSpec = weaponSpec;

                            // Finding #15 fix: preserve locked PreAim separately so an unlocked
                            // PreAim with higher score cannot displace committed PreAim during arbitration.
                            if (currentLockedCandidate) {
                                lockedPreAimSolution = preSol;
                                lockedPreAimFovBaseDeg = preAimSeedFovBaseDeg;
                                activeLockCandidateSelectable = true;
                            }
                            if (!bestPreAim.valid ||
                                TargetPipeline::UtilityBetter(preSol.utilityScore, preSol.entityKey,
                                                              bestPreAim.utilityScore, bestPreAim.entityKey)) {
                                bestPreAim = std::move(preSol);
                                bestPreAimFovBaseDeg = preAimSeedFovBaseDeg;
                            }
                        }
                    }
                }
            } else if (!foundEngageableForCandidate && hasPreAimSeed && std::isfinite(preAimSeedAngleDeg)) {
                // F7 fix: if the tracked or suppressed PreAim actor moved beyond theta_exit(d),
                // step 0 exited before MakeNativeRayDecision (so sawOccludedForCandidate remained false).
                // Still propagate AngularExit / ObserveOutsideWindow cleanly here.
                const float exitGateDeg = PreAim::ComputePeekExitAngleDeg(
                    preAimSeedPeekGateDeg, preAimSeedFovBaseDeg);
                if (preAimSeedAngleDeg > exitGateDeg) {
                    if (isSuppressedPreAimSnapshot) {
                        std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                        TargetingDetail::RuntimePreAimTrackerStorage()
                            .ObserveOutsideWindow(candidateKey, entity.actor_generation);
                    }
                    if (isTrackedPreAimSnapshot) {
                        bool releasedAngular = false;
                        {
                            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                            releasedAngular = TargetingDetail::RuntimePreAimTrackerStorage()
                                .ReleaseAngularExit(candidateKey, entity.actor_generation);
                        }
                        if (releasedAngular && currentLockedCandidate) {
                            preAimHardReleasedLock = true;
                        }
                    }
                }
            }
        }

        // F7 fix: if the active PreAim actor left Stage 0's angular envelope (or disappeared),
        // explicitly release AngularExit and clear lock occupancy instead of retaining via grace/OnDeath.
        if (activePreAimKey != 0 && !activePreAimSeenInStage2) {
            bool releasedAngular = false;
            {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                releasedAngular = TargetingDetail::RuntimePreAimTrackerStorage()
                    .ReleaseAngularExit(activePreAimKey, activePreAimGen);
            }
            if (releasedAngular && activeLock.active && activeLock.entityKey == activePreAimKey) {
                preAimHardReleasedLock = true;
            }
        }

        // Arbitrate Engageable vs locked PreAim vs unlocked PreAim (§5.1, Finding #15):
        // - Committed locked PreAim competes directly against Engageable threats (and honors minLockMs).
        // - Unlocked PreAim never overrides an Engageable threat.
        float selectedPreAimFovBaseDeg = bestPreAimFovBaseDeg;
        bool selectedEngageableViaVacuumGrace = false;
        if (bestEngageable.valid) {
            best = bestEngageable;
            selectedEngageableViaVacuumGrace = bestEngageableViaVacuumGrace;
            if (!reverseLockBroken && lockedPreAimSolution.valid &&
                TargetPipeline::UtilityBetter(lockedPreAimSolution.utilityScore, lockedPreAimSolution.entityKey,
                                              bestEngageable.utilityScore, bestEngageable.entityKey)) {
                best = lockedPreAimSolution;
                selectedEngageableViaVacuumGrace = false;
                selectedPreAimFovBaseDeg = lockedPreAimFovBaseDeg;
            }
        } else if (!reverseLockBroken && lockedPreAimSolution.valid) {
            best = lockedPreAimSolution;
            selectedPreAimFovBaseDeg = lockedPreAimFovBaseDeg;
        } else if (bestPreAim.valid) {
            best = bestPreAim;
            selectedPreAimFovBaseDeg = bestPreAimFovBaseDeg;
        }

        // Explicit minLockMs respects configured lock duration while still allowing
        // reverse-intent break (redline #3) and high-value utility breakthrough (Decision #3).
        const TargetSolution& committedCandidate = lockedSolution.valid
            ? lockedSolution : lockedPreAimSolution;
        constexpr float kMinLockBreakthroughMargin = 0.55f;
        if (committedCandidate.valid && best.valid &&
            !reverseLockBroken &&
            TargetingDetail::CandidateBlockedByMinLock(lockPolicy, activeLock, best.entityKey, now) &&
            (best.utilityScore - committedCandidate.utilityScore) < kMinLockBreakthroughMargin) {
            best = committedCandidate;
            if (best.tier == VisibilityTier::PreAim) {
                selectedPreAimFovBaseDeg = lockedPreAimFovBaseDeg;
                selectedEngageableViaVacuumGrace = false;
            } else {
                selectedEngageableViaVacuumGrace = lockedViaVacuumGrace;
            }
        }

        // Finalize PreAim two-stage state machine (4 release exits + 6-ray EdgeFan borrow)
        // or Engageable ReactionDelayGate (§5.3, §5.4, §5.5, Decision #2, #5).
        bool peekEmergeTriggered = false;
        if (best.valid && best.tier == VisibilityTier::PreAim) {
            bool keepPreAim = false;
            bool needEdgeFanPass = false;
            bool isRefinePass = false;
            float fanLo = 0.0f;
            float fanHi = 0.0f;
            Vector3 fanAnchor{};
            Vector3 fanLateral{};
            float fanMaxWidth = 0.0f;
            bool hasParkPoint = false;
            Vector3 parkPoint{};
            PreAimPhase phase = PreAimPhase::Parked;
            // F1 fix: only pass reverseIntentBroken to the actor that actually triggered it,
            // never to a different PreAim candidate selected afterward in the same tick.
            const bool candidateReverseBroken = reverseLockBroken &&
                reverseBrokenEntityKey != 0 &&
                best.entityKey == reverseBrokenEntityKey &&
                (reverseBrokenActorGeneration == 0 || best.actorGeneration == reverseBrokenActorGeneration);
            const bool barrierPreAim = best.hitKind == TraceHitKind::Barrier;
            const bool dynamicWorldPreAim = best.hitKind == TraceHitKind::DynamicWorld;
            const bool useEmbreeCorner = visCaps.staticWorldQuery && !barrierPreAim && !dynamicWorldPreAim;
            bool shouldRefreshEmbreeCorner = true;
            float cachedPeekDist = (std::numeric_limits<float>::infinity)();
            float cachedTtvSec = (std::numeric_limits<float>::infinity)();
            PeekSide cachedPeekSide = PeekSide::None;
            Vector3 cachedWallNormal{};
            bool cachedHasWallNormal = false;
            {
                std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                auto& tracker = TargetingDetail::RuntimePreAimTrackerStorage();
                const bool canProbeCorner = !barrierPreAim && visCaps.cornerGeometry;
                keepPreAim = tracker.Update(
                    best.entityKey,
                    best.actorGeneration,
                    now64,
                    best.angularErrorDeg,
                    best.distance,
                    selectedPreAimFovBaseDeg,
                    best.peekGateDeg,
                    fovContext.camera,
                    best.rawGuidancePoint,
                    fovContext.forward,
                    best.motion.worldVelocity,
                    candidateReverseBroken,
                    canProbeCorner);
                if (keepPreAim) {
                    if (!barrierPreAim) {
                        TargetingDetail::RuntimeReactionDelayGateStorage()
                            .ObserveOccludedOrPreAim(best.entityKey, best.actorGeneration, now64, true);
                    }
                    needEdgeFanPass = !barrierPreAim && !useEmbreeCorner &&
                        visProvider.ShouldScheduleUnicornBatch(visCtx) &&
                        tracker.NeedsEdgeFanPass(isRefinePass, fanLo, fanHi);
                    shouldRefreshEmbreeCorner = tracker.ShouldRefreshDirectCornerEstimate(now64);
                    cachedPeekDist = tracker.PeekDistanceMeters();
                    cachedTtvSec = tracker.TimeToVisibleSec();
                    cachedPeekSide = tracker.CurrentPeekSide();
                    cachedWallNormal = tracker.BlockingWallNormal();
                    cachedHasWallNormal = tracker.HasBlockingWallNormal();
                    fanAnchor = tracker.FanAnchorTargetPos();
                    fanLateral = tracker.LateralDir();
                    fanMaxWidth = tracker.MaxFanWidthMeters();
                    hasParkPoint = tracker.HasParkPoint();
                    parkPoint = tracker.ParkPoint();
                    phase = tracker.Phase();
                }
            }

            if (!keepPreAim) {
                if (activeLock.active && best.entityKey != 0 && best.entityKey == activeLock.entityKey)
                    preAimHardReleasedLock = true;
                best = bestEngageable.valid ? bestEngageable : TargetSolution{};
                selectedEngageableViaVacuumGrace = bestEngageable.valid ? bestEngageableViaVacuumGrace : false;
            } else {
                // Mode 3 (HybridEmbree): synchronous bilateral corner & peek-distance bisection
                // via visProvider (throttled to ~25ms while PreAimPhase::Parked, zero heap allocs).
                // DynamicWorld occluders (payloads/Mei walls/doors) fall through cleanly to Unicorn
                // EdgeFan since offline .tri meshes exclude them.
                bool ranEmbreeCorner = false;
                if (useEmbreeCorner && fovContext.valid) {
                    if (!shouldRefreshEmbreeCorner) {
                        // Parked throttle hit (<25ms since last Embree corner probe): reuse cached telemetry.
                        ranEmbreeCorner = true;
                        best.peekDistanceMeters = cachedPeekDist;
                        best.timeToVisibleSec = cachedTtvSec;
                        best.peekSide = cachedPeekSide;
                        best.blockingWallNormal = cachedWallNormal;
                        best.hasBlockingWallNormal = cachedHasWallNormal;
                    } else {
                        Visibility::PreAimCornerRequest cornerReq{};
                        cornerReq.entityKey = best.entityKey;
                        cornerReq.actorGeneration = best.actorGeneration;
                        cornerReq.targetPos = best.rawGuidancePoint;
                        cornerReq.targetVelocity = best.motion.worldVelocity;
                        cornerReq.maxFanWidthMeters = fanMaxWidth;
                        cornerReq.seedHitKind = best.hitKind;
                        cornerReq.tracker = nullptr;  // Keep Embree trace outside RuntimePreAimMutex
                        const auto cornerRes = visProvider.ResolvePreAimCorner(visCtx, cornerReq);
                        if (cornerRes.handledSynchronously) {
                            ranEmbreeCorner = true;
                            best.peekDistanceMeters = cornerRes.peekDistanceMeters;
                            best.timeToVisibleSec = cornerRes.timeToVisibleSec;
                            best.peekSide = cornerRes.peekSide;
                            best.blockingWallNormal = cornerRes.blockingWallNormal;
                            best.hasBlockingWallNormal = cornerRes.hasBlockingWallNormal;
                            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                            auto& tracker = TargetingDetail::RuntimePreAimTrackerStorage();
                            tracker.ApplyDirectCornerEstimate(
                                cornerRes.cornerFound,
                                cornerRes.parkPoint,
                                cornerRes.peekDirection,
                                cornerRes.peekDistanceMeters,
                                cornerRes.timeToVisibleSec,
                                now64,
                                cornerRes.peekSide,
                                cornerRes.blockingWallNormal,
                                cornerRes.hasBlockingWallNormal);
                            hasParkPoint = tracker.HasParkPoint();
                            parkPoint = tracker.ParkPoint();
                            phase = tracker.Phase();
                        } else if (cornerRes.needsEdgeFan) {
                            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                            auto& tracker = TargetingDetail::RuntimePreAimTrackerStorage();
                            needEdgeFanPass = tracker.NeedsEdgeFanPass(isRefinePass, fanLo, fanHi);
                        }
                    }
                }
                if (!ranEmbreeCorner && needEdgeFanPass && fovContext.valid) {
                    const auto fanRays = PreAim::BuildEdgeFanRays(
                        fovContext.camera, fanAnchor, fanLateral, fanLo, fanHi, isRefinePass);
                    std::array<std::optional<RayDecision>, PreAim::kEdgeFanRayCount> fanDecisions{};
                    for (size_t r = 0; r < PreAim::kEdgeFanRayCount; ++r) {
                        const auto q = makeBrokerQuery(
                            best.entitySnapshot, best.entityKey, best.guidanceBoneId,
                            fanRays[r].start, fanRays[r].end,
                            RaySegmentKind::EdgeFan, fanRays[r].segmentIndex);
                        fanDecisions[r] = RayRuntime::Broker().Latest(
                            q.request, frame.sequence, best.entitySnapshot.connection_epoch,
                            liveRayScene, best.entityKey, best.actorGeneration,
                            best.guidanceBoneId, 150,
                            EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                            RaySegmentKind::EdgeFan, fanRays[r].segmentIndex,
                            best.entitySnapshot.body_authority_revision);
                    }
                    const auto analysis = PreAim::AnalyzeEdgeFanResults(
                        fovContext.camera, fanAnchor, fanLateral, fanRays, fanDecisions, fanMaxWidth);
                    std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                    auto& tracker = TargetingDetail::RuntimePreAimTrackerStorage();
                    tracker.ApplyEdgeFanAnalysis(analysis, isRefinePass);
                    hasParkPoint = tracker.HasParkPoint();
                    parkPoint = tracker.ParkPoint();
                    phase = tracker.Phase();
                    if (tracker.HasBlockingWallNormal()) {
                        best.blockingWallNormal = tracker.BlockingWallNormal();
                        best.hasBlockingWallNormal = true;
                    }
                    const bool hasUrgentBoneProbe =
                        batchInput.top1Primary.urgentCount > 0 ||
                        batchInput.top1FallbackOrWarmup.urgentCount > 0;
                    if (!hasUrgentBoneProbe && tracker.NeedsEdgeFanPass(isRefinePass, fanLo, fanHi)) {
                        const auto nextFanRays = PreAim::BuildEdgeFanRays(
                            fovContext.camera, tracker.FanAnchorTargetPos(), tracker.LateralDir(),
                            fanLo, fanHi, isRefinePass);
                        batchInput.edgeFanBorrowActive = true;
                        batchInput.edgeFanCount = PreAim::kEdgeFanRayCount;
                        for (size_t r = 0; r < PreAim::kEdgeFanRayCount; ++r) {
                            batchInput.edgeFanQueries[r] = makeBrokerQuery(
                                best.entitySnapshot, best.entityKey, best.guidanceBoneId,
                                nextFanRays[r].start, nextFanRays[r].end,
                                RaySegmentKind::EdgeFan, nextFanRays[r].segmentIndex);
                        }
                    }
                }
                if (!best.hasBlockingWallNormal && cachedHasWallNormal) {
                    best.blockingWallNormal = cachedWallNormal;
                    best.hasBlockingWallNormal = true;
                }
                best.preAimParkPointValid = hasParkPoint;
                if (hasParkPoint) {
                    best.guidanceAimPoint = parkPoint;
                    aimViewMatrix.WorldToScreen(best.guidanceAimPoint, &best.guidanceScreenPoint,
                                                OW::ScreenSizeSnapshot());
                    if (fovContext.valid && phase == PreAimPhase::Positioning) {
                        const float parkErrDeg = TargetingDetail::FovScoreDeg(fovContext, parkPoint);
                        std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
                        auto& tracker = TargetingDetail::RuntimePreAimTrackerStorage();
                        tracker.ObserveParkCrosshairError(parkErrDeg);
                        phase = tracker.Phase();
                    }
                }
                best.preAimPhase = phase;
            }
        }

        if (best.valid && best.tier == VisibilityTier::Engageable) {
            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
            auto& tracker = TargetingDetail::RuntimePreAimTrackerStorage();
            tracker.Reset();
            // F4 fix: only clear released-episode PreAim suppression on VERIFIED emergence,
            // never on tracking-only observation vacuum grace.
            if (!selectedEngageableViaVacuumGrace) {
                tracker.ClearSuppressionForEntity(best.entityKey, best.actorGeneration);
            }
            best.reactionRemainingMs = TargetingDetail::RuntimeReactionDelayGateStorage()
                .OnEngageable(best.entityKey, best.actorGeneration, best.entitySnapshot.HeroID,
                              best.motion.verticalVelocity, now64, peekEmergeTriggered);
        } else if (!best.valid) {
            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
            TargetingDetail::RuntimePreAimTrackerStorage().Reset();
        }

        bool crossoverGraceEligible = crossoverRejectedAny;
        if (!crossoverGraceEligible &&
            acqCtx.useSwitchingFeel &&
            acqCtx.switchingFeel.crossoverRejectionEnabled &&
            activeLock.active && !activeLockCandidateSelectable) {
            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
            crossoverGraceEligible = TargetingDetail::RuntimeCrossoverRejectionTrackerStorage()
                .HasRecentRejection(now64, acqCtx.switchingFeel);
        }
        const DWORD crossoverBriefOcclusionGraceMs =
            (acqCtx.useSwitchingFeel && acqCtx.switchingFeel.crossoverRejectionEnabled && crossoverGraceEligible)
                ? static_cast<DWORD>((std::max)(
                    static_cast<float>(TargetPipeline::CrossoverRejectionTracker::kBriefOcclusionGraceMs),
                    acqCtx.switchingFeel.crossoverMinDwellMs))
                : 0u;
        const DWORD effectiveDropoutGraceMs = (std::max)(
            trackingContinuityGraceMs, crossoverBriefOcclusionGraceMs);
        const bool holdAlternateDuringDropout = (effectiveDropoutGraceMs != 0u) &&
            !reverseLockBroken &&
            !preAimHardReleasedLock &&
            (!Config::targetAimPlanEnabled || (!AimPlan::HasOnlyFilter(planSelection) && planSelection.minHealth==0 && planSelection.maxHealth==0 && Config::View_aimPlan().groups.empty())) &&
            activeLock.active &&
            activeLock.entityKey != 0 &&
            !activeLockCandidateSelectable &&
            best.valid &&
            best.entityKey != activeLock.entityKey &&
            !best.humanLedSwitch &&
            TrackingContinuityPolicy::IsWithinTargetDropoutGrace(
                now,
                activeLock.lastSeenTick,
                effectiveDropoutGraceMs);
        if (holdAlternateDuringDropout) {
            best = TargetSolution{};
            peekEmergeTriggered = false;
        }
        if (postKillWindowActive && best.valid && best.humanLedSwitch) {
            std::lock_guard<std::mutex> preAimLock(TargetingDetail::RuntimePreAimMutex());
            TargetingDetail::RuntimePostKillSwitchWindowStorage().Reset();
        }

        if (best.valid) {
            if (peekEmergeTriggered && best.tier == VisibilityTier::Engageable) {
                best.transition = TransitionKind::PeekEmerge;
            } else if (!activeLock.active || best.entityKey != activeLock.entityKey) {
                best.transition = TransitionKind::TargetSwitch;
            } else if (activeLock.boneId != Plexies20260609::kUnusedRenderSkeletonBone &&
                       best.guidanceBoneId != activeLock.boneId) {
                best.transition = TransitionKind::BoneFallback;
            } else {
                best.transition = TransitionKind::Hold;
            }
        }

        Config::Targetenemyi = best.valid ? best.entityIndex : -1;
        if (best.valid) {
            if (best.tier == VisibilityTier::Engageable && best.extrapolation.active) {
                const Extrapolation::Config teleCfg = ReadRuntimeExtrapolationConfig();
                Extrapolation::Result teleRes{};
                teleRes.active = best.extrapolation.active;
                teleRes.regime = static_cast<Extrapolation::Regime>(best.extrapolation.regime);
                teleRes.displacement = best.extrapolation.displacement;
                teleRes.extrapolatedPoint = best.rawGuidancePoint + best.extrapolation.displacement;
                teleRes.sampleAgeMs = best.extrapolation.sampleAgeMs;
                teleRes.pipelineLeadMs = best.extrapolation.pipelineLeadMs;
                teleRes.appliedHorizonMs = best.extrapolation.appliedHorizonMs;
                teleRes.confidence = best.extrapolation.confidence;
                teleRes.reversalScale = best.extrapolation.reversalScale;
                teleRes.usedSimClock = best.extrapolation.usedSimClock;
                teleRes.clippedByWorld = best.extrapolation.clippedByWorld;
                teleRes.reversalDetected = best.extrapolation.reversalDetected;
                auto& extHub = ExtrapolationRuntime::Global();
                Extrapolation::OnlineValidationStats statsSnap{};
                {
                    std::lock_guard<std::mutex> extLock(extHub.EngineMutex());
                    if (best.extrapolation.clippedByWorld)
                        extHub.Engine().RecordWorldClipEvent();
                    statsSnap = extHub.Engine().Stats();
                }
                ExtrapolationRuntime::PublishFromResult(teleRes, teleCfg, statsSnap);
                if (teleCfg.visualDebugOverlay) {
                    ExtrapolationRuntime::VisualDebugSample dbg{};
                    dbg.valid = true;
                    dbg.actorKey = best.entityKey;
                    dbg.timestampUs = TargetingDetail::MonotonicNowUs();
                    dbg.rawPoint = best.rawGuidancePoint;
                    dbg.extrapolatedPoint = best.rawGuidancePoint + best.extrapolation.displacement;
                    dbg.appliedHorizonMs = best.extrapolation.appliedHorizonMs;
                    dbg.confidence = best.extrapolation.confidence;
                    dbg.regime = teleRes.regime;
                    dbg.clippedByWorld = best.extrapolation.clippedByWorld;
                    extHub.RecordVisualDebugSample(dbg);
                }
            }
            AimCandidateConfig selectedConfig(best.entitySnapshot.HeroID);
            if (best.effectiveFovDeg <= 0.0f) {
                best.effectiveFovDeg = Config::ResolveDynamicAimFovForDistance(
                    Config::View_Fov(), best.distance);
            }
            best.dynamicFov = Config::IsDynamicAimFovActive();
            best.dynamicFovPresetId = best.dynamicFov ? Config::View_aimbotDynamicFovPresetId() : -1;
            const Config::RuntimeDrawFovState drawState = Config::SnapshotRuntimeDrawFov();
            if (drawState.active &&
                drawState.slotKind == static_cast<int>(Config::FovRingSlotKind::Aim)) {
                Config::SetRuntimeDrawFov(best.effectiveFovDeg, drawState.slotKind, drawState.slotIndex);
            }
        }
        Config::aimbotEffectiveHitWindow = best.valid ? best.effectiveHitWindow : 0.0f;

        // Update Stage 2 rotating fallback cursor (R5 fix): reset to 0 when a valid target
        // is acquired so top-ranked candidates always take priority; advance by topK when
        // every evaluated candidate failed so remaining candidates get evaluated next tick.
        if (best.valid || stage1Count <= topK) {
            s_stage2FallbackCursor.store(0, std::memory_order_relaxed);
        } else {
            s_stage2FallbackCursor.store((startCursor + topK) % stage1Count, std::memory_order_relaxed);
        }

        // Bounded off-guidance ray warmup for the winning Hybrid candidate (R4 + Phase 3 barrier
        // fix + Phase 2 ContinuousAnchor warmup): feed into Slot 1 of the 6-slot batch plan when
        // no urgent fallback probe is pending, warming missing/stale world rays first, then
        // missing/stale barrier rays under Ray[World+Barrier] / Hybrid[Embree+UniCore+Barrier],
        // and proactively refreshing aging clear slots via Pass-2 PushRefresh before TTL expiry
        // for AnyValidHitbox slots and (even under SelectedOnly) active Tracking +
        // continuousAnchorEnabled trunk/leg slots.
        const bool anyValidWarmupActive =
            best.hitAcceptance == HitAcceptance::AnyValidHitbox &&
            best.acceptanceMask != 0;
        if (best.valid && best.tier == VisibilityTier::Engageable &&
            hybridLiveWorldGate && liveRayScene != 0 &&
            !best.contour.evidence.exposed &&
            (anyValidWarmupActive || continuousAnchorWarmupSlotMask != 0u) &&
            fovContext.valid &&
            batchInput.top1FallbackOrWarmup.urgentCount == 0 &&
            batchInput.top1FallbackOrWarmup.count < TrajectoryRay::kMaxParabolicSegments) {
            const bool warmOffGuidanceBarrier =
                IsEngineBarrierPolicy(slotVisibilityPolicy) &&
                barrierRayMask != 0;
            const uint32_t warmupRayMaxAgeMs =
                TargetPipeline::ResolveCandidateRayMaxAgeMs(best.entitySnapshot.velocity.Size());
            // Start Pass-2 proactive refresh at 25% of TTL (25ms for 100ms TTL, 15ms for 60ms TTL)
            // so 3 trunk + up to 6 passive leg slots cycle smoothly with 75% headroom before expiry,
            // while freshly-refreshed higher-tier slots naturally yield to lower-tier slots during cooldown.
            const uint32_t warmupRefreshThresholdMs =
                (std::max<uint32_t>)(1u, warmupRayMaxAgeMs / 4u);
            int bestWarmupBoneId = Plexies20260609::kUnusedRenderSkeletonBone;
            Vector3 bestWarmupPoint{};
            RaySegmentKind bestWarmupSegKind = RaySegmentKind::Direct;
            uint64_t bestWarmupMask = worldRayMask;
            int bestWarmupTier = -1;
            float bestWarmupCos = -2.0f;
            int bestRefreshBoneId = Plexies20260609::kUnusedRenderSkeletonBone;
            Vector3 bestRefreshPoint{};
            RaySegmentKind bestRefreshSegKind = RaySegmentKind::Direct;
            uint64_t bestRefreshMask = worldRayMask;
            int bestRefreshTier = -1;
            uint32_t bestRefreshAgeMs = 0;
            float bestRefreshCos = -2.0f;
            for (std::size_t slot = 0; slot < Plexies20260609::kSkeletonSlotCount; ++slot) {
                const SkeletonBoneMask grpBit = kSkeletonBoneGroupForRenderSlot[slot];
                const uint32_t slotBit = slot < 32 ? (1u << static_cast<uint32_t>(slot)) : 0u;
                const bool slotWantedByAnyValid =
                    anyValidWarmupActive && ((best.acceptanceMask & grpBit) != 0);
                const bool slotWantedByContinuousAnchor =
                    (continuousAnchorWarmupSlotMask & slotBit) != 0u;
                if (!slotWantedByAnyValid && !slotWantedByContinuousAnchor)
                    continue;
                const int slotWarmupTier = slotWantedByAnyValid
                    ? 2
                    : (((kCoreRenderSlotMask & slotBit) != 0u) ? 1 : 0);
                int slotBoneId = Plexies20260609::kUnusedRenderSkeletonBone;
                Vector3 slotPoint{};
                if (!TargetingDetail::TryResolveSkeletonBonePoint(best.entitySnapshot, slot, slotBoneId, slotPoint))
                    continue;
                if (slotBoneId == best.guidanceBoneId)
                    continue;
                const Vector3 predictedSlotPoint = TargetPipeline::ComputeAcceptanceRayEndpoint(
                    slotPoint, best.rawGuidancePoint, best.predictedGuidancePoint, best.nativeHitWindow);
                const Vector3 toSlot = predictedSlotPoint - fovContext.camera;
                const float len = toSlot.Size();
                if (!std::isfinite(len) || len <= 1e-4f)
                    continue;
                const float cosAlign = (toSlot.X * fovContext.forward.X +
                    toSlot.Y * fovContext.forward.Y +
                    toSlot.Z * fovContext.forward.Z) / len;

                const bool needWorldWarmup = (best.worldClearSlotMask & slotBit) == 0;
                const bool needBarrierWarmup = !needWorldWarmup && warmOffGuidanceBarrier &&
                    (best.barrierClearSlotMask & slotBit) == 0;
                if (needWorldWarmup || needBarrierWarmup) {
                    // In Mode 3 (HybridEmbree), never waste Slot 1 Unicorn warmup on a static-occluded bone.
                    if (embreeStaticReady && needWorldWarmup &&
                        embreeSnap->IsSegmentOccluded(fovContext.camera, predictedSlotPoint)) {
                        continue;
                    }
                    // Under WaitBarrierDrop, never waste Unicorn engine-barrier warmup on a bone
                    // already analytically blocked by PreparedEnemyBarriers.
                    if (needBarrierWarmup &&
                        preparedBarriers.IsSegmentBlocked(fovContext.camera, predictedSlotPoint)) {
                        continue;
                    }
                    const RaySegmentKind slotSegKind = needBarrierWarmup
                        ? RaySegmentKind::Barrier : RaySegmentKind::Direct;
                    const uint64_t slotMask = needBarrierWarmup ? barrierRayMask : worldRayMask;
                    EngineTrace::Request slotReq{};
                    slotReq.start = {fovContext.camera.X, fovContext.camera.Y, fovContext.camera.Z};
                    slotReq.end = {predictedSlotPoint.X, predictedSlotPoint.Y, predictedSlotPoint.Z};
                    slotReq.mask = slotMask;
                    slotReq.sceneEpoch = liveRayScene;
                    const auto slotCached = RayRuntime::Broker().Latest(
                        slotReq, frame.sequence, best.entitySnapshot.connection_epoch, liveRayScene,
                        best.entityKey, best.actorGeneration, slotBoneId, warmupRayMaxAgeMs,
                        EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                        slotSegKind, 0, best.entitySnapshot.body_authority_revision);
                    if (slotCached && !slotCached->IsObservationVacuum() &&
                        slotCached->Fresh(warmupRayMaxAgeMs))
                        continue;
                    if (slotWarmupTier > bestWarmupTier ||
                        (slotWarmupTier == bestWarmupTier && cosAlign > bestWarmupCos)) {
                        bestWarmupTier = slotWarmupTier;
                        bestWarmupCos = cosAlign;
                        bestWarmupBoneId = slotBoneId;
                        bestWarmupPoint = predictedSlotPoint;
                        bestWarmupSegKind = slotSegKind;
                        bestWarmupMask = slotMask;
                    }
                } else {
                    // Already-clear slot: proactively refresh the stalest aging cache entry
                    // (ageMs >= TTL/2) via Pass-2 PushRefresh so worldClearSlotMask /
                    // barrierClearSlotMask never blink 1->0->1 during sustained engagement.
                    bool slotRefreshFound = false;
                    uint32_t slotRefreshAgeMs = 0;
                    RaySegmentKind slotRefreshSegKind = RaySegmentKind::Direct;
                    uint64_t slotRefreshMask = worldRayMask;
                    EngineTrace::Request worldReq{};
                    worldReq.start = {fovContext.camera.X, fovContext.camera.Y, fovContext.camera.Z};
                    worldReq.end = {predictedSlotPoint.X, predictedSlotPoint.Y, predictedSlotPoint.Z};
                    worldReq.mask = worldRayMask;
                    worldReq.sceneEpoch = liveRayScene;
                    if (const auto worldCached = RayRuntime::Broker().Latest(
                            worldReq, frame.sequence, best.entitySnapshot.connection_epoch, liveRayScene,
                            best.entityKey, best.actorGeneration, slotBoneId, warmupRayMaxAgeMs,
                            EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                            RaySegmentKind::Direct, 0, best.entitySnapshot.body_authority_revision)) {
                        if (!worldCached->IsObservationVacuum() &&
                            worldCached->Fresh(warmupRayMaxAgeMs) &&
                            worldCached->ageMs >= warmupRefreshThresholdMs) {
                            slotRefreshFound = true;
                            slotRefreshAgeMs = worldCached->ageMs;
                            slotRefreshSegKind = RaySegmentKind::Direct;
                            slotRefreshMask = worldRayMask;
                        }
                    }
                    if (warmOffGuidanceBarrier) {
                        EngineTrace::Request barReq = worldReq;
                        barReq.mask = barrierRayMask;
                        if (const auto barCached = RayRuntime::Broker().Latest(
                                barReq, frame.sequence, best.entitySnapshot.connection_epoch, liveRayScene,
                                best.entityKey, best.actorGeneration, slotBoneId, warmupRayMaxAgeMs,
                                EngineTrace::RayQueryBroker::kDefaultMaxEndpointDriftMeters,
                                RaySegmentKind::Barrier, 0, best.entitySnapshot.body_authority_revision)) {
                            if (!barCached->IsObservationVacuum() &&
                                barCached->Fresh(warmupRayMaxAgeMs) &&
                                barCached->ageMs >= warmupRefreshThresholdMs &&
                                (!slotRefreshFound || barCached->ageMs > slotRefreshAgeMs)) {
                                slotRefreshFound = true;
                                slotRefreshAgeMs = barCached->ageMs;
                                slotRefreshSegKind = RaySegmentKind::Barrier;
                                slotRefreshMask = barrierRayMask;
                            }
                        }
                    }
                    if (slotRefreshFound &&
                        (slotWarmupTier > bestRefreshTier ||
                         (slotWarmupTier == bestRefreshTier &&
                          (slotRefreshAgeMs > bestRefreshAgeMs ||
                           (slotRefreshAgeMs == bestRefreshAgeMs && cosAlign > bestRefreshCos))))) {
                        bestRefreshTier = slotWarmupTier;
                        bestRefreshAgeMs = slotRefreshAgeMs;
                        bestRefreshCos = cosAlign;
                        bestRefreshBoneId = slotBoneId;
                        bestRefreshPoint = predictedSlotPoint;
                        bestRefreshSegKind = slotRefreshSegKind;
                        bestRefreshMask = slotRefreshMask;
                    }
                }
            }
            const bool protectHigherTierExpiry =
                bestRefreshBoneId != Plexies20260609::kUnusedRenderSkeletonBone &&
                bestRefreshTier > bestWarmupTier &&
                bestRefreshAgeMs >= (std::max<uint32_t>)(1u, warmupRayMaxAgeMs / 2u);
            if (bestWarmupBoneId != Plexies20260609::kUnusedRenderSkeletonBone &&
                !protectHigherTierExpiry) {
                batchInput.top1FallbackOrWarmup.PushUrgent(makeBrokerQuery(
                    best.entitySnapshot, best.entityKey, bestWarmupBoneId,
                    fovContext.camera, bestWarmupPoint, bestWarmupSegKind, 0, bestWarmupMask));
            } else if (bestRefreshBoneId != Plexies20260609::kUnusedRenderSkeletonBone) {
                if (protectHigherTierExpiry) {
                    batchInput.top1FallbackOrWarmup.PushUrgent(makeBrokerQuery(
                        best.entitySnapshot, best.entityKey, bestRefreshBoneId,
                        fovContext.camera, bestRefreshPoint, bestRefreshSegKind, 0, bestRefreshMask));
                } else {
                    batchInput.top1FallbackOrWarmup.PushRefresh(makeBrokerQuery(
                        best.entitySnapshot, best.entityKey, bestRefreshBoneId,
                        fovContext.camera, bestRefreshPoint, bestRefreshSegKind, 0, bestRefreshMask));
                }
            }
        }

        // §6.3: Atomically submit the planned 6-slot batch to RayQueryBroker so the worker
        // dispatches all slots concurrently in one 6-engine VisionProbe wave.
        if (hybridLiveWorldGate && liveRayScene != 0) {
            batchInput.top1WorldClear = top1WorldClearForBatch || (best.valid && best.ray.WorldClear());
            const TrajectoryRay::RayBatchPlan rayPlan = TrajectoryRay::PlanRayBatch(batchInput);
            if (rayPlan.count > 0) {
                RayRuntime::Broker().SubmitBatch(rayPlan.Span());
            }
        }

        const TargetCandidate legacyCandidate = best.ToCandidate();
        const bool forceClearLock = reverseLockBroken || preAimHardReleasedLock || committedTargetKilled;
        TargetingDetail::CommitTargetLockRuntime(
            legacyCandidate,
            best.valid ? best.utilityScore : TargetingDetail::kNoTargetScore,
            lockPolicy,
            now,
            forceClearLock ? 0 : effectiveDropoutGraceMs,
            forceClearLock,
            lockedReversalStarted,
            lockedReversalLatchedUntil,
            lockedReversalRefVel);

        if (!best.valid) {
            Diagnostics::Aim("target.primary result none reason=no_selectable_target entities=%zu stage0=%zu stage1=%zu candidates=%zu rayRejected=%zu rayPolicy=%s serviceBound=%d fovDeg=%.6f stance=%s",
                entities.size(),
                stage0.size(),
                stage1.size(),
                selectableCandidates,
                rayRejectedCandidates,
                RayDecisionPolicyName(activeRayBackend),
                RayRuntime::HasAttachedService() ? 1 : 0,
                Config::View_Fov(),
                InputStanceName(intentSnapshot.stance));
        } else if (best.entityIndex >= 0 && static_cast<size_t>(best.entityIndex) < entities.size()) {
            const c_entity& selected = entities[static_cast<size_t>(best.entityIndex)];
            const bool hasWorldVerdict = best.ray.world == RayDecisionStatus::Clear ||
                                         best.ray.world == RayDecisionStatus::Occluded;
            const bool visRayDiverge = hasWorldVerdict && (selected.Vis != best.ray.WorldClear());
            Diagnostics::Aim("target.primary result index=%d target=(%.9f,%.9f,%.9f) tier=%s preAimPhase=%d reactionMs=%.1f peekGate=%.2f segs=%u utility=%.6f commit=%.3f intentGain=%.3f align=%.3f stance=%s transition=%s priority=%s accept=%s fovScoreDeg=%.9f distance=%.3f bone=%d hitWindow=%.4f predictedEntry=%d health=%.3f hero=0x%llX vis=%d team=%d rayPolicy=%s rayActor=%s rayWorld=%s rayFrac=%.3f visRayDiverge=%d",
                best.entityIndex,
                best.guidanceAimPoint.X,
                best.guidanceAimPoint.Y,
                best.guidanceAimPoint.Z,
                VisibilityTierName(best.tier),
                static_cast<int>(best.preAimPhase),
                best.reactionRemainingMs,
                best.peekGateDeg,
                static_cast<unsigned>(best.trajectorySegments),
                best.utilityScore,
                best.commitment,
                best.intentGain,
                best.intentAlignment,
                InputStanceName(best.stance),
                TransitionKindName(best.transition),
                AimPriorityName(best.aimPriority),
                HitAcceptanceName(best.hitAcceptance),
                best.angularErrorDeg,
                best.distance,
                best.guidanceBoneId,
                best.effectiveHitWindow,
                best.predictedFovEntry ? 1 : 0,
                selected.PlayerHealth,
                static_cast<unsigned long long>(selected.HeroID),
                selected.Vis ? 1 : 0,
                selected.Team ? 1 : 0,
                RayDecisionPolicyName(activeRayBackend),
                RayDecisionStatusName(best.ray.actor),
                RayDecisionStatusName(best.ray.world),
                best.ray.fraction,
                visRayDiverge ? 1 : 0);
        }
        PublishSelectedAimPlan(legacyCandidate);
        Diagnostics::Aim("target.plan rule=%llu motionOverride=%d method=%d preferred=%d mode=%d priority=%d utility=%.6f",
            static_cast<unsigned long long>(best.plan.ruleId), best.plan.overrideMotion ? 1 : 0,
            best.plan.overrideMotion ? best.plan.motion.method : Config::AimBehaviorMethod(Config::View_aimBehavior()),
            best.planPreferred ? 1 : 0, Config::View_aimPlan().selection.mode, Config::View_aimbotPriority(), best.utilityScore);
        TargetingDetail::StoreLastTargetSolution(best);
        if(contour.enabled && best.valid && best.contour.evidence.fresh && best.contour.evidence.exposed &&
            (best.contour.evidence.identity!=TargetingDetail::lastContourObservation.evidence.identity ||
             best.contour.evidence.sequence>TargetingDetail::lastContourObservation.evidence.sequence))
            TargetingDetail::lastContourObservation=best.contour;
        return best;
    }

    inline TargetCandidate AcquireTarget(
        const ConsumptionFrame& frame,
        bool predit = false,
        bool ignoreInvisible = Config::View_aimbotIgnoreInvisible(),
        DWORD trackingContinuityGraceMs = 0) {
        return AcquireTargetSolution(frame, predit, ignoreInvisible, trackingContinuityGraceMs).ToCandidate();
    }

    inline TargetCandidate AcquireTriggerTarget(const ConsumptionFrame& frame, TriggerBoneMask rawBoneMask,
                                                bool predit = false,
                                                bool ignoreInvisible = Config::View_triggerbotIgnoreInvisible(),
                                                bool secondary = false) {
    OW::Config::ScopedConfigRead configRead;
        TargetCandidate best{};
        const TriggerBoneMask boneMask = NormalizeTriggerBoneMask(rawBoneMask);
        const auto& entities = frame.entities;
        const auto& localEntity = frame.local;
        const DWORD now = GetTickCount();
        const uint64_t now64 = GetTickCount64();
        if (!localEntity.Alive || localEntity.roster_state != EntityRosterState::Fresh ||
            !localEntity.HasUsableBody(now, EntitySceneGeneration()) ||
            !PresentationTiming::Fresh(localEntity.anchor_sample_tick_ms, now))
            return best;
        const Matrix& view = frame.view;
        const TargetingDetail::FovRuntimeContext fovContext =
            TargetingDetail::SnapshotFovRuntimeContext();
        const int triggerAction = secondary ? 1 : Config::View_aimbotAttack();
        const WeaponSpec* weaponSpec = ResolveWeaponSpec(localEntity.HeroID, triggerAction);
        const bool resolvedPrediction = ResolvePredictionEnabled(
            ClampPredictionOverride(Config::View_aimbotPredictionMode()),
            weaponSpec,
            predit);
        const ProjectileRuntimeSpec projectileSpec =
            TargetingDetail::ResolveProjectileRuntimeSpec(weaponSpec, localEntity, false);
        const float hitboxScale = Config::View_hitbox();
        const uint64_t triggerNowUs = RuntimeTrace::NowUs();
        const int activeVisibilityMode = UI::Preferences::ActiveVisibilityMode();
        const bool globalVisionMode =
            activeVisibilityMode == static_cast<int>(UI::Preferences::VisibilityMode::Vision);
        TargetingDetail::ContourEvaluation contour(frame, globalVisionMode);
        const int activeRayBackend = UI::Preferences::ActiveRayBackend();
        const uint64_t barrierRayMask = RayRuntime::BarrierRayMask();
        const BarrierPolicy slotBarrierPolicy = ClampBarrierPolicy(Config::slotTargetRules.active
            ? Config::slotTargetRules.barrierPolicy : Config::aimBarrierPolicy);
        const VisibilityPolicy slotVisibilityPolicy = ResolveVisibilityPolicyFromMode(
            activeVisibilityMode, slotBarrierPolicy, barrierRayMask);
        const bool globalHybridEmbreeMode = UI::Preferences::ActiveUsesEmbree();
        const EmbreeWorld::CompiledScenePtr embreeSnap = globalHybridEmbreeMode
            ? RayRuntime::SnapshotEmbreeScene()
            : EmbreeWorld::CompiledScenePtr{};
        const bool embreeStaticReady = embreeSnap && embreeSnap->Valid();
        if (embreeStaticReady) {
            EnsureHitWindowEmbreeHookRegistered();
        }
        const bool unicornServiceReady =
            RayRuntime::HasAttachedService() &&
            RayRuntime::SceneEpoch() != 0;
        const VisibilityCapabilities trigVisCaps = ResolveRuntimeVisibilityCapabilities(
            slotVisibilityPolicy, embreeStaticReady, unicornServiceReady);
        const bool hybridLiveWorldGate = trigVisCaps.perBoneOcclusion;
        const uint64_t liveTriggerRayScene = hybridLiveWorldGate ? RayRuntime::SceneEpoch() : 0;
        BarrierGeometry::PreparedEnemyBarriers triggerBarriers{};
        if (slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop && !frame.dynamic.empty()) {
            triggerBarriers.Prepare(localEntity, entities, frame.dynamic, now, EntitySceneGeneration());
        }
        WarnIfHybridServiceUnbound(activeRayBackend, now);
        float bestNormalizedScore = (std::numeric_limits<float>::max)();
        size_t rayRejectedCandidates = 0;

        if (fovContext.valid) {
            for (std::size_t entityIndex = 0; entityIndex < entities.size(); ++entityIndex) {
                const c_entity& entity = entities[entityIndex];
                AimCandidateConfig candidateConfig(entity.HeroID);
                if (!candidateConfig.PassesStage0(entity)) continue;
                if (!TargetingDetail::IsRuntimeTargetValidStage0(entity) ||
                    !TargetingDetail::TargetTeamMatches(entity, Config::View_aimbotTeam(), localEntity))
                    continue;
                const bool contourFallback = contour.enabled && !entity.Vis;
                if (contourFallback) {
                    if (!contour.Visible(entityIndex)) {
                        continue;
                    }
                } else if (ignoreInvisible && !hybridLiveWorldGate && !entity.Vis) {
                    continue;
                }
                if (entity.skill2act &&
                    entity.HeroID == eHero::HERO_GENJI &&
                    !entity.SameTeamAs(localEntity)) {
                    continue;
                }
                Vector3 sampleDisplacement{};
                const Extrapolation::Config trigExtrapCfg = ReadRuntimeExtrapolationConfig();
                const bool trigHasLeadSolver = resolvedPrediction &&
                    (projectileSpec.projectileSpeed > 0.0f || projectileSpec.castDelayMs > 0.0f);
                const bool trigUseUnifiedExtrap =
                    trigExtrapCfg.enabled &&
                    trigExtrapCfg.mode != Extrapolation::Mode::Off &&
                    trigExtrapCfg.applyToTriggerbot &&
                    !contourFallback;
                if (trigUseUnifiedExtrap) {
                    const EntityMotionState trigMotion = TargetingDetail::EstimateMotionState(entity, Vector2{});
                    Extrapolation::Input extIn{};
                    extIn.actorKey = TargetingDetail::StableTargetKey(entity);
                    extIn.actorGeneration = entity.actor_generation;
                    extIn.bodyAuthorityRevision = entity.body_authority_revision;
                    extIn.nowUs = triggerNowUs;
                    extIn.sampleTimeUs = entity.sample_time_us;
                    extIn.positionChangedTimeUs = entity.position_changed_time_us;
                    extIn.simTick = entity.sim_tick;
                    extIn.simSubtickUs = entity.sim_subtick_us;
                    extIn.simClockValid = entity.sim_clock_valid;
                    extIn.rootPos = !TargetingDetail::IsZeroVector(entity.pos) ? entity.pos : entity.chest_pos;
                    extIn.aimBonePos = !TargetingDetail::IsZeroVector(entity.head_pos) ? entity.head_pos : extIn.rootPos;
                    extIn.reportedVelocity = entity.velocity;
                    extIn.motionState = trigMotion;
                    extIn.horizonKind = trigHasLeadSolver
                        ? Extrapolation::WeaponHorizonKind::ProjectilePreFire
                        : Extrapolation::WeaponHorizonKind::HitscanOrBeam;
                    extIn.allowWorldClip = embreeStaticReady;
                    auto& extHub = ExtrapolationRuntime::Global();
                    Extrapolation::Result trigExtRes{};
                    {
                        std::lock_guard<std::mutex> extLock(extHub.EngineMutex());
                        trigExtRes = extHub.Engine().Evaluate(
                            extIn,
                            trigExtrapCfg,
                            embreeStaticReady ? &ExtrapolationRuntime::EmbreeWorldClipTrampoline : nullptr,
                            embreeSnap.get());
                    }
                    sampleDisplacement = trigExtRes.active ? trigExtRes.displacement : Vector3{};
                    // Pure hitscan relative-velocity correction (-local.velocity * sampleAgeSec):
                    // projectile paths already apply local velocity in LeadPrediction::ExtrapolateLaunchPoint.
                    if (!trigHasLeadSolver && trigExtRes.active && trigExtRes.sampleAgeMs > 0.0f &&
                        TargetingDetail::IsFiniteVector(localEntity.velocity)) {
                        const float localSpeed = localEntity.velocity.Size();
                        if (std::isfinite(localSpeed) && localSpeed > 0.05f && localSpeed <= 35.0f) {
                            const float localDt = std::clamp(trigExtRes.sampleAgeMs * 0.001f, 0.0f, 0.025f);
                            Vector3 localOffset = localEntity.velocity * localDt;
                            const float localLen = localOffset.Size();
                            if (std::isfinite(localLen) && localLen > 0.15f)
                                localOffset = localOffset * (0.15f / localLen);
                            sampleDisplacement = sampleDisplacement - localOffset;
                        }
                    }
                } else {
                    sampleDisplacement = TriggerSampleAgeDisplacement(
                        entity, triggerNowUs, localEntity.velocity, /*applyRelativeLocalVelocity=*/!trigHasLeadSolver);
                }

                const Vector3 distanceAnchor = !TargetingDetail::IsZeroVector(entity.chest_pos)
                    ? entity.chest_pos
                    : entity.pos;
                const bool hasEntityAnchor = !TargetingDetail::IsZeroVector(distanceAnchor) &&
                    TargetingDetail::IsFiniteVector(distanceAnchor);
                const float initialDistance = fovContext.camera.DistTo(distanceAnchor);
                if (!TargetingDetail::DistancePassesAimFilter(initialDistance))
                    continue;

                // Pure-Trigger decoupled from Aimbot ReactionDelayGate: zero hidden 145-195ms delay.
                // Also track same-entity head visibility & predicted head position (0 extra DMA)
                // so Head-Intent Defer can evaluate in <1us when hitting a non-head bone.
                bool entityHadClearBone = false;
                bool entityHeadVisible = false;
                Vector3 entityHeadPredictedPoint{};
                float entityBestNormalizedScore = (std::numeric_limits<float>::max)();
                TargetCandidate entityBest{};

                // Opportunistically resolve same-entity head point & visibility when Head is in mask
                // (used by Head-Intent Defer when a non-head bone triggers first).
                {
                    const auto entityBoneMask = Config::slotTargetRules.active && !entity.Team
                        ? Config::slotTargetRules.allyBoneMask : boneMask;
                    if ((entityBoneMask & kTriggerBoneHead) != 0u &&
                        (entityBoneMask & ~kTriggerBoneHead) != 0u &&
                        entity.body_authority_revision != 0) {
                        int headBoneId = Plexies20260609::kUnusedRenderSkeletonBone;
                        Vector3 rawHead{};
                        if (TargetingDetail::TryResolveSkeletonBonePoint(entity, 0, headBoneId, rawHead) &&
                            TargetingDetail::IsFiniteVector(rawHead) && !TargetingDetail::IsZeroVector(rawHead) &&
                            (!hasEntityAnchor || rawHead.DistTo(distanceAnchor) <= 3.5f)) {
                            const Vector3 predHead = rawHead + sampleDisplacement;
                            bool headVis = contourFallback
                                ? (contour.Resolve(entityIndex, 1u).evidence.exposed && contour.Resolve(entityIndex, 1u).evidence.fresh)
                                : (embreeStaticReady ? !embreeSnap->IsSegmentOccluded(fovContext.camera, predHead)
                                                     : entity.Vis);
                            if (headVis && !contourFallback &&
                                slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop &&
                                triggerBarriers.IsSegmentBlocked(fovContext.camera, predHead)) {
                                headVis = false;
                            }
                            if (headVis) {
                                entityHeadVisible = true;
                                entityHeadPredictedPoint = predHead;
                            }
                        }
                    }
                }

                for (std::size_t renderSlot = 0;
                     renderSlot < kTriggerBoneGroupForRenderSlot.size();
                     ++renderSlot) {
                    const auto candidateMask=Config::slotTargetRules.active&&!entity.Team ? Config::slotTargetRules.allyBoneMask : boneMask;
                    if (!TriggerBoneMaskIncludesRenderSlot(candidateMask, renderSlot))
                        continue;

                    int boneId = Plexies20260609::kUnusedRenderSkeletonBone;
                    Vector3 rawAimPoint{};
                    Contour::Observation slotContour{};
                    if (contourFallback) {
                        const std::uint16_t slotBit = renderSlot < 16
                            ? static_cast<std::uint16_t>(1u << renderSlot)
                            : 0u;
                        slotContour = contour.Resolve(entityIndex, slotBit);
                        if (!slotContour.evidence.exposed || !slotContour.evidence.fresh)
                            continue;
                    }
                    if (!TargetingDetail::TryResolveSkeletonBonePoint(
                            entity,
                            renderSlot,
                            boneId,
                            rawAimPoint)) {
                        continue;
                    }
                    // Zero-DMA O(1) pure-memory flying-bone sanity check.
                    if (entity.body_authority_revision == 0 ||
                        !TargetingDetail::IsFiniteVector(rawAimPoint) ||
                        TargetingDetail::IsZeroVector(rawAimPoint) ||
                        (hasEntityAnchor && rawAimPoint.DistTo(distanceAnchor) > 3.5f)) {
                        continue;
                    }

                    const bool trigPreShiftLead = trigUseUnifiedExtrap && trigHasLeadSolver;
                    const Vector3 trigLeadInputPoint = trigPreShiftLead
                        ? (rawAimPoint + sampleDisplacement)
                        : rawAimPoint;
                    LeadPredictionResult lead = TargetingDetail::ResolveLeadPrediction(
                        entity,
                        trigLeadInputPoint,
                        projectileSpec,
                        resolvedPrediction,
                        secondary);
                    if (trigPreShiftLead) {
                        // Keep rawAimPoint anchored to the observed bone so MakeNativeHitWindowInput
                        // derives total displacement (freshness + ballistic pre-fire) coherently
                        // without double-adding sampleDisplacement in NativeHitWindowScore.
                        lead.rawAimPoint = rawAimPoint;
                    }
                    const Vector3 aimPoint = trigPreShiftLead
                        ? lead.finalAimPoint
                        : (lead.finalAimPoint + sampleDisplacement);
                    const Vector3 trigExtraHitboxDisp = trigPreShiftLead
                        ? Vector3{}
                        : sampleDisplacement;
                    if (TargetingDetail::IsZeroVector(aimPoint) ||
                        !TargetingDetail::IsFiniteVector(aimPoint))
                        continue;

                    const float hitWindow = ResolveEffectiveHitWindow(
                        entity,
                        boneId,
                        weaponSpec,
                        hitboxScale,
                        Config::kLegacyDefaultHitboxRadius,
                        projectileSpec.projectileRadius);
                    const float distance = fovContext.camera.DistTo(aimPoint);
                    if (!std::isfinite(hitWindow) || hitWindow <= 0.0f ||
                        !std::isfinite(distance) || distance <= 0.0001f) {
                        continue;
                    }

                    const float angularWindowDeg = RAD2DEG(hitWindow / distance);
                    const float angularScoreDeg = TargetingDetail::FovScoreDeg(fovContext, aimPoint);
                    if (!std::isfinite(angularWindowDeg) || angularWindowDeg <= 0.0f ||
                        !std::isfinite(angularScoreDeg)) {
                        continue;
                    }

                    std::optional<float> nativeScore;
                    NativeHitWindowInput nativeInput{};
                    const bool nativeUsable = weaponSpec && NativeHitboxSampleUsable(entity, now);
                    bool nativeInputUsable = false;
                    if (nativeUsable) {
                        nativeInput = MakeNativeHitWindowInput(lead, weaponSpec->aimClass, hitboxScale);
                        // Unsupported weapon classes (Shotgun, Beam, Melee, or prediction-off
                        // projectiles) intentionally carry projectileRadius < 0. Keep the angular
                        // window fallback for those classes while supported classes remain fail-closed.
                        nativeInputUsable = std::isfinite(nativeInput.projectileRadius) &&
                            nativeInput.projectileRadius >= 0.0f;
                        if (nativeInputUsable) {
                            // Use the crosshair direction and preserve range for projectile flight time.
                            nativeScore = NativeHitWindowScore(entity, boneId, now, fovContext.camera,
                                fovContext.forward * distance, nativeInput, trigExtraHitboxDisp);
                        }
                    }
                    if (nativeInputUsable && !nativeScore)
                        continue;
                    const float fallbackScore = angularScoreDeg / (std::max)(angularWindowDeg, 0.0001f);
                    if (nativeScore ? *nativeScore > 1.0f : angularScoreDeg > angularWindowDeg + 0.0001f)
                        continue;
                    const float normalizedScore = nativeScore.value_or(fallbackScore);
                    const bool preferred=candidateConfig.Preferred(entity, distance, angularScoreDeg);
                    const uint64_t entityStableId = entity.address ? entity.address : entity.LinkBase;
                    if (entityBest.valid && !AimPlan::Better(preferred, normalizedScore, entityStableId,
                                                             entityBest.planPreferred, entityBestNormalizedScore, entityBest.entityKey))
                        continue;
                    if (best.valid && !AimPlan::Better(preferred, normalizedScore, entityStableId,
                                                       best.planPreferred, bestNormalizedScore, best.entityKey))
                        continue;

                    TrajectoryRay::ParabolicChordPlan trigChordPlan{};
                    if (projectileSpec.projectileSpeed > 0.0f &&
                        projectileSpec.gravity && projectileSpec.gravityAcceleration > 0.0f) {
                        trigChordPlan = TrajectoryRay::BuildParabolicChordPlan(
                            fovContext.camera, lead.preFireAimPoint, lead.targetVelocity,
                            projectileSpec.projectileSpeed, projectileSpec.gravityAcceleration,
                            aimPoint);
                    } else {
                        trigChordPlan.segmentCount = 1;
                        trigChordPlan.segmentKind = RaySegmentKind::Direct;
                        trigChordPlan.impactPoint = aimPoint;
                        trigChordPlan.segments[0] = {fovContext.camera, aimPoint};
                    }

                    bool triggerStaticOccluded = false;
                    bool triggerUsedEdge = false;
                    bool triggerExposureRatioMeasured = false;
                    float triggerMultipointExposure = 0.0f;
                    TraceHitKind triggerHybridHitKind = TraceHitKind::Unknown;
                    bool resolvedExactCrosshairImpact = false;
                    BoneWorldShapeBuffer trigShapes{};
                    // Mode 3 (HybridEmbree) Triggerbot Exact Crosshair-Impact Verification:
                    // Always resolve the exact crosshair-to-capsule impact point along fovContext.forward
                    // so we BOTH (a) reject shots aimed at the wall-occluded side of a hitbox even when
                    // the bone center is static-clear, AND (b) admit shots on an exposed peeking edge
                    // even when the bone center is behind static cover.
                    if (embreeStaticReady && trigChordPlan.segmentCount == 1 && nativeInputUsable) {
                        trigShapes = BuildBoneWorldShapes(
                            entity, boneId,
                            nativeInput.displacement + sampleDisplacement,
                            1.0f, false);
                        if (!trigShapes.Empty()) {
                            const float clampedScale = Config::ClampHitboxScalePercent(nativeInput.hitboxScalePercent);
                            const float safeProjR = std::isfinite(nativeInput.projectileRadius)
                                ? (std::max)(0.0f, nativeInput.projectileRadius) : 0.0f;
                            V3Raycast::Query q{fovContext.camera, fovContext.forward,
                                               distance + trigShapes.maxRadius + safeProjR + 0.5f,
                                               safeProjR, clampedScale};
                            const auto xhairHit = V3Raycast::TraceNative(q, trigShapes.Span());
                            if (xhairHit.status == V3Raycast::Status::Hit &&
                                TargetingDetail::IsFiniteVector(xhairHit.point) &&
                                std::isfinite(xhairHit.distance) && xhairHit.distance > 0.05f) {
                                const Vector3 xhairPoint = xhairHit.point;
                                trigChordPlan.impactPoint = xhairPoint;
                                trigChordPlan.segments[0] = {fovContext.camera, xhairPoint};
                                resolvedExactCrosshairImpact = true;
                            }
                        }
                    }
                    RayDecision candidateRay = MakeNativeRayDecision(
                        entity, boneId, fovContext.camera,
                        fovContext.forward * distance,
                        resolvedExactCrosshairImpact ? trigChordPlan.impactPoint : aimPoint,
                        nativeInput, frame.sequence, false, &trigChordPlan,
                        /*submitBrokerQuery=*/true, RayDecision::kDefaultMaxAgeMs,
                        &triggerStaticOccluded, &triggerHybridHitKind);
                    if (embreeStaticReady && resolvedExactCrosshairImpact && !triggerStaticOccluded) {
                        triggerUsedEdge = embreeSnap->IsSegmentOccluded(fovContext.camera, aimPoint);
                    }
                    TraceHitKind triggerHitKind = (embreeStaticReady && triggerHybridHitKind != TraceHitKind::Unknown)
                        ? triggerHybridHitKind
                        : (candidateRay.world == RayDecisionStatus::Clear
                            ? TraceHitKind::None
                            : (candidateRay.world == RayDecisionStatus::Occluded ? TraceHitKind::World : TraceHitKind::Unknown));
                    // Phase 3 (§8.2, Decision #4): WaitBarrierDrop Trigger strictly checks engine
                    // barrier layer (when available) + dynamic barrier geometry (Lite & Ray; skipped in Vision/Contour)
                    // so shots are never wasted into shields.
                    if (!contourFallback && slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop) {
                        bool engineBarrierActive = false;
                        if (IsEngineBarrierPolicy(slotVisibilityPolicy) &&
                            hybridLiveWorldGate && liveTriggerRayScene != 0 &&
                            candidateRay.WorldClear()) {
                            const auto barrierEval = TrajectoryRay::EvaluateBarrierLayerDecision(
                                RayRuntime::Broker(),
                                slotVisibilityPolicy,
                                slotBarrierPolicy,
                                barrierRayMask,
                                true,
                                fovContext.camera,
                                trigChordPlan.impactPoint,
                                frame.sequence,
                                entity.connection_epoch,
                                liveTriggerRayScene,
                                entityStableId,
                                entity.actor_generation,
                                boneId,
                                entity.native_hitboxes.tick,
                                RayDecision::kDefaultMaxAgeMs,
                                /*submitImmediately=*/true,
                                entity.body_authority_revision);
                            if (barrierEval.barrierActive) {
                                engineBarrierActive = true;
                                candidateRay.barrierCheckRequired = true;
                                candidateRay.barrier = barrierEval.barrierDecision.world;
                                candidateRay.barrierAgeMs = barrierEval.barrierDecision.ageMs;
                                triggerHitKind = barrierEval.hitKind;
                            }
                        }
                        const bool shouldCheckGeoBarrier =
                            (!hybridLiveWorldGate || candidateRay.WorldClear()) &&
                            !candidateRay.BarrierOccluded();
                        if (shouldCheckGeoBarrier) {
                            const bool geoBarrierBlocked = triggerBarriers.IsSegmentBlocked(
                                fovContext.camera,
                                trigChordPlan.impactPoint);
                            if (geoBarrierBlocked) {
                                candidateRay.barrierCheckRequired = true;
                                candidateRay.barrier = RayDecisionStatus::Occluded;
                                candidateRay.barrierAgeMs = 0;
                                triggerHitKind = TraceHitKind::Barrier;
                            } else if (!engineBarrierActive) {
                                candidateRay.barrierCheckRequired = true;
                                candidateRay.barrier = RayDecisionStatus::Clear;
                                candidateRay.barrierAgeMs = 0;
                            }
                        }
                    }
                    if (!RayDecisionAllowsAutoFire(candidateRay, contourFallback, activeRayBackend) ||
                        (!contourFallback && candidateRay.BarrierOccluded())) {
                        ++rayRejectedCandidates;
                        Diagnostics::Aim(
                            "target.trigger.ray_reject index=%zu bone=%d vis=%d policy=%s visPolicy=%s actor=%s world=%s barrier=%s hitKind=%s segs=%u ageMs=%u latencyUs=%u",
                            entityIndex, boneId, entity.Vis ? 1 : 0,
                            RayDecisionPolicyName(activeRayBackend),
                            VisibilityPolicyName(slotVisibilityPolicy),
                            RayDecisionStatusName(candidateRay.actor),
                            RayDecisionStatusName(candidateRay.world),
                            RayDecisionStatusName(candidateRay.barrier),
                            TraceHitKindName(triggerHitKind),
                            static_cast<unsigned>(trigChordPlan.segmentCount),
                            candidateRay.ageMs, candidateRay.latencyUs);
                        continue;
                    }
                    const bool stage2Vis = contourFallback
                        ? (slotContour.evidence.exposed && slotContour.evidence.fresh)
                        : (hybridLiveWorldGate
                            ? candidateRay.WorldClear()
                            : TargetingDetail::SelectionVisible(entity));
                    if (!candidateConfig.Passes(entity, distance, angularScoreDeg, stage2Vis))
                        continue;

                    // Compute true multipoint exposure ratio in Mode 3 (HybridEmbree) for the
                    // passing trigger bone slot (single 8-wide SIMD batch, zero heap allocs).
                    if (embreeStaticReady && !contourFallback) {
                        if (!trigShapes.Empty() && trigChordPlan.segmentCount == 1) {
                            const float trigScaleFactor = std::clamp(
                                Config::ClampHitboxScalePercent(nativeInput.hitboxScalePercent) / 100.0f,
                                0.05f, 1.0f);
                            const BoneWorldShapeBuffer scaledTrigShapes =
                                ScaleBoneWorldShapes(trigShapes, trigScaleFactor);
                            if (!scaledTrigShapes.Empty()) {
                                HybridRay::DynamicBarrierCheckFn trigBarrierFn{};
                                if (slotBarrierPolicy == BarrierPolicy::WaitBarrierDrop &&
                                    !triggerBarriers.Empty()) {
                                    trigBarrierFn = [&](const Vector3& a, const Vector3& b) {
                                        return triggerBarriers.IsSegmentBlocked(a, b);
                                    };
                                }
                                const auto trigMp = HybridRay::ProbeBoneMultipoints(
                                    *embreeSnap, fovContext.camera, scaledTrigShapes.Span(),
                                    aimPoint, (boneId == BONE_HEAD), trigBarrierFn, 0.78f,
                                    /*scanAllForExposureRatio=*/true);
                                triggerExposureRatioMeasured = trigMp.testedPoints > 0;
                                triggerMultipointExposure = trigMp.testedPoints > 0
                                    ? trigMp.ExposureRatio()
                                    : 1.0f;
                            } else {
                                triggerExposureRatioMeasured = true;
                                triggerMultipointExposure = 1.0f;
                            }
                        } else {
                            triggerExposureRatioMeasured = true;
                            triggerMultipointExposure = 1.0f;
                        }
                    }

                    entityHadClearBone = true;
                    entityBestNormalizedScore = normalizedScore;
                    entityBest = TargetCandidate{};
                    entityBest.valid = true;
                    entityBest.tier = VisibilityTier::Engageable;
                    entityBest.reactionRemainingMs = 0.0f;
                    entityBest.trajectorySegments = trigChordPlan.segmentCount;
                    entityBest.hitAcceptance = HitAcceptance::AnyValidHitbox;
                    entityBest.acceptanceMask = candidateMask;
                    entityBest.worldClearSlotMask = candidateRay.WorldClear()
                        ? TargetPipeline::RenderSlotBitForBoneId(boneId)
                        : 0u;
                    entityBest.barrierClearSlotMask = candidateRay.BarrierClear()
                        ? TargetPipeline::RenderSlotBitForBoneId(boneId)
                        : 0u;
                    entityBest.plan = candidateConfig.value;
                    entityBest.planPreferred = preferred;
                    entityBest.entityIndex = static_cast<int>(entityIndex);
                    entityBest.entityKey = entityStableId;
                    entityBest.actorGeneration = entity.actor_generation;
                    entityBest.entitySnapshot = entity;
                    entityBest.boneId = boneId;
                    entityBest.rawAimPoint = rawAimPoint;
                    entityBest.predictedAimPoint = aimPoint;
                    entityBest.aimPoint = aimPoint;
                    entityBest.screenPoint = TargetingDetail::CrosshairCenter();
                    view.WorldToScreen(
                        aimPoint,
                        &entityBest.screenPoint,
                        OW::ScreenSizeSnapshot());
                    entityBest.distance = distance;
                    entityBest.fovScore = angularScoreDeg;
                    entityBest.effectiveFovDeg = secondary
                        ? Config::ResolveDynamicAimFovForDistance(Config::View_Fov2(), distance)
                        : Config::ResolveDynamicAimFovForDistance(Config::View_Fov(), distance);
                    entityBest.dynamicFov = Config::IsDynamicAimFovActive();
                    entityBest.dynamicFovPresetId = entityBest.dynamicFov
                        ? Config::View_aimbotDynamicFovPresetId()
                        : -1;
                    entityBest.effectiveHitWindow = hitWindow;
                    entityBest.motion = TargetingDetail::EstimateMotionState(entity, entityBest.screenPoint);
                    entityBest.weaponSpec = weaponSpec;
                    entityBest.nativeHitWindow = nativeInput;
                    entityBest.ray = candidateRay;
                    entityBest.visibilityPolicy = slotVisibilityPolicy;
                    entityBest.visibilityCapabilities = trigVisCaps;
                    entityBest.barrierPolicy = slotBarrierPolicy;
                    entityBest.hitKind = triggerHitKind;
                    entityBest.usedMultipointEdge = triggerUsedEdge;
                    entityBest.exposureRatioMeasured = triggerExposureRatioMeasured;
                    entityBest.multipointExposureRatio = triggerMultipointExposure;
                    entityBest.contour = slotContour;
                }

                if (entityHadClearBone && entityBest.valid) {
                    entityBest.transition = TransitionKind::Hold;
                    entityBest.reactionRemainingMs = 0.0f;
                    entityBest.triggerHeadVisible = entityHeadVisible;
                    entityBest.triggerHeadPoint = entityHeadPredictedPoint;
                    bestNormalizedScore = entityBestNormalizedScore;
                    best = std::move(entityBest);
                }
            }
        }

        Config::Targetenemyi = best.valid ? best.entityIndex : -1;
        Config::aimbotEffectiveHitWindow = best.valid ? best.effectiveHitWindow : 0.0f;

        TargetingDetail::StoreLastTargetCandidate(best);
        if (contour.enabled && best.valid && best.contour.evidence.fresh && best.contour.evidence.exposed &&
            (best.contour.evidence.identity != TargetingDetail::lastContourObservation.evidence.identity ||
             best.contour.evidence.sequence > TargetingDetail::lastContourObservation.evidence.sequence)) {
            TargetingDetail::lastContourObservation = best.contour;
        }
        const bool hasTriggerWorldVerdict = best.ray.world == RayDecisionStatus::Clear ||
                                            best.ray.world == RayDecisionStatus::Occluded;
        const bool triggerVisRayDiverge = best.valid && hasTriggerWorldVerdict &&
                                          (best.entitySnapshot.Vis != best.ray.WorldClear());
        Diagnostics::Aim(
            "target.trigger result=%s secondary=%d boneMask=0x%03X entityIndex=%d bone=%d scoreDeg=%.6f hitWindow=%.6f rayPolicy=%s rayActor=%s rayWorld=%s rayAgeMs=%u rayLatencyUs=%u rayRejected=%zu visRayDiverge=%d",
            best.valid ? "hit" : "none",
            secondary ? 1 : 0,
            static_cast<unsigned int>(boneMask),
            best.entityIndex,
            best.boneId,
            best.fovScore,
            best.effectiveHitWindow,
            RayDecisionPolicyName(activeRayBackend),
            RayDecisionStatusName(best.ray.actor),
            RayDecisionStatusName(best.ray.world),
            best.ray.ageMs,
            best.ray.latencyUs,
            rayRejectedCandidates,
            triggerVisRayDiverge ? 1 : 0);
        return best;
    }

    inline TargetCandidate AcquireCurrentAimTarget(bool predit, bool ignoreInvisible = Config::View_aimbotIgnoreInvisible()) {
        const auto frame=consumerFrame?consumerFrame:SnapshotFrame();
        return AcquireTarget(*frame, predit, ignoreInvisible);
    }

    inline Vector3 GetVector3(bool predit = false, bool ignoreInvisible = Config::View_aimbotIgnoreInvisible()) {
        const TargetCandidate candidate = AcquireCurrentAimTarget(predit, ignoreInvisible);
        return candidate.valid ? candidate.aimPoint : Vector3{};
    }

} // namespace OW
