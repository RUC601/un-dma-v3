#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace V2::Output {

struct SerialEvent {
    enum class Kind { Response, Buttons, BinaryFrame, Axes, Fault } kind;
    std::string body;
    uint8_t buttons = 0;
    unsigned frameId = 0;
};

struct SerialBinaryFrame {
    unsigned id;
    std::string header;
    size_t payloadSize;
};

// Shared prompt/button framing. Devices register their own binary envelopes.
// A button bitmap may itself contain NUL, CR or LF.
class KmTextStreamParser {
    std::string pending_;
    std::vector<SerialBinaryFrame> binaryFrames_;
    bool parseAxesLines_ = false;
public:
    explicit KmTextStreamParser(std::vector<SerialBinaryFrame> binaryFrames = {},
                                bool parseAxesLines = false)
        : binaryFrames_(std::move(binaryFrames)), parseAxesLines_(parseAxesLines) {}

    void Reset() { pending_.clear(); }

    std::vector<SerialEvent> Feed(std::string_view bytes) {
        std::vector<SerialEvent> events;
        pending_.append(bytes);
        if (pending_.size() > 8192) {
            Reset();
            events.push_back({SerialEvent::Kind::Fault});
            return events;
        }
        for (;;) {
            size_t binary = std::string::npos;
            const SerialBinaryFrame* frame = nullptr;
            for (const auto& candidate : binaryFrames_) {
                const auto at = pending_.find(candidate.header);
                if (at < binary) {
                    binary = at;
                    frame = &candidate;
                }
            }
            bool extracted = false;
            for (size_t at = pending_.find("km."); at < binary;
                 at = pending_.find("km.", at + 3)) {
                if (at + 4 > pending_.size()) break;
                const auto mask = static_cast<uint8_t>(pending_[at + 3]);
                if (mask >= 32) continue;
                if (at + 6 > pending_.size()) return events;
                if (pending_.compare(at + 4, 2, "\r\n") != 0) {
                    Reset();
                    events.push_back({SerialEvent::Kind::Fault});
                    return events;
                }
                events.push_back({SerialEvent::Kind::Buttons, {}, mask});
                pending_.erase(at, 6);
                extracted = true;
                break;
            }
            if (extracted) continue;
            if (parseAxesLines_) {
                bool axesExtracted = false;
                for (size_t at = pending_.find("Axes("); at < binary;
                     at = pending_.find("Axes(", at + 5)) {
                    const size_t promptBefore = pending_.find(">>> ");
                    const bool hasPromptBefore =
                        promptBefore != std::string::npos && promptBefore < at;
                    const size_t close = pending_.find(')', at + 5);
                    if (close == std::string::npos) {
                        if (pending_.size() - at <= 64) {
                            if (hasPromptBefore) break;
                            return events;
                        }
                        continue;
                    }
                    if (close - at > 64)
                        continue;
                    const size_t after = close + 1;
                    if (after == pending_.size()) {
                        if (hasPromptBefore) break;
                        return events;
                    }
                    size_t eraseEnd = std::string::npos;
                    if (pending_[after] == '\n') {
                        eraseEnd = after + 1;
                    } else if (pending_[after] == '\r') {
                        if (after + 1 == pending_.size()) {
                            if (hasPromptBefore) break;
                            return events;
                        }
                        eraseEnd = (pending_[after + 1] == '\n') ? (after + 2) : (after + 1);
                    } else if (pending_.compare(after, 4, ">>> ") == 0) {
                        eraseEnd = after;
                    } else if (pending_.size() - after < 4 &&
                               std::string_view(">>> ").starts_with(
                                   std::string_view(pending_).substr(after))) {
                        if (hasPromptBefore) break;
                        return events;
                    }
                    if (eraseEnd != std::string::npos) {
                        events.push_back({SerialEvent::Kind::Axes,
                            pending_.substr(at, close - at + 1)});
                        pending_.erase(at, eraseEnd - at);
                        axesExtracted = true;
                        break;
                    }
                }
                if (axesExtracted) continue;
            }
            if (frame) {
                const auto payload = binary + frame->header.size();
                if (payload + frame->payloadSize > pending_.size()) break;
                events.push_back({SerialEvent::Kind::BinaryFrame,
                    pending_.substr(payload, frame->payloadSize), 0, frame->id});
                pending_.erase(binary, frame->header.size() + frame->payloadSize);
                continue;
            }
            const auto prompt = pending_.find(">>> ");
            if (prompt == std::string::npos) break;
            auto body = pending_.substr(0, prompt);
            pending_.erase(0, prompt + 4);
            if (body.find_first_not_of("\r\n ") != std::string::npos)
                events.push_back({SerialEvent::Kind::Response, std::move(body)});
        }
        return events;
    }
};

}
