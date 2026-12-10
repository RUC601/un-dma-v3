#include <Windows.h>
#include "Session.hpp"
#include "Protocol.hpp"
#include <chrono>
#include <thread>

namespace V2::Output {
namespace {
constexpr uint64_t kPhysicalSnapshotMaxAgeMs = 100;
constexpr uint64_t kMakcuButtonPollIntervalMs = 60;
constexpr uint64_t kMakcuTextPollTimeoutMs = 30;
constexpr uint64_t kMakcuBurstSuppressWindowMs = 200;
constexpr uint64_t kMakcuBurstPollHardCapMs = 1000;
constexpr uint64_t kMakcuBurstAfterWriteMinIntervalMs = 8;
constexpr unsigned kPhysicalButtonsFrame = 1;
constexpr unsigned kFirmwareVersionFrame = 2;
constexpr unsigned kFirmwareRejectedFrame = 3;
}

MakcuSession::MakcuSession()
    : KmTextSession({
        {kPhysicalButtonsFrame, std::string("\xDE\xAD\x01\x00\x55", 5), 1},
        {kFirmwareVersionFrame, std::string("\xDE\xAD\x04\x00\x04", 5), 4},
        {kFirmwareRejectedFrame, std::string("\xDE\xAD\x01\x00\x04", 5), 1}}) {}

void MakcuSession::Reset() {
    KmTextSession::Reset();
    makcuPhysicalReply.reset();
    makcuFirmwareVersion.reset();
    makcuBinaryMonitor = false;
    makcuTextNeedsSync = false;
    makcuBinaryPollStartedMs = 0;
    makcuNextButtonPollMs = 0;
    lastMouseMoveMs.store(0, std::memory_order_release);
    lastBurstAfterWriteMs = 0;
    burstPollSuppressStartMs = 0;
    makcuButtonDialect.store(MakcuProtocol::ButtonDialect::Side);
    axisMaskReady.store(false, std::memory_order_release);
}

bool MakcuSession::Identity(std::string_view response) const {
    return KmTextCommands::IdentityMatches(response, MakcuProtocol::Identity);
}

bool MakcuSession::OnConnected(SerialChannel& channel) {
    channel.Purge();
    const auto versionReply = QueryLocked(channel, "km.version()\r\n", true);
    if (!Identity(versionReply)) return false;
    if (const auto parsed = MakcuProtocol::ParseFirmwareVersionText(versionReply)) {
        makcuFirmwareVersion = *parsed;
    }
    const auto route = QueryLocked(channel, "km.device()\r\n");
    const auto begin = route.find("R:");
    const auto end = route.find(';', begin);
    maskReady = begin != std::string::npos;
    keyboardReady = begin != std::string::npos &&
        route.substr(begin, end - begin).find('K') != std::string::npos;
    const bool configured = ConfigureMakcuMonitorLocked(channel, begin != std::string::npos);
    const bool v4AxisMask = configured && maskReady.load(std::memory_order_acquire) &&
        makcuFirmwareVersion.has_value() &&
        MakcuProtocol::SupportsAxisMaskVersion(*makcuFirmwareVersion);
    axisMaskReady.store(v4AxisMask, std::memory_order_release);
    if (configured) MarkIdentityConfirmed();
    return configured;
}

void MakcuSession::OnBinaryFrame(const SerialEvent& event) {
    if (event.frameId == kPhysicalButtonsFrame) {
        const auto buttons = static_cast<uint8_t>(event.body[0]);
        if (makcuBinaryMonitor) {
            if (makcuBinaryPollStartedMs != 0 && buttons < 32 &&
                GetTickCount64() - makcuBinaryPollStartedMs <= kPhysicalSnapshotMaxAgeMs)
                PublishPhysicalButtons(buttons, makcuBinaryPollStartedMs);
            makcuBinaryPollStartedMs = 0;
        } else {
            makcuPhysicalReply = buttons;
        }
    } else if (event.frameId == kFirmwareVersionFrame) {
        uint32_t version = 0;
        for (size_t i = 0; i < event.body.size(); ++i)
            version |= uint32_t(static_cast<uint8_t>(event.body[i])) << (i * 8);
        makcuFirmwareVersion = version;
    } else if (event.frameId == kFirmwareRejectedFrame) {
        makcuFirmwareVersion = 0;
    }
}

bool MakcuSession::AfterWrite(SerialChannel& channel) {
    const uint64_t now = GetTickCount64();
    const uint64_t lastMove = lastMouseMoveMs.load(std::memory_order_acquire);
    const bool activeBurst = lastMove != 0 && now >= lastMove &&
        (now - lastMove) < kMakcuBurstSuppressWindowMs;
    if (activeBurst && makcuBinaryPollStartedMs == 0 && !makcuTextNeedsSync &&
        lastBurstAfterWriteMs != 0 && now >= lastBurstAfterWriteMs &&
        (now - lastBurstAfterWriteMs) < kMakcuBurstAfterWriteMinIntervalMs) {
        return true;
    }
    lastBurstAfterWriteMs = now;
    return ReadInputLocked(channel);
}

bool MakcuSession::Poll(SerialChannel& channel, bool running) {
    return ReadInputLocked(channel) && (!running || RefreshMakcuButtonsLocked(channel));
}

bool MakcuSession::Heartbeat(SerialChannel& channel, bool suppressed) {
    const bool expiredBinaryPoll = makcuBinaryPollStartedMs != 0 &&
        GetTickCount64() - makcuBinaryPollStartedMs > kPhysicalSnapshotMaxAgeMs;
    if (suppressed && !makcuTextNeedsSync && !expiredBinaryPoll) return true;
    if (QueryLocked(channel, "km.version()\r\n", true).empty()) return false;
    makcuTextNeedsSync = false;
    if (expiredBinaryPoll) makcuBinaryPollStartedMs = 0;
    return true;
}

std::string MakcuSession::EncodeMask(int button, bool enabled) const {
    return MakcuProtocol::Mask(button, enabled);
}

std::string MakcuSession::EncodeAxisMask(int axis, bool enabled) const {
    if (!SupportsAxisMask()) return {};
    return MakcuProtocol::AxisMask(axis, enabled);
}

bool MakcuSession::EncodeMove(int x, int y, int duration, std::string& command) const {
    const bool ok = KmTextSession::EncodeMove(x, y, duration, command);
    if (ok) {
        lastMouseMoveMs.store(GetTickCount64(), std::memory_order_release);
    }
    return ok;
}

int MakcuSession::FlushInterval(OutputCommandType type) const {
    if (type == OutputCommandType::MouseMove || type == OutputCommandType::MouseAutoMove)
        return OutputQueueConfig::MouseMoveFlushIntervalMs;
    return KmTextCommands::FlushInterval(type);
}

std::string MakcuSession::EncodeButton(int button, bool down) const {
    return MakcuProtocol::Button(button, down, makcuButtonDialect.load());
}

int MakcuSession::ButtonDomain(std::string_view command) const {
    const auto& queries = MakcuProtocol::Queries(makcuButtonDialect.load());
    for (size_t button = 0; button < queries.size(); ++button) {
        const auto prefix = queries[button].substr(0, queries[button].size() - 1);
        if (command.starts_with(prefix)) return int(button);
    }
    return -1;
}

bool MakcuSession::IsButtonRelease(std::string_view command) const {
    const auto dialect = makcuButtonDialect.load();
    for (int button = 0; button < 5; ++button)
        if (command == MakcuProtocol::Button(button, false, dialect)) return true;
    return false;
}

bool MakcuSession::ConfigureMakcuMonitorLocked(SerialChannel& channel, bool v4Route)
{
    using namespace V2::Output::MakcuProtocol;
    makcuButtonDialect.store(ButtonDialect::Side);
    // Older firmware can send bare bytes that are ambiguous in the text stream.
    if (!channel.Write("km.buttons(0)\r\n")) return false;
    if (v4Route) {
        // Keep the proven PhysicalButtonsRequest-first wire order so older builds
        // cannot drop the monitor probe after a rejected FirmwareVersionRequest.
        auto queryBinaryFirmwareVersion = [&]() -> bool {
            if (makcuFirmwareVersion)
                return true;
            if (!channel.Write(FirmwareVersionRequest)) return false;
            const auto fwDeadline = GetTickCount64() + kPhysicalSnapshotMaxAgeMs;
            while (!makcuFirmwareVersion && GetTickCount64() < fwDeadline) {
                if (!ReadInputLocked(channel, true)) return false;
                if (!makcuFirmwareVersion) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return true;
        };
        if (!channel.Write(PhysicalButtonsRequest)) return false;
        const auto deadline = GetTickCount64() + kPhysicalSnapshotMaxAgeMs;
        while (GetTickCount64() < deadline) {
            if (!ReadInputLocked(channel, true)) return false;
            if (makcuPhysicalReply) {
                if (*makcuPhysicalReply < 32) {
                    makcuBinaryMonitor = true;
                    PublishPhysicalButtons(*makcuPhysicalReply, GetTickCount64());
                    if (!queryBinaryFirmwareVersion()) return false;
                    return channel.Write("km.buttons(1)\r\n");
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // V4.030/031/033 already support the prefixed stream but lack the binary snapshot.
        if (!queryBinaryFirmwareVersion()) return false;
    }
    if (!ReadInputLocked(channel, true)) return false;
    bool complete = false;
    if (!QueryMakcuTextButtonsLocked(channel, ButtonDialect::Side, complete)) return false;
    if (!complete) {
        // Finish the rejected dialect's replies before sending another untagged sweep.
        if (!Identity(QueryLocked(channel, "km.version()\r\n", true))) return false;
        makcuTextNeedsSync = false;
        if (!QueryMakcuTextButtonsLocked(channel, ButtonDialect::Ms, complete)) return false;
        if (complete) makcuButtonDialect.store(ButtonDialect::Ms);
    }
    return !HasLegacyPrefixedButtonStream(makcuFirmwareVersion.value_or(0)) ||
        channel.Write("km.buttons(1)\r\n");
}

bool MakcuSession::QueryMakcuTextButtonsLocked(SerialChannel& channel,
    MakcuProtocol::ButtonDialect dialect, bool& complete)
{
    using namespace V2::Output::MakcuProtocol;
    complete = false;
    const auto& queries = Queries(dialect);
    std::string commands;
    for (const auto query : queries) {
        commands += query;
        commands += "\r\n";
    }
    responses.clear();
    const auto started = GetTickCount64();
    if (!channel.Write(commands)) return false;
    const auto deadline = GetTickCount64() + kMakcuTextPollTimeoutMs;
    size_t button = 0;
    uint8_t buttons = 0;
    bool rejected = false;
    while (!rejected && GetTickCount64() < deadline) {
        if (!ReadInputLocked(channel, true)) return false;
        while (!responses.empty()) {
            const auto body = std::move(responses.front());
            responses.pop_front();
            if (body.find("ERR") != std::string::npos) {
                rejected = true;
                break;
            }
            const auto state = PhysicalButton(body, button, dialect);
            if (!state) continue;
            if (*state) buttons |= uint8_t(1u << button);
            if (++button == queries.size()) {
                std::lock_guard lock(snapshotMutex);
                if (physical.sampledAtMs < started) physical = {true, buttons, GetTickCount64()};
                complete = true;
                return true;
            }
        }
        if (!rejected) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // Drain outstanding text replies through the next identity check before retrying.
    makcuTextNeedsSync = true;
    std::lock_guard lock(snapshotMutex);
    if (physical.sampledAtMs < started) physical = {};
    return true;
}

bool MakcuSession::RefreshMakcuButtonsLocked(SerialChannel& channel)
{
    const auto now = GetTickCount64();
    if (makcuTextNeedsSync || makcuBinaryPollStartedMs != 0 || now < makcuNextButtonPollMs)
        return true;
    const uint64_t lastMove = lastMouseMoveMs.load(std::memory_order_acquire);
    const bool activeBurst = lastMove != 0 && now >= lastMove &&
        (now - lastMove) < kMakcuBurstSuppressWindowMs;
    const bool hasAsyncButtonStream = makcuBinaryMonitor ||
        MakcuProtocol::HasLegacyPrefixedButtonStream(makcuFirmwareVersion.value_or(0));
    {
        std::lock_guard lock(snapshotMutex);
        if (physical.available && now - physical.sampledAtMs < kMakcuButtonPollIntervalMs)
            return true;
        if (activeBurst && hasAsyncButtonStream && physical.available) {
            if (burstPollSuppressStartMs == 0)
                burstPollSuppressStartMs = now;
            if (now - burstPollSuppressStartMs < kMakcuBurstPollHardCapMs) {
                // Async km.buttons(1) callbacks are already drained; keep cached state fresh
                // instead of injecting a blocking 60ms poll mid-burst.
                physical.sampledAtMs = now;
                makcuNextButtonPollMs = now + kMakcuButtonPollIntervalMs;
                return true;
            }
        }
    }
    burstPollSuppressStartMs = 0;
    makcuNextButtonPollMs = now + kMakcuButtonPollIntervalMs;
    if (!makcuBinaryMonitor) {
        bool complete = false;
        return QueryMakcuTextButtonsLocked(channel, makcuButtonDialect.load(), complete);
    }
    if (!channel.Write(V2::Output::MakcuProtocol::PhysicalButtonsRequest)) return false;
    makcuBinaryPollStartedMs = now;
    return true;
}


}
