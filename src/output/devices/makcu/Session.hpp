#pragma once
#include "output/protocols/KmTextSession.hpp"
#include "Protocol.hpp"
#include <optional>

namespace V2::Output {

class MakcuSession final : public KmTextSession {
    std::optional<uint8_t> makcuPhysicalReply;
    std::optional<uint32_t> makcuFirmwareVersion;
    bool makcuBinaryMonitor = false;
    bool makcuTextNeedsSync = false;
    uint64_t makcuBinaryPollStartedMs = 0;
    uint64_t makcuNextButtonPollMs = 0;
    mutable std::atomic<uint64_t> lastMouseMoveMs{ 0 };
    uint64_t lastBurstAfterWriteMs = 0;
    uint64_t burstPollSuppressStartMs = 0;
    std::atomic<MakcuProtocol::ButtonDialect> makcuButtonDialect{MakcuProtocol::ButtonDialect::Side};
    std::atomic<bool> axisMaskReady{ false };

    bool Identity(std::string_view response) const override;
    const char* IdentityTag() const override { return "MAKCU"; }
    const char* CapabilitySource() const override { return "runtime-version-and-monitor"; }
    void OnBinaryFrame(const SerialEvent& event) override;
    bool DrainTextPollForIdentity() const override { return makcuTextNeedsSync; }
    bool ConfigureMakcuMonitorLocked(SerialChannel& channel, bool v4Route);
    bool QueryMakcuTextButtonsLocked(SerialChannel& channel,
        MakcuProtocol::ButtonDialect dialect, bool& complete);
    bool RefreshMakcuButtonsLocked(SerialChannel& channel);
public:
    friend class ::OutputProtocolSelfTestAccess;
    MakcuSession();
    void Reset() override;
    bool OnConnected(SerialChannel& channel) override;
    bool AfterWrite(SerialChannel& channel) override;
    bool Poll(SerialChannel& channel, bool running) override;
    bool Heartbeat(SerialChannel& channel, bool suppressed) override;
    bool SupportsAxisMask() const override { return axisMaskReady.load(std::memory_order_acquire); }
    std::optional<uint32_t> FirmwareVersion() const noexcept { return makcuFirmwareVersion; }
    bool EncodeMove(int x, int y, int duration, std::string& command) const override;
    std::string EncodeButton(int button, bool down) const override;
    int ButtonDomain(std::string_view command) const override;
    bool IsButtonRelease(std::string_view command) const override;
    std::string EncodeMask(int button, bool enabled) const override;
    std::string EncodeAxisMask(int axis, bool enabled) const override;
    int FlushInterval(OutputCommandType type) const override;
};

}
