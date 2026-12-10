#include <Windows.h>
#include "Session.hpp"
#include "Protocol.hpp"
#include <utility>

namespace V2::Output {
namespace {
constexpr uint64_t kButtonPollIntervalMs = 60;
constexpr uint64_t kButtonPollTimeoutMs = 30;
constexpr uint64_t kBurstPollSuppressWindowMs = 200;
constexpr uint64_t kBurstPollHardCapMs = 1000;
constexpr uint64_t kBurstAfterWriteMinIntervalMs = 8;
}

FerrumSession::FerrumSession()
    : KmTextSession({}, /*parseAxesLines=*/true) {}

void FerrumSession::Reset() {
    KmTextSession::Reset();
    buttonPollPending = false;
    buttonPollNeedsSync = false;
    buttonPollStartedMs = 0;
    nextButtonPollMs = 0;
    buttonPollIndex = 0;
    buttonPollBits = 0;
    lastMouseMoveMs.store(0, std::memory_order_release);
    lastBurstAfterWriteMs = 0;
    burstPollSuppressStartMs = 0;
    physicalMotionStreamActive_.store(false, std::memory_order_release);
    pendingPhysDx_.store(0, std::memory_order_release);
    pendingPhysDy_.store(0, std::memory_order_release);
}

void FerrumSession::OnAxesLine(std::string_view line) {
    int dx = 0;
    int dy = 0;
    int scroll = 0;
    if (!FerrumProtocol::ParseAxes(line, dx, dy, scroll))
        return;
    if (!physicalMotionStreamActive_.load(std::memory_order_acquire))
        return;
    dx = (std::clamp)(dx, -32767, 32767);
    dy = (std::clamp)(dy, -32767, 32767);
    const auto saturatingAdd = [](std::atomic<int>& acc, int delta) noexcept {
        if (delta == 0)
            return;
        int cur = acc.load(std::memory_order_acquire);
        for (;;) {
            const int64_t sum = static_cast<int64_t>(cur) + static_cast<int64_t>(delta);
            const int clamped = static_cast<int>(
                (std::clamp<int64_t>)(sum, -32767LL, 32767LL));
            if (acc.compare_exchange_weak(cur, clamped, std::memory_order_acq_rel, std::memory_order_acquire))
                break;
        }
    };
    saturatingAdd(pendingPhysDx_, dx);
    saturatingAdd(pendingPhysDy_, dy);
}

bool FerrumSession::Identity(std::string_view response) const {
    return KmTextCommands::IdentityMatches(response, FerrumProtocol::Identity);
}

bool FerrumSession::OnConnected(SerialChannel& channel) {
    channel.Purge();
    if (!Identity(QueryLocked(channel, "km.version()\r\n", true))) return false;
    if (!ConfirmMousePresence(channel)) return false;
    keyboardReady = true;
    maskReady = true;
    const bool configured = channel.Write("km.buttons(1)\r\n");
    if (configured) MarkIdentityConfirmed();
    return configured;
}

bool FerrumSession::ConfirmMousePresence(SerialChannel& channel) {
    // A virtual COM and a Ferrum identity confirm the App, not a designated mouse.
    const auto response = QueryLocked(channel, "km.has_mouse()\r\n");
    const auto trim = [](std::string_view value) {
        const auto first = value.find_first_not_of(" \t\r\n");
        return first == std::string_view::npos ? std::string_view{} :
            value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
    };
    auto value = trim(response);
    constexpr std::string_view echo = "km.has_mouse()";
    if (value.starts_with(echo) && value.size() > echo.size() &&
        std::string_view(" \t\r\n").find(value[echo.size()]) != std::string_view::npos)
        value = trim(value.substr(echo.size()));
    if (value == "1") return true;
    ClearPhysicalInput();
    keyboardReady = false;
    maskReady = false;
    return false;
}

void FerrumSession::RejectButtonPoll() {
    buttonPollPending = false;
    buttonPollNeedsSync = true;
    // A newer callback is already a complete physical snapshot.
    std::lock_guard lock(snapshotMutex);
    if (physical.sampledAtMs < buttonPollStartedMs) physical = {};
}

bool FerrumSession::ReadButtonReplies(SerialChannel& channel) {
    if (!ReadInputLocked(channel)) return false;
    if (buttonPollPending && GetTickCount64() - buttonPollStartedMs >= kButtonPollTimeoutMs)
        RejectButtonPoll();
    while (!responses.empty()) {
        auto body = std::move(responses.front());
        responses.pop_front();
        if (!buttonPollPending) continue;
        const auto reply = FerrumProtocol::ParseButtonReply(body, buttonPollIndex);
        if (reply == FerrumProtocol::ButtonReply::Other) continue;
        if (reply == FerrumProtocol::ButtonReply::Invalid) {
            RejectButtonPoll();
            continue;
        }
        if (reply == FerrumProtocol::ButtonReply::Pressed)
            buttonPollBits |= uint8_t(1u << buttonPollIndex);
        if (++buttonPollIndex == FerrumProtocol::ButtonQueries.size()) {
            buttonPollPending = false;
            std::lock_guard lock(snapshotMutex);
            // Preserve callbacks received during this sweep, including callbacks
            // in the same clock millisecond. The sweep began before its replies.
            if (physical.sampledAtMs < buttonPollStartedMs)
                physical = {true, buttonPollBits, buttonPollStartedMs};
        }
    }
    return true;
}

bool FerrumSession::IsBurstPollSuppressed(uint64_t nowMs) const noexcept {
    const uint64_t lastMove = lastMouseMoveMs.load(std::memory_order_acquire);
    return lastMove != 0 && nowMs >= lastMove &&
        (nowMs - lastMove) < kBurstPollSuppressWindowMs;
}

bool FerrumSession::EncodeMove(int x, int y, int duration, std::string& command) const {
    const bool ok = KmTextSession::EncodeMove(x, y, duration, command);
    if (ok) {
        lastMouseMoveMs.store(GetTickCount64(), std::memory_order_release);
    }
    return ok;
}

bool FerrumSession::AfterWrite(SerialChannel& channel) {
    const uint64_t now = GetTickCount64();
    const bool motionStreamActive =
        physicalMotionStreamActive_.load(std::memory_order_acquire);
    if (!motionStreamActive && !buttonPollPending && IsBurstPollSuppressed(now) &&
        lastBurstAfterWriteMs != 0 && now >= lastBurstAfterWriteMs &&
        (now - lastBurstAfterWriteMs) < kBurstAfterWriteMinIntervalMs) {
        // Avoid mid-burst per-1ms ClearCommError/ReadFile AfterWrite stalls;
        // async km.buttons(1) callbacks are still drained at least every 8ms.
        // Bypassed while physicalMotionStreamActive_ is true for 1kHz closed-loop braking.
        return true;
    }
    lastBurstAfterWriteMs = now;
    return ReadButtonReplies(channel);
}

bool FerrumSession::Poll(SerialChannel& channel, bool running) {
    if (!ReadButtonReplies(channel)) return false;
    const auto now = GetTickCount64();
    if (!running || buttonPollPending || buttonPollNeedsSync || now < nextButtonPollMs)
        return true;
    const bool activeBurst = IsBurstPollSuppressed(now) ||
        physicalMotionStreamActive_.load(std::memory_order_acquire);
    {
        std::lock_guard lock(snapshotMutex);
        if (physical.available && now - physical.sampledAtMs < kButtonPollIntervalMs)
            return true;
        if (activeBurst && physical.available) {
            if (burstPollSuppressStartMs == 0)
                burstPollSuppressStartMs = now;
            if (now - burstPollSuppressStartMs < kBurstPollHardCapMs) {
                // km.buttons(1) push stream is enabled and was just drained above;
                // keep cached physical button state live without injecting 5 text queries mid-burst.
                physical.sampledAtMs = now;
                nextButtonPollMs = now + kButtonPollIntervalMs;
                return true;
            }
        }
    }
    burstPollSuppressStartMs = 0;
    std::string commands;
    for (const auto query : FerrumProtocol::ButtonQueries) {
        commands += query;
        commands += "\r\n";
    }
    buttonPollStartedMs = now;
    nextButtonPollMs = now + kButtonPollIntervalMs;
    buttonPollIndex = 0;
    buttonPollBits = 0;
    buttonPollPending = true;
    // Do not wait here: the output worker must remain free to process releases.
    return channel.Write(commands);
}

bool FerrumSession::Heartbeat(SerialChannel& channel, bool) {
    if (!ReadButtonReplies(channel)) return false;
    if (buttonPollPending) RejectButtonPoll();
    // The serial command/reply order makes identity a barrier for late numeric
    // replies. Presence must follow it too: a late pressed-button value of 1
    // must never be mistaken for km.has_mouse(). Check even with output suppressed.
    if (QueryLocked(channel, "km.version()\r\n", true).empty()) return false;
    responses.clear();
    buttonPollNeedsSync = false;
    return ConfirmMousePresence(channel);
}

std::string FerrumSession::EncodeMask(int button, bool enabled) const {
    return FerrumProtocol::Mask(button, enabled);
}

std::string FerrumSession::EncodeAxisMask(int axis, bool enabled) const {
    return FerrumProtocol::AxisMask(axis, enabled);
}

std::string FerrumSession::EncodePhysicalMotionStream(bool enabled) const {
    return FerrumProtocol::AxesStream(enabled);
}

void FerrumSession::OnPhysicalMotionStreamChanged(bool enabled) {
    pendingPhysDx_.store(0, std::memory_order_release);
    pendingPhysDy_.store(0, std::memory_order_release);
    physicalMotionStreamActive_.store(enabled, std::memory_order_release);
}

bool FerrumSession::DrainPhysicalMotion(int& outDx, int& outDy) {
    outDx = pendingPhysDx_.exchange(0, std::memory_order_acq_rel);
    outDy = pendingPhysDy_.exchange(0, std::memory_order_acq_rel);
    return physicalMotionStreamActive_.load(std::memory_order_acquire) ||
        outDx != 0 || outDy != 0;
}

int FerrumSession::FlushInterval(OutputCommandType type) const {
    if (type == OutputCommandType::MouseMove || type == OutputCommandType::MouseAutoMove)
        return OutputQueueConfig::MouseMoveFlushIntervalMs;
    return KmTextCommands::FlushInterval(type);
}

}
