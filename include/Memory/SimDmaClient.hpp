#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <string>
#include <vector>

#include "Memory/DmaDeviceConfig.hpp"
#include "SimBusModel.hpp"
#include "SimDmaProtocol.hpp"

class SimDmaClient {
public:
    struct ScatterReq {
        uint64_t address = 0;
        void* buffer = nullptr;
        size_t size = 0;
        DWORD* bytesRead = nullptr;
    };

    SimDmaClient() = default;
    ~SimDmaClient();

    SimDmaClient(const SimDmaClient&) = delete;
    SimDmaClient& operator=(const SimDmaClient&) = delete;

    bool Init(const DmaDeviceConfig& cfg);
    void Close();
    bool IsInitialized() const;

    bool RefreshMetadata() const;
    DWORD GetPidFromName(const std::string& name) const;
    bool Attach(DWORD pid, uint64_t& baseOut, uint32_t& sizeOut, uint64_t& generationOut);
    void Detach();

    bool CheckSessionHealth() const;
    bool CheckAttachedAlive() const;
    bool FixCr3() const;

    bool Read(uint64_t va, void* dst, size_t size, const std::atomic<bool>& cancel, bool isRay = false) const;
    bool Write(uint64_t va, const void* src, size_t size, const std::atomic<bool>& cancel) const;
    bool ExecuteScatter(const std::vector<ScatterReq>& reqs, const std::atomic<bool>& cancel) const;
    uint64_t FindSignature(const char* sig, uint64_t start, uint64_t end, const std::atomic<bool>& cancel) const;

    bool ReadVirtualKeys(uint8_t outKeys[256]) const;
    bool ReadHostInteraction(ecs_sim::HostInteractionShm& out) const;

    ecs_sim::SimBusStatsSnapshot SnapshotBusStats() const;
    void ResetBusStats();
    void NotifyCancel();

    uint64_t AttachedImageBase() const;
    uint32_t AttachedImageSize() const;
    uint64_t AttachedGeneration() const;
    DWORD AttachedPid() const;
    ecs_sim::SimBusProfile ActiveProfile() const;
    std::string SessionName() const;

private:
    bool TryEnsureMappingOpen() const;

    std::atomic<bool> initialized_{ false };
    mutable std::shared_mutex mappingMutex_;
    mutable ecs_sim::SharedArenaMapping mapping_;
    std::string sessionName_ = ecs_sim::kDefaultSessionName;

    bool attached_ = false;
    uint32_t attachedPid_ = 0;
    uint64_t attachedGeneration_ = 0;
    uint64_t attachedImageBase_ = 0;
    uint32_t attachedImageSize_ = 0;

    mutable ecs_sim::SimBusModel bus_;
};
