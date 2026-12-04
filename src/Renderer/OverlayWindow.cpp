#include "Renderer/Overlay.hpp"
#include "Utils/Config.hpp"
#include "Utils/Diagnostics.hpp"
#include <shobjidl.h>

#pragma comment(lib, "ole32.lib")

bool Overlay::InitializeWindowServices() {
    const DWORD thread = GetCurrentThreadId();
    if (m_windowServicesThread)
        return m_windowServicesThread == thread;

    // Shell and text-input services belong to the UI thread's whole window
    // lifetime. A temporary taskbar call must not tear down their apartment
    // while the windows and their IME contexts are still alive.
    const HRESULT result = CoInitializeEx(nullptr,
        COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(result)) {
        Diagnostics::Error("Overlay UI COM initialization failed: hr=0x%08lx.", result);
        return false;
    }
    m_windowServicesThread = thread;
    m_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    return true;
}

void Overlay::ResetTaskbarList() {
    if (m_taskbarList) {
        m_taskbarList->Release();
        m_taskbarList = nullptr;
    }
    m_taskbarFullscreenApplied = false;
    m_taskbarFullscreenState = false;
    m_taskbarFullscreenCanvas = nullptr;
    m_taskbarFullscreenMenu = nullptr;
}

void Overlay::OnTaskbarCreated() {
    if (!m_windowServicesThread || m_windowServicesThread != GetCurrentThreadId())
        return;
    ResetTaskbarList();
}

void Overlay::MarkFullscreenCached(bool fullscreen) {
    if (!m_windowServicesThread || m_windowServicesThread != GetCurrentThreadId())
        return;
    if (m_taskbarFullscreenApplied &&
        m_taskbarFullscreenState == fullscreen &&
        m_taskbarFullscreenCanvas == m_canvasHWnd &&
        m_taskbarFullscreenMenu == m_menuHWnd) {
        return;
    }

    auto tryApply = [&]() -> HRESULT {
        if (!m_taskbarList) {
            ITaskbarList2* taskbar = nullptr;
            HRESULT hr = CoCreateInstance(__uuidof(TaskbarList), nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(&taskbar));
            if (FAILED(hr) || !taskbar)
                return FAILED(hr) ? hr : E_FAIL;
            hr = taskbar->HrInit();
            if (FAILED(hr)) {
                taskbar->Release();
                return hr;
            }
            m_taskbarList = taskbar;
        }
        HRESULT hrCanvas = S_OK;
        HRESULT hrMenu = S_OK;
        if (m_canvasHWnd && IsWindow(m_canvasHWnd))
            hrCanvas = m_taskbarList->MarkFullscreenWindow(m_canvasHWnd, fullscreen ? TRUE : FALSE);
        if (m_menuHWnd && IsWindow(m_menuHWnd))
            hrMenu = m_taskbarList->MarkFullscreenWindow(m_menuHWnd, fullscreen ? TRUE : FALSE);
        return FAILED(hrCanvas) ? hrCanvas : hrMenu;
    };

    const bool wasCached = (m_taskbarList != nullptr);
    HRESULT hr = tryApply();
    if (FAILED(hr)) {
        // Handle RPC/Explorer restart failure by resetting cached proxy; retry once if stale.
        ResetTaskbarList();
        if (wasCached)
            hr = tryApply();
    }
    if (SUCCEEDED(hr)) {
        m_taskbarFullscreenApplied = true;
        m_taskbarFullscreenState = fullscreen;
        m_taskbarFullscreenCanvas = m_canvasHWnd;
        m_taskbarFullscreenMenu = m_menuHWnd;
    }
}

void Overlay::ShutdownWindowServices() {
    if (!m_windowServicesThread)
        return;
    if (m_windowServicesThread != GetCurrentThreadId()) {
        Diagnostics::Error("Overlay UI COM shutdown attempted on a different thread.");
        return;
    }
    // Release cached shell COM interfaces before tearing down the STA apartment.
    ResetTaskbarList();
    // S_OK and S_FALSE both acquire one reference; release only our reference,
    // after both windows and all UI resources have finished their callbacks.
    m_windowServicesThread = 0;
    CoUninitialize();
}

// 【功能约定：Minimize Overlay；2026-10-19 补充，供用户阅读及后续 Agent 维护】
// 用户的用途：调试时观察 Overlay，随后临时收起整层覆盖画面，查看 Codex 的工作结果或其他软件。
// 两种操作必须区分：
//   1. 正常按 Home：只开关设置菜单，画布仍显示，方便继续观察绘制。
//   2. Minimize Overlay：隐藏整个画布，把菜单最小化到任务栏，真正让出屏幕。
// 整层收起后，按一次菜单热键（默认 Home）或从任务栏恢复，必须同时找回画布和可操作菜单。
// 2026-11-04：失焦只让出置顶，不自动收起；点击空白区、Win 和 Alt+Tab 后仍保持窗口可见。
// 维护约束：除非用户明确修改上述交互，后续 Agent 不得把它改回“只最小化菜单、画布继续盖着”，
// 也不得禁用收起状态下的恢复热键，或为维持 render_fps 而重新显示已经隐藏的画布。
// 改动窗口、失焦、热键或渲染循环时，应一起核对 Overlay.cpp 的相关保护及 OverlayWindowSelfTest。
// 详细用途见 docs/UNLEASHED_DEVELOPMENT_GUIDE.zh-CN.md 的“Minimize Overlay 的用途和行为约定”。
// 本文件只控制窗口展示，正式程序与原生窗口回归共用；最小化不代表停止后台连接和采集线程。
void Overlay::MinimizeToTaskbar() {
    if (m_minimizedToTaskbar || !IsWindow(m_menuHWnd) || !IsWindow(m_canvasHWnd))
        return;

    // 先记录“整层已收起”，再操作窗口：ShowWindow 会同步触发激活/尺寸消息，顺序反了可能立刻恢复。
    m_minimizedToTaskbar = true;
    MarkFullscreenCached(false);
    OW::Config::Menu = false;
    if (GetCapture() == m_menuHWnd)
        ReleaseCapture();
    // 这一行负责让出整块覆盖画面；仅把下面的菜单最小化，无法实现用户查看 Codex 的用途。
    ShowWindow(m_canvasHWnd, SW_HIDE);
    // Preserve the APPWINDOW taskbar/Alt+Tab entry without reactivating it when
    // the user has already switched to another application.
    ShowWindow(m_menuHWnd, SW_SHOWMINNOACTIVE);
    Diagnostics::Info("Overlay minimized: canvas hidden; restore with menu hotkey or taskbar.");
}

void Overlay::RestoreFromTaskbar() {
    if (!m_minimizedToTaskbar)
        return;

    // 画布和菜单必须一起恢复；先退出收起状态，避免同步消息重入时重复恢复。
    m_minimizedToTaskbar = false;
    m_lastCanvasBoundsRefreshMs = 0;
    m_lastMenuRenderMs = 0;
    OW::Config::Menu = true;

    ShowWindow(m_canvasHWnd, SW_SHOWNOACTIVATE);
    ShowWindow(m_menuHWnd, SW_RESTORE);
    SetWindowsTopmost(true);
    SetForegroundWindow(m_menuHWnd);
    Diagnostics::Info("Overlay restored: canvas and menu visible.");
}

void Overlay::ToggleMenu() {
    // 收起状态下的一次 Home 是“恢复整层”，不能只翻转 Menu，也不能随后再把刚恢复的菜单关掉。
    // Windows 的“显示桌面”等操作可能绕过 SC_MINIMIZE，必须同时检查实际窗口状态。
    if (m_minimizedToTaskbar || IsIconic(m_menuHWnd) || IsIconic(m_canvasHWnd)) {
        m_minimizedToTaskbar = true;
        RestoreFromTaskbar();
        return;
    }
    OW::Config::Menu = !OW::Config::Menu.load(std::memory_order_acquire);
    UpdateWindowVisibility();
}

void Overlay::HideMenu() {
    // 普通关菜单后仍保持画布可见。
    OW::Config::Menu = false;
    UpdateWindowVisibility();
}

void Overlay::OnMenuActivated() {
    RestoreFromTaskbar();
    SetWindowsTopmost(true);
}

void Overlay::OnMenuDeactivated(HWND activatedWindow) {
    if (m_minimizedToTaskbar)
        return;
    DWORD processId = 0;
    if (activatedWindow) {
        GetWindowThreadProcessId(activatedWindow, &processId);
        if (processId == GetCurrentProcessId())
            return;
    }
    SetWindowsTopmost(false);
}

void Overlay::SetWindowsTopmost(bool topmost) {
    bool changed = false;
    // Raise the canvas before the menu, and lower the menu before the canvas.
    const HWND windows[] = {topmost ? m_canvasHWnd : m_menuHWnd,
                            topmost ? m_menuHWnd : m_canvasHWnd};
    for (HWND window : windows) {
        if (!IsWindow(window))
            continue;
        // Transparent click-through canvas never blocks other apps; keep it topmost
        // so ESP/HUD stays visible over the desktop and underlying windows.
        if (!topmost && window == m_canvasHWnd && m_canvasTransparentBackground)
            continue;
        const bool isTopmost = (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        if (!topmost && !isTopmost)
            continue;
        // BOTTOM also removes TOPMOST and keeps the newly selected application unobscured.
        SetWindowPos(window, topmost ? HWND_TOPMOST : HWND_BOTTOM, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        changed = true;
    }
    if (changed)
        MarkFullscreenCached(topmost && !m_canvasTransparentBackground);
}

void Overlay::UpdateWindowVisibility() {
    if (!m_menuHWnd || m_minimizedToTaskbar)
        return;

    const bool shouldShowMenu = OW::Config::Menu;
    const bool isVisible = IsWindowVisible(m_menuHWnd) != FALSE;
    if (shouldShowMenu && !isVisible) {
        ShowWindow(m_menuHWnd, SW_SHOW);
        SetForegroundWindow(m_menuHWnd);
        OnMenuActivated();
    } else if (!shouldShowMenu && isVisible) {
        // Closing settings keeps focus on the opaque full-screen canvas, not the desktop.
        // In transparent mode the canvas is non-activating click-through.
        if (!m_canvasTransparentBackground && GetForegroundWindow() == m_menuHWnd)
            SetForegroundWindow(m_canvasHWnd);
        ShowWindow(m_menuHWnd, SW_HIDE);
    }
}
