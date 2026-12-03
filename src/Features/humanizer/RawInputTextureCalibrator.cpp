#include "Features/humanizer/RawInputTextureCalibrator.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numeric>
#include <sstream>
#include <vector>

namespace OW::Humanizer {

namespace {

constexpr const wchar_t* kRawInputWindowClass = L"UNDMA_V3_HumanizerRawInputCalibratorWnd";
constexpr const char* kProfileFilePrefix = "mouse_texture_";
constexpr const char* kProfileFileSuffix = ".json";

std::wstring Utf8ToWide(const std::string& utf8)
{
    if (utf8.empty())
        return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0)
        return {};
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

std::string WideToUtf8(const std::wstring& wide)
{
    if (wide.empty())
        return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0)
        return {};
    std::string out(static_cast<std::size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::uint64_t QueryNowMicroseconds(std::int64_t qpcFreq) noexcept
{
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    if (qpcFreq <= 0)
        return 0u;
    const std::int64_t sec = counter.QuadPart / qpcFreq;
    const std::int64_t rem = counter.QuadPart % qpcFreq;
    return static_cast<std::uint64_t>(sec) * 1000000ull +
           static_cast<std::uint64_t>((rem * 1000000ll) / qpcFreq);
}

bool WriteBytesAtomicWin32(const std::filesystem::path& targetPath,
                           const std::string& content,
                           std::string* outError)
{
    std::error_code ec;
    if (targetPath.has_parent_path()) {
        std::filesystem::create_directories(targetPath.parent_path(), ec);
        if (ec) {
            if (outError)
                *outError = "Failed to create profiles directory: " + ec.message();
            return false;
        }
    }

    const DWORD pid = GetCurrentProcessId();
    const DWORD tid = GetCurrentThreadId();
    const auto nowTick = static_cast<unsigned long long>(GetTickCount64());
    wchar_t suffix[96] = {};
    std::swprintf(suffix, sizeof(suffix) / sizeof(suffix[0]), L".tmp.%lu.%lu.%llu",
                  static_cast<unsigned long>(pid),
                  static_cast<unsigned long>(tid),
                  nowTick);

    std::filesystem::path tempPath = targetPath;
    tempPath += suffix;

    HANDLE hFile = CreateFileW(
        tempPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        if (outError)
            *outError = "CreateFileW failed for temporary texture profile.";
        return false;
    }

    const char* ptr = content.data();
    std::size_t remaining = content.size();
    bool writeOk = true;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min)(remaining, static_cast<std::size_t>(1u << 20)));
        DWORD written = 0;
        if (!WriteFile(hFile, ptr, chunk, &written, nullptr) || written != chunk) {
            writeOk = false;
            break;
        }
        ptr += written;
        remaining -= written;
    }

    if (writeOk)
        writeOk = (FlushFileBuffers(hFile) != FALSE);
    CloseHandle(hFile);

    if (!writeOk) {
        DeleteFileW(tempPath.c_str());
        if (outError)
            *outError = "WriteFile/FlushFileBuffers failed for texture profile.";
        return false;
    }

    if (!MoveFileExW(tempPath.c_str(), targetPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        if (outError)
            *outError = "MoveFileExW atomic replace failed for texture profile.";
        return false;
    }

    return true;
}

struct RawInputCaptureContext {
    std::vector<RawMousePacket>* packets = nullptr;
    std::int64_t qpcFreq = 0;
    std::uint64_t startUs = 0;
};

LRESULT CALLBACK RawInputCalibratorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs && cs->lpCreateParams)
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_INPUT) {
        auto* ctx = reinterpret_cast<RawInputCaptureContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (ctx && ctx->packets) {
            UINT size = 0;
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) == 0 &&
                size > 0 && size <= 1024u) {
                alignas(8) std::uint8_t buffer[1024]{};
                if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, buffer, &size, sizeof(RAWINPUTHEADER)) == size) {
                    const auto* raw = reinterpret_cast<const RAWINPUT*>(buffer);
                    if (raw->header.dwType == RIM_TYPEMOUSE) {
                        const RAWMOUSE& m = raw->data.mouse;
                        // Only accept genuine relative mouse hardware reports (ignore absolute digitizers).
                        if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                            const std::int32_t dx = static_cast<std::int32_t>(m.lLastX);
                            const std::int32_t dy = static_cast<std::int32_t>(m.lLastY);
                            if (dx != 0 || dy != 0) {
                                RawMousePacket pkt{};
                                pkt.dx = dx;
                                pkt.dy = dy;
                                pkt.timestampUs = QueryNowMicroseconds(ctx->qpcFreq);
                                ctx->packets->push_back(pkt);
                            }
                        }
                    }
                }
            }
        }
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

std::int16_t ClampInt16(std::int32_t v) noexcept
{
    return static_cast<std::int16_t>((std::clamp)(v, -32767, 32767));
}

} // namespace

RawInputTextureCalibrator::~RawInputTextureCalibrator()
{
    CancelCapture();
}

std::string RawInputTextureCalibrator::SanitizeProfileName(const std::string& rawName)
{
    std::string out;
    out.reserve(rawName.size());
    for (unsigned char ch : rawName) {
        if (std::isalnum(ch) || ch == '_' || ch == '-') {
            out.push_back(static_cast<char>(std::tolower(ch)));
        } else if (ch == ' ' || ch == '.') {
            if (!out.empty() && out.back() != '_')
                out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_')
        out.pop_back();
    if (out.empty())
        out = "default";
    if (out.size() > 48u)
        out.resize(48u);
    return out;
}

std::string RawInputTextureCalibrator::BuildProfileFilePath(const std::string& profileName,
                                                            const std::string& profilesDir)
{
    const std::string cleanName = SanitizeProfileName(profileName);
    const std::filesystem::path dir = profilesDir.empty()
        ? std::filesystem::path("profiles")
        : std::filesystem::path(Utf8ToWide(profilesDir));
    const std::filesystem::path file = dir / (std::string(kProfileFilePrefix) + cleanName + kProfileFileSuffix);
    return WideToUtf8(file.wstring());
}

bool RawInputTextureCalibrator::IsCapturing() const noexcept
{
    return capturing_.load(std::memory_order_acquire);
}

CalibratorSnapshot RawInputTextureCalibrator::Snapshot() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

bool RawInputTextureCalibrator::ConsumeCompletedProfile(MouseTextureProfile& outProfile)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!hasUnconsumedCompletedProfile_)
        return false;
    outProfile = completedProfile_;
    hasUnconsumedCompletedProfile_ = false;
    return true;
}

bool RawInputTextureCalibrator::StartCapture(const std::string& profileName,
                                             const std::string& profilesDir,
                                             std::uint32_t durationMs)
{
    if (capturing_.load(std::memory_order_acquire))
        return false;

    if (worker_.joinable())
        worker_.join();

    const std::string cleanName = SanitizeProfileName(profileName);
    const std::uint32_t clampedDurationMs = (std::clamp)(durationMs, 500u, 15000u);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_ = CalibratorSnapshot{};
        snapshot_.state = CalibratorState::Capturing;
        snapshot_.durationMs = clampedDurationMs;
        snapshot_.profileName = cleanName;
        snapshot_.statusMessage = "Capturing local 1kHz Raw Input (WM_INPUT)... move mouse smoothly for 3s";
        hasUnconsumedCompletedProfile_ = false;
    }

    cancelRequested_.store(false, std::memory_order_release);
    capturing_.store(true, std::memory_order_release);
    worker_ = std::thread(&RawInputTextureCalibrator::CaptureThreadMain,
                          this,
                          cleanName,
                          profilesDir.empty() ? std::string("profiles") : profilesDir,
                          clampedDurationMs);
    return true;
}

void RawInputTextureCalibrator::CancelCapture()
{
    cancelRequested_.store(true, std::memory_order_release);
    if (worker_.joinable())
        worker_.join();
    capturing_.store(false, std::memory_order_release);
}

void RawInputTextureCalibrator::CaptureThreadMain(std::string profileName,
                                                  std::string profilesDir,
                                                  std::uint32_t durationMs)
{
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const std::int64_t qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 10000000ll;

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = RawInputCalibratorWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kRawInputWindowClass;
    RegisterClassExW(&wc); // OK if already registered.

    std::vector<RawMousePacket> packets;
    packets.reserve(static_cast<std::size_t>(durationMs) * 2u);

    RawInputCaptureContext ctx{};
    ctx.packets = &packets;
    ctx.qpcFreq = qpcFreq;
    ctx.startUs = QueryNowMicroseconds(qpcFreq);

    HWND hwnd = CreateWindowExW(
        0,
        kRawInputWindowClass,
        L"UNDMA_V3_RawInputCalibrator",
        0,
        0, 0, 0, 0,
        HWND_MESSAGE,
        nullptr,
        hInst,
        &ctx);

    auto failCapture = [&](const std::string& reason) {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.state = CalibratorState::Failed;
        snapshot_.statusMessage = reason;
        capturing_.store(false, std::memory_order_release);
    };

    if (!hwnd) {
        failCapture("Failed to create hidden HWND_MESSAGE window for WM_INPUT capture.");
        return;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = hwnd;

    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        DestroyWindow(hwnd);
        failCapture("RegisterRawInputDevices(RIDEV_INPUTSINK) failed.");
        return;
    }

    const std::uint64_t startUs = QueryNowMicroseconds(qpcFreq);
    const std::uint64_t durationUs = static_cast<std::uint64_t>(durationMs) * 1000ull;
    std::uint64_t lastUiUpdateUs = startUs;

    while (!cancelRequested_.load(std::memory_order_acquire)) {
        const std::uint64_t nowUs = QueryNowMicroseconds(qpcFreq);
        const std::uint64_t elapsedUs = (nowUs >= startUs) ? (nowUs - startUs) : 0ull;
        if (elapsedUs >= durationUs)
            break;

        const std::uint64_t remMs = (durationUs - elapsedUs) / 1000ull;
        const DWORD waitMs = static_cast<DWORD>((std::min)(remMs, 5ull));
        MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);

        MSG msg{};
        while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (nowUs >= lastUiUpdateUs + 50000ull) {
            lastUiUpdateUs = nowUs;
            const double elapsedSec = static_cast<double>(elapsedUs) * 1e-6;
            const double liveHz = (elapsedSec > 0.05 && !packets.empty())
                ? static_cast<double>(packets.size()) / elapsedSec
                : 0.0;
            std::lock_guard<std::mutex> lock(mutex_);
            snapshot_.elapsedMs = static_cast<std::uint32_t>(elapsedUs / 1000ull);
            snapshot_.progress = (std::clamp)(static_cast<float>(elapsedUs) / static_cast<float>(durationUs), 0.0f, 1.0f);
            snapshot_.capturedPackets = static_cast<std::uint32_t>(packets.size());
            snapshot_.liveMeasuredHz = liveHz;
        }
    }

    // Unregister Raw Input cleanly before destroying window.
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    RegisterRawInputDevices(&rid, 1, sizeof(rid));
    DestroyWindow(hwnd);

    if (cancelRequested_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.state = CalibratorState::Cancelled;
        snapshot_.statusMessage = "Raw Input calibration cancelled.";
        capturing_.store(false, std::memory_order_release);
        return;
    }

    MouseTextureProfile extracted{};
    std::string error;
    if (!ExtractTextureProfile(packets, profileName, extracted, &error)) {
        failCapture(error.empty() ? "Failed to extract 0.256s active movement window." : error);
        return;
    }

    std::string savedPath;
    if (!SaveProfileAtomic(extracted, profilesDir, &savedPath, &error)) {
        failCapture(error.empty() ? "Failed to save mouse texture profile." : error);
        return;
    }

    extracted.sourcePath = savedPath;
    extracted.loaded = true;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_.state = CalibratorState::Completed;
        snapshot_.progress = 1.0f;
        snapshot_.elapsedMs = durationMs;
        snapshot_.capturedPackets = static_cast<std::uint32_t>(packets.size());
        snapshot_.liveMeasuredHz = extracted.stats.measuredHz;
        snapshot_.savedPath = savedPath;
        snapshot_.stats = extracted.stats;
        char msg[256] = {};
        std::snprintf(msg, sizeof(msg),
            "Saved %s (%.0f Hz, zero=%.1f%%, mean=%.2f, p95=%.1f)",
            profileName.c_str(),
            extracted.stats.measuredHz,
            extracted.stats.zeroPacketRatio * 100.0,
            extracted.stats.meanStepSize,
            extracted.stats.p95StepSize);
        snapshot_.statusMessage = msg;
        completedProfile_ = std::move(extracted);
        hasUnconsumedCompletedProfile_ = true;
    }

    capturing_.store(false, std::memory_order_release);
}

bool RawInputTextureCalibrator::ExtractTextureProfile(const std::vector<RawMousePacket>& packets,
                                                      const std::string& profileName,
                                                      MouseTextureProfile& outProfile,
                                                      std::string* outError)
{
    outProfile = MouseTextureProfile{};
    outProfile.name = SanitizeProfileName(profileName);
    outProfile.coordConvention = "win32_raw_y_down";
    outProfile.capturedAtEpochMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    if (packets.size() < 16u) {
        if (outError)
            *outError = "Not enough local Raw Input packets captured (move mouse continuously during calibration).";
        return false;
    }

    // Sort defensively in case callers pass unordered test packets.
    std::vector<RawMousePacket> sorted = packets;
    std::stable_sort(sorted.begin(), sorted.end(), [](const RawMousePacket& a, const RawMousePacket& b) {
        return a.timestampUs < b.timestampUs;
    });

    const std::uint64_t firstUs = sorted.front().timestampUs;
    const std::uint64_t lastUs = sorted.back().timestampUs;
    const std::uint64_t spanUs = (lastUs > firstUs) ? (lastUs - firstUs) : 0ull;

    // Estimate effective hardware polling rate from active inter-packet deltas (200us .. 20ms).
    std::vector<double> activeDeltasUs;
    activeDeltasUs.reserve(sorted.size());
    for (std::size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i].timestampUs > sorted[i - 1].timestampUs) {
            const double dtUs = static_cast<double>(sorted[i].timestampUs - sorted[i - 1].timestampUs);
            if (dtUs >= 200.0 && dtUs <= 20000.0)
                activeDeltasUs.push_back(dtUs);
        }
    }

    double measuredHz = 0.0;
    if (!activeDeltasUs.empty()) {
        std::sort(activeDeltasUs.begin(), activeDeltasUs.end());
        const double medianDtUs = activeDeltasUs[activeDeltasUs.size() / 2u];
        if (medianDtUs > 1.0)
            measuredHz = 1000000.0 / medianDtUs;
    } else if (spanUs > 0ull) {
        measuredHz = static_cast<double>(sorted.size() - 1u) * 1000000.0 / static_cast<double>(spanUs);
    }

    // Bin onto an exact 1kHz (1000us) grid. Cap grid at 20 seconds defensively.
    constexpr std::size_t kWindow = Abi::kRendererProfileSampleCount; // 256 samples = 0.256s
    constexpr std::size_t kMaxGridBins = 20000u;
    const std::size_t binCount = (std::max)(
        kWindow,
        (std::min)(kMaxGridBins, static_cast<std::size_t>(spanUs / 1000ull) + 1u));

    std::vector<std::int32_t> binDx(binCount, 0);
    std::vector<std::int32_t> binDy(binCount, 0);
    for (const auto& pkt : sorted) {
        const std::size_t bin = static_cast<std::size_t>((pkt.timestampUs - firstUs) / 1000ull);
        if (bin < binCount) {
            binDx[bin] += pkt.dx;
            binDy[bin] += pkt.dy;
        }
    }

    // Prefix sums to select the cleanest active 256ms window in O(N).
    std::vector<double> prefixTravel(binCount + 1u, 0.0);
    std::vector<std::uint32_t> prefixNonZero(binCount + 1u, 0u);
    std::vector<std::uint32_t> prefixClipped(binCount + 1u, 0u);
    for (std::size_t i = 0; i < binCount; ++i) {
        const double mag = std::hypot(static_cast<double>(binDx[i]), static_cast<double>(binDy[i]));
        prefixTravel[i + 1u] = prefixTravel[i] + mag;
        prefixNonZero[i + 1u] = prefixNonZero[i] + ((binDx[i] != 0 || binDy[i] != 0) ? 1u : 0u);
        prefixClipped[i + 1u] = prefixClipped[i] + ((std::abs(binDx[i]) > 250 || std::abs(binDy[i]) > 250) ? 1u : 0u);
    }

    std::size_t bestStart = 0u;
    double bestScore = -1.0;
    const std::size_t maxStart = (binCount >= kWindow) ? (binCount - kWindow) : 0u;
    for (std::size_t start = 0; start <= maxStart; ++start) {
        const std::size_t end = start + kWindow;
        const std::uint32_t nonZero = prefixNonZero[end] - prefixNonZero[start];
        const double travel = prefixTravel[end] - prefixTravel[start];
        const std::uint32_t clipped = prefixClipped[end] - prefixClipped[start];
        if (nonZero < 12u || travel <= 1.0)
            continue;

        const double density = static_cast<double>(nonZero) / static_cast<double>(kWindow);
        const double clipPenalty = 1.0 / (1.0 + static_cast<double>(clipped) * 0.5);
        // Prefer sustained active movement (high density & clean travel, penalizing extreme spikes).
        const double score = (density * 2.0 + std::log1p(travel) * 0.35) * clipPenalty;
        if (score > bestScore) {
            bestScore = score;
            bestStart = start;
        }
    }

    if (bestScore < 0.0) {
        if (outError)
            *outError = "No active 0.256s movement window found in captured packets (mouse remained mostly stationary).";
        return false;
    }

    // Copy extracted 256-sample window and compute sanity stats.
    std::uint32_t zeroCount = 0u;
    std::uint32_t signFlips = 0u;
    std::uint32_t signTransitions = 0u;
    std::int16_t prevNonZeroDx = 0;
    std::int16_t prevNonZeroDy = 0;
    bool hasPrevNonZero = false;
    std::vector<double> nonZeroSteps;
    nonZeroSteps.reserve(kWindow);

    for (std::size_t i = 0; i < kWindow; ++i) {
        const std::size_t srcIdx = bestStart + i;
        const std::int16_t dx = ClampInt16(srcIdx < binCount ? binDx[srcIdx] : 0);
        const std::int16_t dy = ClampInt16(srcIdx < binCount ? binDy[srcIdx] : 0);
        outProfile.samples[i] = MouseTextureSample{ dx, dy };

        if (dx == 0 && dy == 0) {
            ++zeroCount;
        } else {
            nonZeroSteps.push_back(std::hypot(static_cast<double>(dx), static_cast<double>(dy)));
            if (hasPrevNonZero) {
                ++signTransitions;
                const bool flipX = (prevNonZeroDx != 0 && dx != 0 && ((prevNonZeroDx > 0) != (dx > 0)));
                const bool flipY = (prevNonZeroDy != 0 && dy != 0 && ((prevNonZeroDy > 0) != (dy > 0)));
                if (flipX || flipY)
                    ++signFlips;
            }
            prevNonZeroDx = dx;
            prevNonZeroDy = dy;
            hasPrevNonZero = true;
        }
    }

    double meanStep = 0.0;
    double p95Step = 0.0;
    if (!nonZeroSteps.empty()) {
        const double sum = std::accumulate(nonZeroSteps.begin(), nonZeroSteps.end(), 0.0);
        meanStep = sum / static_cast<double>(nonZeroSteps.size());
        std::sort(nonZeroSteps.begin(), nonZeroSteps.end());
        const std::size_t p95Idx = (std::min)(
            nonZeroSteps.size() - 1u,
            static_cast<std::size_t>(std::ceil(0.95 * static_cast<double>(nonZeroSteps.size()))) - 1u);
        p95Step = nonZeroSteps[p95Idx];
    }

    MouseTextureStats stats{};
    stats.measuredHz = measuredHz;
    stats.durationMs = static_cast<double>(spanUs) / 1000.0;
    stats.totalRawPackets = static_cast<std::uint32_t>(sorted.size());
    stats.activeWindowSamples = static_cast<std::uint32_t>(kWindow);
    stats.zeroPacketRatio = static_cast<double>(zeroCount) / static_cast<double>(kWindow);
    stats.meanStepSize = meanStep;
    stats.p95StepSize = p95Step;
    stats.signFlipRate = (signTransitions > 0u)
        ? static_cast<double>(signFlips) / static_cast<double>(signTransitions)
        : 0.0;
    stats.valid = (nonZeroSteps.size() >= 12u) && std::isfinite(meanStep) && std::isfinite(p95Step);

    outProfile.stats = stats;
    outProfile.loaded = stats.valid;
    if (!stats.valid && outError)
        *outError = "Extracted texture window did not contain enough valid non-zero steps.";
    return stats.valid;
}

bool RawInputTextureCalibrator::SaveProfileAtomic(const MouseTextureProfile& profile,
                                                  const std::string& profilesDir,
                                                  std::string* outSavedPath,
                                                  std::string* outError)
{
    const std::string cleanName = SanitizeProfileName(profile.name);
    const std::string targetUtf8 = BuildProfileFilePath(cleanName, profilesDir);
    const std::filesystem::path targetPath(Utf8ToWide(targetUtf8));

    rapidjson::StringBuffer sb;
    rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(sb);
    writer.SetIndent(' ', 2);

    writer.StartObject();
    writer.Key("schemaVersion"); writer.Uint(1);
    writer.Key("name"); writer.String(cleanName.c_str());
    writer.Key("coordConvention"); writer.String(profile.coordConvention.empty() ? "win32_raw_y_down" : profile.coordConvention.c_str());
    writer.Key("source"); writer.String("win32_wm_input_raw");
    writer.Key("capturedAtEpochMs"); writer.Uint64(profile.capturedAtEpochMs);

    writer.Key("stats");
    writer.StartObject();
    writer.Key("measuredHz"); writer.Double(profile.stats.measuredHz);
    writer.Key("durationMs"); writer.Double(profile.stats.durationMs);
    writer.Key("totalRawPackets"); writer.Uint(profile.stats.totalRawPackets);
    writer.Key("activeWindowSamples"); writer.Uint(profile.stats.activeWindowSamples);
    writer.Key("zeroPacketRatio"); writer.Double(profile.stats.zeroPacketRatio);
    writer.Key("meanStepSize"); writer.Double(profile.stats.meanStepSize);
    writer.Key("p95StepSize"); writer.Double(profile.stats.p95StepSize);
    writer.Key("signFlipRate"); writer.Double(profile.stats.signFlipRate);
    writer.Key("valid"); writer.Bool(profile.stats.valid);
    writer.EndObject();

    writer.Key("samples");
    writer.SetFormatOptions(rapidjson::kFormatSingleLineArray);
    writer.StartArray();
    for (const auto& s : profile.samples) {
        writer.StartArray();
        writer.Int(s.dx);
        writer.Int(s.dy);
        writer.EndArray();
    }
    writer.EndArray();
    writer.EndObject();

    const std::string payload(sb.GetString(), sb.GetSize());
    if (!WriteBytesAtomicWin32(targetPath, payload, outError))
        return false;

    if (outSavedPath)
        *outSavedPath = targetUtf8;
    return true;
}

bool RawInputTextureCalibrator::LoadProfile(const std::string& profileNameOrPath,
                                            const std::string& profilesDir,
                                            MouseTextureProfile& outProfile,
                                            std::string* outError)
{
    outProfile = MouseTextureProfile{};

    std::filesystem::path filePath(Utf8ToWide(profileNameOrPath));
    std::error_code ec;
    if (!std::filesystem::is_regular_file(filePath, ec)) {
        const std::string built = BuildProfileFilePath(profileNameOrPath, profilesDir);
        filePath = std::filesystem::path(Utf8ToWide(built));
    }

    if (!std::filesystem::is_regular_file(filePath, ec)) {
        if (outError)
            *outError = "Mouse texture profile not found: " + WideToUtf8(filePath.wstring());
        return false;
    }

    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) {
        if (outError)
            *outError = "Failed to open mouse texture profile: " + WideToUtf8(filePath.wstring());
        return false;
    }

    std::ostringstream ss;
    ss << ifs.rdbuf();
    const std::string content = ss.str();

    rapidjson::Document doc;
    doc.Parse(content.c_str(), content.size());
    if (doc.HasParseError() || !doc.IsObject()) {
        if (outError)
            *outError = "Malformed JSON in mouse texture profile.";
        return false;
    }

    if (!doc.HasMember("samples") || !doc["samples"].IsArray() ||
        doc["samples"].Size() != Abi::kRendererProfileSampleCount) {
        if (outError)
            *outError = "Mouse texture profile must contain exactly 256 [dx, dy] samples.";
        return false;
    }

    outProfile.name = (doc.HasMember("name") && doc["name"].IsString())
        ? SanitizeProfileName(doc["name"].GetString())
        : SanitizeProfileName(profileNameOrPath);
    outProfile.coordConvention = (doc.HasMember("coordConvention") && doc["coordConvention"].IsString())
        ? std::string(doc["coordConvention"].GetString())
        : std::string("win32_raw_y_down");
    if (doc.HasMember("capturedAtEpochMs") && doc["capturedAtEpochMs"].IsUint64())
        outProfile.capturedAtEpochMs = doc["capturedAtEpochMs"].GetUint64();

    const auto& arr = doc["samples"];
    for (rapidjson::SizeType i = 0; i < arr.Size(); ++i) {
        const auto& item = arr[i];
        if (!item.IsArray() || item.Size() != 2u || !item[0].IsInt() || !item[1].IsInt()) {
            if (outError)
                *outError = "Invalid sample pair in mouse texture profile.";
            return false;
        }
        outProfile.samples[i].dx = ClampInt16(item[0].GetInt());
        outProfile.samples[i].dy = ClampInt16(item[1].GetInt());
    }

    if (doc.HasMember("stats") && doc["stats"].IsObject()) {
        const auto& st = doc["stats"];
        if (st.HasMember("measuredHz") && st["measuredHz"].IsNumber())
            outProfile.stats.measuredHz = st["measuredHz"].GetDouble();
        if (st.HasMember("durationMs") && st["durationMs"].IsNumber())
            outProfile.stats.durationMs = st["durationMs"].GetDouble();
        if (st.HasMember("totalRawPackets") && st["totalRawPackets"].IsUint())
            outProfile.stats.totalRawPackets = st["totalRawPackets"].GetUint();
        if (st.HasMember("activeWindowSamples") && st["activeWindowSamples"].IsUint())
            outProfile.stats.activeWindowSamples = st["activeWindowSamples"].GetUint();
        if (st.HasMember("zeroPacketRatio") && st["zeroPacketRatio"].IsNumber())
            outProfile.stats.zeroPacketRatio = st["zeroPacketRatio"].GetDouble();
        if (st.HasMember("meanStepSize") && st["meanStepSize"].IsNumber())
            outProfile.stats.meanStepSize = st["meanStepSize"].GetDouble();
        if (st.HasMember("p95StepSize") && st["p95StepSize"].IsNumber())
            outProfile.stats.p95StepSize = st["p95StepSize"].GetDouble();
        if (st.HasMember("signFlipRate") && st["signFlipRate"].IsNumber())
            outProfile.stats.signFlipRate = st["signFlipRate"].GetDouble();
        if (st.HasMember("valid") && st["valid"].IsBool())
            outProfile.stats.valid = st["valid"].GetBool();
    } else {
        outProfile.stats.activeWindowSamples = static_cast<std::uint32_t>(Abi::kRendererProfileSampleCount);
        outProfile.stats.valid = true;
    }

    outProfile.sourcePath = WideToUtf8(filePath.wstring());
    outProfile.loaded = true;
    return true;
}

std::vector<std::string> RawInputTextureCalibrator::EnumerateProfiles(const std::string& profilesDir)
{
    std::vector<std::string> names;
    const std::filesystem::path dir = profilesDir.empty()
        ? std::filesystem::path("profiles")
        : std::filesystem::path(Utf8ToWide(profilesDir));

    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
        return names;

    const std::string prefix(kProfileFilePrefix);
    const std::string suffix(kProfileFileSuffix);

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec || !entry.is_regular_file())
            continue;
        const std::string fname = WideToUtf8(entry.path().filename().wstring());
        if (fname.size() > prefix.size() + suffix.size() &&
            fname.rfind(prefix, 0) == 0 &&
            fname.compare(fname.size() - suffix.size(), suffix.size(), suffix) == 0) {
            names.push_back(fname.substr(prefix.size(), fname.size() - prefix.size() - suffix.size()));
        }
    }

    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

} // namespace OW::Humanizer
