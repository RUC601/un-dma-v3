#pragma once
#include "output/protocols/KmTextSession.hpp"
#include <cstddef>
#include <cstdint>

class Transport1kHzSelfTestAccess;

namespace V2::Output {

class FerrumSession final : public KmTextSession {
    bool buttonPollPending = false;
    bool buttonPollNeedsSync = false;
    uint64_t buttonPollStartedMs = 0;
    uint64_t nextButtonPollMs = 0;
    size_t buttonPollIndex = 0;
    uint8_t buttonPollBits = 0;
    mutable std::atomic<uint64_t> lastMouseMoveMs{ 0 };
    uint64_t lastBurstAfterWriteMs = 0;
    uint64_t burstPollSuppressStartMs = 0;
    std::atomic<bool> physicalMotionStreamActive_{ false };
    std::atomic<int> pendingPhysDx_{ 0 };
    std::atomic<int> pendingPhysDy_{ 0 };

    bool Identity(std::string_view response) const override;
    const char* IdentityTag() const override { return "Ferrum"; }
    const char* CapabilitySource() const override { return "runtime-version-and-mouse-presence"; }
    bool DrainTextPollForIdentity() const override { return buttonPollNeedsSync; }
    void OnAxesLine(std::string_view line) override;
    bool ConfirmMousePresence(SerialChannel& channel);
    bool ReadButtonReplies(SerialChannel& channel);
    void RejectButtonPoll();
public:
    friend class ::OutputProtocolSelfTestAccess;
    friend class ::Transport1kHzSelfTestAccess;
    FerrumSession();
    void Reset() override;
    bool OnConnected(SerialChannel& channel) override;
    bool AfterWrite(SerialChannel& channel) override;
    bool Poll(SerialChannel& channel, bool running) override;
    bool Heartbeat(SerialChannel& channel, bool suppressed) override;
    bool SupportsAxisMask() const override { return maskReady.load(std::memory_order_acquire); }
    bool SupportsPhysicalMotionStream() const override { return maskReady.load(std::memory_order_acquire); }
    bool IsPhysicalMotionStreamActive() const override { return physicalMotionStreamActive_.load(std::memory_order_acquire); }
    bool EncodeMove(int x, int y, int duration, std::string& command) const override;
    std::string EncodeMask(int button, bool enabled) const override;
    std::string EncodeAxisMask(int axis, bool enabled) const override;
    std::string EncodePhysicalMotionStream(bool enabled) const override;
    void OnPhysicalMotionStreamChanged(bool enabled) override;
    bool DrainPhysicalMotion(int& outDx, int& outDy) override;
    int FlushInterval(OutputCommandType type) const override;
    bool IsBurstPollSuppressed(uint64_t nowMs) const noexcept;
};

}
