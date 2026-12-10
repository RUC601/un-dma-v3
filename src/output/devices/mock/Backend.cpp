#include "Backend.hpp"

#include "Utils/Diagnostics.hpp"

#include <algorithm>

namespace V2::Output
{
    namespace
    {
        constexpr std::size_t kMaxRecentEvents = 512;

        bool BuildKeyboardState(
            unsigned char modifierMask,
            const std::vector<unsigned char>& usages,
            std::array<bool, 256>& state,
            std::array<unsigned char, 10>& usageSlots)
        {
            state.fill(false);
            usageSlots.fill(0);
            if (usages.size() > usageSlots.size())
                return false;

            for (unsigned int bit = 0; bit < 8; ++bit) {
                if ((modifierMask & (1u << bit)) != 0)
                    state[KEY_LEFTCONTROL + bit] = true;
            }

            std::array<bool, 256> seen{};
            for (std::size_t index = 0; index < usages.size(); ++index) {
                const unsigned char usage = usages[index];
                if (usage < KEY_A || usage >= KEY_LEFTCONTROL || seen[usage])
                    return false;
                seen[usage] = true;
                state[usage] = true;
                usageSlots[index] = usage;
            }
            return true;
        }
    }

    MockHardware MockHardwareMgr;

    MockHardware::~MockHardware()
    {
        (void)Shutdown();
    }

    const char* ToString(MockFaultMode mode)
    {
        switch (mode) {
        case MockFaultMode::None:          return "None";
        case MockFaultMode::OutputTimeout: return "OutputTimeout";
        case MockFaultMode::DropOutput:    return "DropOutput";
        default:                           return "Unknown";
        }
    }

    const char* ToString(MockEventType type)
    {
        switch (type) {
        case MockEventType::Move:            return "move";
        case MockEventType::AutoMove:        return "automove";
        case MockEventType::Button:          return "button";
        case MockEventType::ButtonStateMask: return "button_state_mask";
        case MockEventType::Keyboard:        return "keyboard";
        case MockEventType::MaskMouse:            return "mask_mouse";
        case MockEventType::UnmaskAll:            return "unmask_all";
        case MockEventType::PhysicalMotionStream: return "physical_motion_stream";
        case MockEventType::PhysicalAxisScale:    return "physical_axis_scale";
        default:                                  return "unknown";
        }
    }

    int MockHardware::Initialize()
    {
        std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
        lifecycleState_.store(LifecycleState::Starting, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex_);
        ClearStateLocked(true);
        lifecycleState_.store(LifecycleState::Running, std::memory_order_release);
        Diagnostics::Info("[OUTPUT-MOCK] initialized.");
        Diagnostics::Aim("output.mock init success");
        return success;
    }

    int MockHardware::Shutdown(std::chrono::milliseconds timeout)
    {
        std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
        if (lifecycleState_.load(std::memory_order_acquire) == LifecycleState::Stopped)
            return success;

        lifecycleState_.store(LifecycleState::Stopping, std::memory_order_release);
        const int cleanupStatus = ReleaseAllOutputAndWait(timeout);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ClearStateLocked(false);
        }
        lifecycleState_.store(LifecycleState::Stopped, std::memory_order_release);
        Diagnostics::Info("[OUTPUT-MOCK] shutdown.");
        return cleanupStatus;
    }

    void MockHardware::Reset()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool keepInitialized = initialized_;
        ClearStateLocked(keepInitialized);
        Diagnostics::Info("[OUTPUT-MOCK] state reset.");
        Diagnostics::Aim("output.mock reset initialized=%d", keepInitialized ? 1 : 0);
    }

    bool MockHardware::IsInitialized() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return initialized_;
    }

    MockHardware::LifecycleState MockHardware::GetLifecycleState() const
    {
        return lifecycleState_.load(std::memory_order_acquire);
    }

    void MockHardware::SetFaultMode(MockFaultMode mode)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        faultMode_ = mode;
        Diagnostics::Info("[OUTPUT-MOCK] fault mode set to %s.", ToString(mode));
        Diagnostics::Aim("output.mock fault_mode=%s", ToString(mode));
    }

    MockFaultMode MockHardware::GetFaultMode() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return faultMode_;
    }

    int MockHardware::RecordMove(int x, int y, int runtimeMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        MockEvent event{};
        event.type = runtimeMs > 0 ? MockEventType::AutoMove : MockEventType::Move;
        event.x = x;
        event.y = y;
        event.runtimeMs = runtimeMs;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            event.status = err_net_rx_timeout;
            event.attempted = true;
            PushOutputEventLocked(event);
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        event.status = success;
        PushOutputEventLocked(event);
        return success;
    }

    int MockHardware::RecordButton(int button, bool down)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        const uint32_t buttonMask = MouseMaskForButton(button);
        if (buttonMask == 0)
            return err_net_cmd;

        const uint32_t next = down
            ? (outputMouseButtons_ | buttonMask)
            : (outputMouseButtons_ & ~buttonMask);
        if (next == outputMouseButtons_)
            return success;

        MockEvent event{};
        event.type = MockEventType::Button;
        event.button = button;
        event.down = down;
        event.stateMask = next;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            event.status = err_net_rx_timeout;
            event.attempted = true;
            PushOutputEventLocked(event);
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        outputMouseButtons_ = next;
        event.status = success;
        PushOutputEventLocked(event);
        return success;
    }

    int MockHardware::SetMouseButtonStateMask(uint32_t stateMask, bool force)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        const uint32_t next = stateMask & 0x7u;
        if (!force && next == outputMouseButtons_)
            return success;

        MockEvent event{};
        event.type = MockEventType::ButtonStateMask;
        event.stateMask = next;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            event.status = err_net_rx_timeout;
            event.attempted = true;
            PushOutputEventLocked(event);
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        outputMouseButtons_ = next;
        event.status = success;
        PushOutputEventLocked(event);
        return success;
    }

    int MockHardware::ForceReleaseMouseButton(int button)
    {
        const uint32_t buttonMask = MouseMaskForButton(button);
        if (buttonMask == 0)
            return err_net_cmd;

        uint32_t next = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            next = outputMouseButtons_ & ~buttonMask;
        }
        return SetMouseButtonStateMask(next, true);
    }

    int MockHardware::ForceReleaseMouseButtons()
    {
        return SetMouseButtonStateMask(0x00, true);
    }

    int MockHardware::ReleaseAllOutputAndWait(std::chrono::milliseconds timeout)
    {
        (void)timeout;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_)
            return err_creat_socket;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            MockEvent failed{};
            failed.type = MockEventType::ButtonStateMask;
            failed.stateMask = 0;
            failed.status = err_net_rx_timeout;
            failed.attempted = true;
            PushOutputEventLocked(failed);
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        MockEvent mouseRelease{};
        mouseRelease.type = MockEventType::ButtonStateMask;
        mouseRelease.stateMask = 0;
        outputMouseButtons_ = 0;
        PushOutputEventLocked(mouseRelease);

        for (std::size_t hidCode = 0; hidCode < hidStates_.size(); ++hidCode) {
            if (!hidStates_[hidCode])
                continue;
            hidStates_[hidCode] = false;
            MockEvent keyRelease{};
            keyRelease.type = MockEventType::Keyboard;
            keyRelease.hidCode = static_cast<unsigned char>(hidCode);
            keyRelease.down = false;
            PushOutputEventLocked(keyRelease);
        }
        keyboardModifierMask_ = 0;
        keyboardUsages_.fill(0);

        MockEvent unmask{};
        unmask.type = MockEventType::UnmaskAll;
        maskedButtons_ = 0;
        physicalMotionStreamEnabled_.store(false, std::memory_order_release);
        pendingPhysDx_.store(0, std::memory_order_release);
        pendingPhysDy_.store(0, std::memory_order_release);
        PushOutputEventLocked(unmask);
        return success;
    }

    int MockHardware::MaskMouse(uint32_t mask)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        if (!capabilities_.mouseMask)
            return err_net_cmd;
        if ((mask & kMouseMaskAxesXY) != 0 && !capabilities_.axisMask)
            return err_net_cmd;

        MockEvent event{};
        event.type = MockEventType::MaskMouse;
        event.mask = mask & kMouseMaskAll;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            event.status = err_net_rx_timeout;
            event.attempted = true;
            PushOutputEventLocked(event);
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        maskedButtons_ |= event.mask;
        event.status = success;
        PushOutputEventLocked(event);
        return success;
    }

    int MockHardware::UnmaskAll()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        MockEvent event{};
        event.type = MockEventType::UnmaskAll;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            event.status = err_net_rx_timeout;
            event.attempted = true;
            PushOutputEventLocked(event);
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        maskedButtons_ = 0;
        event.status = success;
        PushOutputEventLocked(event);
        return success;
    }

    int MockHardware::RecordKeyboardReport(
        unsigned char modifierMask,
        const std::vector<unsigned char>& usages)
    {
        return RecordKeyboardReport(
            modifierMask,
            usages,
            modifierMask == 0 && usages.empty()
                ? OutputIntent::SafetyRelease
                : OutputIntent::Normal);
    }

    int MockHardware::RecordKeyboardReport(
        unsigned char modifierMask,
        const std::vector<unsigned char>& usages,
        OutputIntent intent)
    {
        std::array<bool, 256> desiredState{};
        std::array<unsigned char, 10> desiredUsages{};
        if (!BuildKeyboardState(
                modifierMask, usages, desiredState, desiredUsages)) {
            return err_net_cmd;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        if (intent == OutputIntent::SafetyRelease) {
            for (std::size_t index = 0; index < desiredState.size(); ++index) {
                if (desiredState[index] && !hidStates_[index])
                    return err_net_cmd;
            }
        }

        std::vector<MockEvent> changes;
        changes.reserve(hidStates_.size());
        for (std::size_t hidCode = 0; hidCode < hidStates_.size(); ++hidCode) {
            if (hidStates_[hidCode] && !desiredState[hidCode]) {
                MockEvent event{};
                event.type = MockEventType::Keyboard;
                event.hidCode = static_cast<unsigned char>(hidCode);
                event.down = false;
                changes.push_back(event);
            }
        }
        for (std::size_t hidCode = 0; hidCode < hidStates_.size(); ++hidCode) {
            if (!hidStates_[hidCode] && desiredState[hidCode]) {
                MockEvent event{};
                event.type = MockEventType::Keyboard;
                event.hidCode = static_cast<unsigned char>(hidCode);
                event.down = true;
                changes.push_back(event);
            }
        }

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            for (MockEvent& event : changes) {
                event.status = err_net_rx_timeout;
                event.attempted = true;
                PushOutputEventLocked(event);
            }
            return err_net_rx_timeout;
        }

        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        hidStates_ = desiredState;
        keyboardModifierMask_ = modifierMask;
        keyboardUsages_ = desiredUsages;
        for (MockEvent& event : changes) {
            event.status = success;
            PushOutputEventLocked(event);
        }
        return success;
    }

    int MockHardware::RecordKeyboardKey(unsigned char hidCode, bool down)
    {
        const bool isModifier =
            hidCode >= KEY_LEFTCONTROL && hidCode <= KEY_RIGHT_GUI;
        const bool isUsage = hidCode >= KEY_A && hidCode < KEY_LEFTCONTROL;
        if (!isModifier && !isUsage)
            return err_net_cmd;

        if (!down)
            return RecordKeyboardReport(0, {});
        if (isModifier) {
            const auto modifierBit = static_cast<unsigned char>(
                1u << (hidCode - KEY_LEFTCONTROL));
            return RecordKeyboardReport(modifierBit, {});
        }
        return RecordKeyboardReport(0, { hidCode });
    }

    void MockHardware::SetPhysicalMouseButtons(uint32_t buttons) {
        std::lock_guard<std::mutex> lock(mutex_);physicalButtons_=buttons&0x7fu;
    }
    PhysicalInputSnapshot MockHardware::PhysicalInput() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {initialized_,physicalButtons_,initialized_?GetTickCount64():0};
    }

    void MockHardware::SetCapabilities(const MockCapabilityProfile& profile)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        capabilities_ = profile;
        if (!capabilities_.physicalMotionStream) {
            physicalMotionStreamEnabled_.store(false, std::memory_order_release);
            pendingPhysDx_.store(0, std::memory_order_release);
            pendingPhysDy_.store(0, std::memory_order_release);
        }
    }

    MockCapabilityProfile MockHardware::GetCapabilities() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return capabilities_;
    }

    bool MockHardware::SetPhysicalMotionStreamEnabled(bool enabled)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!capabilities_.physicalMotionStream)
            return false;
        if (enabled && (lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running || !initialized_))
            return false;
        pendingPhysDx_.store(0, std::memory_order_release);
        pendingPhysDy_.store(0, std::memory_order_release);
        physicalMotionStreamEnabled_.store(enabled, std::memory_order_release);

        MockEvent event{};
        event.type = MockEventType::PhysicalMotionStream;
        event.streamEnabled = enabled;
        event.status = success;
        PushOutputEventLocked(event);
        return true;
    }

    bool MockHardware::IsPhysicalMotionStreamEnabled() const noexcept
    {
        return physicalMotionStreamEnabled_.load(std::memory_order_acquire);
    }

    void MockHardware::InjectPhysicalMotion(int dx, int dy)
    {
        if (!physicalMotionStreamEnabled_.load(std::memory_order_acquire))
            return;
        if (dx != 0)
            pendingPhysDx_.fetch_add(dx, std::memory_order_acq_rel);
        if (dy != 0)
            pendingPhysDy_.fetch_add(dy, std::memory_order_acq_rel);
    }

    bool MockHardware::DrainPhysicalMotion(int& outDx, int& outDy)
    {
        outDx = 0;
        outDy = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!capabilities_.physicalMotionStream)
                return false;
        }
        outDx = pendingPhysDx_.exchange(0, std::memory_order_acq_rel);
        outDy = pendingPhysDy_.exchange(0, std::memory_order_acq_rel);
        return physicalMotionStreamEnabled_.load(std::memory_order_acquire) ||
            outDx != 0 || outDy != 0;
    }

    int MockHardware::SetPhysicalAxisScale(float withGain, float againstGain,
                                           float dirX, float dirY, int durationMs)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!capabilities_.hardwareAxisScale)
            return err_unsupported;
        if (durationMs > 0 && lifecycleState_.load(std::memory_order_acquire) != LifecycleState::Running)
            return err_queue_stopped;
        if (!initialized_)
            return err_creat_socket;

        MockEvent event{};
        event.type = MockEventType::PhysicalAxisScale;
        event.withGain = withGain;
        event.againstGain = againstGain;
        event.dirX = dirX;
        event.dirY = dirY;
        event.runtimeMs = durationMs;

        if (faultMode_ == MockFaultMode::OutputTimeout) {
            event.status = err_net_rx_timeout;
            event.attempted = true;
            PushOutputEventLocked(event);
            return err_net_rx_timeout;
        }
        if (faultMode_ == MockFaultMode::DropOutput)
            return success;

        event.status = success;
        PushOutputEventLocked(event);
        return success;
    }

    MockHardwareSnapshot MockHardware::Snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        MockHardwareSnapshot snapshot{};
        snapshot.initialized = initialized_;
        snapshot.faultMode = faultMode_;
        snapshot.outputMouseButtons = outputMouseButtons_;
        snapshot.maskedButtons = maskedButtons_;
        snapshot.outputKeyboardKeys = static_cast<std::size_t>(std::count(
            hidStates_.begin(), hidStates_.end(), true));
        snapshot.outputKeyboardModifierMask = keyboardModifierMask_;
        snapshot.outputKeyboardUsages = keyboardUsages_;
        snapshot.totalEvents = totalEvents_;
        snapshot.moveEvents = moveEvents_;
        snapshot.buttonEvents = buttonEvents_;
        snapshot.keyboardEvents = keyboardEvents_;
        snapshot.maskEvents = maskEvents_;
        snapshot.physicalMotionStreamEnabled =
            physicalMotionStreamEnabled_.load(std::memory_order_acquire);
        snapshot.recentEventCount = events_.size();
        return snapshot;
    }

    std::vector<MockEvent> MockHardware::RecentEvents() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return std::vector<MockEvent>(events_.begin(), events_.end());
    }

    uint32_t MockHardware::MouseMaskForButton(int button) const
    {
        switch (button) {
        case 0: return 0x01u;
        case 1: return 0x02u;
        case 2: return 0x04u;
        default: return 0u;
        }
    }

    bool MockHardware::PushOutputEventLocked(MockEvent event)
    {
        event.sequence = ++totalEvents_;
        events_.push_back(event);
        while (events_.size() > kMaxRecentEvents)
            events_.pop_front();

        switch (event.type) {
        case MockEventType::Move:
        case MockEventType::AutoMove:
            ++moveEvents_;
            break;
        case MockEventType::Button:
        case MockEventType::ButtonStateMask:
            ++buttonEvents_;
            break;
        case MockEventType::Keyboard:
            ++keyboardEvents_;
            break;
        case MockEventType::MaskMouse:
        case MockEventType::UnmaskAll:
            ++maskEvents_;
            break;
        default:
            break;
        }

        Diagnostics::Aim("output.mock event seq=%llu type=%s status=%d attempted=%d x=%d y=%d runtimeMs=%d button=%d down=%d stateMask=0x%02X mask=0x%02X hid=0x%02X",
            event.sequence,
            ToString(event.type),
            event.status,
            event.attempted ? 1 : 0,
            event.x,
            event.y,
            event.runtimeMs,
            event.button,
            event.down ? 1 : 0,
            event.stateMask,
            event.mask,
            static_cast<unsigned int>(event.hidCode));
        return true;
    }

    void MockHardware::ClearStateLocked(bool keepInitialized)
    {
        initialized_ = keepInitialized;
        faultMode_ = MockFaultMode::None;
        hidStates_.fill(false);
        keyboardModifierMask_ = 0;
        keyboardUsages_.fill(0);
        outputMouseButtons_ = 0;
        maskedButtons_ = 0;
        physicalButtons_ = 0;
        totalEvents_ = 0;
        moveEvents_ = 0;
        buttonEvents_ = 0;
        keyboardEvents_ = 0;
        maskEvents_ = 0;
        physicalMotionStreamEnabled_.store(false, std::memory_order_release);
        pendingPhysDx_.store(0, std::memory_order_release);
        pendingPhysDy_.store(0, std::memory_order_release);
        events_.clear();
    }
}
