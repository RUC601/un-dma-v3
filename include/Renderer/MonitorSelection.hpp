#pragma once

#include <Windows.h>
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace OW::OverlayMonitor {

struct MonitorInfo {
    std::string deviceName;
    std::string friendlyName;
    int x = 0;
    int y = 0;
    UINT width = 0;
    UINT height = 0;
    bool isPrimary = false;
};

struct ResolutionResult {
    int x = 0;
    int y = 0;
    UINT width = 1;
    UINT height = 1;
    std::string activeDeviceName;
    bool matchedRequested = true;
    bool usedFallbackPrimary = false;
};

inline std::string WideToUtf8(const wchar_t* wide) {
    if (!wide || !wide[0])
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1)
        return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

inline std::vector<MonitorInfo> SortMonitors(std::vector<MonitorInfo> monitors) {
    std::stable_sort(monitors.begin(), monitors.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        if (a.isPrimary != b.isPrimary)
            return a.isPrimary;
        if (a.x != b.x)
            return a.x < b.x;
        if (a.y != b.y)
            return a.y < b.y;
        return a.deviceName < b.deviceName;
    });
    return monitors;
}

inline ResolutionResult ResolveTargetMonitorBounds(
    const std::vector<MonitorInfo>& monitors,
    const std::string& requestedDeviceName,
    UINT fallbackWidth,
    UINT fallbackHeight)
{
    ResolutionResult result{};
    result.width = fallbackWidth > 0 ? fallbackWidth : 1u;
    result.height = fallbackHeight > 0 ? fallbackHeight : 1u;

    if (monitors.empty()) {
        result.matchedRequested = requestedDeviceName.empty();
        result.usedFallbackPrimary = !requestedDeviceName.empty();
        return result;
    }

    auto fillFrom = [&](const MonitorInfo& mon, bool matched, bool fallbackPrimary) {
        result.x = mon.x;
        result.y = mon.y;
        result.width = mon.width > 0 ? mon.width : 1u;
        result.height = mon.height > 0 ? mon.height : 1u;
        result.activeDeviceName = mon.deviceName;
        result.matchedRequested = matched;
        result.usedFallbackPrimary = fallbackPrimary;
        return result;
    };

    if (!requestedDeviceName.empty()) {
        for (const auto& mon : monitors) {
            if (mon.deviceName == requestedDeviceName && mon.width > 0 && mon.height > 0)
                return fillFrom(mon, true, false);
        }
    }

    for (const auto& mon : monitors) {
        if (mon.isPrimary && mon.width > 0 && mon.height > 0)
            return fillFrom(mon, requestedDeviceName.empty(), !requestedDeviceName.empty());
    }

    const MonitorInfo* largest = nullptr;
    long long bestArea = 0;
    for (const auto& mon : monitors) {
        const long long area = static_cast<long long>(mon.width) * static_cast<long long>(mon.height);
        if (area > bestArea) {
            bestArea = area;
            largest = &mon;
        }
    }
    if (largest)
        return fillFrom(*largest, requestedDeviceName.empty(), !requestedDeviceName.empty());

    result.matchedRequested = requestedDeviceName.empty();
    result.usedFallbackPrimary = !requestedDeviceName.empty();
    return result;
}

inline std::string FormatMonitorLabel(const MonitorInfo& info, size_t oneBasedIndex, bool chinese) {
    char buf[256] = {};
    const char* primaryTag = info.isPrimary ? (chinese ? " (主屏)" : " (Primary)") : "";
    if (!info.friendlyName.empty()) {
        std::snprintf(buf, sizeof(buf), "#%zu · %s · %ux%u%s",
                      oneBasedIndex,
                      info.friendlyName.c_str(),
                      static_cast<unsigned>(info.width),
                      static_cast<unsigned>(info.height),
                      primaryTag);
    } else if (!info.deviceName.empty()) {
        std::string shortDev = info.deviceName;
        const size_t slash = shortDev.find_last_of("\\/");
        if (slash != std::string::npos && slash + 1 < shortDev.size())
            shortDev = shortDev.substr(slash + 1);
        std::snprintf(buf, sizeof(buf), "#%zu · %s · %ux%u%s",
                      oneBasedIndex,
                      shortDev.c_str(),
                      static_cast<unsigned>(info.width),
                      static_cast<unsigned>(info.height),
                      primaryTag);
    } else {
        std::snprintf(buf, sizeof(buf), "#%zu · %ux%u%s",
                      oneBasedIndex,
                      static_cast<unsigned>(info.width),
                      static_cast<unsigned>(info.height),
                      primaryTag);
    }
    return buf;
}

inline std::string QueryFriendlyMonitorName(const wchar_t* gdiDeviceName) {
    if (!gdiDeviceName || !gdiDeviceName[0])
        return {};

    // First try DisplayConfig (gives actual EDID monitor model name like "DELL U2723QE").
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS &&
        pathCount > 0 && modeCount > 0) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                               &modeCount, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < pathCount; ++i) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
                sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                sourceName.header.size = sizeof(sourceName);
                sourceName.header.adapterId = paths[i].sourceInfo.adapterId;
                sourceName.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS)
                    continue;
                if (_wcsicmp(sourceName.viewGdiDeviceName, gdiDeviceName) != 0)
                    continue;

                DISPLAYCONFIG_TARGET_DEVICE_NAME targetName{};
                targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
                targetName.header.size = sizeof(targetName);
                targetName.header.adapterId = paths[i].targetInfo.adapterId;
                targetName.header.id = paths[i].targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&targetName.header) == ERROR_SUCCESS &&
                    targetName.flags.friendlyNameFromEdid &&
                    targetName.monitorFriendlyDeviceName[0] != L'\0') {
                    std::string name = WideToUtf8(targetName.monitorFriendlyDeviceName);
                    if (!name.empty())
                        return name;
                }
            }
        }
    }

    // Fallback to EnumDisplayDevicesW monitor description.
    DISPLAY_DEVICEW monitorDev{};
    monitorDev.cb = sizeof(monitorDev);
    if (EnumDisplayDevicesW(gdiDeviceName, 0, &monitorDev, 0) && monitorDev.DeviceString[0] != L'\0') {
        return WideToUtf8(monitorDev.DeviceString);
    }
    return {};
}

inline std::vector<MonitorInfo> EnumerateOverlayMonitors() {
    std::vector<MonitorInfo> result;
    auto callback = [](HMONITOR monitor, HDC, LPRECT, LPARAM lParam) -> BOOL {
        auto* list = reinterpret_cast<std::vector<MonitorInfo>*>(lParam);
        if (!list)
            return TRUE;

        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info))
            return TRUE;

        const int width = info.rcMonitor.right - info.rcMonitor.left;
        const int height = info.rcMonitor.bottom - info.rcMonitor.top;
        if (width <= 0 || height <= 0)
            return TRUE;

        MonitorInfo entry{};
        entry.deviceName = WideToUtf8(info.szDevice);
        entry.friendlyName = QueryFriendlyMonitorName(info.szDevice);
        entry.x = info.rcMonitor.left;
        entry.y = info.rcMonitor.top;
        entry.width = static_cast<UINT>(width);
        entry.height = static_cast<UINT>(height);
        entry.isPrimary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
        list->push_back(std::move(entry));
        return TRUE;
    };

    EnumDisplayMonitors(nullptr, nullptr, callback, reinterpret_cast<LPARAM>(&result));
    return SortMonitors(std::move(result));
}

} // namespace OW::OverlayMonitor
