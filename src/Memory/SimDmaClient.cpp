#include "Memory/SimDmaClient.hpp"
#include "Memory/SignaturePattern.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <mutex>

namespace {

std::string ToLowerAscii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

bool IsSimulatedTargetProcessName(const std::string& name) {
    const std::string lower = ToLowerAscii(name);
    return lower == "overwatch.exe" || lower == "overwatch";
}

constexpr uint32_t kDataBlockingFaultMask =
    ecs_sim::kFaultCr3Unreadable |
    ecs_sim::kFaultSessionDown |
    ecs_sim::kFaultProcessDead;

} // namespace

SimDmaClient::~SimDmaClient() {
    Close();
}

bool SimDmaClient::Init(const DmaDeviceConfig& cfg) {
    Close();

    ecs_sim::SimBusProfile profile =
        ecs_sim::ParseBusProfileOrDefault(cfg.simProfile, ecs_sim::kProfileFpga35T);
    bool customized = false;
    if (cfg.hasSimRttUs) {
        profile.rttUs = cfg.simRttUs;
        customized = true;
    }
    if (cfg.hasSimPageUs) {
        profile.perPage4kUs = cfg.simPageUs;
        customized = true;
    }
    if (cfg.hasSimBwMbps && cfg.simBwMbps > 0.0) {
        profile.bandwidthMBps = cfg.simBwMbps;
        customized = true;
    }
    if (customized) {
        profile.id = ecs_sim::SimBusProfileId::Custom;
    }

    bus_.SetProfile(profile);
    bus_.ResetStats();
    bus_.ResetShutdown();

    {
        std::unique_lock<std::shared_mutex> lock(mappingMutex_);
        sessionName_ = cfg.simTarget.empty()
            ? std::string(ecs_sim::kDefaultSessionName)
            : cfg.simTarget;
        attached_ = false;
        attachedPid_ = 0;
        attachedGeneration_ = 0;
        attachedImageBase_ = 0;
        attachedImageSize_ = 0;

        // Target may not have created its FileMapping yet; opening is opportunistic here.
        mapping_.Open(sessionName_, /*readOnly=*/false);
        initialized_.store(true, std::memory_order_release);
    }

    return true;
}

void SimDmaClient::Close() {
    initialized_.store(false, std::memory_order_release);
    bus_.RequestShutdown();

    std::unique_lock<std::shared_mutex> lock(mappingMutex_);
    attached_ = false;
    attachedPid_ = 0;
    attachedGeneration_ = 0;
    attachedImageBase_ = 0;
    attachedImageSize_ = 0;
    mapping_.Close();
}

bool SimDmaClient::IsInitialized() const {
    return initialized_.load(std::memory_order_acquire);
}

bool SimDmaClient::TryEnsureMappingOpen() const {
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::shared_lock<std::shared_mutex> lock(mappingMutex_);
        if (mapping_.IsOpen()) {
            return true;
        }
    }
    std::unique_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }
    if (!mapping_.IsOpen()) {
        mapping_.Open(sessionName_, /*readOnly=*/false);
    }
    return mapping_.IsOpen();
}

bool SimDmaClient::RefreshMetadata() const {
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    bool shouldReopen = !mapping_.IsOpen();
    if (!shouldReopen) {
        const auto view = mapping_.View();
        if (!view.Valid()) {
            shouldReopen = true;
        } else {
            const auto* hdr = mapping_.Header();
            if (hdr->totalArenaSize != mapping_.MappedBytes()) {
                shouldReopen = true;
            } else if (!attached_ && hdr->alive.load(std::memory_order_acquire) == 0U) {
                shouldReopen = true;
            }
        }
    }

    if (shouldReopen) {
        if (mapping_.IsOpen()) {
            mapping_.Close();
        }
        mapping_.Open(sessionName_, /*readOnly=*/false);
    }

    if (mapping_.IsOpen() && mapping_.View().Valid()) {
        const uint32_t faults = mapping_.Header()->faultFlags.load(std::memory_order_acquire);
        if ((faults & ecs_sim::kFaultSessionDown) != 0U) {
            return false;
        }
    }

    // Metadata refresh succeeds even if the simulated target has not started yet.
    return true;
}

DWORD SimDmaClient::GetPidFromName(const std::string& name) const {
    if (!initialized_.load(std::memory_order_acquire) || !IsSimulatedTargetProcessName(name)) {
        return 0;
    }

    TryEnsureMappingOpen();

    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire) || !mapping_.IsOpen() || !mapping_.View().Valid()) {
        return 0;
    }

    auto* hdr = mapping_.Header();
    const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
    if ((faults & (ecs_sim::kFaultSessionDown | ecs_sim::kFaultProcessDead)) != 0U) {
        return 0;
    }
    if (hdr->alive.load(std::memory_order_acquire) == 0U) {
        return 0;
    }
    return static_cast<DWORD>(hdr->LoadTargetPid());
}

bool SimDmaClient::Attach(DWORD pid, uint64_t& baseOut, uint32_t& sizeOut, uint64_t& generationOut) {
    baseOut = 0;
    sizeOut = 0;
    generationOut = 0;

    if (!initialized_.load(std::memory_order_acquire) || pid == 0) {
        return false;
    }

    std::unique_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    if (!mapping_.IsOpen() || !mapping_.View().Valid() ||
        mapping_.Header()->totalArenaSize != mapping_.MappedBytes()) {
        if (mapping_.IsOpen()) {
            mapping_.Close();
        }
        if (!mapping_.Open(sessionName_, /*readOnly=*/false)) {
            return false;
        }
    }

    if (!mapping_.View().Valid()) {
        return false;
    }

    auto* hdr = mapping_.Header();
    const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
    if ((faults & (ecs_sim::kFaultSessionDown | ecs_sim::kFaultProcessDead)) != 0U) {
        return false;
    }
    if (hdr->alive.load(std::memory_order_acquire) == 0U) {
        return false;
    }

    const uint32_t livePid = hdr->LoadTargetPid();
    if (livePid == 0U || livePid != static_cast<uint32_t>(pid)) {
        return false;
    }

    const uint64_t gen = hdr->LoadCreationGeneration();
    if (hdr->imageBase == 0ULL || hdr->imageSize == 0U) {
        return false;
    }

    attached_ = true;
    attachedPid_ = livePid;
    attachedGeneration_ = gen;
    attachedImageBase_ = hdr->imageBase;
    attachedImageSize_ = hdr->imageSize;

    baseOut = attachedImageBase_;
    sizeOut = attachedImageSize_;
    generationOut = attachedGeneration_;
    return true;
}

void SimDmaClient::Detach() {
    std::unique_lock<std::shared_mutex> lock(mappingMutex_);
    attached_ = false;
    attachedPid_ = 0;
    attachedGeneration_ = 0;
    attachedImageBase_ = 0;
    attachedImageSize_ = 0;
}

bool SimDmaClient::CheckSessionHealth() const {
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    TryEnsureMappingOpen();

    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }
    if (!mapping_.IsOpen() || !mapping_.View().Valid()) {
        return true;
    }

    const uint32_t faults = mapping_.Header()->faultFlags.load(std::memory_order_acquire);
    return (faults & ecs_sim::kFaultSessionDown) == 0U;
}

bool SimDmaClient::CheckAttachedAlive() const {
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire) || !attached_ ||
        !mapping_.IsOpen() || !mapping_.View().Valid()) {
        return false;
    }

    auto* hdr = mapping_.Header();
    const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
    if ((faults & (ecs_sim::kFaultSessionDown | ecs_sim::kFaultProcessDead)) != 0U) {
        return false;
    }
    if (hdr->alive.load(std::memory_order_acquire) == 0U) {
        return false;
    }
    if (hdr->LoadTargetPid() != attachedPid_) {
        return false;
    }
    if (hdr->LoadCreationGeneration() != attachedGeneration_) {
        return false;
    }
    return true;
}

bool SimDmaClient::FixCr3() const {
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire) || !mapping_.IsOpen() || !mapping_.View().Valid()) {
        return false;
    }

    auto* hdr = mapping_.Header();
    const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
    if ((faults & kDataBlockingFaultMask) != 0U) {
        bus_.RecordFaultInjected();
        return false;
    }
    if (hdr->alive.load(std::memory_order_acquire) == 0U) {
        return false;
    }
    return true;
}

bool SimDmaClient::Read(uint64_t va, void* dst, size_t size,
                        const std::atomic<bool>& cancel, bool isRay) const {
    if (!initialized_.load(std::memory_order_acquire) || !dst || size == 0 ||
        cancel.load(std::memory_order_acquire)) {
        return false;
    }

    // SimBusModel only loads `cancel` (acquire), never modifies it.
    auto& cancelRef = const_cast<std::atomic<bool>&>(cancel);
    return bus_.ExecuteRead(va, size, cancelRef, [&]() -> bool {
        std::shared_lock<std::shared_mutex> lock(mappingMutex_);
        if (!initialized_.load(std::memory_order_acquire) || !attached_ ||
            !mapping_.IsOpen() || !mapping_.View().Valid()) {
            return false;
        }

        auto* hdr = mapping_.Header();
        const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
        if ((faults & kDataBlockingFaultMask) != 0U) {
            bus_.RecordFaultInjected();
            return false;
        }
        if (hdr->alive.load(std::memory_order_acquire) == 0U ||
            hdr->LoadTargetPid() != attachedPid_ ||
            hdr->LoadCreationGeneration() != attachedGeneration_) {
            return false;
        }

        return mapping_.View().ReadBytes(va, dst, size);
    }, isRay);
}

bool SimDmaClient::Write(uint64_t va, const void* src, size_t size,
                         const std::atomic<bool>& cancel) const {
    if (!initialized_.load(std::memory_order_acquire) || !src || size == 0 ||
        cancel.load(std::memory_order_acquire)) {
        return false;
    }

    auto& cancelRef = const_cast<std::atomic<bool>&>(cancel);
    return bus_.ExecuteWrite(va, size, cancelRef, [&]() -> bool {
        std::shared_lock<std::shared_mutex> lock(mappingMutex_);
        if (!initialized_.load(std::memory_order_acquire) || !attached_ ||
            !mapping_.IsOpen() || !mapping_.View().Valid()) {
            return false;
        }

        auto* hdr = mapping_.Header();
        const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
        if ((faults & kDataBlockingFaultMask) != 0U) {
            bus_.RecordFaultInjected();
            return false;
        }
        if (hdr->alive.load(std::memory_order_acquire) == 0U ||
            hdr->LoadTargetPid() != attachedPid_ ||
            hdr->LoadCreationGeneration() != attachedGeneration_) {
            return false;
        }

        return mapping_.View().WriteBytes(va, src, size);
    });
}

bool SimDmaClient::ExecuteScatter(const std::vector<ScatterReq>& reqs,
                                  const std::atomic<bool>& cancel) const {
    for (const auto& req : reqs) {
        if (req.bytesRead) {
            *req.bytesRead = 0;
        }
    }

    if (!initialized_.load(std::memory_order_acquire) ||
        cancel.load(std::memory_order_acquire)) {
        return false;
    }

    std::vector<ecs_sim::SimBusSpan> spans;
    spans.reserve(reqs.size());
    for (const auto& req : reqs) {
        if (req.buffer && req.size > 0 && req.size <= MAXDWORD) {
            spans.push_back(ecs_sim::SimBusSpan{ req.address, req.size });
        }
    }

    auto& cancelRef = const_cast<std::atomic<bool>&>(cancel);
    return bus_.ExecuteScatter(spans, cancelRef, [&]() -> bool {
        std::shared_lock<std::shared_mutex> lock(mappingMutex_);
        if (!initialized_.load(std::memory_order_acquire) || !attached_ ||
            !mapping_.IsOpen() || !mapping_.View().Valid()) {
            return false;
        }

        auto* hdr = mapping_.Header();
        const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
        if ((faults & kDataBlockingFaultMask) != 0U) {
            bus_.RecordFaultInjected();
            return false;
        }
        if (hdr->alive.load(std::memory_order_acquire) == 0U ||
            hdr->LoadTargetPid() != attachedPid_ ||
            hdr->LoadCreationGeneration() != attachedGeneration_) {
            return false;
        }

        const auto view = mapping_.View();
        // Read directly from live shared arena with no global snapshot freeze so
        // real cross-tick tearing remains observable to V3 algorithms.
        for (const auto& req : reqs) {
            if (!req.buffer || req.size == 0 || req.size > MAXDWORD) {
                if (req.bytesRead) {
                    *req.bytesRead = 0;
                }
                continue;
            }
            if (view.ReadBytes(req.address, req.buffer, req.size)) {
                if (req.bytesRead) {
                    *req.bytesRead = static_cast<DWORD>(req.size);
                }
            } else if (req.bytesRead) {
                *req.bytesRead = 0;
            }
        }
        return true;
    }, /*isRay=*/false);
}

uint64_t SimDmaClient::FindSignature(const char* sig, uint64_t start, uint64_t end,
                                     const std::atomic<bool>& cancel) const {
    if (!initialized_.load(std::memory_order_acquire) || !sig || sig[0] == '\0' || start >= end) {
        return 0;
    }

    return DmaSignature::Scan(
        sig, start, end,
        [&](uint64_t address, uint8_t* data, size_t size) -> size_t {
            return Read(address, data, size, cancel, /*isRay=*/false) ? size : 0;
        },
        [&]() {
            return cancel.load(std::memory_order_acquire) || bus_.IsShutdown();
        });
}

bool SimDmaClient::ReadVirtualKeys(uint8_t outKeys[256]) const {
    if (!outKeys) {
        return false;
    }
    std::memset(outKeys, 0, 256);

    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    TryEnsureMappingOpen();

    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire) || !mapping_.IsOpen() || !mapping_.View().Valid()) {
        return false;
    }

    auto* hdr = mapping_.Header();
    const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
    if ((faults & ecs_sim::kFaultSessionDown) != 0U) {
        return false;
    }

    for (size_t i = 0; i < 256; ++i) {
        outKeys[i] = std::atomic_ref<uint8_t>(hdr->virtualKeyState[i]).load(std::memory_order_acquire);
    }
    return true;
}

bool SimDmaClient::ReadHostInteraction(ecs_sim::HostInteractionShm& out) const {
    out = {};
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    TryEnsureMappingOpen();

    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    if (!initialized_.load(std::memory_order_acquire) || !mapping_.IsOpen() || !mapping_.View().Valid()) {
        return false;
    }

    auto* hdr = mapping_.Header();
    const uint32_t faults = hdr->faultFlags.load(std::memory_order_acquire);
    if ((faults & ecs_sim::kFaultSessionDown) != 0U) {
        return false;
    }

    return hdr->ReadHostInteraction(out);
}

ecs_sim::SimBusStatsSnapshot SimDmaClient::SnapshotBusStats() const {
    return bus_.SnapshotStats();
}

void SimDmaClient::ResetBusStats() {
    bus_.ResetStats();
}

void SimDmaClient::NotifyCancel() {
    bus_.NotifyCancel();
}

uint64_t SimDmaClient::AttachedImageBase() const {
    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    return attached_ ? attachedImageBase_ : 0ULL;
}

uint32_t SimDmaClient::AttachedImageSize() const {
    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    return attached_ ? attachedImageSize_ : 0U;
}

uint64_t SimDmaClient::AttachedGeneration() const {
    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    return attached_ ? attachedGeneration_ : 0ULL;
}

DWORD SimDmaClient::AttachedPid() const {
    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    return attached_ ? static_cast<DWORD>(attachedPid_) : 0UL;
}

ecs_sim::SimBusProfile SimDmaClient::ActiveProfile() const {
    return bus_.Profile();
}

std::string SimDmaClient::SessionName() const {
    std::shared_lock<std::shared_mutex> lock(mappingMutex_);
    return sessionName_;
}
