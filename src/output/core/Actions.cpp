#include "output/Actions.hpp"
#include "output/DeviceRegistry.hpp"
#include "output/MicroTickOutputPacer.hpp"
#include "output/devices/kmbox_net/Settings.hpp"
#include "Game/HeroSettings.hpp"
#include "Game/snapshots/SnapshotAccess.hpp"
#include "Utils/Diagnostics.hpp"
#include <atomic>
#include <cstdio>
#include <chrono>
#include <thread>
namespace OW {
    bool DmaKeyToMouseButton(uint32_t key, int& button) {
        switch (key) {
        case 0x1: button = 0; return true;
        case 0x2: button = 1; return true;
        case 0x4: button = 2; return true;
        default: return false;
        }
    }

    int ClampOutputAutomoveRuntimeMs(int moveTimeMs) {
        return std::clamp(moveTimeMs, 0, 20);
    }

    const char* OutputTransportName() {
        return V2::Output::OutputTransportTag(V2::Output::ActiveRuntimeSnapshot().descriptor);
    }

    bool ShouldSuppressOutput(
        const char* action,
        OutputIntent intent) {
        if(intent==OutputIntent::Normal && V2::HostInteraction::paused.load(std::memory_order_acquire))return true;
        if (intent == OutputIntent::Normal &&
            CalibrationBlocksNormalOutput(Config::calibrationInProgress.load(std::memory_order_acquire)))
            return true;
        if (intent == OutputIntent::Normal &&
            !RuntimeOutputSessionEnabled()) {
            static std::atomic_flag sessionLogged = ATOMIC_FLAG_INIT;
            if (!sessionLogged.test_and_set(std::memory_order_relaxed)) {
                Diagnostics::Aim(
                    "output.output suppressed action=%s reason=process_session_closed intent=%s",
                    action ? action : "unknown",
                    ToString(intent));
            }
            return true;
        }
        if (!ShouldSuppressOutputForMenu(Config::OutputSuppressedByMenu(), intent))
            return false;

        static std::atomic_flag logged = ATOMIC_FLAG_INIT;
        if (!logged.test_and_set(std::memory_order_relaxed)) {
            Diagnostics::Aim("output.output suppressed action=%s reason=menu_open intent=%s",
                action ? action : "unknown",
                ToString(intent));
        }
        return true;
    }

    int EnqueueOutputCountMoveForGeneration(
        int countX,
        int countY,
        int automoveRuntimeMs,
        std::uint64_t expectedGeneration,
        std::uint64_t expectedConnectionEpoch) {
        if (ShouldSuppressOutput("mouse_move"))
            return Config::kOutputSuppressedStatus;

        const OutputRuntimeState runtime = CurrentOutputRuntimeState();
        if (!runtime.outputGateOpen || expectedGeneration == 0 ||
            runtime.backendGeneration != expectedGeneration ||
            (expectedConnectionEpoch != 0 &&
             (!ProcessConnection::IsConnected() ||
              ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch))) {
            return err_queue_stopped;
        }
        if (!V2::Output::SupportsTimedMove(V2::Output::ActiveRuntimeSnapshot().descriptor)) automoveRuntimeMs=0;
        return V2::Output::DispatchMouseMoveForGeneration(
            expectedGeneration,
            countX,
            countY,
            automoveRuntimeMs);
    }

    int EnqueueOutputCountMove(
        int countX,
        int countY,
        int automoveRuntimeMs) {
        const OutputRuntimeState runtime = CurrentOutputRuntimeState();
        return EnqueueOutputCountMoveForGeneration(
            countX,
            countY,
            automoveRuntimeMs,
            runtime.backendGeneration);
    }

    RawHumanizedCountMoveResult EnqueueRawHumanizedCountMoveForGeneration(
        int countX,
        int countY,
        std::uint64_t expectedGeneration,
        std::uint64_t expectedConnectionEpoch,
        MouseMoveOwner owner) {
        RawHumanizedCountMoveResult result{};
        if (countX == 0 && countY == 0) {
            result.status = success;
            return result;
        }

        if (!RuntimeMouseMoveOwnership().AllowsMove(owner)) {
            result.status = Config::kOutputSuppressedStatus;
            result.mutedByOwnership = true;
            return result;
        }

        if (ShouldSuppressOutput("mouse_move_raw_1khz", OutputIntent::Normal)) {
            result.status = Config::kOutputSuppressedStatus;
            return result;
        }

        const OutputRuntimeState runtime = CurrentOutputRuntimeState();
        const std::uint64_t targetGeneration =
            expectedGeneration != 0 ? expectedGeneration : runtime.backendGeneration;
        if (!runtime.outputGateOpen ||
            targetGeneration == 0 ||
            runtime.backendGeneration != targetGeneration ||
            !V2::Output::RuntimeController().CanDispatch(targetGeneration) ||
            (expectedConnectionEpoch != 0 &&
             (!ProcessConnection::IsConnected() ||
              ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch))) {
            result.status = err_queue_stopped;
            return result;
        }

        const int clampedX = std::clamp(countX, -32767, 32767);
        const int clampedY = std::clamp(countY, -32767, 32767);

        // Hard-bypass QuantizeMouseMoveCounts, forceNonZero, moveSplit, and Move_Auto
        // (automoveRuntimeMs is unconditionally forced to 0), and prevent UDP coalescing.
        V2::Output::ScopedKmBoxNetNoCoalesce noCoalesceGuard(true);
        const int status = V2::Output::DispatchMouseMoveForGeneration(
            targetGeneration,
            clampedX,
            clampedY,
            /*runtimeMs=*/0);
        result.status = status;
        result.dispatched = (status == success);
        return result;
    }

    int EnqueueRawHumanizedCountMove(
        int countX,
        int countY,
        std::uint64_t expectedGeneration,
        std::uint64_t expectedConnectionEpoch,
        MouseMoveOwner owner) {
        return EnqueueRawHumanizedCountMoveForGeneration(
            countX,
            countY,
            expectedGeneration,
            expectedConnectionEpoch,
            owner).status;
    }

    namespace {
        bool ProductionMicroTickGateOpen(
            std::uint64_t expectedGeneration,
            std::uint64_t expectedConnectionEpoch) {
            if (ShouldSuppressOutput("mouse_move_raw_1khz", OutputIntent::Normal))
                return false;
            const OutputRuntimeState runtime = CurrentOutputRuntimeState();
            const std::uint64_t targetGeneration =
                expectedGeneration != 0 ? expectedGeneration : runtime.backendGeneration;
            if (!runtime.outputGateOpen ||
                targetGeneration == 0 ||
                runtime.backendGeneration != targetGeneration ||
                !V2::Output::RuntimeController().CanDispatch(targetGeneration)) {
                return false;
            }
            if (expectedConnectionEpoch != 0 &&
                (!ProcessConnection::IsConnected() ||
                 ProcessConnection::ConnectionEpoch() != expectedConnectionEpoch)) {
                return false;
            }
            return true;
        }

        int ProductionMicroTickDispatchRawCount(
            int countX,
            int countY,
            std::uint64_t expectedGeneration,
            std::uint64_t expectedConnectionEpoch,
            MouseMoveOwner owner) {
            return EnqueueRawHumanizedCountMove(
                countX,
                countY,
                expectedGeneration,
                expectedConnectionEpoch,
                owner);
        }

        bool ProductionMicroTickReadCountsPerRadian(
            float& outYawCountsPerRad,
            float& outPitchCountsPerRad) {
            const auto conversion = Config::ReadOutputConversionSnapshot();
            if (!std::isfinite(conversion.yawCountsPerRadian) || conversion.yawCountsPerRadian <= 0.0f)
                return false;
            const float pitchScale = std::clamp(Config::View_aimbotPitchScale(), 0.1f, 3.0f);
            outYawCountsPerRad = conversion.yawCountsPerRadian;
            outPitchCountsPerRad =
                (std::isfinite(conversion.pitchCountsPerRadian) && conversion.pitchCountsPerRadian > 0.0f
                    ? conversion.pitchCountsPerRadian
                    : conversion.yawCountsPerRadian) * pitchScale;
            return true;
        }

        struct InstallMicroTickProductionHooks {
            InstallMicroTickProductionHooks() {
                SetMicroTickProductionHooks({
                    &ProductionMicroTickGateOpen,
                    &ProductionMicroTickDispatchRawCount,
                    &ProductionMicroTickReadCountsPerRadian
                });
            }
        };

        InstallMicroTickProductionHooks g_installMicroTickProductionHooks;
    }

    MouseMoveQuantizationState& DefaultMouseMoveQuantizationState() {
        thread_local MouseMoveQuantizationState state{};
        return state;
    }

    MouseMoveQuantizationResult SendMouseMove(
        const Vector3& delta,
        int moveTimeMs,
        const MouseMoveQuantizationOptions& quantization) {
        MouseMoveQuantizationResult result{};
        const std::uint64_t connectionEpoch =
            ProcessConnection::ConnectionEpoch();
        const OutputRuntimeState outputRuntime =
            CurrentOutputRuntimeState();
        if (connectionEpoch == 0 || !ProcessConnection::IsConnected() ||
            !outputRuntime.outputGateOpen ||
            outputRuntime.backendGeneration == 0) {
            Diagnostics::Aim(
                "mouse.move early_return reason=stale_or_unavailable_output_session connectionEpoch=%llu generation=%llu gate=%d",
                static_cast<unsigned long long>(connectionEpoch),
                static_cast<unsigned long long>(outputRuntime.backendGeneration),
                outputRuntime.outputGateOpen ? 1 : 0);
            return result;
        }
        if (moveTimeMs < 0) moveTimeMs = Config::outputInputDelayMs;
        const int automoveRuntimeMs = ClampOutputAutomoveRuntimeMs(moveTimeMs);
        Diagnostics::Aim("mouse.move request delta_rad=(%.9f,%.9f,%.9f) moveTimeMs=%d automoveRuntimeMs=%d enabled=%d deviceType=%d",
            delta.X,
            delta.Y,
            delta.Z,
            moveTimeMs,
            automoveRuntimeMs,
            Config::outputEnabled ? 1 : 0,
            Config::outputDeviceType);
        const V2::Output::OutputRuntimeAppliedState applied = V2::Output::RuntimeController().Applied();
        if (applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None ||
            !V2::Output::RuntimeController().CanDispatch(applied.generation)) {
            static std::atomic_flag once = ATOMIC_FLAG_INIT;
            if (!once.test_and_set(std::memory_order_relaxed)) {
                std::printf("[OUTPUT] SendMouseMove called without an active Output runtime!\n");
            }
            Diagnostics::Aim("mouse.move early_return reason=no_active_runtime lastError=%d",
                V2::Output::RuntimeController().LastError());
            return result;
        }
        if (ShouldSuppressOutput("mouse_move")) {
            Diagnostics::Aim("mouse.move early_return reason=menu_open_suppressed");
            return result;
        }

        {
            const auto conversion = Config::ReadOutputConversionSnapshot();
            const float baseCountsPerRadian = conversion.baseYaw;
            const float syncScale = conversion.sensitivityScale;
            float sensitivity = conversion.yawCountsPerRadian;
            float pitchSensitivity = conversion.pitchCountsPerRadian;

            if (!std::isfinite(sensitivity) || sensitivity <= 0.0f) {
                Diagnostics::Aim("mouse.convert warning invalid_counts_per_rad computed=%.9f fallback=%.9f autoScale=%d gameSens=%.9f effectiveGameSens=%.9f refSens=%.9f pitchCountsPerRad=%.9f",
                    sensitivity,
                    baseCountsPerRadian,
                    conversion.autoScaleByGameSensitivity ? 1 : 0,
                    conversion.manualGameSensitivity,
                    conversion.effectiveGameSensitivity,
                    conversion.referenceGameSensitivity,
                    pitchSensitivity);
                sensitivity = baseCountsPerRadian;
                pitchSensitivity = sensitivity;
            }

            static std::atomic<int> calls{0};
            MouseMoveQuantizationState& quantizationState = quantization.state
                ? *quantization.state
                : DefaultMouseMoveQuantizationState();

            // delta.X = pitch (vertical), delta.Y = yaw (horizontal).
            // Positive KMBox X drives the measured yaw negative, so yaw correction is inverted here.
            float scaledYaw   = -delta.Y * sensitivity;         // yaw -> horizontal X
            const float pitchScale = std::clamp(Config::View_aimbotPitchScale(), 0.1f, 3.0f);
            float scaledPitch = delta.X * pitchSensitivity * pitchScale; // pitch -> vertical Y
            const char* conversionModel = "angle-radians";
            if (quantization.conversionModel == MouseMoveConversionModel::PurePixels) {
                Vector2 pixelCounts{};
                if (ConvertPurePixelErrorToCounts(
                        quantization.screenErrorPixels,
                        quantization.pureCountsPerPixel,
                        conversion.effectiveGameSensitivity,
                        pixelCounts)) {
                    scaledYaw = pixelCounts.X;
                    scaledPitch = pixelCounts.Y * pitchScale;
                    conversionModel = "pure-pixels";
                } else {
                    Diagnostics::Aim("mouse.convert pure_pixels_invalid_input fallback=angle-radians screen=(%.3f,%.3f) countsPerPixel=(%.6f,%.6f) effectiveSens=%.6f",
                        quantization.screenErrorPixels.X,
                        quantization.screenErrorPixels.Y,
                        quantization.pureCountsPerPixel.X,
                        quantization.pureCountsPerPixel.Y,
                        conversion.effectiveGameSensitivity);
                }
            }
            const float fallbackScaledYaw =
                -quantization.fallbackDirectionDelta.Y * sensitivity;
            const float fallbackScaledPitch =
                quantization.fallbackDirectionDelta.X * pitchSensitivity * pitchScale;
            const float accumBeforeX = quantizationState.residualX;
            const float accumBeforeY = quantizationState.residualY;
            result = QuantizeMouseMoveCounts(
                scaledYaw,
                scaledPitch,
                fallbackScaledYaw,
                fallbackScaledPitch,
                quantizationState,
                quantization.forceNonZero);
            const int countX = result.countX;
            const int countY = result.countY;

            const int callCount = calls.fetch_add(1, std::memory_order_relaxed) + 1;
            Diagnostics::Aim("mouse.convert call=%d model=%s delta_rad_pitch=%.9f delta_rad_yaw=%.9f baseCountsPerRad=%.6f yawCountsPerRad=%.6f pitchCountsPerRad=%.6f autoScale=%d syncScale=%.6f pitchScale=%.6f scaled_counts=(yaw=%.9f,pitch=%.9f) fallback_counts=(yaw=%.9f,pitch=%.9f) accum_before=(%.9f,%.9f) counts=(%d,%d) accum_after=(%.9f,%.9f) forced_min_step=%d",
                callCount,
                conversionModel,
                delta.X,
                delta.Y,
                baseCountsPerRadian,
                sensitivity,
                pitchSensitivity,
                Config::autoScaleByGameSensitivity ? 1 : 0,
                syncScale,
                pitchScale,
                scaledYaw,
                scaledPitch,
                fallbackScaledYaw,
                fallbackScaledPitch,
                accumBeforeX,
                accumBeforeY,
                countX,
                countY,
                quantizationState.residualX,
                quantizationState.residualY,
                result.forcedMinimumStep ? 1 : 0);
            if (Config::aimVerboseLog &&
                (callCount <= 50 || countX != 0 || countY != 0)) {
                std::printf("[OUTPUT] #%d pitch=%.6f yaw=%.6f yawCountsPerRad=%.1f pitchCountsPerRad=%.1f counts=(%d,%d) accum=(%.3f,%.3f)\n",
                    callCount, delta.X, delta.Y, sensitivity, pitchSensitivity,
                    countX, countY,
                    quantizationState.residualX,
                    quantizationState.residualY);
            }

            if (countX == 0 && countY == 0) {
                Diagnostics::Aim("mouse.move early_return reason=zero_counts scaled=(yaw_%.9f,pitch_%.9f) accum_after=(%.9f,%.9f) forced_min_step=%d note=%s",
                    scaledYaw,
                    scaledPitch,
                    quantizationState.residualX,
                    quantizationState.residualY,
                    result.forcedMinimumStep ? 1 : 0,
                    quantization.forceNonZero
                        ? "magnetic_no_valid_direction"
                        : "integer_truncation_waiting_for_accumulator");
                return result;
            }

            if (result.forcedMinimumStep) {
                static std::atomic<DWORD> lastForcedMinimumStepLogTick{0};
                const DWORD now = GetTickCount();
                if (Config::aimVerboseLog ||
                    lastForcedMinimumStepLogTick == 0 ||
                    now - lastForcedMinimumStepLogTick >= 250) {
                    Diagnostics::Aim("mouse.move magnetic_quantize forced_min_step=1 counts=(%d,%d) raw_delta=(%.9f,%.9f) residual=(%.9f,%.9f)",
                        countX,
                        countY,
                        quantization.fallbackDirectionDelta.X,
                        quantization.fallbackDirectionDelta.Y,
                        quantizationState.residualX,
                        quantizationState.residualY);
                    lastForcedMinimumStepLogTick = now;
                }
            }

            // ---- Micro-split mouse movement ----
            const int splitBehavior = Config::ClampAimBehaviorIndex(Config::View_aimBehavior());
            const bool splitConfigured = Config::AimBehaviorMoveSplitEnabled(splitBehavior);
            // The device reports whether it needs caller-side movement splitting.
            // Transports that pace and coalesce movement own their scheduling.
            const bool splitEnabled = splitConfigured &&
                V2::Output::CapabilitiesFor(applied.descriptor).callerMoveSplit;
            const int maxCounts = Config::AimBehaviorMoveSplitMaxPixels(splitBehavior);
            const int delayUs = Config::AimBehaviorMoveSplitDelayUs(splitBehavior);
            const int absX = std::abs(countX);
            const int absY = std::abs(countY);
            const int maxComponent = (std::max)(absX, absY);
            const int steps = splitEnabled
                ? (std::max)(1, (maxComponent + maxCounts - 1) / maxCounts)
                : 1;

            if (steps <= 1) {
                const int status = EnqueueOutputCountMoveForGeneration(
                    countX,
                    countY,
                    automoveRuntimeMs,
                    outputRuntime.backendGeneration,
                    connectionEpoch);
                result.status = status;
                result.dispatched = status == success;
                Diagnostics::Aim("mouse.enqueue transport=%s command=%s counts=(%d,%d) runtimeMs=%d behavior=%d splitConfigured=%d splitApplied=%d status=%d",
                    OutputTransportName(),
                    automoveRuntimeMs > 0 ? "automove" : "move",
                    countX,
                    countY,
                    automoveRuntimeMs,
                    splitBehavior,
                    splitConfigured ? 1 : 0,
                    splitEnabled ? 1 : 0,
                    status);
                OutputMotionTelemetry::RecordMouseMove(
                    delta,
                    countX,
                    countY,
                    automoveRuntimeMs,
                    status,
                    false,
                    1);
            } else {
                // Split into micro-movements
                Diagnostics::Aim("mouse.move.split total_counts=(%d,%d) steps=%d max_counts_per_step=%d delay_us=%d runtimeMs=%d command=%s behavior=%d",
                    countX,
                    countY,
                    steps,
                    maxCounts,
                    delayUs,
                    automoveRuntimeMs,
                    automoveRuntimeMs > 0 ? "automove" : "move",
                    splitBehavior);
                int remainingX = countX;
                int remainingY = countY;
                int lastStatus = 0;
                int completedSteps = 0;
                for (int i = 0; i < steps; i++) {
                    const int curX = remainingX / (steps - i);
                    const int curY = remainingY / (steps - i);
                    remainingX -= curX;
                    remainingY -= curY;

                    const int status = EnqueueOutputCountMoveForGeneration(
                        curX,
                        curY,
                        automoveRuntimeMs,
                        outputRuntime.backendGeneration,
                        connectionEpoch);
                    lastStatus = status;
                    Diagnostics::Aim("mouse.enqueue.split transport=%s command=%s step=%d/%d cur=(%d,%d) runtimeMs=%d status=%d",
                        OutputTransportName(),
                        automoveRuntimeMs > 0 ? "automove" : "move",
                        i + 1,
                        steps,
                        curX,
                        curY,
                        automoveRuntimeMs,
                        status);

                    if (status != success) {
                        Diagnostics::Aim(
                            "mouse.move.split_abort step=%d/%d status=%d expectedGeneration=%llu connectionEpoch=%llu",
                            i + 1,
                            steps,
                            status,
                            static_cast<unsigned long long>(
                                outputRuntime.backendGeneration),
                            static_cast<unsigned long long>(connectionEpoch));
                        break;
                    }
                    ++completedSteps;

                    if (i < steps - 1 && delayUs > 0) {
                        std::this_thread::sleep_for(std::chrono::microseconds(delayUs));
                    }
                }
                Diagnostics::Aim("mouse.move.split_complete steps=%d total=(%d,%d)",
                    completedSteps, countX, countY);
                OutputMotionTelemetry::RecordMouseMove(
                    delta,
                    countX,
                    countY,
                    automoveRuntimeMs,
                    lastStatus,
                    true,
                    completedSteps);
                result.status = lastStatus;
                result.dispatched = completedSteps > 0;
            }
            return result;
        }
    }

    void SendMouseMove(const Vector3& delta, int moveTimeMs) {
        MouseMoveQuantizationOptions quantization{};
        quantization.state = &DefaultMouseMoveQuantizationState();
        (void)SendMouseMove(delta, moveTimeMs, quantization);
    }

    void SendMouseMove(float deltaX, float deltaY, int moveTimeMs) {
        SendMouseMove(Vector3(deltaX, deltaY, 0.0f), moveTimeMs);
    }

    bool ActionOutputSucceeded(ActionOutputStatus status) {
        return status == ActionOutputStatus::Sent;
    }

    ActionOutputStatus UnavailableActionOutputStatus() {
        return V2::Output::RuntimeController().Desired().backend == V2::Output::OutputRuntimeBackend::None
            ? ActionOutputStatus::Disabled
            : ActionOutputStatus::TransportError;
    }

    std::string DefaultMouseButtonOwnerKey(OutputOwnerSource ownerSource, int button) {
        return "target.mouse." +
            std::to_string(static_cast<unsigned int>(ownerSource)) + "." +
            std::to_string(button);
    }

    const char* GameActionOwnerKey(GameAction action) {
        switch (action) {
        case GameAction::PrimaryFire:   return "game_action.primary_fire";
        case GameAction::SecondaryFire: return "game_action.secondary_fire";
        case GameAction::MiddleMouse:   return "game_action.middle_mouse";
        case GameAction::Ability1:      return "game_action.ability1";
        case GameAction::Ability2:      return "game_action.ability2";
        case GameAction::Ultimate:      return "game_action.ultimate";
        case GameAction::Melee:         return "game_action.melee";
        case GameAction::MoveForward:   return "game_action.move_forward";
        default:                        return nullptr;
        }
    }

    ActionOutputStatus SetOwnedOutputControl(
        const std::string& ownerKey,
        OutputOwnerSource ownerSource,
        OutputControl control,
        bool down,
        const char* outputName,
        bool requireKeyboardOutput,
        OutputUnownedControlCallback ownerlessRelease,
        std::uint64_t expectedGeneration,
        bool requireNewPress) {
        if(control.kind==OutputControlKind::MouseButton&&control.code>4)return ActionOutputStatus::UnsupportedTransport;
        const V2::Output::OutputRuntimeAppliedState applied = V2::Output::RuntimeController().Applied();
        if (applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None ||
            !V2::Output::RuntimeController().CanDispatch(applied.generation) ||
            (expectedGeneration != 0 &&
             applied.generation != expectedGeneration)) {
            return UnavailableActionOutputStatus();
        }
        const OutputIntent intent = OutputIntentForState(down);
        if (ShouldSuppressOutput(outputName, intent))
            return ActionOutputStatus::Suppressed;
        if (requireKeyboardOutput &&
            !V2::Output::SupportsKeyboardOutput(applied.descriptor)) {
            return ActionOutputStatus::UnsupportedTransport;
        }

        OutputScheduler& scheduler = RuntimeOutputScheduler();
        if (expectedGeneration != 0 && down &&
            !scheduler.SynchronizeRuntime(
                { expectedGeneration, true })) {
            return ActionOutputStatus::TransportError;
        }
        bool accepted = false;
        if (expectedGeneration != 0) {
            accepted = !down && ownerlessRelease
                ? scheduler.ReleaseManualControlOrExecuteIfUnownedForGeneration(
                    ownerKey,
                    ownerSource,
                    control,
                    expectedGeneration,
                    std::move(ownerlessRelease))
                : scheduler.SetManualControlsForGeneration(
                    ownerKey,
                    ownerSource,
                    down
                        ? std::vector<OutputControl>{ control }
                        : std::vector<OutputControl>{},
                    expectedGeneration,
                    requireNewPress && down);
        } else {
            accepted = !down && ownerlessRelease
                ? scheduler.ReleaseManualControlOrExecuteIfUnowned(
                    ownerKey,
                    ownerSource,
                    control,
                    std::move(ownerlessRelease))
                : scheduler.SetManualControl(
                    ownerKey,
                    ownerSource,
                    control,
                    down);
        }
        return accepted
            ? ActionOutputStatus::Sent
            : ActionOutputStatus::TransportError;
    }

    ActionOutputStatus SendMouseButtonActionState(
        int button,
        bool down,
        OutputOwnerSource ownerSource,
        const char* ownerKey,
        std::uint64_t expectedGeneration,
        bool requireNewPress) {
        if (button < 0 || button > 2)
            return ActionOutputStatus::InvalidAction;

        if (Config::outputDebugLog) {
            std::printf("[OUTPUT] mouse.button button=%d down=%d transport=%s generation=%llu\n",
                button,
                down ? 1 : 0,
                OutputTransportName(),
                static_cast<unsigned long long>(
                    V2::Output::RuntimeController().Applied().generation));
        }

        const std::string resolvedOwnerKey = ownerKey && *ownerKey
            ? std::string(ownerKey)
            : DefaultMouseButtonOwnerKey(ownerSource, button);
        const auto action=button==0?V2::HeroSettings::Action::Primary:button==1?V2::HeroSettings::Action::Secondary:V2::HeroSettings::Action::Middle;
        const int vk=V2::HeroSettings::Key(SnapshotLocalEntity().HeroID,action);
        const int mappedButton=vk==1?0:vk==2?1:vk==4?2:vk==5?3:vk==6?4:-1;
        const auto hid=V2::HeroSettings::HidUsage(vk);
        if(mappedButton<0&&!hid)return ActionOutputStatus::InvalidAction;
        const auto generation=expectedGeneration?expectedGeneration:V2::Output::ActiveRuntimeSnapshot().generation;
        return SetOwnedOutputControl(resolvedOwnerKey,ownerSource,
            {mappedButton>=0?OutputControlKind::MouseButton:hid>=0xE0?OutputControlKind::KeyboardModifier:OutputControlKind::KeyboardUsage,
             static_cast<std::uint16_t>(mappedButton>=0?mappedButton:hid)},
            down,"hero_action",mappedButton<0,{},generation,requireNewPress);
    }

    ActionOutputStatus ReleaseMouseButtonActionStateOrPhysicalFallback(
        int button,
        OutputOwnerSource ownerSource,
        const char* ownerKey,
        std::uint64_t expectedGeneration,
        bool* physicalFallbackReleased) {
        if (button < 0 || button > 2)
            return ActionOutputStatus::InvalidAction;
        if (physicalFallbackReleased)
            *physicalFallbackReleased = false;

        const std::string resolvedOwnerKey = ownerKey && *ownerKey
            ? std::string(ownerKey)
            : DefaultMouseButtonOwnerKey(ownerSource, button);
        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::RuntimeController().Applied();
        if (expectedGeneration == 0 ||
            applied.generation != expectedGeneration ||
            applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None ||
            !V2::Output::RuntimeController().CanDispatch(applied.generation)) {
            return UnavailableActionOutputStatus();
        }
        if (ShouldSuppressOutput(
                "mouse_button",
                OutputIntent::SafetyRelease)) {
            return ActionOutputStatus::Suppressed;
        }

        const int vk=V2::HeroSettings::Key(SnapshotLocalEntity().HeroID,button==0?V2::HeroSettings::Action::Primary:button==1?V2::HeroSettings::Action::Secondary:V2::HeroSettings::Action::Middle);
        const int mappedButton=vk==1?0:vk==2?1:vk==4?2:vk==5?3:vk==6?4:-1;
        const auto hid=V2::HeroSettings::HidUsage(vk);
        if(mappedButton<0&&!hid)return ActionOutputStatus::InvalidAction;
        const OutputControl mappedControl{mappedButton>=0?OutputControlKind::MouseButton:hid>=0xE0?OutputControlKind::KeyboardModifier:OutputControlKind::KeyboardUsage,static_cast<std::uint16_t>(mappedButton>=0?mappedButton:hid)};
        const bool accepted = RuntimeOutputScheduler()
            .ReleaseManualControlOrExecuteIfUnownedForGeneration(
            resolvedOwnerKey,
            ownerSource,
            mappedControl,
            expectedGeneration,
            [mappedButton, physicalFallbackReleased](
                std::uint64_t backendGeneration) {
                // Transport has no isolated physical-key release. Never emit an all-key-up report.
                if(mappedButton<0)return false;
                const bool released =
                    V2::Output::DispatchForceReleaseMouseButtonForGeneration(
                        backendGeneration,
                        mappedButton) == success;
                if (physicalFallbackReleased)
                    *physicalFallbackReleased = released;
                return released;
            });
        return accepted
            ? ActionOutputStatus::Sent
            : ActionOutputStatus::TransportError;
    }

    ActionOutputStatus ReleaseMouseButtonActionStateForGeneration(
        int button,
        OutputOwnerSource ownerSource,
        const char* ownerKey,
        std::uint64_t expectedGeneration) {
        if (button < 0 || button > 2)
            return ActionOutputStatus::InvalidAction;

        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::RuntimeController().Applied();
        if (expectedGeneration == 0 ||
            applied.generation != expectedGeneration ||
            applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None ||
            !V2::Output::RuntimeController().CanDispatch(applied.generation)) {
            return UnavailableActionOutputStatus();
        }
        if (ShouldSuppressOutput(
                "mouse_button",
                OutputIntent::SafetyRelease)) {
            return ActionOutputStatus::Suppressed;
        }

        const std::string resolvedOwnerKey = ownerKey && *ownerKey
            ? std::string(ownerKey)
            : DefaultMouseButtonOwnerKey(ownerSource, button);
        const int vk=V2::HeroSettings::Key(SnapshotLocalEntity().HeroID,button==0?V2::HeroSettings::Action::Primary:button==1?V2::HeroSettings::Action::Secondary:V2::HeroSettings::Action::Middle);
        const int mappedButton=vk==1?0:vk==2?1:vk==4?2:vk==5?3:vk==6?4:-1;
        const auto hid=V2::HeroSettings::HidUsage(vk);
        if(mappedButton<0&&!hid)return ActionOutputStatus::InvalidAction;
        const OutputControl mappedControl{mappedButton>=0?OutputControlKind::MouseButton:hid>=0xE0?OutputControlKind::KeyboardModifier:OutputControlKind::KeyboardUsage,static_cast<std::uint16_t>(mappedButton>=0?mappedButton:hid)};
        const bool accepted = RuntimeOutputScheduler()
            .ReleaseManualControlOrExecuteIfUnownedForGeneration(
            resolvedOwnerKey,
            ownerSource,
            mappedControl,
            expectedGeneration,
            [](std::uint64_t) { return true; });
        return accepted
            ? ActionOutputStatus::Sent
            : ActionOutputStatus::TransportError;
    }

    void SendMouseButton(
        int button,
        bool down,
        OutputOwnerSource ownerSource,
        const char* ownerKey) {
        (void)SendMouseButtonActionState(button, down, ownerSource, ownerKey);
    }

    static int MappedActionVk(GameAction action) {
        using A=V2::HeroSettings::Action;
        A mapped;
        switch(action) {
        case GameAction::PrimaryFire:mapped=A::Primary;break;
        case GameAction::SecondaryFire:mapped=A::Secondary;break;
        case GameAction::MiddleMouse:mapped=A::Middle;break;
        case GameAction::Ability1:mapped=A::Ability1;break;
        case GameAction::Ability2:mapped=A::Ability2;break;
        case GameAction::Ultimate:mapped=A::Ultimate;break;
        case GameAction::Melee:mapped=A::Melee;break;
        case GameAction::MoveForward:mapped=A::Forward;break;
        default:return 0;
        }
        return V2::HeroSettings::Key(SnapshotLocalEntity().HeroID,mapped);
    }
    unsigned char GameActionKeyboardHid(GameAction action) {return V2::HeroSettings::HidUsage(MappedActionVk(action));}

    ActionOutputStatus SetActionStateForGeneration(
        GameAction action,
        bool down,
        std::uint64_t expectedGeneration) {
        const char* ownerKey = GameActionOwnerKey(action);
        if (!ownerKey)
            return ActionOutputStatus::InvalidAction;

        const int vk=MappedActionVk(action);
        int button=-1;
        if(vk==VK_LBUTTON)button=0;else if(vk==VK_RBUTTON)button=1;else if(vk==VK_MBUTTON)button=2;
        else if(vk==VK_XBUTTON1)button=3;else if(vk==VK_XBUTTON2)button=4;
        const unsigned char hid=V2::HeroSettings::HidUsage(vk);
        if(button<0&&!hid)return ActionOutputStatus::InvalidAction;
        const auto generation=expectedGeneration?expectedGeneration:V2::Output::ActiveRuntimeSnapshot().generation;
        return SetOwnedOutputControl(ownerKey,OutputOwnerSource::GameAction,
            {button>=0?OutputControlKind::MouseButton:hid>=0xE0?OutputControlKind::KeyboardModifier:OutputControlKind::KeyboardUsage,
             static_cast<std::uint16_t>(button>=0?button:hid)},down,button>=0?"mouse_button":"keyboard",button<0,{},generation);
    }

    ActionOutputStatus SetActionState(GameAction action, bool down) {
        return SetActionStateForGeneration(action, down, 0);
    }

    ActionOutputStatus PulseAction(GameAction action, DWORD durationMs) {
        const std::uint64_t operationGeneration =
            V2::Output::ActiveRuntimeSnapshot().generation;
        const ActionOutputStatus pressStatus = SetActionStateForGeneration(
            action,
            true,
            operationGeneration);
        if (!ActionOutputSucceeded(pressStatus))
            return pressStatus;

        Sleep(durationMs);
        return SetActionStateForGeneration(
            action,
            false,
            operationGeneration);
    }

    ActionOutputStatus ScheduleActionPulse(GameAction action, DWORD durationMs) {
        const char* ownerKey = GameActionOwnerKey(action);
        if (!ownerKey)
            return ActionOutputStatus::InvalidAction;

        const int vk = MappedActionVk(action);
        int button = -1;
        if (vk == VK_LBUTTON) button = 0;
        else if (vk == VK_RBUTTON) button = 1;
        else if (vk == VK_MBUTTON) button = 2;
        else if (vk == VK_XBUTTON1) button = 3;
        else if (vk == VK_XBUTTON2) button = 4;
        const unsigned char hid = V2::HeroSettings::HidUsage(vk);
        if (button < 0 && !hid)
            return ActionOutputStatus::InvalidAction;

        const OutputControl control{
            button >= 0
                ? OutputControlKind::MouseButton
                : (hid >= 0xE0 ? OutputControlKind::KeyboardModifier : OutputControlKind::KeyboardUsage),
            static_cast<std::uint16_t>(button >= 0 ? button : hid)
        };
        if (control.kind == OutputControlKind::MouseButton && control.code > 4)
            return ActionOutputStatus::UnsupportedTransport;

        const V2::Output::OutputRuntimeAppliedState applied =
            V2::Output::RuntimeController().Applied();
        if (applied.descriptor.backend == V2::Output::OutputRuntimeBackend::None ||
            !V2::Output::RuntimeController().CanDispatch(applied.generation) ||
            applied.generation == 0) {
            return UnavailableActionOutputStatus();
        }
        const bool requireKeyboard = button < 0;
        if (ShouldSuppressOutput(requireKeyboard ? "keyboard" : "mouse_button", OutputIntent::Normal))
            return ActionOutputStatus::Suppressed;
        if (requireKeyboard && !V2::Output::SupportsKeyboardOutput(applied.descriptor))
            return ActionOutputStatus::UnsupportedTransport;

        OutputScheduler& scheduler = RuntimeOutputScheduler();
        if (!scheduler.SynchronizeRuntime({ applied.generation, true }))
            return ActionOutputStatus::TransportError;

        const DWORD boundedDurationMs = (std::max)(DWORD{ 1 }, durationMs);
        return scheduler.ScheduleTimedHold(
                   ownerKey,
                   OutputOwnerSource::GameAction,
                   { control },
                   std::chrono::milliseconds(boundedDurationMs))
            ? ActionOutputStatus::Sent
            : ActionOutputStatus::TransportError;
    }

    void ForceReleaseMouseButtons() {
        if (ShouldSuppressOutput(
                "force_release_buttons", OutputIntent::SafetyRelease))
            return;
        (void)V2::Output::DispatchForceReleaseMouseButtons();
    }

    void ForceReleaseMouseButton(int button) {
        if (ShouldSuppressOutput(
                "force_release_button", OutputIntent::SafetyRelease))
            return;
        (void)V2::Output::DispatchForceReleaseMouseButton(button);
    }

    bool SendMouseButtonStateMask(uint32_t stateMask, bool force) {
        if (ShouldSuppressOutput("mouse_button_state"))
            return false;
        return V2::Output::DispatchMouseButtonStateMask(stateMask & 0x1Fu, force) == success;
    }

    bool MaskPhysicalMouseButtons(uint32_t mask) {
        if (ShouldSuppressOutput("mouse_mask"))
            return false;
        return V2::Output::DispatchMouseMask(mask & 0x7Fu) == success;
    }

    bool UnmaskPhysicalMouseButtons() {
        if (ShouldSuppressOutput(
                "mouse_unmask", OutputIntent::SafetyRelease))
            return false;
        return V2::Output::DispatchMouseUnmask() == success;
    }
}
