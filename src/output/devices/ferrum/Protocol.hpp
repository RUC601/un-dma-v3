#pragma once
#include <array>
#include <charconv>
#include <cstddef>
#include <string>
#include <string_view>
namespace V2::Output::FerrumProtocol {
inline constexpr std::array<std::string_view, 5> ButtonQueries = {
    "km.left()", "km.right()", "km.middle()", "km.side1()", "km.side2()"
};

enum class ButtonReply { Other, Released, Pressed, Invalid };

// Ferrum returns a physical 0/1, including while the output button is masked.
// Do not interpret MAKCU's 0..3 ownership bitmap as a Ferrum reply.
inline ButtonReply ParseButtonReply(std::string_view response, size_t button) {
    constexpr std::string_view whitespace = " \r\n\t";
    const auto trim = [whitespace](std::string_view text) {
        const auto first = text.find_first_not_of(whitespace);
        return first == std::string_view::npos ? std::string_view{} :
            text.substr(first, text.find_last_not_of(whitespace) - first + 1);
    };
    response = trim(response);
    if (button >= ButtonQueries.size()) return ButtonReply::Invalid;
    for (size_t i = 0; i < ButtonQueries.size(); ++i) {
        const auto echo = ButtonQueries[i];
        if (!response.starts_with(echo)) continue;
        if (i != button) return ButtonReply::Invalid;
        if (response.size() == echo.size()) return ButtonReply::Other;
        if (whitespace.find(response[echo.size()]) == std::string_view::npos)
            return ButtonReply::Invalid;
        response = trim(response.substr(echo.size()));
        break;
    }
    // A queued move, mask or key setter can echo between query replies.
    if (response.starts_with("km.")) return ButtonReply::Other;
    if (response == "0") return ButtonReply::Released;
    if (response == "1") return ButtonReply::Pressed;
    return response.empty() ? ButtonReply::Other : ButtonReply::Invalid;
}

inline bool Identity(std::string_view line) { return line == "kmbox: Ferrum"; }
inline std::string Mask(int button, bool enabled) {
    constexpr const char* names[] = {"ml", "mr", "mm", "ms1", "ms2"};
    if (button < 0 || button > 4) return {};
    return std::string("km.lock_") + names[button] + "(" + (enabled ? "1" : "0") + ")\r\n";
}
inline std::string LockAxisX(bool enabled) {
    return std::string("km.lock_mx(") + (enabled ? "1" : "0") + ")\r\n";
}
inline std::string LockAxisY(bool enabled) {
    return std::string("km.lock_my(") + (enabled ? "1" : "0") + ")\r\n";
}
inline std::string AxisMask(int axis, bool enabled) {
    if (axis == 0) return LockAxisX(enabled);
    if (axis == 1) return LockAxisY(enabled);
    return {};
}
inline std::string AxesStream(bool enabled) {
    return std::string("km.axes(") + (enabled ? "1" : "0") + ")\r\n";
}

struct AxesSample {
    int dx = 0;
    int dy = 0;
    int scroll = 0;
};

// Parses Ferrum's asynchronous physical motion line: "Axes(dx, dy, scroll)"
inline bool ParseAxes(std::string_view line, int& outDx, int& outDy, int& outScroll) noexcept {
    constexpr std::string_view ws = " \t\r\n";
    auto trim = [ws](std::string_view s) {
        const auto first = s.find_first_not_of(ws);
        if (first == std::string_view::npos) return std::string_view{};
        return s.substr(first, s.find_last_not_of(ws) - first + 1);
    };
    line = trim(line);
    if (!line.starts_with("Axes(") || !line.ends_with(')'))
        return false;
    std::string_view inner = line.substr(5, line.size() - 6);
    auto parseInt = [&](std::string_view tok, int& dst) noexcept -> bool {
        tok = trim(tok);
        if (tok.empty()) return false;
        const char* begin = tok.data();
        const char* end = tok.data() + tok.size();
        int value = 0;
        const auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc{} || ptr != end) return false;
        dst = value;
        return true;
    };
    const size_t c1 = inner.find(',');
    if (c1 == std::string_view::npos) return false;
    const size_t c2 = inner.find(',', c1 + 1);
    if (c2 == std::string_view::npos) return false;
    if (inner.find(',', c2 + 1) != std::string_view::npos) return false;
    int dx = 0, dy = 0, scroll = 0;
    if (!parseInt(inner.substr(0, c1), dx) ||
        !parseInt(inner.substr(c1 + 1, c2 - c1 - 1), dy) ||
        !parseInt(inner.substr(c2 + 1), scroll)) {
        return false;
    }
    outDx = dx;
    outDy = dy;
    outScroll = scroll;
    return true;
}

inline bool ParseAxes(std::string_view line, AxesSample& out) noexcept {
    return ParseAxes(line, out.dx, out.dy, out.scroll);
}
inline constexpr int physicalRestoreMaxMs = 175;
}
