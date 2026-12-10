#pragma once
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>

#include "Protocol.hpp"

#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <iostream>
#include <mutex>
#include <math.h>
#include <random>
#include <string>
#include <thread>
#include <vector>

class KmBoxNetMouse
{
public:
    soft_mouse_t MouseData{};
public:
    // Move mouse by relative offset
    int Move(int x, int y);
    // Move mouse on 1kHz raw-count direct path (never coalesced in the UDP queue)
    int MoveNoCoalesce(int x, int y);
    // Move mouse with automatic trajectory over given runtime
    int Move_Auto(int x, int y, int Runtime);
    // Left mouse button
    int Left(bool Down);
    // Right mouse button
    int Right(bool Down);
    // Middle mouse button
    int Middle(bool Down);
};

class KmBoxNetKeyboard
{
public:
    std::thread t_Listen;
    WORD MonitorPort;
    SOCKET s_ListenSocket = 0;
    std::atomic<bool> ListenerRuned{ false };
    std::mutex monitorMutex;
    std::condition_variable monitorStartCv;
    bool monitorStartResolved = false;
    int monitorStartStatus = err_creat_socket;
    std::atomic<unsigned long long> inputPacketCount{ 0 };
    uint64_t inputSampledAtMs = 0; // guarded by monitorMutex
    std::atomic<unsigned char> lastLoggedMouseButtons{ 0 };
    std::atomic<DWORD> listenerThreadId{ 0 };
    std::atomic<bool> physicalMotionStreamActive_{ false };
    std::atomic<int> pendingPhysDx_{ 0 };
    std::atomic<int> pendingPhysDy_{ 0 };
public:
    standard_keyboard_report_t hw_Keyboard;
    standard_mouse_report_t hw_Mouse;
public:
    ~KmBoxNetKeyboard();
    void ListenThread();
    int StartMonitor(WORD Port);
    void EndMonitor();
    unsigned long long InputPacketCount() const;
    V2::Output::PhysicalInputSnapshot PhysicalInput();
    bool SetPhysicalMotionStreamEnabled(bool enabled) noexcept;
    bool DrainPhysicalMotion(int& outDx, int& outDy) noexcept;
    void AccumulatePhysicalMotionDelta(int dx, int dy) noexcept;
public:
    bool IsMouseButtonPressed(int vkButton);
    bool GetKeyState(WORD vKey);
};

class KmBoxNetBackend
{
public:
    enum class LifecycleState : int {
        Stopped = 0,
        Starting,
        Running,
        Stopping
    };

private:
    SOCKADDR_IN AddrServer;
    SOCKET s_Client = 0;
    client_data ReceiveData;
    client_data PostData;
    std::string configuredIp;
    WORD configuredPort = 0;
    std::string configuredMac;
    std::mt19937 randomEngine;
    bool wsaStarted = false;

    std::atomic<OutputConnectionState> connectionState{ OutputConnectionState::Disconnected };
    std::atomic<LifecycleState> lifecycleState{ LifecycleState::Stopped };
    std::atomic<bool> queueRunning{ false };
    std::atomic<bool> heartbeatRunning{ false };

    std::mutex lifecycleMutex;
    std::mutex sendMutex;
    std::mutex dataMutex;
    std::mutex mouseStateMutex;
    std::mutex keyboardStateMutex;
    std::mutex reconnectMutex;
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::mutex heartbeatMutex;
    std::condition_variable heartbeatCv;
    std::deque<OutputQueuedNetCommand> commandQueue;
    std::thread queueThread;
    std::thread heartbeatThread;
    std::atomic<DWORD> queueThreadId{ 0 };
    std::atomic<DWORD> heartbeatThreadId{ 0 };
    std::atomic<unsigned long long> outputSendCount{ 0 };
    std::atomic<bool> rawCountNoCoalesceMode_{ false };
    std::function<int(unsigned int, const client_data&, int)> safetySendOverride;
    unsigned char desiredKeyboardModifierMask = 0;
    std::array<unsigned char, 10> desiredKeyboardUsages{};
    unsigned char lastSentKeyboardModifierMask = 0;
    std::array<unsigned char, 10> lastSentKeyboardUsages{};
    unsigned int lastSentMouseButtonStateMask = 0;
private:
    int NetHandler();
    int SendData(int DataLength);
    int SendPacketWithRetry(client_data& packet, int DataLength, OutputCommandType Type);
    int SendPacketOnce(client_data& packet, int DataLength, OutputCommandType Type);
    int EnqueueCommand(const OutputQueuedNetCommand& Command);
    int ExecuteSafetyReleaseAll();
    int SendSynchronousCommand(unsigned int Cmd, unsigned int RandValue, int DataLength,
        OutputCommandType Type, client_data* PacketOverride = nullptr);
    client_data BuildPacket(unsigned int Cmd, unsigned int RandValue);
    void StampPacketForSend(client_data& Packet);
    unsigned int NextRandom();
    void SetConnectionState(OutputConnectionState State);
    bool ConfigureSocketTimeouts(SOCKET SocketHandle);
    void CloseSocket();
    bool OpenSocket();
    int ConnectLocked();
    bool EnsureConnected();
    bool LifecycleAllowsReconnect() const;
    bool IsOwnedWorkerThread() const;
    void StartWorkers();
    void StopWorkers();
    void CompletePendingCommands(int Status);
    void ClearDesiredKeyboardReport();
    void ClearLastSentKeyboardReport();
    void QueueWorkerLoop();
    void HeartbeatLoop();
    int SetMouseButton(unsigned int Mask, bool Down, unsigned int Cmd, bool Force = false);
public:
    friend class OutputQueueSelfTestAccess;
    friend class OutputLifecycleSelfTestAccess;
    friend class Transport1kHzSelfTestAccess;
    KmBoxNetBackend();
    ~KmBoxNetBackend();
    void SetRawCountNoCoalesceMode(bool enabled) noexcept;
    bool IsRawCountNoCoalesceMode() const noexcept;
    int RecoverMousePassthrough();
    int ForceReleaseMouseButton(int button);
    int ForceReleaseMouseButtons();
    int ReleaseAllOutputAndWait(std::chrono::milliseconds Timeout);
    int Shutdown(std::chrono::milliseconds Timeout = std::chrono::milliseconds(500));
    int SetMouseButtonStateMask(unsigned int StateMask, bool Force = false);
    int MaskMouse(unsigned int Mask);
    // Queue a mask command with a completion token. The token is resolved by
    // the queue worker only after suppression/transport handling finishes.
    int MaskMouseTracked(
        unsigned int Mask,
        const std::shared_ptr<OutputCommandCompletion>& Completion);
    bool CancelQueuedMouseMask(
        const std::shared_ptr<OutputCommandCompletion>& Completion);
    // Emergency ordering for a timed-out, possibly in-flight mask: this
    // cleanup is placed directly behind the worker's current command even if
    // the bounded queue is otherwise full.
    int QueueMouseUnmaskCleanup(
        const std::shared_ptr<OutputCommandCompletion>& Completion);
    int UnmaskAll();
    int UnmaskAllTracked(
        const std::shared_ptr<OutputCommandCompletion>& Completion);
    static bool BuildKeyboardReport(
        unsigned char modifierMask,
        const std::vector<unsigned char>& usages,
        soft_keyboard_t& report);
    static bool BuildKeyboardReport(unsigned char HidCode, bool Down, soft_keyboard_t& Report);
    int SendKeyboardReport(
        unsigned char modifierMask,
        const std::vector<unsigned char>& usages,
        OutputIntent intent);
    int SendKeyboardReport(
        unsigned char modifierMask,
        const std::vector<unsigned char>& usages);
    int SendKeyboardKey(unsigned char hidCode, bool down);
    OutputConnectionState GetConnectionState() const;
    LifecycleState GetLifecycleState() const;
    bool IsConnected() const;
    // Initialize device connection
    int InitDevice(const std::string& IP, WORD Port, const std::string& Mac);
    // Reboot the device
    int RebootDevice();
    // Set network configuration
    int SetConfig(const std::string& IP, WORD Port);
public:
    friend class KmBoxNetMouse;
    KmBoxNetMouse Mouse;
    friend class KmBoxNetKeyboard;
    KmBoxNetKeyboard KeyBoard;
};

namespace V2::Output
{
    extern KmBoxNetBackend KmBoxNetMgr;
}
