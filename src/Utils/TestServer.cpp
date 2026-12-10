#include "Utils/TestServer.hpp"

#ifdef UNLEASHED_TEST_SERVER

#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include "runtime/Acquisition.hpp"
#include "Utils/RuntimeTrace.hpp"
#include "Game/ModelWireMesh.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Game/Decrypt.hpp"
#include "Game/GameData.hpp"
#include "Game/HeroPerks.hpp"
#include "Game/Overwatch.hpp"
#include "Game/BarrierGeometry.hpp"
#include "Game/RayRuntime.hpp"
#include "Game/WorldObjectIds.hpp"
#include "Game/map/MapReader.hpp"
#include "Game/entities/EntityWorkers.hpp"
#include "Game/profiles/LayoutProbe.hpp"
#include "Game/profiles/ProfileState.hpp"
#include "Game/snapshots/SnapshotAccess.hpp"
#include "Game/Target.hpp"
#include "Game/ExtrapolationRuntime.hpp"
#include "Game/SimulationClock.hpp"
#include "Memory/DmaAdmission.hpp"
#include "Memory/Memory.h"
#include "SimDmaProtocol.hpp"
#include "Utils/Config.hpp"
#include "Utils/Diagnostics.hpp"
#include "Utils/ProcessConnection.hpp"
#include "output/Actions.hpp"
#include "output/FerrumLab.hpp"
#include "vision/ContourService.hpp"

namespace TestServer {
namespace {

constexpr int kSchemaVersion = 1;
constexpr const char* kBindAddress = "127.0.0.1";
constexpr size_t kMaxRequestBytes = 8192;
constexpr size_t kTargetHistoryCapacity = 1024;
constexpr int kTargetHistoryPeriodMs = 8;
constexpr size_t kMaxClientWorkers = 16;
constexpr auto kVisionFrameRequestInterval = std::chrono::milliseconds(16);
std::mutex g_visionFrameRequestMutex;
std::chrono::steady_clock::time_point g_lastVisionFrameRequest{};

std::mutex g_lifecycleMutex;
std::thread g_serverThread;
std::thread g_targetHistoryThread;
std::atomic<bool> g_running{ false };
std::shared_ptr<std::atomic<bool>> g_runFlag;
SOCKET g_listenSocket = INVALID_SOCKET;
struct ClientWorker {
    SOCKET socket = INVALID_SOCKET;
    std::shared_ptr<std::atomic<bool>> done;
    std::thread thread;
};
std::mutex g_clientsMutex;
std::vector<ClientWorker> g_clients;
std::atomic<uint16_t> g_port{ 19550 };
std::atomic<bool> g_allowWildcardCors{ false };
std::mutex g_testInputMutex;
std::atomic<bool> g_testInputArmed{ false };
std::string g_testInputToken;
bool g_testInputOwnerUsed = false;
constexpr const char* kTestInputOwner = "test-server.mouse-hold";

struct RequestTarget {
    std::string path;
    std::unordered_map<std::string, std::string> query;
    std::string method = "GET";
};

struct EntityQuery {
    float maxDistanceM = 50.0f;
    std::string team = "enemy";
    bool includeDead = false;
    bool teamDebug = false;
    int limit = 32;
    std::vector<std::string> warnings;
};

struct TargetHistorySample {
    uint64_t sequence = 0;
    uint64_t capturedAtMs = 0;
    std::string targetJson;
};

std::mutex g_targetHistoryMutex;
std::vector<TargetHistorySample> g_targetHistory;
uint64_t g_targetHistorySequence = 0;

uint64_t TimestampMs()
{
    const auto now = std::chrono::system_clock::now();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
}

std::string JsonEscape(const std::string& value)
{
    std::ostringstream out;
    out << std::hex << std::uppercase << std::setfill('0');
    for (const unsigned char ch : value) {
        switch (ch) {
        case '\\': out << "\\\\"; break;
        case '"':  out << "\\\""; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (ch < 0x20)
                out << "\\u" << std::setw(4) << static_cast<int>(ch);
            else
                out << static_cast<char>(ch);
            break;
        }
    }
    return out.str();
}

void AppendJsonString(std::ostringstream& out, const std::string& value)
{
    out << '"' << JsonEscape(value) << '"';
}

void AppendStringArray(std::ostringstream& out, const std::vector<std::string>& values)
{
    out << '[';
    for (size_t index = 0; index < values.size(); ++index) {
        if (index != 0)
            out << ',';
        AppendJsonString(out, values[index]);
    }
    out << ']';
}

void AppendNumberOrNull(std::ostringstream& out, float value)
{
    if (!std::isfinite(value)) {
        out << "null";
        return;
    }
    out << std::setprecision(6) << value;
}

bool IsFiniteVector(const OW::Vector3& value)
{
    return std::isfinite(value.X) && std::isfinite(value.Y) && std::isfinite(value.Z);
}

void AppendVectorOrNull(std::ostringstream& out, const OW::Vector3& value)
{
    if (!IsFiniteVector(value)) {
        out << "null";
        return;
    }

    out << "{\"x\":";
    AppendNumberOrNull(out, value.X);
    out << ",\"y\":";
    AppendNumberOrNull(out, value.Y);
    out << ",\"z\":";
    AppendNumberOrNull(out, value.Z);
    out << '}';
}

OW::Vector3 YawForwardFromRotation(const OW::Vector3& rotation)
{
    if (!IsFiniteVector(rotation))
        return OW::Vector3{};
    return OW::Vector3(
        static_cast<float>(std::sin(rotation.X)),
        0.0f,
        static_cast<float>(std::cos(rotation.X)));
}

int SkeletonValidCount(const OW::c_entity& entity)
{
    return static_cast<int>(
        std::count(entity.skeleton_bone_valid.begin(), entity.skeleton_bone_valid.end(), true));
}

bool IsTrainingBotEntity(const OW::c_entity& entity)
{
    return OW::GameData::IsTrainingBotHeroId(entity.HeroID);
}

bool IsKnownRealHeroEntity(const OW::c_entity& entity)
{
    return OW::GameData::IsKnownHeroId(entity.HeroID) &&
        !IsTrainingBotEntity(entity);
}

bool IsZeroRotation(const OW::Vector3& rotation)
{
    constexpr float kZeroRotationEpsilon = 0.0001f;
    return IsFiniteVector(rotation) &&
        std::fabs(rotation.X) <= kZeroRotationEpsilon &&
        std::fabs(rotation.Y) <= kZeroRotationEpsilon &&
        std::fabs(rotation.Z) <= kZeroRotationEpsilon;
}

void AppendIntArray(std::ostringstream& out, const std::array<int, 18>& values)
{
    out << '[';
    for (size_t index = 0; index < values.size(); ++index) {
        if (index != 0)
            out << ',';
        out << values[index];
    }
    out << ']';
}

void AppendBoolArray(std::ostringstream& out, const std::array<bool, 18>& values)
{
    out << '[';
    for (size_t index = 0; index < values.size(); ++index) {
        if (index != 0)
            out << ',';
        out << (values[index] ? "true" : "false");
    }
    out << ']';
}

void AppendSkeletonVectors(std::ostringstream& out, const OW::c_entity& entity)
{
    out << '[';
    for (size_t index = 0; index < entity.skeleton_bones.size(); ++index) {
        if (index != 0)
            out << ',';
        if (!entity.skeleton_bone_valid[index])
            out << "null";
        else
            AppendVectorOrNull(out, entity.skeleton_bones[index]);
    }
    out << ']';
}

void AppendSkeletonDiagnosticJson(std::ostringstream& out, const OW::c_entity& entity, bool includeVectors)
{
    const auto renderMap = entity.GetRenderSkel();
    const int validCount = SkeletonValidCount(entity);

    out << "{\"valid_count\":" << validCount
        << ",\"render_map\":";
    AppendIntArray(out, renderMap);
    out << ",\"valid_slots\":";
    AppendBoolArray(out, entity.skeleton_bone_valid);
    if (includeVectors) {
        out << ",\"world_slots\":";
        AppendSkeletonVectors(out, entity);
    }
    out << '}';
}

std::string HexString(uint64_t value)
{
    char buffer[32] = {};
    std::snprintf(buffer, sizeof(buffer), "0x%llX", static_cast<unsigned long long>(value));
    return buffer;
}

void AppendHexString(std::ostringstream& out, uint64_t value)
{
    AppendJsonString(out, HexString(value));
}

void AppendHexOrNull(std::ostringstream& out, uint64_t value)
{
    if (value == 0) {
        out << "null";
        return;
    }
    AppendHexString(out, value);
}

void AppendEnemyAngleProbeJson(std::ostringstream& out, const OW::c_entity& entity, bool allowLiveProbe)
{
    const uint64_t enemyAngleBase = entity.EnemyAngleBase;
    out << "{\"base\":";
    AppendHexOrNull(out, enemyAngleBase);
    out << ",\"view_direction_address\":";
    AppendHexOrNull(
        out,
        enemyAngleBase ? enemyAngleBase + OW::PlayerControllerViewDirectionOffset() : 0);

    OW::Vector3 viewDirection = entity.view_direction;
    if (allowLiveProbe && enemyAngleBase &&
        OW::RuntimeWorkersRunning() &&
        OW::ProcessConnection::IsConnected() &&
        OW::SDK && OW::SDK->IsInitialized()) {
        V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
        viewDirection = OW::SDK->RPM<OW::Vector3>(
            enemyAngleBase + OW::PlayerControllerViewDirectionOffset());
    }

    const float length = std::sqrt(
        viewDirection.X * viewDirection.X +
        viewDirection.Y * viewDirection.Y +
        viewDirection.Z * viewDirection.Z);
    const bool valid =
        IsFiniteVector(viewDirection) &&
        length > 0.5f &&
        length < 1.5f;

    out << ",\"view_direction\":";
    AppendVectorOrNull(out, viewDirection);
    out << ",\"view_direction_length\":";
    AppendNumberOrNull(out, length);
    out << ",\"valid\":" << (valid ? "true" : "false");
    out << ",\"aim_euler\":";
    AppendVectorOrNull(out, valid ? OW::DirectionToAimEuler(viewDirection) : OW::Vector3{});
    out << '}';
}

void AppendDmaWindowFields(std::ostringstream& out, const Diagnostics::DmaWindowStats& window)
{
    uint64_t maxCallsiteLatencyUs = 0;
    const char* maxCallsiteName = "Unknown";
    for (int i = 0; i < static_cast<int>(Diagnostics::DmaCallsite::Count); ++i) {
        if (window.perCallsiteMaxUs[i] > maxCallsiteLatencyUs) {
            maxCallsiteLatencyUs = window.perCallsiteMaxUs[i];
            maxCallsiteName = Diagnostics::ToString(static_cast<Diagnostics::DmaCallsite>(i));
        }
    }

    out << ",\"window_ms\":" << window.windowMs
        << ",\"window_total\":" << window.totalReads
        << ",\"window_failed\":" << window.failedReads
        << ",\"window_max_latency_us\":" << window.maxLatencyUs
        << ",\"window_slow_threshold_us\":" << window.slowThresholdUs
        << ",\"window_slow_reads\":" << window.slowReads
        << ",\"window_slow_failed\":" << window.slowFailedReads
        << ",\"window_max_callsite\":";
    AppendJsonString(out, maxCallsiteName);
    out << ",\"window_max_callsite_latency_us\":" << maxCallsiteLatencyUs
        << ",\"window_callsite\":{";
    for (int i = 0; i < static_cast<int>(Diagnostics::DmaCallsite::Count); ++i) {
        if (i != 0)
            out << ',';
        AppendJsonString(out, Diagnostics::ToString(static_cast<Diagnostics::DmaCallsite>(i)));
        out << ":{\"reads\":" << window.perCallsiteReads[i]
            << ",\"failed\":" << window.perCallsiteFailedReads[i]
            << ",\"max_latency_us\":" << window.perCallsiteMaxUs[i]
            << ",\"success_max_latency_us\":" << window.perCallsiteSuccessMaxUs[i]
            << ",\"failed_max_latency_us\":" << window.perCallsiteFailedMaxUs[i]
            << ",\"slow_reads\":" << window.perCallsiteSlowReads[i]
            << ",\"slow_failed\":" << window.perCallsiteSlowFailedReads[i]
            << '}';
    }
    out << '}';
}

void AppendDmaSlowReadSamples(
    std::ostringstream& out,
    uint64_t windowMs,
    uint64_t minLatencyUs,
    size_t maxSamples)
{
    const auto samples = Diagnostics::GetDmaSlowReadSamples(
        windowMs,
        minLatencyUs,
        maxSamples);
    out << ",\"slow_samples_window_ms\":" << windowMs
        << ",\"slow_samples_min_latency_us\":" << minLatencyUs
        << ",\"slow_samples\":[";
    for (size_t i = 0; i < samples.size(); ++i) {
        const auto& sample = samples[i];
        if (i != 0)
            out << ',';
        out << "{\"sequence\":" << sample.sequence
            << ",\"thread_id\":" << sample.threadId
            << ",\"callsite\":";
        AppendJsonString(out, Diagnostics::ToString(sample.callsite));
        out << ",\"success\":" << (sample.success ? "true" : "false")
            << ",\"latency_us\":" << sample.latencyUs
            << ",\"started_tick_ms\":" << sample.startedTickMs
            << ",\"completed_tick_ms\":" << sample.completedTickMs
            << ",\"completed_age_ms\":" << sample.completedAgeMs
            << ",\"started_age_ms\":" << sample.startedAgeMs
            << '}';
    }
    out << ']';
}

struct JsonObj {
    std::ostringstream& out;
    bool first = true;
    explicit JsonObj(std::ostringstream& s, bool openBrace = true) : out(s) { if (openBrace) out << '{'; }
    void Key(const char* k) { if (!first) out << ','; first = false; out << '"' << k << "\":"; }
    template <typename T> JsonObj& F(const char* k, const T& v) {
        using D = std::decay_t<T>;
        static_assert(std::is_integral_v<D> && !std::is_same_v<D, bool>,
                      "JsonObj::F accepts non-bool integral types only; use B()/N()/S()");
        Key(k);
        if constexpr (sizeof(D) == 1)
            out << static_cast<int>(v);
        else
            out << v;
        return *this;
    }
    JsonObj& B(const char* k, bool v) { Key(k); out << (v ? "true" : "false"); return *this; }
    JsonObj& N(const char* k, double v) { Key(k); AppendNumberOrNull(out, static_cast<float>(v)); return *this; }
    JsonObj& S(const char* k, const std::string& v) { Key(k); AppendJsonString(out, v); return *this; }
    JsonObj& H(const char* k, uint64_t v) { Key(k); AppendHexOrNull(out, v); return *this; }
    JsonObj& HS(const char* k, uint64_t v) { Key(k); AppendHexString(out, v); return *this; }
    JsonObj& HL(const char* k, uint64_t v) { Key(k); out << "\"0x" << std::hex << v << std::dec << '"'; return *this; }
    JsonObj& V(const char* k, const OW::Vector3& v) { Key(k); AppendVectorOrNull(out, v); return *this; }
    JsonObj& Null(const char* k) { Key(k); out << "null"; return *this; }
    JsonObj& OptB(const char* k, bool has, bool v) { return has ? B(k, v) : Null(k); }
    JsonObj& OptS(const char* k, const char* v) { return (v && v[0] != '\0') ? S(k, v) : Null(k); }
    JsonObj& OptN(const char* k, bool has, double v) { return has ? N(k, v) : Null(k); }
    JsonObj& OptV(const char* k, bool has, const OW::Vector3& v) { return has ? V(k, v) : Null(k); }
    JsonObj& OptHS(const char* k, bool has, uint64_t v) { return has ? HS(k, v) : Null(k); }
    JsonObj& CS(const char* k, uint8_t c) { return S(k, Diagnostics::ToString(static_cast<Diagnostics::DmaCallsite>(c))); }
    template <typename Fn> JsonObj& Raw(const char* k, Fn&& fn) { Key(k); fn(); return *this; }
    template <typename Fn> JsonObj& Obj(const char* k, Fn&& fn) { Key(k); JsonObj sub(out); fn(sub); out << '}'; return *this; }
    template <typename Fn> JsonObj& Arr(const char* k, Fn&& fn) { Key(k); out << '['; fn(); out << ']'; return *this; }
    void Close() { out << '}'; }
};

void AppendEntityPipelineJson(std::ostringstream& out, const Diagnostics::StatusSnapshot& snapshot)
{
    const auto& scan = snapshot.entityPipelineScan;
    const auto& proc = snapshot.entityPipelineProcess;
    const auto& ph = proc.phase;
    const auto& lc = proc.lifecycle;
    JsonObj root(out);
    root.Obj("scan", [&](JsonObj& j) {
        j.N("scan_loop_hz", scan.loopHz).N("scan_due_hz", scan.dueHz)
         .N("scan_started_hz", scan.startedHz).N("scan_completed_hz", scan.completedHz)
         .F("scan_loop_count", scan.loopCount).F("scan_due_count", scan.dueCount)
         .F("scan_skip_pending_count", scan.skipPendingCount).F("scan_skip_not_due_count", scan.skipNotDueCount)
         .F("scan_skip_stable_topology_count", scan.skipStableTopologyCount)
         .F("scan_started_count", scan.startedCount).F("scan_completed_count", scan.completedCount)
         .F("scan_failed_count", scan.failedCount).N("scan_get_ow_entities_ms", scan.getOwEntitiesMs)
         .F("scan_result_raw_count", scan.resultRawCount).N("scan_max_get_ow_entities_ms", scan.maxGetOwEntitiesMs)
         .F("scan_max_get_ow_entities_generation", scan.maxGetOwEntitiesGeneration)
         .F("scan_max_get_ow_entities_records", scan.maxGetOwEntitiesRecords)
         .F("scan_max_get_ow_entities_pairs", scan.maxGetOwEntitiesPairs)
         .N("scan_max_record_build_ms", scan.maxGetOwEntitiesRecordBuildMs)
         .N("scan_max_match_link_ms", scan.maxGetOwEntitiesMatchLinkMs)
         .N("scan_max_cn_ne_target_map_ms", scan.maxGetOwEntitiesTargetMapMs)
         .N("scan_max_component_only_validation_ms", scan.maxGetOwEntitiesComponentValidationMs)
         .F("scan_max_dma_reads_delta", scan.maxGetOwEntitiesDmaReadsDelta)
         .F("scan_max_dma_fail_delta", scan.maxGetOwEntitiesDmaFailDelta)
         .B("scan_max_dma_range_diag_enabled", scan.maxGetOwEntitiesDmaRangeDiagEnabled)
         .F("scan_max_dma_range_reads", scan.maxGetOwEntitiesDmaRangeReads)
         .F("scan_max_dma_range_failed", scan.maxGetOwEntitiesDmaRangeFailed)
         .F("scan_max_dma_range_max_latency_us", scan.maxGetOwEntitiesDmaRangeMaxLatencyUs)
         .CS("scan_max_dma_range_max_callsite", scan.maxGetOwEntitiesDmaRangeMaxCallsite)
         .F("scan_max_dma_range_scanner_reads", scan.maxGetOwEntitiesDmaRangeScannerReads)
         .F("scan_max_dma_range_scanner_max_latency_us", scan.maxGetOwEntitiesDmaRangeScannerMaxLatencyUs)
         .CS("scan_max_dma_range_scanner_max_callsite", scan.maxGetOwEntitiesDmaRangeScannerMaxCallsite)
         .F("scan_max_dma_range_foreign_reads", scan.maxGetOwEntitiesDmaRangeForeignReads)
         .F("scan_max_dma_range_foreign_max_latency_us", scan.maxGetOwEntitiesDmaRangeForeignMaxLatencyUs)
         .CS("scan_max_dma_range_foreign_max_callsite", scan.maxGetOwEntitiesDmaRangeForeignMaxCallsite)
         .F("scan_max_dma_range_root_max_us", scan.maxGetOwEntitiesDmaRangeRootMaxUs)
         .F("scan_max_dma_range_list_read_max_us", scan.maxGetOwEntitiesDmaRangeListReadMaxUs)
         .F("scan_max_dma_range_record_header_max_us", scan.maxGetOwEntitiesDmaRangeRecordHeaderMaxUs)
         .F("scan_max_dma_range_record_pool_id_max_us", scan.maxGetOwEntitiesDmaRangeRecordPoolIdMaxUs)
         .F("scan_max_dma_range_target_map_max_us", scan.maxGetOwEntitiesDmaRangeTargetMapMaxUs)
         .F("scan_max_dma_range_component_validation_max_us", scan.maxGetOwEntitiesDmaRangeComponentValidationMaxUs)
         .F("scan_max_dma_range_viewmatrix_max_us", scan.maxGetOwEntitiesDmaRangeViewMatrixMaxUs)
         .F("scan_max_cn_ne_entity_list_root_cache_hit_count", scan.maxGetOwEntitiesRootCacheHitCount)
         .F("scan_max_cn_ne_entity_list_root_cache_read_count", scan.maxGetOwEntitiesRootCacheReadCount)
         .F("scan_max_cn_ne_entity_list_root_cache_store_count", scan.maxGetOwEntitiesRootCacheStoreCount)
         .F("scan_max_cn_ne_entity_list_root_cache_expired_count", scan.maxGetOwEntitiesRootCacheExpiredCount)
         .F("scan_max_cn_ne_entity_list_root_cache_stale_hit_count", scan.maxGetOwEntitiesRootCacheStaleHitCount)
         .F("scan_max_list_read_skipped_count", scan.maxGetOwEntitiesListReadSkippedCount)
         .F("scan_max_cn_ne_entity_list_read_negative_cache_hit_count", scan.maxGetOwEntitiesListReadNegativeCacheHitCount)
         .F("scan_max_cn_ne_entity_list_read_negative_cache_store_count", scan.maxGetOwEntitiesListReadNegativeCacheStoreCount)
         .F("scan_max_cn_ne_entity_list_read_negative_cache_expired_count", scan.maxGetOwEntitiesListReadNegativeCacheExpiredCount)
         .F("scan_max_cn_ne_entity_list_read_negative_cache_stale_hit_count", scan.maxGetOwEntitiesListReadNegativeCacheStaleHitCount)
         .F("scan_max_cn_ne_entity_list_read_cache_hit_count", scan.maxGetOwEntitiesListReadCacheHitCount)
         .F("scan_max_cn_ne_entity_list_read_cache_store_count", scan.maxGetOwEntitiesListReadCacheStoreCount)
         .F("scan_max_cn_ne_entity_list_read_cache_expired_count", scan.maxGetOwEntitiesListReadCacheExpiredCount)
         .F("scan_max_cn_ne_entity_list_read_cache_stale_hit_count", scan.maxGetOwEntitiesListReadCacheStaleHitCount)
         .F("scan_max_record_match_id_direct_read_count", scan.maxGetOwEntitiesRecordMatchIdDirectReadCount)
         .F("scan_max_record_match_id_direct_zero_count", scan.maxGetOwEntitiesRecordMatchIdDirectZeroCount)
         .F("scan_max_record_match_id_header_hit_count", scan.maxGetOwEntitiesRecordMatchIdHeaderHitCount)
         .F("scan_max_record_match_id_header_miss_count", scan.maxGetOwEntitiesRecordMatchIdHeaderMissCount)
         .F("scan_max_record_match_id_header_match_count", scan.maxGetOwEntitiesRecordMatchIdHeaderMatchCount)
         .F("scan_max_record_match_id_header_mismatch_count", scan.maxGetOwEntitiesRecordMatchIdHeaderMismatchCount)
         .F("scan_max_record_match_id_header_use_count", scan.maxGetOwEntitiesRecordMatchIdHeaderUseCount)
         .F("scan_max_persistent_refresh_count", scan.maxGetOwEntitiesPersistentRefreshCount)
         .F("scan_max_persistent_stale_hit_count", scan.maxGetOwEntitiesPersistentStaleHitCount)
         .F("scan_publish_attempt_count", scan.publishAttemptCount).F("scan_publish_success_count", scan.publishSuccessCount)
         .F("scan_overwritten_count", scan.overwrittenCount).F("scan_pending_age_ms", scan.pendingAgeMs)
         .F("scan_generation", scan.generation).F("scan_last_success_age_ms", scan.lastSuccessAgeMs)
         .B("scan_cold_topology_enabled", scan.coldTopologyScanEnabled)
         .F("scan_topology_rescan_request_count", scan.topologyRescanRequestCount)
         .F("scan_topology_count_probe_count", scan.topologyCountProbeCount)
         .F("scan_topology_count_probe_change_count", scan.topologyCountProbeChangeCount)
         .F("scan_topology_candidate_count", scan.topologyCandidateCount);
    }).Obj("process", [&](JsonObj& j) {
        j.N("entity_cycle_ms", proc.entityCycleMs)
         .F("entity_cycle_raw_count", proc.rawCount).F("entity_cycle_validated_count", proc.validatedCount)
         .F("entity_cycle_published_count", proc.publishedCount)
         .F("entity_cycle_dma_reads_delta", proc.dmaReadsDelta).F("entity_cycle_dma_fail_delta", proc.dmaFailDelta)
         .Obj("phases", [&](JsonObj& p) {
            const std::pair<const char*, double> kPhases[] = {
                {"phase_begin_frame_ms", ph.beginFrameMs}, {"phase_consume_scan_ms", ph.consumeScanMs},
                {"phase_previous_snapshot_copy_ms", ph.previousSnapshotCopyMs}, {"phase_prefetch_ms", ph.prefetchMs},
                {"phase_previous_index_ms", ph.previousIndexMs}, {"phase_hot_scatter_prepare_ms", ph.hotScatterPrepareMs},
                {"phase_hot_scatter_execute_ms", ph.hotScatterExecuteMs}, {"phase_base_cache_ms", ph.baseCacheMs},
                {"phase_base_decrypt_ms", ph.baseDecryptMs}, {"phase_health_ms", ph.healthMs},
                {"phase_hero_ms", ph.heroMs}, {"phase_visibility_ms", ph.visibilityMs},
                {"phase_skeleton_ms", ph.skeletonMs}, {"phase_skeleton_velocity_read_ms", ph.skeletonVelocityReadMs},
                {"phase_skeleton_cache_call_ms", ph.skeletonCacheCallMs}, {"phase_skill_ms", ph.skillMs},
                {"phase_team_name_ms", ph.teamNameMs}, {"phase_team_name_hero_lookup_ms", ph.teamNameHeroLookupMs},
                {"phase_team_name_bot_adjust_ms", ph.teamNameBotAdjustMs}, {"phase_team_name_battle_tag_ms", ph.teamNameBattleTagMs},
                {"phase_team_name_team_read_ms", ph.teamNameTeamReadMs}, {"phase_local_select_ms", ph.localSelectMs},
                {"phase_publish_ms", ph.publishMs}, {"phase_record_sync_ms", ph.recordSyncMs},
                {"phase_entity_loop_wall_ms", ph.entityLoopWallMs}, {"phase_entity_loop_setup_ms", ph.entityLoopSetupMs},
                {"phase_entity_header_special_ms", ph.entityHeaderSpecialMs}, {"phase_entity_header_component_ms", ph.entityHeaderComponentMs},
                {"phase_entity_header_link_ms", ph.entityHeaderLinkMs}, {"phase_entity_special_probe_ms", ph.entitySpecialProbeMs},
                {"phase_entity_cache_apply_ms", ph.entityCacheApplyMs}, {"phase_entity_cache_match_id_ms", ph.entityCacheMatchIdMs},
                {"phase_entity_cache_record_update_ms", ph.entityCacheRecordUpdateMs}, {"phase_entity_hot_fields_ms", ph.entityHotFieldsMs},
                {"phase_entity_rotation_position_ms", ph.entityRotationPositionMs}, {"phase_entity_loop_gap_ms", ph.entityLoopGapMs},
                {"phase_cycle_gap_ms", ph.cycleGapMs},
            };
            for (const auto& [k, v] : kPhases) p.N(k, v);
         });
    }).Obj("hot", [&](JsonObj& j) {
        j.F("hot_scatter_requested_count", proc.hotScatterRequestedCount)
         .F("hot_scatter_prepare_requested_count", proc.hotScatterPrepareRequestedCount)
         .F("hot_scatter_prepare_success_count", proc.hotScatterPrepareSuccessCount)
         .F("hot_scatter_prepare_fail_count", proc.hotScatterPrepareFailCount)
         .F("hot_scatter_execute_count", proc.hotScatterExecuteCount).F("hot_scatter_execute_fail_count", proc.hotScatterExecuteFailCount)
         .F("hot_scatter_bytes_requested", proc.hotScatterBytesRequested).F("hot_scatter_bytes_read", proc.hotScatterBytesRead)
         .F("hot_scatter_short_read_count", proc.hotScatterShortReadCount).F("hot_scatter_batch_items", proc.hotScatterBatchItems)
         .F("hot_scatter_batch_requests", proc.hotScatterBatchRequests).F("hot_scatter_estimated_unique_pages", proc.hotScatterEstimatedUniquePages)
         .F("geometry_layout_loads", proc.hotGeometryLayoutLoads).F("geometry_layout_reads", proc.hotGeometryLayoutReads)
         .F("geometry_layout_bytes", proc.hotGeometryLayoutBytes).F("geometry_layout_failures", proc.hotGeometryLayoutFailures)
         .F("geometry_pose_bytes", proc.hotGeometryPoseBytes).F("geometry_full_pose_reference_bytes", proc.hotGeometryFullPoseBytes)
         .F("geometry_pose_ranges", proc.hotGeometryPoseRanges).F("geometry_shape_bytes", proc.hotGeometryShapeBytes)
         .F("geometry_binding_changes", proc.hotGeometryBindingChanges).F("geometry_rejected_samples", proc.hotGeometryRejectedSamples)
         .F("wire_cache_hits_total", OW::ModelShapes::WireCacheHits.load(std::memory_order_relaxed))
         .F("wire_cache_misses_total", OW::ModelShapes::WireCacheMisses.load(std::memory_order_relaxed))
         .F("wire_projected_vertices_total", OW::ModelShapes::WireProjectedVertices.load(std::memory_order_relaxed))
         .F("wire_candidate_segments_total", OW::ModelShapes::WireCandidateSegments.load(std::memory_order_relaxed))
         .F("hot_scatter_success_count", proc.hotScatterSuccessCount).F("hot_scatter_partial_count", proc.hotScatterPartialCount)
         .F("visibility_scatter_hit_count", proc.visibilityScatterHitCount).F("skeleton_cache_hit_count", proc.skeletonCacheHitCount)
         .F("skeleton_cache_miss_count", proc.skeletonCacheMissCount).F("skeleton_exact_bone_read_count", proc.skeletonExactBoneReadCount)
         .F("skeleton_block_read_bytes", proc.skeletonBlockReadBytes).F("skeleton_slow_call_count", proc.skeletonSlowCallCount)
         .N("skeleton_max_call_ms", proc.skeletonMaxCallMs).F("skeleton_max_call_op", proc.skeletonMaxCallOp)
         .HL("skeleton_max_call_hero_id", proc.skeletonMaxCallHeroId).HL("skeleton_max_call_entity", proc.skeletonMaxCallEntity)
         .HL("skeleton_max_call_bone_base", proc.skeletonMaxCallBoneBase).HL("skeleton_max_call_velocity_base", proc.skeletonMaxCallVelocityBase)
         .HL("skeleton_max_call_velocity_bone_data", proc.skeletonMaxCallVelocityBoneData)
         .B("skeleton_max_call_cache_hit", proc.skeletonMaxCallCacheHit).B("skeleton_max_call_cache_valid", proc.skeletonMaxCallCacheValid)
         .B("skeleton_max_call_fallback", proc.skeletonMaxCallFallback).F("skeleton_max_call_max_mapped_index", proc.skeletonMaxCallMaxMappedIndex)
         .B("skeleton_max_call_success", proc.skeletonMaxCallSuccess);
    }).Obj("cold", [&](JsonObj& j) {
        j.F("base_cache_hit_count", proc.baseCacheHitCount).F("base_cache_miss_count", proc.baseCacheMissCount)
         .F("base_decrypt_attempt_count", proc.baseDecryptAttemptCount).F("base_decrypt_success_count", proc.baseDecryptSuccessCount)
         .F("base_decrypt_fail_count", proc.baseDecryptFailCount).F("base_decrypt_slow_call_count", proc.baseDecryptSlowCallCount)
         .F("base_decrypt_fallback_attempt_count", proc.baseDecryptFallbackAttemptCount)
         .F("base_decrypt_fallback_success_count", proc.baseDecryptFallbackSuccessCount)
         .F("base_decrypt_fallback_fail_count", proc.baseDecryptFallbackFailCount)
         .F("base_decrypt_unique_key_count", proc.baseDecryptUniqueKeyCount).F("base_decrypt_duplicate_key_count", proc.baseDecryptDuplicateKeyCount)
         .F("base_decrypt_max_duplicate_key_count", proc.baseDecryptMaxDuplicateKeyCount)
         .F("base_decrypt_max_duplicate_key_type", proc.baseDecryptMaxDuplicateKeyType)
         .HL("base_decrypt_max_duplicate_key_parent", proc.baseDecryptMaxDuplicateKeyParent)
         .N("base_decrypt_max_call_ms", proc.baseDecryptMaxCallMs).F("base_decrypt_max_call_type", proc.baseDecryptMaxCallType)
         .HL("base_decrypt_max_call_parent", proc.baseDecryptMaxCallParent).B("base_decrypt_max_call_success", proc.baseDecryptMaxCallSuccess)
         .F("team_name_slow_call_count", proc.teamNameSlowCallCount).N("team_name_max_call_ms", proc.teamNameMaxCallMs)
         .F("team_name_max_call_op", proc.teamNameMaxCallOp).HL("team_name_max_call_hero_id", proc.teamNameMaxCallHeroId)
         .HL("team_name_max_call_link_base", proc.teamNameMaxCallLinkBase).HL("team_name_max_call_team_base", proc.teamNameMaxCallTeamBase)
         .B("team_name_max_call_success", proc.teamNameMaxCallSuccess).F("skill_due_count", proc.skillDueCount)
         .F("skill_read_count", proc.skillReadCount).F("skill_skipped_not_due_count", proc.skillSkippedNotDueCount);
    }).Obj("fallback", [&](JsonObj& j) {
        j.F("hot_scatter_fallback_read_count", proc.hotScatterFallbackReadCount)
         .F("skeleton_fallback_get_bone_pos_count", proc.skeletonFallbackGetBonePosCount)
         .F("visibility_fallback_count", proc.visibilityFallbackCount);
    }).Obj("lifecycle", [&](JsonObj& j) {
        const std::pair<const char*, uint64_t> kLifecycle[] = {
            {"entity_record_created_count", lc.entityRecordCreatedCount},
            {"entity_record_updated_actor_count", lc.entityRecordUpdatedActorCount},
            {"entity_record_link_changed_count", lc.entityRecordLinkChangedCount},
            {"entity_record_link_changed_same_component_count", lc.entityRecordLinkChangedSameComponentCount},
            {"entity_record_link_changed_component_changed_count", lc.entityRecordLinkChangedComponentChangedCount},
            {"entity_record_link_changed_same_hero_count", lc.entityRecordLinkChangedSameHeroCount},
            {"entity_record_link_changed_hero_changed_count", lc.entityRecordLinkChangedHeroChangedCount},
            {"entity_record_link_changed_hero_unknown_count", lc.entityRecordLinkChangedHeroUnknownCount},
            {"entity_record_link_changed_match_key_count", lc.entityRecordLinkChangedMatchKeyCount},
            {"entity_record_link_changed_link_key_count", lc.entityRecordLinkChangedLinkKeyCount},
            {"entity_record_link_changed_component_key_count", lc.entityRecordLinkChangedComponentKeyCount},
            {"entity_record_mark_missing_count", lc.entityRecordMarkMissingCount},
            {"entity_record_mark_dead_count", lc.entityRecordMarkDeadCount},
            {"entity_record_expired_count", lc.entityRecordExpiredCount},
            {"entity_scene_generation", lc.sceneGeneration}, {"entity_scene_clear_count", lc.sceneClearCount},
            {"entity_seat_expired_count", lc.seatExpiredCount}, {"entity_stale_scene_rejected_count", lc.staleSceneRejectedCount},
        };
        for (const auto& [k, v] : kLifecycle) j.F(k, v);
        j.B("entity_empty_scene_pending", lc.emptyScenePending).F("entity_empty_scene_age_ms", lc.emptySceneAgeMs);
        const std::pair<const char*, uint64_t> kLifecycle2[] = {
            {"entity_record_scan_miss_soft_gap_count", lc.entityRecordScanMissSoftGapCount},
            {"entity_record_scan_miss_hard_gap_count", lc.entityRecordScanMissHardGapCount},
            {"entity_record_scan_miss_grace_append_count", lc.entityRecordScanMissGraceAppendCount},
            {"entity_record_scan_miss_grace_drop_count", lc.entityRecordScanMissGraceDropCount},
            {"entity_record_scan_miss_hot_read_success_count", lc.entityRecordScanMissHotReadSuccessCount},
            {"entity_record_scan_miss_hot_read_fail_count", lc.entityRecordScanMissHotReadFailCount},
            {"component_cache_hit_count", lc.componentCacheHitCount}, {"component_cache_miss_count", lc.componentCacheMissCount},
            {"component_cache_invalidate_interval_count", lc.componentCacheInvalidateIntervalCount},
            {"component_cache_invalidate_interval_skipped_lifetime_count", lc.componentCacheInvalidateIntervalSkippedLifetimeCount},
            {"component_cache_invalidate_link_change_count", lc.componentCacheInvalidateLinkChangeCount},
            {"component_cache_invalidate_health_resurrect_count", lc.componentCacheInvalidateHealthResurrectCount},
            {"component_cache_invalidate_hero_change_count", lc.componentCacheInvalidateHeroChangeCount},
            {"component_cache_link_change_previous_match_id_known_count", lc.componentCacheLinkChangePreviousMatchIdKnownCount},
            {"component_cache_link_change_previous_match_id_zero_count", lc.componentCacheLinkChangePreviousMatchIdZeroCount},
            {"component_cache_link_change_previous_match_id_unknown_count", lc.componentCacheLinkChangePreviousMatchIdUnknownCount},
            {"component_cache_link_change_record_alias_hit_count", lc.componentCacheLinkChangeRecordAliasHitCount},
            {"component_cache_link_change_record_alias_miss_count", lc.componentCacheLinkChangeRecordAliasMissCount},
            {"component_cache_link_change_record_published_count", lc.componentCacheLinkChangeRecordPublishedCount},
            {"component_cache_link_change_record_bases_valid_count", lc.componentCacheLinkChangeRecordBasesValidCount},
            {"component_cache_link_change_record_match_key_count", lc.componentCacheLinkChangeRecordMatchKeyCount},
            {"component_cache_link_change_record_link_key_count", lc.componentCacheLinkChangeRecordLinkKeyCount},
            {"component_cache_link_change_record_component_key_count", lc.componentCacheLinkChangeRecordComponentKeyCount},
            {"component_cache_link_retain_attempt_count", lc.componentCacheLinkRetainAttemptCount},
            {"component_cache_link_retain_success_count", lc.componentCacheLinkRetainSuccessCount},
            {"component_cache_link_retain_rejected_disabled_count", lc.componentCacheLinkRetainRejectedDisabledCount},
            {"component_cache_link_retain_rejected_record_store_disabled_count", lc.componentCacheLinkRetainRejectedRecordStoreDisabledCount},
            {"component_cache_link_retain_rejected_missing_record_count", lc.componentCacheLinkRetainRejectedMissingRecordCount},
            {"component_cache_link_retain_rejected_missing_match_id_count", lc.componentCacheLinkRetainRejectedMissingMatchIdCount},
            {"component_cache_link_retain_rejected_component_changed_count", lc.componentCacheLinkRetainRejectedComponentChangedCount},
            {"component_cache_link_retain_rejected_interval_count", lc.componentCacheLinkRetainRejectedIntervalCount},
            {"component_cache_link_retain_interval_bypassed_lifetime_count", lc.componentCacheLinkRetainIntervalBypassedLifetimeCount},
            {"component_cache_link_retain_rejected_hero_changed_count", lc.componentCacheLinkRetainRejectedHeroChangedCount},
            {"component_cache_link_retain_rejected_hero_unknown_count", lc.componentCacheLinkRetainRejectedHeroUnknownCount},
            {"component_cache_link_retain_rejected_decrypt_fail_count", lc.componentCacheLinkRetainRejectedDecryptFailCount},
            {"component_cache_link_retain_cached_hero_validate_count", lc.componentCacheLinkRetainCachedHeroValidateCount},
            {"component_cache_link_retain_refresh_decrypt_attempt_count", lc.componentCacheLinkRetainRefreshDecryptAttemptCount},
            {"component_cache_link_retain_refresh_decrypt_success_count", lc.componentCacheLinkRetainRefreshDecryptSuccessCount},
            {"component_cache_link_retain_refresh_decrypt_fail_count", lc.componentCacheLinkRetainRefreshDecryptFailCount},
            {"component_cache_link_retain_refresh_link_attempt_count", lc.componentCacheLinkRetainRefreshLinkAttemptCount},
            {"component_cache_link_retain_refresh_link_success_count", lc.componentCacheLinkRetainRefreshLinkSuccessCount},
            {"component_cache_link_retain_refresh_link_fail_count", lc.componentCacheLinkRetainRefreshLinkFailCount},
            {"component_cache_link_retain_refresh_hero_attempt_count", lc.componentCacheLinkRetainRefreshHeroAttemptCount},
            {"component_cache_link_retain_refresh_hero_success_count", lc.componentCacheLinkRetainRefreshHeroSuccessCount},
            {"component_cache_link_retain_refresh_hero_fail_count", lc.componentCacheLinkRetainRefreshHeroFailCount},
            {"component_cache_link_retain_refresh_visibility_attempt_count", lc.componentCacheLinkRetainRefreshVisibilityAttemptCount},
            {"component_cache_link_retain_refresh_visibility_success_count", lc.componentCacheLinkRetainRefreshVisibilitySuccessCount},
            {"component_cache_link_retain_refresh_visibility_fail_count", lc.componentCacheLinkRetainRefreshVisibilityFailCount},
            {"component_cache_link_retain_refresh_angle_attempt_count", lc.componentCacheLinkRetainRefreshAngleAttemptCount},
            {"component_cache_link_retain_refresh_angle_success_count", lc.componentCacheLinkRetainRefreshAngleSuccessCount},
            {"component_cache_link_retain_refresh_angle_fail_count", lc.componentCacheLinkRetainRefreshAngleFailCount},
            {"component_cache_link_retain_refresh_angle_skipped_no_prior_count", lc.componentCacheLinkRetainRefreshAngleSkippedNoPriorCount},
            {"component_cache_link_retain_refresh_angle_prior_count", lc.componentCacheLinkRetainRefreshAnglePriorCount},
            {"component_cache_link_retain_refresh_angle_prior_fail_rejected_count", lc.componentCacheLinkRetainRefreshAnglePriorFailRejectedCount},
            {"dynamic_cache_created_count", lc.dynamicCacheCreatedCount}, {"dynamic_cache_reused_count", lc.dynamicCacheReusedCount},
            {"dynamic_cache_replaced_count", lc.dynamicCacheReplacedCount}, {"dynamic_cache_expired_count", lc.dynamicCacheExpiredCount},
        };
        for (const auto& [k, v] : kLifecycle2) j.F(k, v);
        j.B("record_store_enabled", lc.recordStoreEnabled)
         .F("record_store_size", lc.recordStoreSize).F("record_store_fresh_count", lc.recordStoreFreshCount)
         .F("record_store_missing_count", lc.recordStoreMissingCount).F("record_store_dead_count", lc.recordStoreDeadCount)
         .F("record_store_expired_count", lc.recordStoreExpiredCount).F("record_store_bases_valid_count", lc.recordStoreBasesValidCount)
         .F("record_store_dynamic_valid_count", lc.recordStoreDynamicValidCount).F("record_store_published_valid_count", lc.recordStorePublishedValidCount);
    });
    root.Close();
}

template <typename T>
bool TryReadValue(uint64_t address, T& value);

uint32_t ReadU32OrZero(uint64_t address)
{
    uint32_t value = 0;
    TryReadValue(address, value);
    return value;
}

void AppendTeamDebugJson(std::ostringstream& out, uint64_t teamBase)
{
    out << "{\"base\":";
    AppendHexOrNull(out, teamBase);
    const uint32_t flags58 = teamBase ? ReadU32OrZero(teamBase + OW::offset::Team_FlagsOffset) : 0;
    out << ",\"flags_58\":";
    AppendHexString(out, flags58);
    out << ",\"mask_58\":";
    AppendHexString(out, static_cast<uint64_t>(flags58 & OW::offset::Team_LegacyMask));
    out << ",\"comparison_key\":";
    AppendHexString(out, static_cast<uint64_t>(OW::offset::TeamComparisonKeyFromFlags(flags58)));
    out << ",\"raw_comparison_key\":";
    AppendHexString(out, static_cast<uint64_t>(OW::offset::TeamRawComparisonKeyFromFlags(flags58)));
    out << ",\"relation_code\":";
    AppendHexString(out, static_cast<uint64_t>(OW::offset::TeamRelationCodeFromFlags(flags58)));
    out << ",\"dwords\":[";
    for (uint64_t offset = 0x40; offset <= 0x80; offset += 4) {
        if (offset != 0x40)
            out << ',';
        out << "{\"offset\":";
        AppendHexString(out, offset);
        out << ",\"value\":";
        AppendHexString(out, teamBase ? ReadU32OrZero(teamBase + offset) : 0);
        out << '}';
    }
    out << "]}";
}

template <typename T>
bool TryReadValue(uint64_t address, T& value)
{
    value = {};
    if (!OW::RuntimeWorkersRunning() ||
        !OW::ProcessConnection::IsConnected() ||
        !OW::SDK ||
        !OW::SDK->IsInitialized() ||
        address == 0) {
        return false;
    }
    V2::Memory::DmaAdmissionController::ScopedContext coldScope(V2::Memory::DmaReadClass::Cold);
    return OW::SDK->read_range(address, &value, sizeof(T));
}

struct ProjectionRawSample {
    float clipX = 0.0f;
    float clipY = 0.0f;
    float clipW = 0.0f;
    float ndcX = 0.0f;
    float ndcY = 0.0f;
    float screenX = 0.0f;
    float screenY = 0.0f;
    bool finite = false;
    bool wPositive = false;
    bool inBounds = false;
    bool ok = false;
};

ProjectionRawSample ProjectRaw(const OW::Matrix& matrix, const OW::Vector3& world, const OW::Vector2& window)
{
    ProjectionRawSample sample{};
    sample.clipX = matrix.m11 * world.X + matrix.m21 * world.Y + matrix.m31 * world.Z + matrix.m41;
    sample.clipY = matrix.m12 * world.X + matrix.m22 * world.Y + matrix.m32 * world.Z + matrix.m42;
    sample.clipW = matrix.m14 * world.X + matrix.m24 * world.Y + matrix.m34 * world.Z + matrix.m44;
    sample.wPositive = sample.clipW >= 0.001f;
    if (std::fabs(sample.clipW) >= 0.001f) {
        sample.ndcX = sample.clipX / sample.clipW;
        sample.ndcY = sample.clipY / sample.clipW;
        sample.screenX = (sample.ndcX + 1.0f) * 0.5f * window.X;
        sample.screenY = (1.0f - sample.ndcY) * 0.5f * window.Y;
    }
    sample.finite =
        std::isfinite(sample.clipX) &&
        std::isfinite(sample.clipY) &&
        std::isfinite(sample.clipW) &&
        std::isfinite(sample.ndcX) &&
        std::isfinite(sample.ndcY) &&
        std::isfinite(sample.screenX) &&
        std::isfinite(sample.screenY);
    sample.inBounds =
        sample.finite &&
        sample.screenX >= 0.0f &&
        sample.screenY >= 0.0f &&
        sample.screenX < window.X &&
        sample.screenY < window.Y;
    sample.ok = sample.wPositive && sample.inBounds;
    return sample;
}

ProjectionRawSample ProjectRawRowMajor(const OW::Matrix& matrix, const OW::Vector3& world, const OW::Vector2& window)
{
    ProjectionRawSample sample{};
    sample.clipX = matrix.m11 * world.X + matrix.m12 * world.Y + matrix.m13 * world.Z + matrix.m14;
    sample.clipY = matrix.m21 * world.X + matrix.m22 * world.Y + matrix.m23 * world.Z + matrix.m24;
    sample.clipW = matrix.m41 * world.X + matrix.m42 * world.Y + matrix.m43 * world.Z + matrix.m44;
    sample.wPositive = sample.clipW >= 0.001f;
    if (std::fabs(sample.clipW) >= 0.001f) {
        sample.ndcX = sample.clipX / sample.clipW;
        sample.ndcY = sample.clipY / sample.clipW;
        sample.screenX = (sample.ndcX + 1.0f) * 0.5f * window.X;
        sample.screenY = (1.0f - sample.ndcY) * 0.5f * window.Y;
    }
    sample.finite =
        std::isfinite(sample.clipX) &&
        std::isfinite(sample.clipY) &&
        std::isfinite(sample.clipW) &&
        std::isfinite(sample.ndcX) &&
        std::isfinite(sample.ndcY) &&
        std::isfinite(sample.screenX) &&
        std::isfinite(sample.screenY);
    sample.inBounds =
        sample.finite &&
        sample.screenX >= 0.0f &&
        sample.screenY >= 0.0f &&
        sample.screenX < window.X &&
        sample.screenY < window.Y;
    sample.ok = sample.wPositive && sample.inBounds;
    return sample;
}

void AppendProjectionRawSampleJson(std::ostringstream& out, const ProjectionRawSample& sample)
{
    out << "{\"ok\":" << (sample.ok ? "true" : "false")
        << ",\"finite\":" << (sample.finite ? "true" : "false")
        << ",\"w_positive\":" << (sample.wPositive ? "true" : "false")
        << ",\"in_bounds\":" << (sample.inBounds ? "true" : "false")
        << ",\"clip\":{\"x\":";
    AppendNumberOrNull(out, sample.clipX);
    out << ",\"y\":";
    AppendNumberOrNull(out, sample.clipY);
    out << ",\"w\":";
    AppendNumberOrNull(out, sample.clipW);
    out << "},\"ndc\":{\"x\":";
    AppendNumberOrNull(out, sample.ndcX);
    out << ",\"y\":";
    AppendNumberOrNull(out, sample.ndcY);
    out << "},\"screen\":{\"x\":";
    AppendNumberOrNull(out, sample.screenX);
    out << ",\"y\":";
    AppendNumberOrNull(out, sample.screenY);
    out << "}}";
}

void AppendMatrixProjectionJson(
    std::ostringstream& out,
    const char* name,
    bool matrixRead,
    bool matrixValid,
    const OW::Matrix& matrix,
    const OW::Vector3& world,
    const OW::Vector2& window)
{
    out << "{\"name\":";
    AppendJsonString(out, name ? name : "");
    out << ",\"matrix_read\":" << (matrixRead ? "true" : "false")
        << ",\"matrix_valid\":" << (matrixValid ? "true" : "false")
        << ",\"projection\":";
    if (matrixRead)
        AppendProjectionRawSampleJson(out, ProjectRaw(matrix, world, window));
    else
        out << "null";
    out << '}';
}

void AppendMatrixProjectionRowMajorJson(
    std::ostringstream& out,
    const char* name,
    bool matrixRead,
    bool matrixValid,
    const OW::Matrix& matrix,
    const OW::Vector3& world,
    const OW::Vector2& window)
{
    out << "{\"name\":";
    AppendJsonString(out, name ? name : "");
    out << ",\"matrix_read\":" << (matrixRead ? "true" : "false")
        << ",\"matrix_valid\":" << (matrixValid ? "true" : "false")
        << ",\"projection\":";
    if (matrixRead)
        AppendProjectionRawSampleJson(out, ProjectRawRowMajor(matrix, world, window));
    else
        out << "null";
    out << '}';
}

void AppendProjectionSetJson(
    std::ostringstream& out,
    const OW::Vector3& world,
    const OW::Vector2& window,
    const OW::Matrix& published,
    bool publishedValid,
    const OW::Matrix& directRender,
    bool directRead,
    bool directValid,
    const OW::Matrix& cameraProjection,
    bool cameraProjectionRead,
    bool cameraProjectionValid,
    const OW::Matrix& projectionCamera,
    bool projectionCameraRead,
    bool projectionCameraValid)
{
    out << '[';
    AppendMatrixProjectionJson(out, "published", true, publishedValid, published, world, window);
    out << ',';
    AppendMatrixProjectionRowMajorJson(out, "published_row_major", true, publishedValid, published, world, window);
    out << ',';
    AppendMatrixProjectionJson(out, "direct_render_vp", directRead, directValid, directRender, world, window);
    out << ',';
    AppendMatrixProjectionRowMajorJson(out, "direct_render_vp_row_major", directRead, directValid, directRender, world, window);
    out << ',';
    AppendMatrixProjectionJson(out, "camera_times_projection", cameraProjectionRead, cameraProjectionValid, cameraProjection, world, window);
    out << ',';
    AppendMatrixProjectionJson(out, "projection_times_camera", projectionCameraRead, projectionCameraValid, projectionCamera, world, window);
    out << ']';
}

float Dot(const OW::Vector3& lhs, const OW::Vector3& rhs)
{
    return lhs.X * rhs.X + lhs.Y * rhs.Y + lhs.Z * rhs.Z;
}

bool MatrixNonIdentity(const OW::Matrix& matrix)
{
    const float values[] = {
        matrix.m11, matrix.m12, matrix.m13, matrix.m14,
        matrix.m21, matrix.m22, matrix.m23, matrix.m24,
        matrix.m31, matrix.m32, matrix.m33, matrix.m34,
        matrix.m41, matrix.m42, matrix.m43, matrix.m44
    };
    const float identity[] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f
    };

    bool differsFromIdentity = false;
    bool hasNonZeroValue = false;
    for (size_t index = 0; index < 16; ++index) {
        if (!std::isfinite(values[index]))
            return false;
        if (std::fabs(values[index]) > 0.0001f)
            hasNonZeroValue = true;
        if (std::fabs(values[index] - identity[index]) > 0.001f)
            differsFromIdentity = true;
    }
    return hasNonZeroValue && differsFromIdentity;
}

bool CameraViewMatrixPlausible(const OW::Matrix& matrix)
{
    if (!MatrixNonIdentity(matrix))
        return false;
    const DirectX::XMFLOAT3 camera = matrix.get_location();
    const DirectX::XMFLOAT3 forward = matrix.get_rotation();
    const float cameraLengthSq = camera.x * camera.x + camera.y * camera.y + camera.z * camera.z;
    const float forwardLengthSq = forward.x * forward.x + forward.y * forward.y + forward.z * forward.z;
    return std::isfinite(camera.x) && std::isfinite(camera.y) && std::isfinite(camera.z) &&
        std::isfinite(forward.x) && std::isfinite(forward.y) && std::isfinite(forward.z) &&
        cameraLengthSq > 0.000001f && cameraLengthSq < 1000000000000.0f &&
        forwardLengthSq > 0.0625f && forwardLengthSq < 4.0f;
}

OW::Matrix MultiplyMatricesLocal(const OW::Matrix& a, const OW::Matrix& b)
{
    OW::Matrix result{};
    result.m11 = a.m11 * b.m11 + a.m12 * b.m21 + a.m13 * b.m31 + a.m14 * b.m41;
    result.m12 = a.m11 * b.m12 + a.m12 * b.m22 + a.m13 * b.m32 + a.m14 * b.m42;
    result.m13 = a.m11 * b.m13 + a.m12 * b.m23 + a.m13 * b.m33 + a.m14 * b.m43;
    result.m14 = a.m11 * b.m14 + a.m12 * b.m24 + a.m13 * b.m34 + a.m14 * b.m44;
    result.m21 = a.m21 * b.m11 + a.m22 * b.m21 + a.m23 * b.m31 + a.m24 * b.m41;
    result.m22 = a.m21 * b.m12 + a.m22 * b.m22 + a.m23 * b.m32 + a.m24 * b.m42;
    result.m23 = a.m21 * b.m13 + a.m22 * b.m23 + a.m23 * b.m33 + a.m24 * b.m43;
    result.m24 = a.m21 * b.m14 + a.m22 * b.m24 + a.m23 * b.m34 + a.m24 * b.m44;
    result.m31 = a.m31 * b.m11 + a.m32 * b.m21 + a.m33 * b.m31 + a.m34 * b.m41;
    result.m32 = a.m31 * b.m12 + a.m32 * b.m22 + a.m33 * b.m32 + a.m34 * b.m42;
    result.m33 = a.m31 * b.m13 + a.m32 * b.m23 + a.m33 * b.m33 + a.m34 * b.m43;
    result.m34 = a.m31 * b.m14 + a.m32 * b.m24 + a.m33 * b.m34 + a.m34 * b.m44;
    result.m41 = a.m41 * b.m11 + a.m42 * b.m21 + a.m43 * b.m31 + a.m44 * b.m41;
    result.m42 = a.m41 * b.m12 + a.m42 * b.m22 + a.m43 * b.m32 + a.m44 * b.m42;
    result.m43 = a.m41 * b.m13 + a.m42 * b.m23 + a.m43 * b.m33 + a.m44 * b.m43;
    result.m44 = a.m41 * b.m14 + a.m42 * b.m24 + a.m43 * b.m34 + a.m44 * b.m44;
    return result;
}

OW::Matrix ProbeMultiplyMatrices(const OW::Matrix& a, const OW::Matrix& b)
{
    OW::Matrix result{};
    result.m11 = a.m11 * b.m11 + a.m12 * b.m21 + a.m13 * b.m31 + a.m14 * b.m41;
    result.m12 = a.m11 * b.m12 + a.m12 * b.m22 + a.m13 * b.m32 + a.m14 * b.m42;
    result.m13 = a.m11 * b.m13 + a.m12 * b.m23 + a.m13 * b.m33 + a.m14 * b.m43;
    result.m14 = a.m11 * b.m14 + a.m12 * b.m24 + a.m13 * b.m34 + a.m14 * b.m44;
    result.m21 = a.m21 * b.m11 + a.m22 * b.m21 + a.m23 * b.m31 + a.m24 * b.m41;
    result.m22 = a.m21 * b.m12 + a.m22 * b.m22 + a.m23 * b.m32 + a.m24 * b.m42;
    result.m23 = a.m21 * b.m13 + a.m22 * b.m23 + a.m23 * b.m33 + a.m24 * b.m43;
    result.m24 = a.m21 * b.m14 + a.m22 * b.m24 + a.m23 * b.m34 + a.m24 * b.m44;
    result.m31 = a.m31 * b.m11 + a.m32 * b.m21 + a.m33 * b.m31 + a.m34 * b.m41;
    result.m32 = a.m31 * b.m12 + a.m32 * b.m22 + a.m33 * b.m32 + a.m34 * b.m42;
    result.m33 = a.m31 * b.m13 + a.m32 * b.m23 + a.m33 * b.m33 + a.m34 * b.m43;
    result.m34 = a.m31 * b.m14 + a.m32 * b.m24 + a.m33 * b.m34 + a.m34 * b.m44;
    result.m41 = a.m41 * b.m11 + a.m42 * b.m21 + a.m43 * b.m31 + a.m44 * b.m41;
    result.m42 = a.m41 * b.m12 + a.m42 * b.m22 + a.m43 * b.m32 + a.m44 * b.m42;
    result.m43 = a.m41 * b.m13 + a.m42 * b.m23 + a.m43 * b.m33 + a.m44 * b.m43;
    result.m44 = a.m41 * b.m14 + a.m42 * b.m24 + a.m43 * b.m34 + a.m44 * b.m44;
    return result;
}

float ProjectionScaleToFovDeg(float scale)
{
    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
    const float absScale = std::fabs(scale);
    if (!std::isfinite(absScale) || absScale <= 0.000001f)
        return (std::numeric_limits<float>::quiet_NaN)();
    return kRadToDeg * 2.0f * std::atan(1.0f / absScale);
}

void AppendProjectionFovJson(std::ostringstream& out,
                             const OW::Matrix& projection,
                             bool projectionRead,
                             const OW::Vector2& window)
{
    const float aspect = window.Y > 0.0f ? window.X / window.Y : 0.0f;
    out << "{\"projection_read\":" << (projectionRead ? "true" : "false")
        << ",\"aspect\":";
    AppendNumberOrNull(out, aspect);
    out << ",\"m11\":";
    AppendNumberOrNull(out, projection.m11);
    out << ",\"m22\":";
    AppendNumberOrNull(out, projection.m22);
    out << ",\"m14\":";
    AppendNumberOrNull(out, projection.m14);
    out << ",\"m24\":";
    AppendNumberOrNull(out, projection.m24);
    out << ",\"m34\":";
    AppendNumberOrNull(out, projection.m34);
    out << ",\"m43\":";
    AppendNumberOrNull(out, projection.m43);
    out << ",\"m44\":";
    AppendNumberOrNull(out, projection.m44);
    out << ",\"composition_m14_zeroed\":"
        << (projectionRead && OW::ProjectionMatrixNeedsCompositionM14Zero(projection) ? "true" : "false");
    out << ",\"horizontal_deg_from_m11\":";
    AppendNumberOrNull(out, projectionRead ? ProjectionScaleToFovDeg(projection.m11) : (std::numeric_limits<float>::quiet_NaN)());
    out << ",\"vertical_deg_from_m22\":";
    AppendNumberOrNull(out, projectionRead ? ProjectionScaleToFovDeg(projection.m22) : (std::numeric_limits<float>::quiet_NaN)());
    out << ",\"horizontal_deg_from_m22_aspect\":";
    AppendNumberOrNull(out,
        projectionRead && aspect > 0.0f && std::fabs(projection.m22) > 0.000001f
            ? ProjectionScaleToFovDeg(projection.m22 / aspect)
            : (std::numeric_limits<float>::quiet_NaN)());
    out << ",\"vertical_deg_from_m11_aspect\":";
    AppendNumberOrNull(out,
        projectionRead && aspect > 0.0f && std::fabs(projection.m11) > 0.000001f
            ? ProjectionScaleToFovDeg(projection.m11 * aspect)
            : (std::numeric_limits<float>::quiet_NaN)());
    out << ",\"default_horizontal_deg\":";
    AppendNumberOrNull(out, OW::offset::Default_FOV_Horizontal_Deg);
    out << ",\"configured_aim_fov_deg\":";
    AppendNumberOrNull(out, OW::Config::View_Fov());
    out << ",\"runtime_draw_fov_deg\":";
    AppendNumberOrNull(out, OW::Config::RuntimeDrawFovOrDefault(OW::Config::View_Fov()));
    out << '}';
}

constexpr uint64_t kWorldInputOptionsVtableRva = 0x2ED8D60;
constexpr uint64_t kWorldModuleProbeSize = 0x5000000;
constexpr float kWorldInputOptionsAngleScale = 0.011519159190356731f;

void AppendCandidateSlotSelectedBooleanJson(std::ostringstream& out, const OW::HeroPerks::CandidateSlotSelectedBoolean& s)
{
    JsonObj j(out);
    j.S("evidence", "20260615_candidate_slot_family_fail_closed").B("supported_hero", s.supportedHero).B("available", s.available)
     .OptB("selected", s.available, s.selected).S("result", s.result ? s.result : "").OptS("family", s.family)
     .S("confidence", s.confidence ? s.confidence : "none").OptS("side", s.side)
     .Arr("matched_offsets", [&] { for (size_t i = 0; i < s.matchedOffsetCount; ++i) { if (i) out << ','; AppendHexString(out, s.matchedOffsets[i]); } })
     .Obj("used_signals", [](JsonObj& u) { u.B("candidate_slots", true).B("e78", false).B("ultimate_charge", false).B("legacy_keys", false); });
    j.Close();
}

void AppendRawSelectedBooleanJson(std::ostringstream& out, const OW::HeroPerks::RawSelectedBoolean& s)
{
    JsonObj j(out);
    j.S("evidence", "20260615_raw_per_hero_fail_closed").B("supported_hero", s.supportedHero).B("available", s.available)
     .OptB("selected", s.available, s.selected).OptS("rule", s.rule)
     .Obj("used_signals", [](JsonObj& u) {
         u.B("skill_16c2", true).B("symmetra_02e8", true).B("zarya_component55_270", true)
          .B("e78", false).B("ultimate_charge", false).B("legacy_keys", false);
     });
    j.Close();
}

template <size_t N>
void AppendAnaScanJson(JsonObj& sc, uint64_t begin, uint64_t end, uint64_t stride, uint64_t hash,
                       size_t readCount, size_t nonzeroCount, const std::array<bool, N>& readFlags, const std::array<uint64_t, N>& qwords)
{
    sc.HS("range_begin", begin).HS("range_end_exclusive", end).HS("stride", stride).HS("hash", hash)
      .F("read_count", readCount).F("nonzero_count", nonzeroCount)
      .Arr("nonzero_qwords", [&] {
          bool first = true;
          for (size_t i = 0; i < N; ++i) {
              if (!readFlags[i] || qwords[i] == 0) continue;
              if (!first) sc.out << ',';
              first = false;
              JsonObj item(sc.out);
              item.HS("offset", begin + static_cast<uint64_t>(i) * stride).HS("u64", qwords[i]);
              item.Close();
          }
      });
}

void AppendAnaHeadshotSelectedBooleanJson(std::ostringstream& out, const OW::HeroPerks::AnaHeadshotSelectedBoolean& s)
{
    JsonObj j(out);
    j.S("evidence", "20260616_ana_e44_not_no_pri_component21_02e8_headshot_major_right")
     .B("supported_hero", s.supportedHero).B("available", s.available).OptB("selected", s.available, s.selected)
     .S("result", s.result ? s.result : "")
     .B("primary_gate_e44_read", s.primaryGateRead).HS("primary_gate_e44_u32", s.primaryGateE44).B("primary_gate_active", s.primaryGateActive)
     .B("major_selected_known", s.majorSelectedKnown).B("major_selected", s.majorSelected)
     .B("skill_02e8_read", s.skill02E8Read).HS("skill_02e8_u64", s.skill02E8).HS("skill_02e8_high32", s.skill02E8High32).HS("skill_02e8_low32", s.skill02E8Low32)
     .B("skill_02e8_gate_known", s.skill02E8GateKnown).B("skill_02e8_gate_active", s.skill02E8GateActive)
     .B("skill_0348_target_read", s.skill0348TargetRead).H("skill_0348_target", s.skill0348Target).B("skill_0348_target_plausible", s.skill0348TargetPlausible)
     .B("skill_0348_target_01d4_read", s.skill0348Target1D4Read).HS("skill_0348_target_01d4_u32", s.skill0348Target1D4)
     .B("skill_0348_target_01d4_qword_read", s.skill0348Target1D4QwordRead).HS("skill_0348_target_01d4_u64", s.skill0348Target1D4Qword)
     .H("component21_base", s.component21Base)
     .B("component21_021c_read", s.component21_021CRead).HS("component21_021c_u32", s.component21_021C)
     .B("component21_0228_read", s.component21_0228Read).HS("component21_0228_u32", s.component21_0228)
     .B("component21_0228_qword_read", s.component21_0228QwordRead).HS("component21_0228_u64", s.component21_0228Qword)
     .B("component21_02e0_read", s.component21_02E0Read).HS("component21_02e0_u32", s.component21_02E0)
     .B("component21_02e8_read", s.component21_02E8Read).HS("component21_02e8_u32", s.component21_02E8)
     .B("component21_02e8_qword_read", s.component21_02E8QwordRead).HS("component21_02e8_u64", s.component21_02E8Qword)
     .H("component7f_base", s.component7fBase)
     .B("component7f_d4_read", s.component7fD4Read).HS("component7f_d4_u64", s.component7fD4)
     .B("component7f_d8_read", s.component7fD8Read).HS("component7f_d8_u32", s.component7fD8)
     .B("component7f_d8_qword_read", s.component7fD8QwordRead).HS("component7f_d8_u64", s.component7fD8Qword)
     .Obj("component7f_scan", [&](JsonObj& sc) {
         AppendAnaScanJson(sc, OW::HeroPerks::kAnaComponent7fScanBegin, OW::HeroPerks::kAnaComponent7fScanEnd, OW::HeroPerks::kAnaComponent7fScanStride,
             s.component7fScanHash, s.component7fScanReadCount, s.component7fScanNonzeroCount, s.component7fScanRead, s.component7fScanQword);
     })
     .Obj("component7f_raw_slot", [&](JsonObj& rs) {
         rs.B("bitset_read", s.component7fRawSlotBitsetRead).B("present", s.component7fRawSlotPresent)
           .B("index_read", s.component7fRawSlotIndexRead).B("table_read", s.component7fRawSlotTableRead)
           .B("table_plausible", s.component7fRawSlotTablePlausible).B("slot_read", s.component7fRawSlotRead).B("slot_plausible", s.component7fRawSlotPlausible)
           .HS("bitset", s.component7fRawSlotBitset).HS("index_base", s.component7fRawSlotIndexBase).HS("component_index", s.component7fRawSlotComponentIndex)
           .H("table", s.component7fRawSlotTable).H("base", s.component7fRawSlotBase)
           .B("d8_read", s.component7fRawSlotD8Read).HS("d8_u32", s.component7fRawSlotD8)
           .B("d8_qword_read", s.component7fRawSlotD8QwordRead).HS("d8_u64", s.component7fRawSlotD8Qword)
           .Obj("scan", [&](JsonObj& sc) {
               AppendAnaScanJson(sc, OW::HeroPerks::kAnaComponent7fRawSlotScanBegin, OW::HeroPerks::kAnaComponent7fRawSlotScanEnd, OW::HeroPerks::kAnaComponent7fRawSlotScanStride,
                   s.component7fRawSlotScanHash, s.component7fRawSlotScanReadCount, s.component7fRawSlotScanNonzeroCount, s.component7fRawSlotScanRead, s.component7fRawSlotScanQword);
           });
     })
     .Obj("candidate_diagnostics", [&](JsonObj& cd) {
         cd.B("skill_09a_read", s.skill09ARead).HS("skill_09a_u16", s.skill09A)
           .B("skill_592_read", s.skill592Read).HS("skill_592_u16", s.skill592)
           .B("skill_0bd0_read", s.skill0BD0Read).HS("skill_0bd0_u64", s.skill0BD0)
           .H("component22_base", s.component22Base)
           .B("component22_0140_read", s.component22_0140Read).HS("component22_0140_u16", s.component22_0140)
           .B("component22_01f2_read", s.component22_01F2Read).HS("component22_01f2_u16", s.component22_01F2)
           .B("component22_0200_read", s.component22_0200Read).HS("component22_0200_u32", s.component22_0200)
           .B("component22_0202_read", s.component22_0202Read).HS("component22_0202_u16", s.component22_0202)
           .B("component22_0203_read", s.component22_0203Read).HS("component22_0203_u8", s.component22_0203)
           .B("component22_0350_read", s.component22_0350Read).HS("component22_0350_u16", s.component22_0350);
     })
     .Obj("used_signals", [](JsonObj& u) {
         u.B("statescript_major_selected", false).B("component21_02e8", true).B("component21_0228", false)
          .B("e44_primary_gate", true).B("skill_0348_target_01d4", false).B("skill_02e8_gate", false)
          .B("component7f_d4_d8", false).B("component7f_scan", false).B("component7f_raw_slot", false)
          .B("ana_candidate_diagnostics", false).B("e78", false).B("ultimate_charge", false).B("legacy_keys", false);
     });
    j.Close();
}

void AppendMergedSelectedBooleanJson(std::ostringstream& out, const OW::HeroPerks::MergedSelectedBoolean& s)
{
    JsonObj j(out);
    j.S("evidence", "20260615_merged_fail_closed").B("supported_hero", s.supportedHero).B("available", s.available)
     .OptB("selected", s.available, s.selected).S("result", s.result ? s.result : "").OptS("source", s.source).OptS("rule", s.rule)
     .Obj("used_signals", [](JsonObj& u) { u.B("raw", true).B("candidate_slots", true).B("e78", false).B("ultimate_charge", false).B("legacy_keys", false); });
    j.Close();
}

void AppendStateScriptEa0cRecordSignalJson(std::ostringstream& out, const OW::HeroPerks::StateScriptEa0cRecordSignal& sig)
{
    JsonObj j(out);
    j.B("found", sig.found).B("qword_0050_read", sig.qword50Read).HS("qword_0050", sig.qword50)
     .B("qword_0058_read", sig.qword58Read).HS("qword_0058", sig.qword58);
    j.Close();
}

void AppendStateScriptEa0cSelectedBooleanJson(std::ostringstream& out, const OW::HeroPerks::StateScriptEa0cSelectedBoolean& s)
{
    JsonObj j(out);
    j.S("evidence", "20260615_ea0c_10127_unique_candidate_fail_closed").B("supported_hero", s.supportedHero).B("available", s.available)
     .OptB("selected", s.selectedKnown, s.selected).S("result", s.result ? s.result : "").S("resolution", s.resolution ? s.resolution : "")
     .S("source_name", "skill_qword_c0_storage").B("hero_map_known", s.heroMapKnown).OptHS("mapped_source_offset", s.heroMapKnown, s.mappedSourceOffset)
     .B("map_consistent", s.mapConsistent).F("known_candidate_count", s.knownCandidateCount)
     .B("source_found", s.sourceFound).OptHS("matched_source_offset", s.sourceFound, s.matchedSourceOffset)
     .Obj("used_signals", [](JsonObj& u) { u.B("statescript_record_qwords", true).B("e78", false).B("ultimate_charge", false).B("legacy_keys", false); })
     .Obj("records", [&](JsonObj& r) {
         r.Raw("0x0000EA0C", [&] { AppendStateScriptEa0cRecordSignalJson(out, s.recordEa0c); })
          .Raw("0x00010127", [&] { AppendStateScriptEa0cRecordSignalJson(out, s.record10127); });
     });
    j.Close();
}

void AppendCandidateSlotRawJson(std::ostringstream& out, const OW::HeroPerks::CandidateSlot& slot)
{
    const auto& c = slot.targetCompletion;
    JsonObj j(out);
    j.HS("offset", slot.offset).B("qword_read", slot.qwordRead).HS("qword", slot.qword)
     .B("pointer_plausible", slot.pointerPlausible).HS("target_semantic_signature", slot.targetSemanticSignature)
     .Obj("target_completion", [&](JsonObj& tc) {
         tc.B("count_u32_read", c.countU32Read).HS("count_u32", c.countU32).B("count_plausible", c.countPlausible).F("values_read", c.valuesRead)
           .Arr("values_u32_hex", [&] { for (size_t i = 0; i < c.valuesRead; ++i) { if (i) out << ','; AppendHexString(out, c.values[i]); } });
     });
    j.Close();
}

void AppendCandidateSlotsJson(std::ostringstream& out, const OW::HeroPerks::State& perk)
{
    out << '[';
    for (size_t i = 0; i < perk.candidateSlots.size(); ++i) { if (i) out << ','; AppendCandidateSlotRawJson(out, perk.candidateSlots[i]); }
    out << ']';
}

std::string RosterStateName(OW::EntityRosterState state)
{
    switch (state) {
    case OW::EntityRosterState::Fresh: return "fresh";
    case OW::EntityRosterState::Missing: return "missing";
    case OW::EntityRosterState::Dead: return "dead";
    default: return "unknown";
    }
}

uint64_t EntityKey(const OW::c_entity& entity)
{
    if (entity.roster_key != 0)
        return entity.roster_key;
    if (entity.address != 0)
        return entity.address;
    if (entity.LinkBase != 0)
        return entity.LinkBase;
    return 0;
}

bool EntityFreshAndAlive(const OW::c_entity& entity)
{
    return entity.roster_state == OW::EntityRosterState::Fresh && entity.Alive;
}

const char* MotionKindName(OW::EntityMotionState::Kind kind)
{
    switch (kind) {
    case OW::EntityMotionState::Kind::Grounded: return "grounded";
    case OW::EntityMotionState::Kind::AirborneRising: return "airborne_rising";
    case OW::EntityMotionState::Kind::AirborneApex: return "airborne_apex";
    case OW::EntityMotionState::Kind::AirborneFalling: return "airborne_falling";
    case OW::EntityMotionState::Kind::Strafing: return "strafing";
    case OW::EntityMotionState::Kind::SuddenStop: return "sudden_stop";
    case OW::EntityMotionState::Kind::TeleportOrInvalid: return "teleport_or_invalid";
    case OW::EntityMotionState::Kind::Unknown:
    default: return "unknown";
    }
}

float DiagnosticGroundedBaselineY(uint64_t key, const OW::c_entity& entity, const OW::EntityMotionState& motion)
{
    static std::mutex baselineMutex;
    static std::unordered_map<uint64_t, float> baselines;

    if (key == 0 || !IsFiniteVector(entity.pos))
        return (std::numeric_limits<float>::quiet_NaN)();

    std::lock_guard<std::mutex> lock(baselineMutex);
    float& baseline = baselines[key];
    if (baseline == 0.0f ||
        (motion.kind == OW::EntityMotionState::Kind::Grounded &&
         std::fabs(motion.verticalVelocity) < 0.35f)) {
        baseline = entity.pos.Y;
    }
    return baseline;
}

std::string HeroName(uint64_t heroId, uint64_t linkBase = 0)
{
    if (heroId == 0)
        return {};

    std::string name = OW::GetHeroEngNames(heroId, linkBase);
    if (!name.empty() && name != "Unknown")
        return name;

    return "Unknown";
}

template <typename Candidate>
void AppendHeroDiagnosticSummaryJson(std::ostringstream& out, const std::vector<Candidate>& candidates)
{
    struct HeroSummary {
        uint64_t heroId = 0;
        std::string heroName;
        bool knownRealHero = false;
        bool trainingBot = false;
        int count = 0;
        int rotationZeroCount = 0;
        int maxSkeletonValidCount = 0;
    };

    std::vector<HeroSummary> summaries;
    for (const Candidate& candidate : candidates) {
        const OW::c_entity& entity = candidate.entity;
        auto summaryIt = std::find_if(
            summaries.begin(),
            summaries.end(),
            [&](const HeroSummary& summary) {
                return summary.heroId == entity.HeroID;
            });
        if (summaryIt == summaries.end()) {
            HeroSummary summary{};
            summary.heroId = entity.HeroID;
            summary.heroName = HeroName(entity.HeroID, entity.LinkBase);
            summary.knownRealHero = IsKnownRealHeroEntity(entity);
            summary.trainingBot = IsTrainingBotEntity(entity);
            summaries.push_back(summary);
            summaryIt = summaries.end() - 1;
        }

        ++summaryIt->count;
        if (IsZeroRotation(entity.Rot))
            ++summaryIt->rotationZeroCount;
        summaryIt->maxSkeletonValidCount =
            (std::max)(summaryIt->maxSkeletonValidCount, SkeletonValidCount(entity));
    }

    out << '[';
    for (size_t index = 0; index < summaries.size(); ++index) {
        if (index != 0)
            out << ',';
        const HeroSummary& summary = summaries[index];
        out << "{\"hero_id\":";
        AppendHexString(out, summary.heroId);
        out << ",\"hero_name\":";
        AppendJsonString(out, summary.heroName.empty() ? "Unknown" : summary.heroName);
        out << ",\"known_real_hero\":" << (summary.knownRealHero ? "true" : "false")
            << ",\"training_bot\":" << (summary.trainingBot ? "true" : "false")
            << ",\"count\":" << summary.count
            << ",\"rotation_zero_count\":" << summary.rotationZeroCount
            << ",\"all_rotation_zero\":"
            << (summary.count > 0 && summary.rotationZeroCount == summary.count ? "true" : "false")
            << ",\"max_skeleton_valid_count\":" << summary.maxSkeletonValidCount
            << '}';
    }
    out << ']';
}

void AppendCommonStart(std::ostringstream& out, const std::vector<std::string>& warnings = {})
{
    out << "{\"ok\":true,\"schema_version\":" << kSchemaVersion
        << ",\"timestamp_ms\":" << TimestampMs();
    if (!warnings.empty()) {
        out << ",\"warnings\":";
        AppendStringArray(out, warnings);
    }
}

void AppendErrorBody(std::ostringstream& out, int statusCode, const std::string& message)
{
    out << "{\"ok\":false,\"schema_version\":" << kSchemaVersion
        << ",\"timestamp_ms\":" << TimestampMs()
        << ",\"error\":{\"status\":" << statusCode << ",\"message\":";
    AppendJsonString(out, message);
    out << "}}";
}

std::string UrlDecode(const std::string& value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (size_t index = 0; index < value.size(); ++index) {
        const char ch = value[index];
        if (ch == '+') {
            decoded.push_back(' ');
        } else if (ch == '%' && index + 2 < value.size() &&
                   std::isxdigit(static_cast<unsigned char>(value[index + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(value[index + 2]))) {
            const char hex[] = { value[index + 1], value[index + 2], '\0' };
            decoded.push_back(static_cast<char>(std::strtoul(hex, nullptr, 16)));
            index += 2;
        } else {
            decoded.push_back(ch);
        }
    }
    return decoded;
}

std::unordered_map<std::string, std::string> ParseQuery(std::string query)
{
    std::unordered_map<std::string, std::string> parsed;
    while (!query.empty()) {
        const size_t amp = query.find('&');
        const std::string part = query.substr(0, amp);
        query = amp == std::string::npos ? std::string{} : query.substr(amp + 1);

        if (part.empty())
            continue;

        const size_t eq = part.find('=');
        const std::string key = UrlDecode(part.substr(0, eq));
        const std::string value = eq == std::string::npos ? std::string{} : UrlDecode(part.substr(eq + 1));
        if (!key.empty())
            parsed[key] = value;
    }
    return parsed;
}

std::optional<RequestTarget> ParseRequestTarget(const std::string& request)
{
    const size_t lineEnd = request.find("\r\n");
    const std::string requestLine = request.substr(0, lineEnd);
    const size_t methodEnd = requestLine.find(' ');
    if (methodEnd == std::string::npos)
        return std::nullopt;

    const std::string method = requestLine.substr(0, methodEnd);
    if (method != "GET" && method != "POST")
        return RequestTarget{ "__method_not_allowed__", {} };

    const size_t targetStart = methodEnd + 1;
    const size_t targetEnd = requestLine.find(' ', targetStart);
    if (targetEnd == std::string::npos || targetEnd <= targetStart)
        return std::nullopt;

    std::string target = requestLine.substr(targetStart, targetEnd - targetStart);
    const size_t queryStart = target.find('?');
    RequestTarget parsed{};
    parsed.method = method;
    parsed.path = queryStart == std::string::npos ? target : target.substr(0, queryStart);
    if (queryStart != std::string::npos)
        parsed.query = ParseQuery(target.substr(queryStart + 1));
    return parsed;
}

std::string TestInputEnvironment(const char* name)
{
    char value[256]{};
    const DWORD count = GetEnvironmentVariableA(name, value, DWORD(sizeof(value)));
    return count > 0 && count < sizeof(value) ? std::string(value, count) : std::string{};
}

void ArmTestInputFromEnvironment(bool wildcardCors)
{
    std::lock_guard lock(g_testInputMutex);
    g_testInputToken.clear();
    g_testInputArmed.store(false, std::memory_order_release);
    const auto token = TestInputEnvironment("UN_DMA_TEST_INPUT_TOKEN");
    const bool validToken = token.size() >= 32 && token.size() <= 128 &&
        std::all_of(token.begin(), token.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        });
    if (!wildcardCors && TestInputEnvironment("UN_DMA_TEST_INPUT_ARM") == "1" && validToken) {
        g_testInputToken = token;
        g_testInputArmed.store(true, std::memory_order_release);
        Diagnostics::Info("[TEST_INPUT] Bounded localhost input armed for this server session.");
    }
}

void DisarmTestInput()
{
    // Serialize disarming with submission so a concurrent HTTP worker cannot
    // create a new hold after shutdown has cancelled the diagnostic owner.
    std::lock_guard lock(g_testInputMutex);
    g_testInputArmed.store(false, std::memory_order_release);
    g_testInputToken.clear();
    if (g_testInputOwnerUsed) {
        OW::RuntimeOutputScheduler().Cancel(kTestInputOwner);
        g_testInputOwnerUsed = false;
    }
}

std::string BuildTestInputJson(const RequestTarget& target, int& statusCode)
{
    auto error = [&](int code, const char* message) {
        statusCode = code;
        std::ostringstream out;
        AppendErrorBody(out, code, message);
        return out.str();
    };
    if (target.method != "POST") return error(405, "Diagnostic input requires POST");
    std::lock_guard lock(g_testInputMutex);
    const auto token = target.query.find("token");
    if (!g_testInputArmed.load(std::memory_order_acquire) || token == target.query.end() ||
        token->second != g_testInputToken) return error(403, "Diagnostic input is not armed or token is invalid");
    const auto actionIt = target.query.find("action");
    if (actionIt == target.query.end()) return error(400, "Missing diagnostic action");
    const auto& action = actionIt->second;
    if (V2::Output::FerrumLabMotionEnabled() && action != "move")
        return error(403, "Ferrum Lab session permits movement only");
    if (action != "left-hold" && action != "mouse-hold" && action != "release" && action != "move")
        return error(400, "Unknown diagnostic action");
    const auto dryIt = target.query.find("dry_run");
    if (dryIt != target.query.end() && dryIt->second != "0" && dryIt->second != "1")
        return error(400, "dry_run must be 0 or 1");
    const bool dryRun = dryIt != target.query.end() && dryIt->second == "1";
    const auto integer = [&](const char* key, int minimum, int maximum, int& value) {
        const auto found = target.query.find(key);
        if (found == target.query.end() || found->second.empty() || found->second.size() > 8) return false;
        const auto& text = found->second;
        const size_t firstDigit = text.front() == '-' ? 1 : 0;
        if (firstDigit == text.size() || !std::all_of(text.begin() + firstDigit, text.end(),
                [](unsigned char c) { return c >= '0' && c <= '9'; })) return false;
        const long parsed = std::strtol(text.c_str(), nullptr, 10);
        if (parsed < minimum || parsed > maximum) return false;
        value = static_cast<int>(parsed);
        return true;
    };
    const bool mouseHold = action == "left-hold" || action == "mouse-hold";
    int durationMs = 0, dx = 0, dy = 0, button = 0;
    if (mouseHold && !integer("duration_ms", 1, 3000, durationMs))
        return error(400, "duration_ms must be an integer from 1 to 3000");
    if (action == "mouse-hold" && (!integer("button", 0, 4, button) ||
            (button != 0 && button != 3 && button != 4)))
        return error(400, "button must be 0 (left), 3 (Mouse4), or 4 (Mouse5)");
    if (action == "move" && (!integer("dx", -100, 100, dx) || !integer("dy", -100, 100, dy)))
        return error(400, "dx and dy must be integers from -100 to 100");
    bool accepted = true;
    int outputStatus = 0;
    if (!dryRun) {
        if (action == "release") {
            if (g_testInputOwnerUsed) OW::RuntimeOutputScheduler().Cancel(kTestInputOwner);
        } else {
            const auto runtime = OW::CurrentOutputRuntimeState();
            if (!g_running.load(std::memory_order_acquire) || !runtime.outputGateOpen ||
                !ProcessConnection::IsConnected()) return error(409, "Runtime output or process connection is not ready");
            if (mouseHold) {
                auto& scheduler = OW::RuntimeOutputScheduler();
                if (scheduler.IsActive(kTestInputOwner)) return error(409, "A diagnostic hold is already active");
                g_testInputOwnerUsed = true;
                accepted = scheduler.ScheduleTimedHold(kTestInputOwner, OW::OutputOwnerSource::Test,
                    {{OW::OutputControlKind::MouseButton, static_cast<uint16_t>(button)}}, std::chrono::milliseconds(durationMs));
            } else {
                outputStatus = OW::EnqueueOutputCountMoveForGeneration(dx, dy, 0,
                    runtime.backendGeneration, ProcessConnection::ConnectionEpoch());
                accepted = outputStatus == 0;
            }
        }
    }
    // Never log the URL, token, or unvalidated client strings.
    Diagnostics::Info("[TEST_INPUT] at_ms=%llu caller=localhost action=%s button=%d duration_ms=%d dx=%d dy=%d dry_run=%d accepted=%d status=%d",
        static_cast<unsigned long long>(TimestampMs()), action.c_str(), button, durationMs, dx, dy,
        dryRun ? 1 : 0, accepted ? 1 : 0, outputStatus);
    statusCode = accepted ? 200 : 409;
    std::ostringstream out;
    out << "{\"accepted\":" << (accepted ? "true" : "false") << ",\"dry_run\":" << (dryRun ? "true" : "false")
        << ",\"action\":\"" << action << "\",\"duration_ms\":" << durationMs
        << ",\"button\":" << button
        << ",\"dx\":" << dx << ",\"dy\":" << dy << ",\"output_status\":" << outputStatus << '}';
    return out.str();
}

bool ParseBool(const std::string& value, bool fallback)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (const unsigned char ch : value)
        normalized.push_back(static_cast<char>(std::tolower(ch)));

    if (normalized == "1" || normalized == "true" || normalized == "yes")
        return true;
    if (normalized == "0" || normalized == "false" || normalized == "no")
        return false;
    return fallback;
}

float ParseFloatQuery(
    const std::unordered_map<std::string, std::string>& query,
    const char* key,
    float fallback,
    std::vector<std::string>& warnings)
{
    const auto it = query.find(key);
    if (it == query.end())
        return fallback;

    char* end = nullptr;
    const float value = std::strtof(it->second.c_str(), &end);
    if (end == it->second.c_str() || *end != '\0' || !std::isfinite(value)) {
        warnings.emplace_back(std::string("invalid query parameter: ") + key);
        return fallback;
    }
    return value;
}

int ParseIntQuery(
    const std::unordered_map<std::string, std::string>& query,
    const char* key,
    int fallback,
    std::vector<std::string>& warnings)
{
    const auto it = query.find(key);
    if (it == query.end())
        return fallback;

    char* end = nullptr;
    const long value = std::strtol(it->second.c_str(), &end, 10);
    if (end == it->second.c_str() || *end != '\0') {
        warnings.emplace_back(std::string("invalid query parameter: ") + key);
        return fallback;
    }
    return static_cast<int>(value);
}

EntityQuery ParseEntityQuery(const std::unordered_map<std::string, std::string>& query)
{
    EntityQuery parsed{};
    parsed.maxDistanceM = ParseFloatQuery(query, "max_distance_m", parsed.maxDistanceM, parsed.warnings);
    parsed.maxDistanceM = std::clamp(parsed.maxDistanceM, 0.0f, 10000.0f);
    parsed.limit = std::clamp(ParseIntQuery(query, "limit", parsed.limit, parsed.warnings), 0, 256);

    if (const auto it = query.find("team"); it != query.end()) {
        parsed.team = it->second;
        std::string normalized;
        normalized.reserve(parsed.team.size());
        for (const unsigned char ch : parsed.team)
            normalized.push_back(static_cast<char>(std::tolower(ch)));
        if (normalized != "enemy" && normalized != "ally" && normalized != "all") {
            parsed.warnings.emplace_back("invalid team query parameter; using enemy");
            normalized = "enemy";
        }
        parsed.team = normalized;
    }

    if (const auto it = query.find("include_dead"); it != query.end())
        parsed.includeDead = ParseBool(it->second, parsed.includeDead);

    if (const auto it = query.find("team_debug"); it != query.end())
        parsed.teamDebug = ParseBool(it->second, parsed.teamDebug);

    return parsed;
}

bool TeamMatches(const OW::c_entity& entity, const std::string& requestedTeam)
{
    if (requestedTeam == "all")
        return true;
    if (!entity.team_known)
        return false;
    if (requestedTeam == "ally")
        return !entity.Team;
    return entity.Team;
}

std::string BuildHealthJson()
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out);
    out << ",\"process\":{\"connected\":" << (OW::ProcessConnection::IsConnected() ? "true" : "false")
        << ",\"connecting\":" << (OW::ProcessConnection::IsConnecting() ? "true" : "false")
        << ",\"pid\":" << OW::ProcessConnection::ConnectedPid()
        << ",\"base_address\":";
    AppendHexOrNull(out, OW::ProcessConnection::ConnectedBaseAddress());
    out << ",\"status_text\":";
    AppendJsonString(out, OW::ProcessConnection::StatusText());
    const bool inputArmed = g_testInputArmed.load(std::memory_order_acquire);
    out << "},\"test_server\":{\"read_only\":" << (inputArmed ? "false" : "true")
        << ",\"write_armed\":" << (inputArmed ? "true" : "false") << ",\"bind\":";
    AppendJsonString(out, kBindAddress);
    out << ",\"port\":" << g_port.load(std::memory_order_acquire) << ",\"cors_mode\":";
    AppendJsonString(out, g_allowWildcardCors.load(std::memory_order_acquire) ? "wildcard" : "disabled");
    out << "}}";
    return out.str();
}

std::string BuildDiagnosticsJson()
{
    const Diagnostics::StatusSnapshot snapshot = Diagnostics::Snapshot();
    const OW::CriticalMatrixReadPlan criticalMatrixPlan =
        OW::SnapshotCriticalMatrixReadPlan();
    const V2::Memory::DmaPhase3LatencyStats phase3Admission =
        mem.SnapshotPhase3LatencyStats();
    const OW::ColdWorkerTelemetrySnapshot coldWorker =
        OW::GetColdWorkerTelemetrySnapshot();
    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out);
    const bool fusedCameraScatterActive =
        criticalMatrixPlan.valid && OW::ProcessConnection::IsConnected() &&
        criticalMatrixPlan.connectionEpoch == OW::ProcessConnection::ConnectionEpoch();
    const auto& vm = snapshot.viewMatrixPublish;
    const auto& vt = snapshot.viewMatrixTiming;
    const auto& rv = snapshot.renderViewMatrixUse;
    const auto& epub = snapshot.entityPublish;
    const auto& ecopy = snapshot.entitySnapshotCopy;
    const auto& dcopy = snapshot.dynamicSnapshotCopy;
    const auto& vms = snapshot.viewMatrixStability;
    const auto& ps = snapshot.projectionStability;
    const auto& oc = snapshot.overlayCanvas;
    auto appendSources = [](JsonObj& j, const Diagnostics::PresentSourceCounts& src) {
        j.F("raw", src.raw).F("interp", src.interp).F("extrap", src.extrap).F("hold", src.hold);
    };
    auto appendCopy = [](JsonObj& j, const Diagnostics::SnapshotCopyStats& c) {
        j.F("copies", c.copies).F("last_count", c.lastCount).N("last_ms", c.lastMs).N("max_ms", c.maxMs);
    };
    out << ",\"diagnostics\":";
    JsonObj diag(out);
    diag.B("dma_ready", snapshot.dmaReady).B("process_attached", snapshot.processAttached)
        .N("entity_scan_hz", snapshot.entityScanHz).N("entity_process_hz", snapshot.entityProcessHz)
        .F("entity_count", snapshot.entityCount).F("last_scan_entity_count", snapshot.lastScanEntityCount)
        .F("entity_scan_cycles", snapshot.entityScanCycles).F("entity_process_cycles", snapshot.entityProcessCycles)
        .N("render_fps", snapshot.fps).N("viewmatrix_publish_hz", vm.hz)
        .S("runtime_profile", OW::offset::ActiveProfileName()).B("entity_pipeline_v2_enabled", true)
        .B("scan_latest_wins_enabled", V2::Acquisition::kLatestWins).B("cold_topology_scan_enabled", V2::Acquisition::kColdTopology)
        .F("viewmatrix_poll_sleep_ms", 0).N("viewmatrix_effective_poll_sleep_ms", 1000.0f / V2::Acquisition::kTargetHz)
        .F("viewmatrix_effective_poll_period_us", 1000000 / V2::Acquisition::kTargetHz).F("acquisition_target_hz", V2::Acquisition::kTargetHz)
        .B("steady_entity_scheduler_enabled", true).B("critical_batch_fusion_enabled", true)
        .B("critical_batch_fusion_active", fusedCameraScatterActive).B("critical_matrix_plan_valid", criticalMatrixPlan.valid)
        .F("critical_matrix_plan_generation", criticalMatrixPlan.generation).F("connection_epoch", OW::ProcessConnection::ConnectionEpoch())
        .F("critical_matrix_plan_connection_epoch", criticalMatrixPlan.connectionEpoch)
        .F("viewmatrix_scan_backoff_ms", 0).F("viewmatrix_scan_due_guard_ms", 0)
        .F("viewmatrix_scan_backoff_count", OW::ViewMatrixScanBackoffCount()).F("viewmatrix_scan_due_guard_count", OW::ViewMatrixScanDueGuardCount())
        .F("viewmatrix_publish_age_ms", vm.ageMs).F("viewmatrix_publish_cycles", vm.cycles)
        .F("viewmatrix_publish_last_interval_ms", vm.lastIntervalMs).F("viewmatrix_publish_max_interval_ms", vm.maxIntervalMs)
        .F("viewmatrix_publish_last_interval_us", vm.lastIntervalUs).F("viewmatrix_publish_max_interval_us", vm.maxIntervalUs)
        .F("viewmatrix_timing_requested_period_us", vt.requestedPeriodUs).F("viewmatrix_timing_spin_tail_us", vt.configuredSpinTailUs)
        .B("process_timer_resolution_requested", vt.processTimerResolutionRequested)
        .B("process_timer_resolution_enabled", vt.processTimerResolutionEnabled)
        .F("process_timer_resolution_result", vt.processTimerResolutionResult)
        .B("viewmatrix_above_normal_requested", vt.aboveNormalRequested).B("viewmatrix_above_normal_applied", vt.aboveNormalApplied)
        .F("viewmatrix_timing_samples", vt.samples).F("viewmatrix_missed_periods", vt.missedPeriods)
        .N("viewmatrix_actual_wait_us_avg", vt.actualWaitAvgUs).F("viewmatrix_actual_wait_us_last", vt.actualWaitLastUs).F("viewmatrix_actual_wait_us_max", vt.actualWaitMaxUs)
        .N("viewmatrix_scheduler_lateness_us_avg", vt.schedulerLatenessAvgUs).F("viewmatrix_scheduler_lateness_us_last", vt.schedulerLatenessLastUs).F("viewmatrix_scheduler_lateness_us_max", vt.schedulerLatenessMaxUs)
        .N("viewmatrix_dma_execute_us_avg", vt.dmaExecuteAvgUs).F("viewmatrix_dma_execute_us_last", vt.dmaExecuteLastUs).F("viewmatrix_dma_execute_us_max", vt.dmaExecuteMaxUs)
        .N("viewmatrix_cycle_interval_us_avg", vt.cycleIntervalAvgUs).F("viewmatrix_cycle_interval_us_last", vt.cycleIntervalLastUs).F("viewmatrix_cycle_interval_us_max", vt.cycleIntervalMaxUs)
        .N("viewmatrix_sample_execute_us_avg", vt.sampleExecuteAvgUs).F("viewmatrix_sample_execute_us_last", vt.sampleExecuteLastUs).F("viewmatrix_sample_execute_us_max", vt.sampleExecuteMaxUs)
        .F("render_viewmatrix_age_ms", rv.lastAgeMs).F("render_viewmatrix_max_age_ms", rv.maxAgeMs).F("render_viewmatrix_uses", rv.uses)
        .F("render_viewmatrix_missing_publish_uses", rv.missingPublishUses)
        .F("render_viewmatrix_over_16ms", rv.over16Ms).F("render_viewmatrix_over_33ms", rv.over33Ms).F("render_viewmatrix_over_50ms", rv.over50Ms)
        .N("entity_publish_hz", epub.hz).N("entity_raw_publish_hz", epub.hz).N("entity_present_hz", snapshot.entityPresent.hz)
        .Obj("entity_present_source_counts", [&](JsonObj& j) { appendSources(j, snapshot.entityPresentSources); })
        .N("entity_present_prediction_ms_avg", snapshot.entityPresentPrediction.avgMs)
        .N("entity_present_prediction_ms_max", snapshot.entityPresentPrediction.maxMs)
        .F("entity_present_delay_ms", 0).N("entity_render_present_hz", snapshot.entityRenderPresent.hz)
        .Obj("entity_render_present_source_counts", [&](JsonObj& j) { appendSources(j, snapshot.entityRenderPresentSources); })
        .N("entity_render_present_prediction_ms_avg", snapshot.entityRenderPresentPrediction.avgMs)
        .N("entity_render_present_prediction_ms_max", snapshot.entityRenderPresentPrediction.maxMs)
        .F("entity_render_present_delay_ms", 0).F("render_present_micro_extrap_ms", 0)
        .B("present_interp_enabled", false).B("present_for_aim_enabled", false).B("present_for_render_enabled", false)
        .F("entity_publish_age_ms", epub.ageMs).F("entity_publish_cycles", epub.cycles).F("entity_publish_count", epub.lastCount)
        .F("entity_publish_last_interval_ms", epub.lastIntervalMs).F("entity_publish_max_interval_ms", epub.maxIntervalMs)
        .N("snapshot_entities_copy_ms", ecopy.lastMs).N("snapshot_entities_copy_max_ms", ecopy.maxMs)
        .F("snapshot_entities_copy_count", ecopy.copies).F("snapshot_entities_copy_last_count", ecopy.lastCount)
        .N("snapshot_dynamic_copy_ms", dcopy.lastMs).N("snapshot_dynamic_copy_max_ms", dcopy.maxMs)
        .F("snapshot_dynamic_copy_count", dcopy.copies).F("snapshot_dynamic_copy_last_count", dcopy.lastCount)
        .B("view_matrix_ok", snapshot.viewMatrixResolved && snapshot.viewMatrixValid)
        .B("view_matrix_resolved", snapshot.viewMatrixResolved).B("view_matrix_valid", snapshot.viewMatrixValid)
        .Obj("publish", [&](JsonObj& p) {
            p.Obj("viewmatrix", [&](JsonObj& j) {
                j.N("hz", vm.hz).F("age_ms", vm.ageMs).F("cycles", vm.cycles)
                 .F("last_interval_ms", vm.lastIntervalMs).F("max_interval_ms", vm.maxIntervalMs);
            }).Obj("entity", [&](JsonObj& j) {
                j.N("hz", epub.hz).F("age_ms", epub.ageMs).F("cycles", epub.cycles).F("count", epub.lastCount)
                 .F("last_interval_ms", epub.lastIntervalMs).F("max_interval_ms", epub.maxIntervalMs);
            });
        }).Obj("consume", [&](JsonObj& c) {
            c.Obj("viewmatrix", [&](JsonObj& j) {
                j.F("uses", rv.uses).F("age_ms", rv.lastAgeMs).F("max_age_ms", rv.maxAgeMs)
                 .F("missing_publish_uses", rv.missingPublishUses)
                 .F("over_16ms", rv.over16Ms).F("over_33ms", rv.over33Ms).F("over_50ms", rv.over50Ms);
            });
        }).Obj("snapshot_copy", [&](JsonObj& sc) {
            sc.Obj("entities", [&](JsonObj& j) { appendCopy(j, ecopy); })
              .Obj("dynamic_entities", [&](JsonObj& j) { appendCopy(j, dcopy); });
        }).Obj("view_matrix_stability", [&](JsonObj& j) {
            j.F("rejected", vms.rejected).F("transient_rejected", vms.transientRejected)
             .F("accepted_large_jump", vms.acceptedLargeJump).F("last_reject_age_ms", vms.lastRejectAgeMs)
             .F("last_reject_delta_milli", vms.lastRejectDeltaMilli).F("max_reject_delta_milli", vms.maxRejectDeltaMilli)
             .F("last_accepted_jump_delta_milli", vms.lastAcceptedJumpDeltaMilli);
        }).Obj("projection_stability", [&](JsonObj& j) {
            j.F("global_jump_frames", ps.globalJumpFrames).F("last_global_jump_age_ms", ps.lastGlobalJumpAgeMs)
             .F("last_global_jump_matched", ps.lastGlobalJumpMatched)
             .F("last_global_jump_median_dx_px", ps.lastGlobalJumpMedianDxPx).F("last_global_jump_median_dy_px", ps.lastGlobalJumpMedianDyPx)
             .F("last_global_jump_delta_px", ps.lastGlobalJumpDeltaPx).F("max_global_jump_delta_px", ps.maxGlobalJumpDeltaPx);
        }).Obj("screen", [&](JsonObj& j) {
            j.F("manual_width", OW::Config::manualScreenWidth).F("manual_height", OW::Config::manualScreenHeight)
             .F("detected_width", OW::detectedScreenWidth.load(std::memory_order_relaxed))
             .F("detected_height", OW::detectedScreenHeight.load(std::memory_order_relaxed))
             .N("resolved_wx", OW::ScreenWidth()).N("resolved_wy", OW::ScreenHeight());
        }).Obj("overlay_canvas", [&](JsonObj& j) {
            j.F("x", oc.x).F("y", oc.y).F("window_width", oc.windowWidth).F("window_height", oc.windowHeight)
             .F("client_width", oc.clientWidth).F("client_height", oc.clientHeight)
             .F("swapchain_width", oc.swapchainWidth).F("swapchain_height", oc.swapchainHeight)
             .F("display_width", oc.displayWidth).F("display_height", oc.displayHeight).B("visible", oc.visible)
             .F("bounds_changes", oc.boundsChanges).F("swapchain_resizes", oc.swapchainResizes)
             .F("last_bounds_change_age_ms", oc.lastBoundsChangeAgeMs).F("last_swapchain_resize_age_ms", oc.lastSwapchainResizeAgeMs);
        }).S("key_status", Diagnostics::ToString(snapshot.keyStatus)).N("fps", snapshot.fps)
        .Obj("dma_reads", [&](JsonObj& j) {
            j.F("total", snapshot.dmaReads.total).F("succeeded", snapshot.dmaReads.succeeded).F("failed", snapshot.dmaReads.failed)
             .F("avg_latency_us", snapshot.dmaReads.avgLatencyUs).F("max_latency_us", snapshot.dmaReads.maxLatencyUs);
            AppendDmaWindowFields(out, snapshot.dmaWindow);
            AppendDmaSlowReadSamples(out, snapshot.dmaWindow.windowMs, snapshot.dmaWindow.slowThresholdUs, 16);
        }).Obj("roster", [&](JsonObj& j) {
            j.F("fresh", snapshot.roster.fresh).F("dead", snapshot.roster.dead).F("missing", snapshot.roster.missing)
             .F("expired", snapshot.roster.expired).F("hero_changed", snapshot.roster.heroChanged);
        }).Obj("sdk", [&](JsonObj& j) {
            j.F("component_key_cache_hit_count", snapshot.sdkCache.componentKeyCacheHitCount)
             .F("component_key_cache_miss_count", snapshot.sdkCache.componentKeyCacheMissCount)
             .F("begin_frame_scan_count", snapshot.sdkCache.beginFrameScanCount)
             .F("begin_frame_process_count", snapshot.sdkCache.beginFrameProcessCount)
             .F("begin_frame_unknown_count", snapshot.sdkCache.beginFrameUnknownCount);
        });
    out << ",\"entity_scan_detail\":{\"entity_list\":";
    AppendHexOrNull(out, snapshot.entityScanDetail.entityList);
    OW::EntityRegistry::State registry;
    {std::lock_guard<std::mutex> lock(OW::entityRegistryMonitor.mutex);registry=OW::entityRegistryMonitor.state;}
    out << ",\"registry\":{\"capacity\":" << registry.snapshot.capacity
        << ",\"bytes\":" << registry.snapshot.Bytes()
        << ",\"generation\":" << registry.snapshot.generation
        << ",\"sampled_ms\":" << registry.snapshot.sampledMs
        << ",\"poll_interval_ms\":" << registry.lastIntervalMs
        << ",\"read_us\":" << registry.readUs
        << ",\"changes\":" << registry.changes
        << ",\"failures\":" << registry.failures
        << ",\"available\":" << (registry.available?"true":"false")
        << ",\"rescan_pending\":" << (registry.rescanPending?"true":"false")
        << ",\"error\":" << unsigned(registry.error)
        << "},\"planned_bytes\":" << snapshot.entityScanDetail.plannedBytes
        << ",\"scan_registry_generation\":" << snapshot.entityScanDetail.registryGeneration
        << ",\"scan_status\":" << unsigned(snapshot.entityScanDetail.registryScanStatus);
    {
        const auto& sd = snapshot.entityScanDetail;
        JsonObj d(out, false); d.first = false;
        d.Obj("scanner_subphases", [&](JsonObj& j) {
            j.N("scan_root_ms", sd.scanRootMs).N("scan_list_read_ms", sd.scanListReadMs)
             .N("scan_slot_walk_ms", sd.scanSlotWalkMs).N("scan_record_build_ms", sd.scanRecordBuildMs)
             .N("scan_match_link_ms", sd.scanMatchLinkMs).N("scan_cn_ne_target_map_ms", sd.scanCnTargetMapMs)
             .N("scan_cn_ne_self_validation_ms", sd.scanCnSelfValidationMs)
             .N("scan_component_only_validation_ms", sd.scanComponentOnlyValidationMs)
             .N("scan_dynamic_pair_ms", sd.scanDynamicPairMs).N("scan_finalize_ms", sd.scanFinalizeMs)
             .F("scan_dma_reads_delta", sd.scanDmaReadsDelta).F("scan_dma_fail_delta", sd.scanDmaFailDelta)
             .B("scan_dma_range_diag_enabled", sd.scanDmaRangeDiagEnabled)
             .F("scan_dma_range_reads", sd.scanDmaRangeReads).F("scan_dma_range_failed", sd.scanDmaRangeFailed)
             .F("scan_dma_range_max_latency_us", sd.scanDmaRangeMaxLatencyUs).CS("scan_dma_range_max_callsite", sd.scanDmaRangeMaxCallsite)
             .F("scan_dma_range_scanner_reads", sd.scanDmaRangeScannerReads)
             .F("scan_dma_range_scanner_max_latency_us", sd.scanDmaRangeScannerMaxLatencyUs).CS("scan_dma_range_scanner_max_callsite", sd.scanDmaRangeScannerMaxCallsite)
             .F("scan_dma_range_foreign_reads", sd.scanDmaRangeForeignReads)
             .F("scan_dma_range_foreign_max_latency_us", sd.scanDmaRangeForeignMaxLatencyUs).CS("scan_dma_range_foreign_max_callsite", sd.scanDmaRangeForeignMaxCallsite)
             .F("scan_dma_range_root_max_us", sd.scanDmaRangeRootMaxUs).F("scan_dma_range_list_read_max_us", sd.scanDmaRangeListReadMaxUs)
             .F("scan_dma_range_record_header_max_us", sd.scanDmaRangeRecordHeaderMaxUs).F("scan_dma_range_record_pool_id_max_us", sd.scanDmaRangeRecordPoolIdMaxUs)
             .F("scan_dma_range_target_map_max_us", sd.scanDmaRangeTargetMapMaxUs)
             .F("scan_dma_range_component_validation_max_us", sd.scanDmaRangeComponentValidationMaxUs)
             .F("scan_dma_range_viewmatrix_max_us", sd.scanDmaRangeViewMatrixMaxUs);
        }).Obj("scanner_counters", [&](JsonObj& j) {
            j.F("list_read_count", sd.listReadCount).F("list_read_fail_count", sd.listReadFailCount)
             .F("list_fallback_read_count", sd.listFallbackReadCount).F("list_read_skipped_count", sd.listReadSkippedCount)
             .F("cn_ne_entity_list_chunk_size", sd.cnEntityListChunkSize)
             .F("record_add_attempt_count", sd.recordAddAttemptCount).F("record_duplicate_count", sd.recordDuplicateCount)
             .F("record_header_read_count", sd.recordHeaderReadCount).F("record_header_fail_count", sd.recordHeaderFailCount)
             .F("record_remote_fallback_read_count", sd.recordRemoteFallbackReadCount)
             .F("record_match_id_direct_read_count", sd.recordMatchIdDirectReadCount).F("record_match_id_direct_zero_count", sd.recordMatchIdDirectZeroCount)
             .F("record_match_id_header_hit_count", sd.recordMatchIdHeaderHitCount).F("record_match_id_header_miss_count", sd.recordMatchIdHeaderMissCount)
             .F("record_match_id_header_match_count", sd.recordMatchIdHeaderMatchCount).F("record_match_id_header_mismatch_count", sd.recordMatchIdHeaderMismatchCount)
             .F("record_match_id_header_use_count", sd.recordMatchIdHeaderUseCount)
             .B("cn_ne_record_match_id_from_header_enabled", sd.cnRecordMatchIdFromHeaderEnabled)
             .B("cn_ne_entity_list_root_cache_enabled", sd.cnEntityListRootCacheEnabled)
             .F("cn_ne_entity_list_root_cache_ttl_ms", sd.cnEntityListRootCacheTtlMs)
             .F("cn_ne_entity_list_root_cache_hit_count", sd.cnEntityListRootCacheHitCount)
             .F("cn_ne_entity_list_root_cache_read_count", sd.cnEntityListRootCacheReadCount)
             .F("cn_ne_entity_list_root_cache_store_count", sd.cnEntityListRootCacheStoreCount)
             .F("cn_ne_entity_list_root_cache_expired_count", sd.cnEntityListRootCacheExpiredCount)
             .F("cn_ne_entity_list_root_cache_stale_hit_count", sd.cnEntityListRootCacheStaleHitCount)
             .B("cn_ne_entity_list_read_negative_cache_enabled", sd.cnEntityListReadNegativeCacheEnabled)
             .F("cn_ne_entity_list_read_negative_cache_ttl_ms", sd.cnEntityListReadNegativeCacheTtlMs)
             .F("cn_ne_entity_list_read_negative_cache_lookup_count", sd.cnEntityListReadNegativeCacheLookupCount)
             .F("cn_ne_entity_list_read_negative_cache_hit_count", sd.cnEntityListReadNegativeCacheHitCount)
             .F("cn_ne_entity_list_read_negative_cache_store_count", sd.cnEntityListReadNegativeCacheStoreCount)
             .F("cn_ne_entity_list_read_negative_cache_expired_count", sd.cnEntityListReadNegativeCacheExpiredCount)
             .F("cn_ne_entity_list_read_negative_cache_stale_hit_count", sd.cnEntityListReadNegativeCacheStaleHitCount)
             .B("cn_ne_entity_list_read_cache_enabled", sd.cnEntityListReadCacheEnabled)
             .F("cn_ne_entity_list_read_cache_ttl_ms", sd.cnEntityListReadCacheTtlMs)
             .F("cn_ne_entity_list_read_cache_lookup_count", sd.cnEntityListReadCacheLookupCount)
             .F("cn_ne_entity_list_read_cache_hit_count", sd.cnEntityListReadCacheHitCount)
             .F("cn_ne_entity_list_read_cache_store_count", sd.cnEntityListReadCacheStoreCount)
             .F("cn_ne_entity_list_read_cache_expired_count", sd.cnEntityListReadCacheExpiredCount)
             .F("cn_ne_entity_list_read_cache_stale_hit_count", sd.cnEntityListReadCacheStaleHitCount)
             .F("cn_ne_scanner_stale_metadata_ms", sd.cnScannerStaleMetadataMs)
             .B("cn_ne_scanner_stale_metadata_only_enabled", sd.cnScannerStaleMetadataOnlyEnabled)
             .B("cn_ne_record_snapshot_cache_enabled", sd.cnRecordSnapshotCacheEnabled)
             .F("cn_ne_record_snapshot_cache_ttl_ms", sd.cnRecordSnapshotCacheTtlMs)
             .F("cn_ne_record_snapshot_cache_lookup_count", sd.cnRecordSnapshotCacheLookupCount)
             .F("cn_ne_record_snapshot_cache_hit_count", sd.cnRecordSnapshotCacheHitCount)
             .F("cn_ne_record_snapshot_cache_store_count", sd.cnRecordSnapshotCacheStoreCount)
             .F("cn_ne_record_snapshot_cache_expired_count", sd.cnRecordSnapshotCacheExpiredCount)
             .F("cn_ne_record_snapshot_cache_refresh_budget", sd.cnRecordSnapshotCacheRefreshBudget)
             .F("cn_ne_record_snapshot_cache_refresh_count", sd.cnRecordSnapshotCacheRefreshCount)
             .F("cn_ne_record_snapshot_cache_stale_hit_count", sd.cnRecordSnapshotCacheStaleHitCount)
             .F("pool_id_read_count", sd.poolIdReadCount).F("match_lookup_count", sd.matchLookupCount)
             .F("match_lookup_hit_count", sd.matchLookupHitCount).F("add_pair_attempt_count", sd.addPairAttemptCount)
             .F("add_pair_duplicate_count", sd.addPairDuplicateCount).F("link_decrypt_attempt_count", sd.linkDecryptAttemptCount)
             .F("link_decrypt_success_count", sd.linkDecryptSuccessCount)
             .B("cn_ne_link_decrypt_negative_cache_enabled", sd.cnLinkDecryptNegativeCacheEnabled)
             .F("cn_ne_link_decrypt_negative_cache_ttl_ms", sd.cnLinkDecryptNegativeCacheTtlMs)
             .F("cn_ne_link_decrypt_negative_cache_lookup_count", sd.cnLinkDecryptNegativeCacheLookupCount)
             .F("cn_ne_link_decrypt_negative_cache_hit_count", sd.cnLinkDecryptNegativeCacheHitCount)
             .F("cn_ne_link_decrypt_negative_cache_store_count", sd.cnLinkDecryptNegativeCacheStoreCount)
             .F("cn_ne_link_decrypt_negative_cache_expired_count", sd.cnLinkDecryptNegativeCacheExpiredCount)
             .F("cn_ne_link_decrypt_negative_cache_stale_hit_count", sd.cnLinkDecryptNegativeCacheStaleHitCount)
             .F("playable_validation_attempt_count", sd.playableValidationAttemptCount)
             .F("playable_validation_success_count", sd.playableValidationSuccessCount)
             .F("cn_ne_map_candidate_count", sd.cnMapCandidateCount).F("cn_ne_target_map_attempt_count", sd.cnTargetMapAttemptCount)
             .F("cn_ne_target_map_success_count", sd.cnTargetMapSuccessCount).F("cn_ne_bucket_entry_scan_count", sd.cnBucketEntryScanCount)
             .B("cn_ne_map_candidate_cache_enabled", sd.cnMapCandidateCacheEnabled)
             .F("cn_ne_map_candidate_cache_lookup_count", sd.cnMapCandidateCacheLookupCount)
             .F("cn_ne_map_candidate_cache_hit_count", sd.cnMapCandidateCacheHitCount)
             .F("cn_ne_map_candidate_cache_miss_count", sd.cnMapCandidateCacheMissCount)
             .B("cn_ne_map_candidate_persistent_cache_enabled", sd.cnMapCandidatePersistentCacheEnabled)
             .F("cn_ne_map_candidate_persistent_cache_ttl_ms", sd.cnMapCandidatePersistentCacheTtlMs)
             .F("cn_ne_map_candidate_persistent_cache_lookup_count", sd.cnMapCandidatePersistentCacheLookupCount)
             .F("cn_ne_map_candidate_persistent_cache_hit_count", sd.cnMapCandidatePersistentCacheHitCount)
             .F("cn_ne_map_candidate_persistent_cache_miss_count", sd.cnMapCandidatePersistentCacheMissCount)
             .F("cn_ne_map_candidate_persistent_cache_store_count", sd.cnMapCandidatePersistentCacheStoreCount)
             .F("cn_ne_map_candidate_persistent_cache_expired_count", sd.cnMapCandidatePersistentCacheExpiredCount)
             .F("cn_ne_map_candidate_persistent_cache_refresh_budget", sd.cnMapCandidatePersistentCacheRefreshBudget)
             .F("cn_ne_map_candidate_persistent_cache_refresh_count", sd.cnMapCandidatePersistentCacheRefreshCount)
             .F("cn_ne_map_candidate_persistent_cache_stale_hit_count", sd.cnMapCandidatePersistentCacheStaleHitCount)
             .B("cn_ne_component_negative_cache_enabled", sd.cnComponentNegativeCacheEnabled)
             .F("cn_ne_component_negative_cache_ttl_ms", sd.cnComponentNegativeCacheTtlMs)
             .F("cn_ne_component_negative_cache_lookup_count", sd.cnComponentNegativeCacheLookupCount)
             .F("cn_ne_component_negative_cache_hit_count", sd.cnComponentNegativeCacheHitCount)
             .F("cn_ne_component_negative_cache_store_count", sd.cnComponentNegativeCacheStoreCount)
             .F("cn_ne_component_negative_cache_expired_count", sd.cnComponentNegativeCacheExpiredCount)
             .F("cn_ne_component_negative_cache_refresh_budget", sd.cnComponentNegativeCacheRefreshBudget)
             .F("cn_ne_component_negative_cache_refresh_count", sd.cnComponentNegativeCacheRefreshCount)
             .F("cn_ne_component_negative_cache_stale_hit_count", sd.cnComponentNegativeCacheStaleHitCount)
             .B("cn_ne_map_diag_enabled", sd.cnMapDiagEnabled)
             .F("cn_ne_map_candidate_parent_lookup_count", sd.cnMapCandidateParentLookupCount)
             .F("cn_ne_map_candidate_unique_parent_count", sd.cnMapCandidateUniqueParentCount)
             .F("cn_ne_map_candidate_duplicate_parent_count", sd.cnMapCandidateDuplicateParentCount)
             .F("cn_ne_map_candidate_direct_source_count", sd.cnMapCandidateDirectSourceCount)
             .F("cn_ne_map_candidate_plus8_source_count", sd.cnMapCandidatePlus8SourceCount)
             .F("cn_ne_map_candidate_wrapper_source_count", sd.cnMapCandidateWrapperSourceCount)
             .F("component_only_validation_attempt_count", sd.componentOnlyValidationAttemptCount)
             .F("component_only_validation_success_count", sd.componentOnlyValidationSuccessCount);
        });
        d.F("readable_bytes", sd.readableBytes).F("readable_chunks", sd.readableChunks)
         .F("slots_scanned", sd.slotsScanned).F("nonzero_slots", sd.nonZeroSlots).F("plausible_slots", sd.plausibleSlots)
         .F("records", sd.records).F("match_ids", sd.matchIds).F("link_present", sd.linkPresent)
         .F("link_uid_nonzero", sd.linkUidNonZero).F("link_matched", sd.linkMatched).F("link_pairs", sd.linkPairs)
         .F("self_health_base", sd.selfHealthBase).F("self_health_read", sd.selfHealthRead).F("self_health_plausible", sd.selfHealthPlausible)
         .F("self_hero_base", sd.selfHeroBase).F("self_hero_read", sd.selfHeroRead).F("self_hero_known", sd.selfHeroKnown)
         .F("self_velocity_base", sd.selfVelocityBase).F("self_bone_base", sd.selfBoneBase).F("self_playable", sd.selfPlayable)
         .F("dynamic_pairs", sd.dynamicPairs).F("total_pairs", sd.totalPairs)
         .B("light_scan_requested", sd.lightScanRequested).B("light_scan_enabled", sd.lightScanEnabled)
         .F("light_scan_pair_cap", sd.lightScanPairCap).F("light_scan_cap_hits", sd.lightScanCapHits)
         .F("light_scan_unvalidated_pairs", sd.lightScanUnvalidatedPairs)
         .Obj("sample_reject", [&](JsonObj& j) {
            j.F("reason", sd.sampleRejectReason).H("parent", sd.sampleRejectParent)
             .H("match_id", sd.sampleRejectMatchId).H("health_base", sd.sampleRejectHealthBase)
             .H("hero_base", sd.sampleRejectHeroBase).H("hero_id", sd.sampleRejectHeroId)
             .H("velocity_base", sd.sampleRejectVelocityBase).H("bone_base", sd.sampleRejectBoneBase)
             .F("health_cm", sd.sampleRejectHealthCm).F("health_max_cm", sd.sampleRejectHealthMaxCm);
         });
    }
    out << "},\"entity_pipeline\":";
    AppendEntityPipelineJson(out, snapshot);
    OW::ViewMatrixSampleState cameraSample{};
    {std::lock_guard<std::mutex> lock(OW::g_viewMatrixMutex);cameraSample=OW::viewMatrixSampleState;}
    out << ",\"camera_observation\":{\"connection_epoch\":" << cameraSample.connectionEpoch
        << ",\"read_started_ms\":" << cameraSample.readStartedMs << ",\"read_completed_ms\":" << cameraSample.readCompletedMs
        << ",\"publish_sequence\":" << cameraSample.publishSequence << "}";
    out << ",\"runtime_trace\":{\"enabled\":" << (RuntimeTrace::enabled.load()?"true":"false")
        << ",\"dropped\":" << RuntimeTrace::dropped.load() << ",\"io_errors\":" << RuntimeTrace::ioErrors.load() << ",\"events\":[";
    for(unsigned i=0;i<RuntimeTrace::Count;++i){if(i)out<<',';out<<RuntimeTrace::counts[i].load();}
    out << "]}";
    {
        const auto& rw = snapshot.renderWorkload;
        const auto& pi = snapshot.playerInfo;
        const auto& ep = snapshot.entityProcess;
        JsonObj d(out, false); d.first = false;
        d.Obj("render", [&](JsonObj& j) {
            j.S("mode", rw.boxPerfMode ? "box_perf" : "normal").B("box_perf_mode", rw.boxPerfMode)
             .B("draw_radar_called", snapshot.renderDrawRadarCalled).B("player_info_called", snapshot.renderPlayerInfoCalled)
             .B("skill_info_called", snapshot.renderSkillInfoCalled).B("entity_list_empty", snapshot.renderEntityListEmpty)
             .N("frame_ms", rw.totalMs).N("render_callback_ms", rw.renderCallbackMs).N("present_ms", rw.presentMs)
             .F("line_primitives", rw.linePrimitives).F("rect_primitives", rw.rectPrimitives)
             .F("filled_rect_primitives", rw.filledRectPrimitives).F("text_calls", rw.textCalls)
             .F("icon_calls", rw.iconCalls).F("corner_boxes", rw.cornerBoxes).F("fast_boxes", rw.fastBoxes);
        }).Obj("player_info", [&](JsonObj& j) {
            auto appendBoxSample = [&](const char* name, bool avail, uint64_t addr, uint64_t hero, int l, int t, int w, int h, int cx, int b, int dm) {
                j.Obj(name, [&](JsonObj& s) {
                    s.B("available", avail).H("address", addr).H("hero_id", hero)
                     .F("left", l).F("top", t).F("width", w).F("height", h)
                     .F("center_x", cx).F("bottom", b).F("distance_m", dm);
                });
            };
            j.B("box_perf_mode", pi.boxPerfMode).B("fast_box_path", pi.fastBoxPath).N("elapsed_ms", pi.elapsedMs)
             .F("input", pi.input).F("projected", pi.projected).F("drawn", pi.drawn)
             .F("skipped_dead", pi.skippedDead).F("skipped_local_health", pi.skippedLocalHealth)
             .F("skipped_local_entity", pi.skippedLocalEntity).F("skipped_distance", pi.skippedDistance)
             .F("skipped_opacity", pi.skippedOpacity).F("skipped_world_to_screen", pi.skippedWorldToScreen)
             .F("skipped_world_to_screen_low", pi.skippedWorldToScreenLow).F("skipped_world_to_screen_high", pi.skippedWorldToScreenHigh)
             .F("skipped_box", pi.skippedBox).F("skipped_window", pi.skippedWindow);
            appendBoxSample("sample_projected", pi.sampleProjected, pi.sampleProjectedAddress, pi.sampleProjectedHeroId,
                pi.sampleProjectedLeft, pi.sampleProjectedTop, pi.sampleProjectedWidth, pi.sampleProjectedHeight,
                pi.sampleProjectedCenterX, pi.sampleProjectedBottom, pi.sampleProjectedDistanceM);
            appendBoxSample("sample_drawn", pi.sampleDrawn, pi.sampleDrawnAddress, pi.sampleDrawnHeroId,
                pi.sampleDrawnLeft, pi.sampleDrawnTop, pi.sampleDrawnWidth, pi.sampleDrawnHeight,
                pi.sampleDrawnCenterX, pi.sampleDrawnBottom, pi.sampleDrawnDistanceM);
            j.Obj("render_prediction", [&](JsonObj& s) {
                s.F("candidates", pi.renderPredictionCandidates).F("applied", pi.renderPredictionApplied)
                 .F("world_delta_fallback", pi.renderPredictionWorldDeltaFallback)
                 .F("max_lead_ms", pi.renderPredictionMaxLeadMs).F("max_offset_cm", pi.renderPredictionMaxOffsetCm);
            }).Obj("training_bot_prediction", [&](JsonObj& s) {
                s.F("candidates", pi.trainingBotPredictionCandidates).F("applied", pi.trainingBotPredictionApplied)
                 .F("lead_drops", pi.trainingBotPredictionLeadDrops).F("max_lead_ms", pi.trainingBotPredictionMaxLeadMs)
                 .F("max_offset_cm", pi.trainingBotPredictionMaxOffsetCm)
                 .Obj("last_drop", [&](JsonObj& ld) {
                    ld.H("address", pi.trainingBotPredictionLastDropAddress)
                      .F("from_ms", pi.trainingBotPredictionLastDropFromMs).F("to_ms", pi.trainingBotPredictionLastDropToMs)
                      .F("offset_cm", pi.trainingBotPredictionLastDropOffsetCm);
                 });
            });
        }).Obj("entity_process", [&](JsonObj& j) {
            j.F("raw", ep.raw).F("validated", ep.validated).F("dynamic", ep.dynamic)
             .F("null_pair", ep.nullPair).F("duplicate", ep.duplicate).F("health_base_fail", ep.healthBaseFail)
             .F("health_base_missing", ep.healthBaseMissing).F("health_read_fail", ep.healthReadFail)
             .F("link_base_fail", ep.linkBaseFail).F("hero_base_missing", ep.heroBaseMissing)
             .F("hero_fallback_fail", ep.heroFallbackFail).F("name_unknown", ep.nameUnknown)
             .F("bone_candidates", ep.boneCandidates).F("bone_base_nonzero", ep.boneBaseNonZero)
             .F("velocity_bone_data_nonzero", ep.velocityBoneDataNonZero).F("bone_data_ptr_nonzero", ep.boneDataPtrNonZero)
             .F("bones_base_nonzero", ep.bonesBaseNonZero).F("velocity_bone_id_table_nonzero", ep.velocityBoneIdTableNonZero)
             .F("velocity_bone_count_valid", ep.velocityBoneCountValid).F("velocity_bone_id_table_readable", ep.velocityBoneIdTableReadable)
             .F("velocity_bone_head_id_found", ep.velocityBoneHeadIdFound).F("skeleton_any_valid", ep.skeletonAnyValid)
             .F("skeleton_head_valid", ep.skeletonHeadValid).F("head_probe_candidates", ep.headProbeCandidates)
             .F("head_probe_resolved", ep.headProbeResolved).F("head_probe_id_found", ep.headProbeIdFound)
             .F("head_probe_local_finite", ep.headProbeLocalFinite).F("head_probe_local_nonzero", ep.headProbeLocalNonZero)
             .F("head_probe_world_nonzero", ep.headProbeWorldNonZero).F("head_probe_exceptions", ep.headProbeExceptions)
             .F("head_probe_near_candidates", ep.headProbeNearCandidates).F("head_probe_near_world_nonzero", ep.headProbeNearWorldNonZero)
             .F("head_probe_far_candidates", ep.headProbeFarCandidates).F("head_probe_far_world_nonzero", ep.headProbeFarWorldNonZero)
             .H("sample_bone_address", ep.sampleBoneAddress)
             .H("sample_health_fail_component_parent", ep.sampleHealthFailComponentParent)
             .H("sample_health_fail_link_parent", ep.sampleHealthFailLinkParent)
             .H("sample_health_fail_health_base", ep.sampleHealthFailHealthBase)
             .H("sample_health_fail_link_base", ep.sampleHealthFailLinkBase)
             .H("sample_health_fail_velocity_base", ep.sampleHealthFailVelocityBase)
             .H("sample_health_fail_hero_base", ep.sampleHealthFailHeroBase)
             .H("sample_health_fail_team_base", ep.sampleHealthFailTeamBase)
             .H("sample_health_fail_bone_base", ep.sampleHealthFailBoneBase)
             .F("sample_health_fail_read_ok", ep.sampleHealthFailReadOk)
             .H("sample_name_unknown_component_parent", ep.sampleNameUnknownComponentParent)
             .H("sample_name_unknown_link_parent", ep.sampleNameUnknownLinkParent)
             .H("sample_name_unknown_component_match_id", ep.sampleNameUnknownComponentMatchId)
             .H("sample_name_unknown_link_match_id", ep.sampleNameUnknownLinkMatchId)
             .H("sample_name_unknown_hero_base", ep.sampleNameUnknownHeroBase)
             .H("sample_name_unknown_hero_id", ep.sampleNameUnknownHeroId)
             .H("sample_name_unknown_hero_id_candidate", ep.sampleNameUnknownHeroIdCandidate)
             .F("sample_name_unknown_hero_id_candidate_offset", ep.sampleNameUnknownHeroIdCandidateOffset)
             .H("sample_name_unknown_component_hero_base", ep.sampleNameUnknownComponentHeroBase)
             .H("sample_name_unknown_component_hero_id", ep.sampleNameUnknownComponentHeroId)
             .H("sample_name_unknown_component_hero_id_candidate", ep.sampleNameUnknownComponentHeroIdCandidate)
             .F("sample_name_unknown_component_hero_id_candidate_offset", ep.sampleNameUnknownComponentHeroIdCandidateOffset)
             .H("sample_name_unknown_link_base", ep.sampleNameUnknownLinkBase)
             .H("sample_name_unknown_skill_base", ep.sampleNameUnknownSkillBase)
             .H("sample_name_unknown_team_base", ep.sampleNameUnknownTeamBase)
             .H("sample_name_unknown_bone_base", ep.sampleNameUnknownBoneBase)
             .F("sample_name_unknown_kind", ep.sampleNameUnknownKind)
             .H("sample_velocity_base", ep.sampleVelocityBase).H("sample_bone_base", ep.sampleBoneBase)
             .H("sample_velocity_bone_data", ep.sampleVelocityBoneData).H("sample_bone_data_ptr", ep.sampleBoneDataPtr)
             .H("sample_bones_base", ep.sampleBonesBase).H("sample_bone_id_table", ep.sampleBoneIdTable)
             .F("sample_bone_count", ep.sampleBoneCount).F("sample_bone_id_table_readable", ep.sampleBoneIdTableReadable)
             .F("sample_bone_head_index", ep.sampleBoneHeadIndex);
        });
    }
    {
        JsonObj tail(out, false); tail.first = false;
        tail.Obj("local_entity", [&](JsonObj& j) {
            j.F("selected", snapshot.localEntity.selected).F("selected_health", snapshot.localEntity.selectedHealth)
             .F("best_distance_cm", snapshot.localEntity.bestDistanceCm);
        }).B("serialized_priority_mode", phase3Admission.serializedPriorityEnabled)
          .B("dual_thread_split_active", coldWorker.dualThreadSplitActive)
          .F("hot_wait_us_p99", phase3Admission.hotWaitUsP99)
          .F("cold_quantum_us_p95", phase3Admission.coldQuantumUsP95).F("cold_quantum_us_p99", phase3Admission.coldQuantumUsP99)
          .N("cold_max_wait_ms", phase3Admission.coldMaxWaitMs).N("ray_max_wait_ms", phase3Admission.rayMaxWaitMs)
          .F("cold_queue_depth", coldWorker.coldQueueDepth).N("handoff_read_us_p99", coldWorker.handoffReadUsP99)
          .N("hot_deadline_miss_pct", coldWorker.hotDeadlineMissPct).F("stale_epoch_drops", coldWorker.staleEpochDrops)
          .Obj("phase3", [&](JsonObj& p) {
              p.B("serialized_priority_mode", phase3Admission.serializedPriorityEnabled)
               .B("dual_thread_split_enabled", coldWorker.dualThreadSplitEnabled)
               .B("dual_thread_split_active", coldWorker.dualThreadSplitActive)
               .Obj("hot_wait_us", [&](JsonObj& h) {
                   h.F("samples", phase3Admission.hotWaitSamples).N("mean", phase3Admission.hotWaitUsMean)
                    .F("p95", phase3Admission.hotWaitUsP95).F("p99", phase3Admission.hotWaitUsP99).F("max", phase3Admission.hotWaitUsMax);
               }).Obj("cold_quantum_us", [&](JsonObj& c) {
                   c.F("samples", phase3Admission.coldQuantumSamples).N("mean", phase3Admission.coldQuantumUsMean)
                    .F("p95", phase3Admission.coldQuantumUsP95).F("p99", phase3Admission.coldQuantumUsP99).F("max", phase3Admission.coldQuantumUsMax);
               }).N("cold_max_wait_ms", phase3Admission.coldMaxWaitMs).N("ray_max_wait_ms", phase3Admission.rayMaxWaitMs)
                .F("cold_cycles", coldWorker.coldCycles).F("cold_discovery_steps", coldWorker.coldDiscoverySteps)
                .F("cold_metadata_publishes", coldWorker.coldMetadataPublishes).F("cold_metadata_merges", coldWorker.coldMetadataMerges)
                .F("cold_queue_depth", coldWorker.coldQueueDepth).F("cold_queue_peak", coldWorker.coldQueuePeak)
                .N("handoff_read_us_p99", coldWorker.handoffReadUsP99).N("handoff_read_us_max", coldWorker.handoffReadUsMax)
                .F("handoff_read_samples", coldWorker.handoffReadSamples).N("hot_deadline_miss_pct", coldWorker.hotDeadlineMissPct)
                .F("hot_cycles_total", coldWorker.hotCyclesTotal).F("hot_deadline_miss_count", coldWorker.hotDeadlineMissCount)
                .F("stale_epoch_drops", coldWorker.staleEpochDrops);
          });
    }
    out << "}}";
    return out.str();
}

void AppendHeroPerkJson(std::ostringstream& out, const OW::HeroPerks::State& perk)
{
    const auto& cl = perk.classification;
    const auto& rs = perk.researchSelected;
    JsonObj j(out);
    j.B("available", perk.available).B("lookup_ready", perk.lookupReady)
     .S("policy", OW::HeroPerkLookupSeed::kPolicyName).S("seed_generated_at_utc", OW::HeroPerkLookupSeed::kGeneratedAtUtc)
     .F("seed_trusted_rows", OW::HeroPerkLookupSeed::kTrustedRows).F("seed_trusted_samples", OW::HeroPerkLookupSeed::kTrustedSamples)
     .F("seed_source_holdout_known", OW::HeroPerkLookupSeed::kSourceHoldoutKnownSamples)
     .F("seed_source_holdout_samples", OW::HeroPerkLookupSeed::kSourceHoldoutSamples)
     .F("seed_source_holdout_false_known", OW::HeroPerkLookupSeed::kSourceHoldoutFalseKnown)
     .H("skill_base", perk.skillBase)
     .B("e44_read", perk.e44Read).HS("e44_u32", perk.e44U32).HS("e44_u64", perk.e44U64)
     .B("e78_read", perk.e78Read).HS("e78_u32", perk.e78U32).HS("e78_u64", perk.e78U64)
     .Obj("research_selected_boolean", [&](JsonObj& r) {
         r.S("evidence", "20260615_live_validation_fail_closed").B("supported_hero", rs.supportedHero).B("available", rs.available)
          .OptB("selected", rs.available, rs.selected).OptS("rule", rs.rule)
          .Obj("raw", [&](JsonObj& rw) {
              rw.B("skill_16c2_read", rs.skill16C2Read).HS("skill_16c2_u16", rs.skill16C2)
                .B("symmetra_02e8_read", rs.symmetra02E8Read).HS("symmetra_02e8_u64", rs.symmetra02E8)
                .H("component55_base", rs.component55Base).B("component55_270_read", rs.component55_270Read).HS("component55_270_u32", rs.component55_270);
          });
     })
     .Raw("selected_boolean", [&] { AppendMergedSelectedBooleanJson(out, perk.mergedSelected); })
     .Raw("statescript_ea0c_selected_boolean", [&] { AppendStateScriptEa0cSelectedBooleanJson(out, perk.stateScriptEa0cSelected); })
     .Raw("ana_headshot_selected_boolean", [&] { AppendAnaHeadshotSelectedBooleanJson(out, perk.anaHeadshotSelected); })
     .Raw("raw_selected_boolean", [&] { AppendRawSelectedBooleanJson(out, perk.rawSelected); })
     .Raw("candidate_slot_selected_boolean", [&] { AppendCandidateSlotSelectedBooleanJson(out, perk.candidateSlotSelected); })
     .Raw("candidate_slots", [&] { AppendCandidateSlotsJson(out, perk); })
     .S("result", OW::HeroPerks::ResultName(cl.result)).OptB("selected", OW::HeroPerks::IsKnown(cl.result), cl.selected)
     .OptS("tier", cl.tier).H("key", cl.key)
     .Obj("signatures", [&](JsonObj& s) {
         s.HS("ordered", perk.orderedSignature).HS("cluster", perk.clusterSignature)
          .HS("unique_no338", perk.uniqueNo338Signature).HS("multiset", perk.multisetSignature);
     }).Obj("keys", [&](JsonObj& k) {
         k.HS("ordered", perk.orderedKey).HS("cluster", perk.clusterKey)
          .HS("unique_no338", perk.uniqueNo338Key).HS("multiset", perk.multisetKey).HS("state_code", perk.stateCodeKey);
     }).Raw("research_candidate_signatures", [&] {
         out << '{';
         for (size_t i = 0; i < perk.researchCandidateKeyCount; ++i) {
             if (i) out << ',';
             const auto& c = perk.researchCandidateKeys[i];
             AppendJsonString(out, c.name ? c.name : ""); out << ':'; AppendHexString(out, c.signature);
         }
         out << '}';
     }).Raw("research_candidate_keys", [&] {
         out << '{';
         for (size_t i = 0; i < perk.researchCandidateKeyCount; ++i) {
             if (i) out << ',';
             const auto& c = perk.researchCandidateKeys[i];
             AppendJsonString(out, c.name ? c.name : ""); out << ':'; AppendHexString(out, c.key);
         }
         out << '}';
     }).Arr("checked", [&] {
         for (size_t i = 0; i < cl.checkedCount; ++i) {
             if (i) out << ',';
             const auto& ck = cl.checked[i];
             JsonObj item(out);
             item.S("tier", ck.tier ? ck.tier : "").HS("key", ck.key).B("hit", ck.hit).B("collision", ck.collision);
             item.Close();
         }
     });
    j.Close();
}

std::string BuildLocalJson()
{
    OW::ScopedConsumptionFrame frame;
    std::vector<std::string> warnings;
    const OW::c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
    const OW::TargetingDetail::FovRuntimeContext fov = OW::TargetingDetail::SnapshotFovRuntimeContext();
    const OW::HeroPerks::State perk{};
    const bool hasLocal = local.address != 0 || local.HeroID != 0 || local.LinkBase != 0;
    if (!hasLocal) warnings.emplace_back("local entity snapshot is unavailable");
    if (!fov.valid) warnings.emplace_back("camera/view direction is unavailable");

    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out, warnings);
    const std::string heroName = HeroName(local.HeroID, local.LinkBase);
    const bool sojournChargeFresh = local.hero_skill_signals.sojournRailChargeKnown &&
        local.hero_skill_signals.sojournRailChargeTick != 0 &&
        DWORD(GetTickCount() - local.hero_skill_signals.sojournRailChargeTick) <= 250;
    out << ",\"local\":";
    JsonObj j(out);
    j.OptHS("hero_id", local.HeroID != 0, local.HeroID)
     .OptS("hero_name", heroName.empty() ? nullptr : heroName.c_str())
     .OptN("health", hasLocal, local.PlayerHealth).OptN("health_max", hasLocal, local.PlayerHealthMax)
     .OptB("alive", hasLocal, local.Alive).OptV("position", hasLocal, local.pos)
     .OptV("camera_position", fov.valid, fov.camera).OptV("view_direction", fov.valid, fov.forward)
     .H("link_base", local.LinkBase).H("skill_base", local.SkillBase)
     .OptN("sojourn_rail_charge", local.HeroID == OW::eHero::HERO_SOJOURN && sojournChargeFresh && std::isfinite(local.hero_skill_signals.sojournRailCharge),
           local.hero_skill_signals.sojournRailCharge * 100.0f)
     .B("sojourn_rail_charge_known", local.HeroID == OW::eHero::HERO_SOJOURN && sojournChargeFresh)
     .H("player_controller", OW::SDK ? OW::SDK->g_player_controller.load() : 0)
     .Raw("ultimate_perk", [&] { AppendHeroPerkJson(out, perk); });
    j.Close();
    out << '}';
    return out.str();
}

std::string BuildEntitiesJson(const std::unordered_map<std::string, std::string>& rawQuery)
{
    OW::ScopedConsumptionFrame frame;
    EntityQuery query = ParseEntityQuery(rawQuery);
    const OW::c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
    std::vector<OW::c_entity> entities = OW::TargetingDetail::SnapshotEntities();

    struct Candidate {
        OW::c_entity entity{};
        float distanceM = 0.0f;
        uint64_t key = 0;
    };

    std::vector<Candidate> candidates;
    candidates.reserve(entities.size());
    for (const OW::c_entity& entity : entities) {
        const bool alive = EntityFreshAndAlive(entity);
        if (!query.includeDead && !alive)
            continue;
        if (!TeamMatches(entity, query.team))
            continue;

        const float distance = IsFiniteVector(entity.pos) && IsFiniteVector(local.pos)
            ? entity.pos.DistTo(local.pos)
            : (std::numeric_limits<float>::max)();
        if (distance > query.maxDistanceM)
            continue;

        candidates.push_back(Candidate{ entity, distance, EntityKey(entity) });
    }

    std::sort(candidates.begin(), candidates.end(),
        [](const Candidate& lhs, const Candidate& rhs) {
            const bool lhsAlive = EntityFreshAndAlive(lhs.entity);
            const bool rhsAlive = EntityFreshAndAlive(rhs.entity);
            if (lhsAlive != rhsAlive)
                return lhsAlive && !rhsAlive;
            if (lhs.distanceM != rhs.distanceM)
                return lhs.distanceM < rhs.distanceM;
            return lhs.key < rhs.key;
        });

    if (static_cast<int>(candidates.size()) > query.limit)
        candidates.resize(static_cast<size_t>(query.limit));

    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out, query.warnings);
    out << ",\"query\":{\"max_distance_m\":";
    AppendNumberOrNull(out, query.maxDistanceM);
    out << ",\"team\":";
    AppendJsonString(out, query.team);
    out << ",\"include_dead\":" << (query.includeDead ? "true" : "false")
        << ",\"limit\":" << query.limit
        << "},\"hero_summary\":";
    AppendHeroDiagnosticSummaryJson(out, candidates);
    out << ",\"entities\":[";

    for (size_t index = 0; index < candidates.size(); ++index) {
        if (index != 0)
            out << ',';

        const OW::c_entity& entity = candidates[index].entity;
        const std::string heroName = HeroName(entity.HeroID, entity.LinkBase);
        const bool syntheticCnTrainingBot =
            OW::offset::UsesProtectedEntityLayout() && !entity.HeroBase && OW::GameData::IsTrainingBotHeroId(entity.HeroID);
        const OW::EntityMotionState motion = OW::TargetingDetail::EstimateMotionState(entity, OW::Vector2{});
        const float groundedBaselineY = DiagnosticGroundedBaselineY(candidates[index].key, entity, motion);
        const DWORD nowTick = GetTickCount();
        JsonObj ej(out);
        ej.HS("key", candidates[index].key).H("roster_key", entity.roster_key).H("participant_key", entity.participant_key)
          .F("match_id", entity.match_id).F("actor_generation", entity.actor_generation)
          .F("connection_epoch", entity.connection_epoch).F("scene_generation", entity.scene_generation)
          .F("last_discovered_tick_ms", entity.last_discovered_tick_ms)
          .B("body_valid", entity.HasUsableBody(nowTick, OW::EntitySceneGeneration()))
          .F("publish_sequence", entity.publish_sequence).F("actual_scan_generation", entity.actual_scan_generation)
          .F("actual_scan_source", unsigned(entity.actual_scan_source))
          .F("anchor_sample_tick_ms", entity.anchor_sample_tick_ms).F("read_started_tick_ms", entity.read_started_tick_ms)
          .F("read_completed_tick_ms", entity.read_completed_tick_ms).F("skeleton_sample_tick_ms", entity.skeleton_sample_tick_ms)
          .F("skeleton_revision", entity.skeleton_revision).B("rotation_valid", entity.rotation_valid)
          .S("skeleton_form", OW::SkeletonSemantics::FormName(entity.skeleton_form))
          .S("skeleton_status", OW::Skeleton::StatusName(entity.skeleton_status))
          .S("skeleton_mapping_source", OW::SkeletonSemantics::MappingSource(entity.skeleton_form))
          .Raw("skeleton_requested_ids", [&] { AppendIntArray(out, entity.skeleton_requested_ids); })
          .Arr("core_anchor_sources", [&] {
              for (size_t slot = 0; slot < entity.core_anchor_source.size(); ++slot) {
                  if (slot) out << ',';
                  const auto src = entity.core_anchor_source[slot];
                  AppendJsonString(out, src == OW::SkeletonSemantics::CoreAnchorSource::ObservedBone ? "observed_bone" :
                      src == OW::SkeletonSemantics::CoreAnchorSource::PositionEstimate ? "position_estimate" : "unavailable");
              }
          })
          .HS("address", entity.address).H("component_parent", entity.address).H("link_parent", entity.LinkParent)
          .H("health_base", entity.HealthBase).H("link_base", entity.LinkBase).H("team_base", entity.TeamBase).H("velocity_base", entity.VelocityBase)
          .B("model_world_valid", entity.HasCurrentModelWorldTransform())
          .F("native_hitbox_count", entity.native_hitboxes.shapes.size()).F("native_hitbox_tick", entity.native_hitboxes.tick)
          .F("native_hitbox_revision", entity.native_hitboxes.skeletonRevision).F("bone_count_offset", OW::Skeleton::BoneCountOffset())
          .H("hero_base", entity.HeroBase).H("bone_base", entity.BoneBase).H("skill_base", entity.SkillBase)
          .Arr("skill_active", [&] { out << (entity.skill1act ? "true" : "false") << ',' << (entity.skill2act ? "true" : "false"); })
          .Obj("display_ultimate", [&](JsonObj& u) {
              u.F("tick", entity.display_ultimate_tick)
               .B("valid", entity.display_ultimate_tick && DWORD(nowTick - entity.display_ultimate_tick) <= 1500)
               .N("percent", entity.ultimate);
          })
          .Arr("cooldown_timers", [&] {
              for (size_t slot = 0; slot < entity.display_cooldowns.size(); ++slot) {
                  if (slot) out << ',';
                  const auto& cd = entity.display_cooldowns[slot];
                  JsonObj c(out);
                  c.F("slot", slot).B("valid", cd.Fresh(nowTick)).B("estimated", cd.estimated).F("tick", cd.tick).N("seconds", cd.Remaining());
                  c.Close();
              }
          })
          .H("visibility_base", entity.VisBase).H("player_controller_base", entity.AngleBase).H("enemy_angle_base", entity.EnemyAngleBase)
          .Raw("enemy_angle_probe", [&] { AppendEnemyAngleProbeJson(out, entity, false); })
          .HS("hero_id", entity.HeroID)
          .S("hero_source", entity.HeroBase ? "component" : (syntheticCnTrainingBot ? "health_fallback" : "missing"))
          .S("hero_name", heroName.empty() ? "Unknown" : heroName)
          .B("known_real_hero", IsKnownRealHeroEntity(entity)).B("training_bot", IsTrainingBotEntity(entity))
          .B("rotation_zero", IsZeroRotation(entity.Rot)).F("skeleton_valid_count", SkeletonValidCount(entity))
          .S("team", !entity.team_known ? "unknown" : (entity.Team ? "enemy" : "ally")).B("team_known", entity.team_known);
        if (query.teamDebug) ej.Raw("team_debug", [&] { AppendTeamDebugJson(out, entity.TeamBase); });
        ej.B("alive", entity.Alive).B("visible", entity.Vis)
          .S("visibility_source", entity.VisBase ? "component" : (syntheticCnTrainingBot ? "synthetic_training_bot" : "missing"))
          .N("health", entity.PlayerHealth).N("health_max", entity.PlayerHealthMax).N("distance_m", candidates[index].distanceM)
          .V("position", entity.pos).V("head_position", entity.head_pos).V("chest_position", entity.chest_pos)
          .H("rotation_base", entity.RotationBase).V("rotation", entity.Rot).V("yaw_forward", YawForwardFromRotation(entity.Rot))
          .Raw("skeleton", [&] { AppendSkeletonDiagnosticJson(out, entity, false); })
          .V("velocity", motion.worldVelocity).S("motion_state", MotionKindName(motion.kind)).N("motion_confidence", motion.confidence)
          .N("grounded_y_baseline", groundedBaselineY)
          .N("height_above_ground", IsFiniteVector(entity.pos) && std::isfinite(groundedBaselineY) ? entity.pos.Y - groundedBaselineY : (std::numeric_limits<float>::quiet_NaN)())
          .N("vertical_velocity_y", motion.verticalVelocity).S("roster_state", RosterStateName(entity.roster_state))
          .F("last_scan_seen_tick_ms", entity.last_scan_seen_tick_ms).F("last_hot_read_tick_ms", entity.last_hot_read_tick_ms)
          .F("scan_seen_gap_ms", entity.scan_seen_gap_ms).F("hot_read_gap_ms", entity.hot_read_gap_ms)
          .F("consecutive_scan_miss_count", entity.consecutive_scan_miss_count);
        ej.Close();
    }

    out << "]}";
    return out.str();
}

std::string BuildProjectionDebugJson(const std::unordered_map<std::string, std::string>& rawQuery)
{
    OW::ScopedConsumptionFrame frame;
    EntityQuery query = ParseEntityQuery(rawQuery);
    query.includeDead = true;

    const OW::c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
    std::vector<OW::c_entity> entities = OW::TargetingDetail::SnapshotEntities();
    const float fallbackWidth = OW::Config::manualScreenWidth > 0
        ? static_cast<float>(OW::Config::manualScreenWidth)
        : static_cast<float>(GetSystemMetrics(SM_CXSCREEN));
    const float fallbackHeight = OW::Config::manualScreenHeight > 0
        ? static_cast<float>(OW::Config::manualScreenHeight)
        : static_cast<float>(GetSystemMetrics(SM_CYSCREEN));
    const OW::Vector2 window(OW::ScreenWidth() > 0.0f ? OW::ScreenWidth() : fallbackWidth,
        OW::ScreenHeight() > 0.0f ? OW::ScreenHeight() : fallbackHeight);

    OW::Matrix published{}, publishedCamera{};
    OW::SnapshotViewMatrices(published, publishedCamera);
    const bool publishedValid = MatrixNonIdentity(published);
    const bool publishedCameraValid = CameraViewMatrixPlausible(publishedCamera);
    const DirectX::XMFLOAT3 cameraPosRaw = publishedCamera.get_location();
    const DirectX::XMFLOAT3 cameraForwardRaw = publishedCamera.get_rotation();
    const OW::Vector3 cameraPos(cameraPosRaw.x, cameraPosRaw.y, cameraPosRaw.z);
    const OW::Vector3 cameraForward(cameraForwardRaw.x, cameraForwardRaw.y, cameraForwardRaw.z);

    const uint64_t moduleBase = OW::SDK && OW::SDK->IsInitialized() ? OW::SDK->dwGameBase.load() : 0;
    const auto& activeOffsets = OW::offset::Active();
    const auto activeBackend = OW::offset::ActiveRenderBackend();
    const auto activeMatrixOffsets = OW::offset::CameraOffsetsForBackend(activeOffsets, activeBackend);
    const auto backendState = V2::Profiles::SnapshotRenderBackend();
    const bool selectedShortChain = activeOffsets.viewMatrixChain ==
        OW::offset::ViewMatrixChainMode::CameraProjectionShort;
    const auto viewMatrixMode = activeOffsets.viewMatrixMode;

    uint64_t root = 0;
    uint64_t decoded = 0;
    uint64_t p1 = 0;
    uint64_t p2 = 0;
    uint64_t p3 = 0;
    uint64_t p4 = 0;
    uint64_t directRenderPtr = 0;
    uint64_t cameraPtr = 0;
    uint64_t projectionPtr = 0;
    OW::Matrix directRender{};
    OW::Matrix cameraView{};
    OW::Matrix projection{};
    bool directRead = false;
    bool cameraRead = false;
    bool projectionRead = false;

    if (moduleBase != 0 && activeOffsets.Address_viewmatrix_base != 0 &&
        TryReadValue(moduleBase + activeOffsets.Address_viewmatrix_base, root) && root != 0) {
        decoded = OW::offset::DecodeCameraRoot(activeOffsets, root);

        if (decoded != 0) {
            if (viewMatrixMode == OW::offset::ViewMatrixMode::EncryptedDirectMatrix) {
                directRenderPtr = decoded + activeOffsets.VM_DirectMatrix;
                cameraPtr = activeOffsets.VM_ViewMatrix ? decoded + activeOffsets.VM_ViewMatrix : 0;
            } else {
                TryReadValue(decoded + activeOffsets.VM_P1, p1);
                if (p1 != 0)
                    TryReadValue(p1 + activeOffsets.VM_P2, p2);
                if (p2 != 0) {
                    TryReadValue(p2 + activeOffsets.VM_ViewProjectionParent, p3);
                    if (p3 != 0)
                        TryReadValue(p3 + activeOffsets.VM_ViewProjectionPtr, p4);
                    if (p4 != 0)
                        directRenderPtr = p4 + activeOffsets.VM_ViewProjectionMatrix;
                    cameraPtr = activeMatrixOffsets.valid ? p2 + activeMatrixOffsets.viewMatrix : 0;
                    projectionPtr = activeMatrixOffsets.valid
                        ? (activeOffsets.projectionFromRender
                            ? (p4 ? p4 + activeMatrixOffsets.projMatrix : 0)
                            : p2 + activeMatrixOffsets.projMatrix)
                        : 0;
                }
            }
        }
    }

    if (directRenderPtr != 0)
        directRead = TryReadValue(directRenderPtr, directRender);
    if (cameraPtr != 0)
        cameraRead = TryReadValue(cameraPtr, cameraView);
    if (projectionPtr != 0)
        projectionRead = TryReadValue(projectionPtr, projection);

    const bool directValid = directRead && MatrixNonIdentity(directRender);
    const bool cameraValid = cameraRead && CameraViewMatrixPlausible(cameraView);
    const bool projectionValid = projectionRead && MatrixNonIdentity(projection);
    const bool composedRead = cameraRead && projectionRead;
    const OW::Matrix cameraProjection = composedRead ? OW::ComposeCameraProjection(cameraView, projection) : OW::Matrix{};
    const OW::Matrix projectionCamera = composedRead ? MultiplyMatricesLocal(projection, cameraView) : OW::Matrix{};
    const bool cameraProjectionValid = composedRead && MatrixNonIdentity(cameraProjection);
    const bool projectionCameraValid = composedRead && MatrixNonIdentity(projectionCamera);

    struct Candidate {
        OW::c_entity entity{};
        float distanceM = 0.0f;
        uint64_t key = 0;
    };

    std::vector<Candidate> candidates;
    candidates.reserve(entities.size());
    for (const OW::c_entity& entity : entities) {
        if (!TeamMatches(entity, query.team))
            continue;
        const float distance = IsFiniteVector(entity.pos) && IsFiniteVector(local.pos)
            ? entity.pos.DistTo(local.pos)
            : (std::numeric_limits<float>::max)();
        if (distance > query.maxDistanceM)
            continue;
        candidates.push_back(Candidate{ entity, distance, EntityKey(entity) });
    }

    std::sort(candidates.begin(), candidates.end(),
        [](const Candidate& lhs, const Candidate& rhs) {
            if (lhs.distanceM != rhs.distanceM)
                return lhs.distanceM < rhs.distanceM;
            return lhs.key < rhs.key;
        });
    if (static_cast<int>(candidates.size()) > query.limit)
        candidates.resize(static_cast<size_t>(query.limit));

    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out, query.warnings);
    JsonObj top(out, false); top.first = false;
    top.Obj("query", [&](JsonObj& j) { j.N("max_distance_m", query.maxDistanceM).S("team", query.team).F("limit", query.limit); })
        .Raw("hero_summary", [&] { AppendHeroDiagnosticSummaryJson(out, candidates); })
        .Obj("screen", [&](JsonObj& j) { j.N("width", window.X).N("height", window.Y); })
        .Obj("matrix_chain", [&](JsonObj& mc) {
            mc.S("profile", activeOffsets.name).S("render_backend", OW::offset::RenderBackendName(activeBackend))
              .S("render_backend_status", V2::Profiles::RenderBackendProbeStatusName(backendState.status))
              .F("render_backend_raw", backendState.rawValue).B("render_backend_raw_valid", backendState.rawValueValid)
              .B("render_backend_manual", backendState.manualOverride != OW::offset::RenderBackend::Unknown)
              .F("mode", static_cast<int>(viewMatrixMode))
              .S("selected_chain", selectedShortChain ? "camera-projection-short" : "legacy-long")
              .S("chain_selection", "profile-static")
              .S("published_source", (selectedShortChain || OW::offset::UsesProtectedEntityLayout()) ? "camera_times_projection" : "render_vp")
              .H("module_base", moduleBase).HS("root_rva", activeOffsets.Address_viewmatrix_base)
              .H("root", root)
              .H("decoded", decoded).H("p1", p1).H("p2", p2).H("p3", p3).H("p4", p4)
              .H("direct_render_ptr", directRenderPtr).H("camera_ptr", cameraPtr).H("projection_ptr", projectionPtr)
              .H("published_ptr", OW::offset::UsesProtectedEntityLayout() ? 0 : directRenderPtr).H("published_camera_ptr", cameraPtr)
              .B("direct_read", directRead).B("direct_valid", directValid).B("camera_read", cameraRead).B("camera_valid", cameraValid)
              .B("projection_read", projectionRead).B("projection_valid", projectionValid)
              .B("camera_times_projection_valid", cameraProjectionValid).B("projection_times_camera_valid", projectionCameraValid)
              .B("published_valid", publishedValid).B("published_camera_valid", publishedCameraValid)
              .V("camera_position", cameraPos).V("camera_forward", cameraForward)
              .Raw("projection_fov", [&] { AppendProjectionFovJson(out, projection, projectionRead, window); });
        })
        .Arr("entities", [&] {
            auto appendProj = [&](const OW::Vector3& pt) {
                AppendProjectionSetJson(out, pt, window, published, publishedValid,
                    directRender, directRead, directValid,
                    cameraProjection, composedRead, cameraProjectionValid,
                    projectionCamera, composedRead, projectionCameraValid);
            };
            for (size_t i = 0; i < candidates.size(); ++i) {
                if (i) out << ',';
                const OW::c_entity& e = candidates[i].entity;
                const std::string heroName = HeroName(e.HeroID, e.LinkBase);
                const auto fdot = [&](const OW::Vector3& p) {
                    return IsFiniteVector(p) && IsFiniteVector(cameraPos) && IsFiniteVector(cameraForward)
                        ? Dot(p - cameraPos, cameraForward) : std::numeric_limits<float>::quiet_NaN();
                };
                JsonObj ej(out);
                ej.HS("key", candidates[i].key).HS("address", e.address).HS("hero_id", e.HeroID)
                  .S("hero_name", heroName.empty() ? "Unknown" : heroName)
                  .B("known_real_hero", IsKnownRealHeroEntity(e)).B("training_bot", IsTrainingBotEntity(e))
                  .B("rotation_zero", IsZeroRotation(e.Rot)).F("skeleton_valid_count", SkeletonValidCount(e))
                  .S("team", !e.team_known ? "unknown" : (e.Team ? "enemy" : "ally")).B("team_known", e.team_known)
                  .B("alive", e.Alive).B("visible", e.Vis).N("health", e.PlayerHealth).N("health_max", e.PlayerHealthMax)
                  .N("distance_m", candidates[i].distanceM).N("forward_dot_root", fdot(e.pos)).N("forward_dot_chest", fdot(e.chest_pos))
                  .H("rotation_base", e.RotationBase).V("rotation", e.Rot).V("yaw_forward", YawForwardFromRotation(e.Rot))
                  .H("enemy_angle_base", e.EnemyAngleBase)
                  .Raw("enemy_angle_probe", [&] { AppendEnemyAngleProbeJson(out, e, true); })
                  .Raw("skeleton", [&] { AppendSkeletonDiagnosticJson(out, e, true); })
                  .Obj("positions", [&](JsonObj& p) { p.V("root", e.pos).V("head", e.head_pos).V("chest", e.chest_pos); })
                  .Obj("projection", [&](JsonObj& p) {
                      p.Raw("root", [&] { appendProj(e.pos); }).Raw("head", [&] { appendProj(e.head_pos); }).Raw("chest", [&] { appendProj(e.chest_pos); });
                  });
                ej.Close();
            }
        });
    out << '}';
    return out.str();
}

std::optional<std::pair<size_t, OW::c_entity>> FindTargetEntity(
    const std::vector<OW::c_entity>& entities,
    const OW::TargetingDetail::TargetLockRuntime& lock)
{
    if (lock.active && lock.entityKey != 0) {
        for (size_t index = 0; index < entities.size(); ++index) {
            if (EntityKey(entities[index]) == lock.entityKey)
                return std::make_pair(index, entities[index]);
        }
    }

    if (OW::Config::Targetenemyi >= 0 &&
        static_cast<size_t>(OW::Config::Targetenemyi) < entities.size()) {
        return std::make_pair(static_cast<size_t>(OW::Config::Targetenemyi),
            entities[static_cast<size_t>(OW::Config::Targetenemyi)]);
    }

    if (lock.entityIndex >= 0 && static_cast<size_t>(lock.entityIndex) < entities.size())
        return std::make_pair(static_cast<size_t>(lock.entityIndex),
            entities[static_cast<size_t>(lock.entityIndex)]);

    return std::nullopt;
}

void AppendTargetObjectJson(std::ostringstream& out, std::vector<std::string>* warnings)
{
    std::vector<OW::c_entity> entities = OW::TargetingDetail::SnapshotEntities();
    const OW::c_entity local = OW::TargetingDetail::SnapshotLocalEntity();
    const OW::TargetingDetail::TargetLockRuntime lock =
        OW::TargetingDetail::SnapshotTargetLockRuntime();
    const OW::TargetingDetail::FovRuntimeContext fov = OW::TargetingDetail::SnapshotFovRuntimeContext();
    const OW::TargetCandidate candidate = OW::TargetingDetail::SnapshotLastTargetCandidate();
    const auto target = FindTargetEntity(entities, lock);
    if (warnings) {
        if (!target && candidate.valid)
            warnings->emplace_back("selected target uses last candidate snapshot because target lock is inactive");
        else if (!target)
            warnings->emplace_back("selected target snapshot is unavailable");
        if (!fov.valid)
            warnings->emplace_back("target angular error is unavailable");
    }

    JsonObj j(out);
    if (target) j.F("selected_index", target->first);
    else if (lock.entityIndex >= 0) j.F("selected_index", lock.entityIndex);
    else if (candidate.valid && candidate.entityIndex >= 0) j.F("selected_index", candidate.entityIndex);
    else j.Null("selected_index");
    uint64_t selectedKey = target ? EntityKey(target->second) : lock.entityKey;
    if (selectedKey == 0 && candidate.valid) selectedKey = candidate.entityKey;
    j.H("selected_key", selectedKey).B("lock_active", lock.active);

    if (target || candidate.valid) {
        const OW::c_entity& entity = target ? target->second : candidate.entitySnapshot;
        const bool cm = candidate.valid && candidate.entityKey != 0 && candidate.entityKey == selectedKey;
        OW::Vector3 aimPoint = entity.head_pos;
        if (!IsFiniteVector(aimPoint) || aimPoint == OW::Vector3(0, 0, 0)) aimPoint = entity.chest_pos;
        if (!IsFiniteVector(aimPoint) || aimPoint == OW::Vector3(0, 0, 0)) aimPoint = entity.pos;

        const float distance = IsFiniteVector(entity.pos) && IsFiniteVector(local.pos)
            ? entity.pos.DistTo(local.pos) : (std::numeric_limits<float>::quiet_NaN)();
        const OW::WeaponSpec* weaponSpec = cm ? candidate.weaponSpec : nullptr;
        const OW::ProjectileRuntimeSpec projectile = OW::TargetingDetail::ResolveProjectileRuntimeSpec(weaponSpec, local, false);
        const bool predictionEnabled = cm && OW::ResolvePredictionEnabled(
            OW::ClampPredictionOverride(OW::Config::View_aimbotPredictionMode()), weaponSpec, OW::Config::View_Prediction());
        const OW::Motion::EntityMotionEstimate motion = cm ? OW::Motion::EstimateEntityMotion(candidate.entitySnapshot) : OW::Motion::EntityMotionEstimate{};
        const OW::Vector3 targetVelocity = cm ? OW::TargetingDetail::AccelerationAwareVelocity(candidate.entitySnapshot, candidate.distance, projectile.projectileSpeed) : OW::Vector3{};
        const OW::LeadTimingEstimate timing = cm ? OW::TargetingDetail::EstimateLeadTimingForAimPoint(candidate.rawAimPoint, false) : OW::LeadTimingEstimate{};

        j.N("health", entity.PlayerHealth).N("distance_m", distance).V("aim_point", aimPoint)
         .OptN("angular_error_deg", fov.valid && IsFiniteVector(aimPoint), fov.valid && IsFiniteVector(aimPoint) ? OW::TargetingDetail::FovScoreDeg(fov, aimPoint) : 0.0f)
         .OptN("effective_fov_deg", cm, candidate.effectiveFovDeg).B("dynamic_fov", cm && candidate.dynamicFov);
        if (cm && candidate.dynamicFovPresetId >= 0) j.F("dynamic_fov_preset_id", candidate.dynamicFovPresetId);
        else j.Null("dynamic_fov_preset_id");
        j.OptN("candidate_fov_score_deg", cm, candidate.fovScore)
         .OptV("raw_aim_point", cm, candidate.rawAimPoint).OptV("predicted_aim_point", cm, candidate.predictedAimPoint).OptV("final_aim_point", cm, candidate.aimPoint)
         .OptB("prediction_enabled", cm, predictionEnabled).OptN("projectile_speed", cm, projectile.projectileSpeed).OptB("gravity", cm, projectile.gravity)
         .OptS("motion_source", cm ? OW::TargetingDetail::MotionVelocitySourceName(motion.velocitySource) : nullptr)
         .OptN("motion_confidence", cm, motion.confidence).OptV("target_velocity", cm, targetVelocity);
        if (cm) j.Obj("lead_timing_ms", [&](JsonObj& lt) { lt.N("settle", timing.estimatedSettleMs).F("input", timing.inputDelayMs).N("prefire", timing.preFireDelayMs); });
        else j.Null("lead_timing_ms");
    } else {
        for (const char* k : {"health","distance_m","aim_point","angular_error_deg","raw_aim_point","predicted_aim_point","final_aim_point",
                              "prediction_enabled","projectile_speed","gravity","motion_source","motion_confidence","target_velocity","lead_timing_ms"})
            j.Null(k);
    }
    j.Close();
}

std::string BuildTargetJson()
{
    OW::ScopedConsumptionFrame frame;
    std::vector<std::string> warnings;
    std::ostringstream targetOut;
    targetOut.imbue(std::locale::classic());
    AppendTargetObjectJson(targetOut, &warnings);

    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out, warnings);
    out << ",\"target\":" << targetOut.str() << '}';
    return out.str();
}

void AppendOutputMotionJson(std::ostringstream& out, uint64_t capturedAtMs)
{
    constexpr uint64_t kOutputMotionWindowMs = 120;
    const auto samples = OW::OutputMotionTelemetry::SnapshotSince(capturedAtMs, kOutputMotionWindowMs);

    out << "{\"available\":" << (!samples.empty() ? "true" : "false")
        << ",\"window_ms\":" << kOutputMotionWindowMs
        << ",\"sample_count\":" << samples.size();

    if (samples.empty()) {
        out << ",\"latest_sequence\":null"
            << ",\"latest_at_ms\":null"
            << ",\"latest_age_ms\":null"
            << ",\"delta_x\":null"
            << ",\"delta_y\":null"
            << ",\"delta_pitch_rad\":null"
            << ",\"delta_yaw_rad\":null"
            << ",\"movement_unit\":\"relative_device_counts\""
            << ",\"count_x\":null"
            << ",\"count_y\":null"
            << ",\"pixel_x\":null"
            << ",\"pixel_y\":null"
            << ",\"automove_runtime_ms\":null"
            << ",\"status\":null"
            << ",\"split\":null"
            << ",\"steps\":null"
            << ",\"speed_deg_s\":null"
            << ",\"accel_deg_s2\":null"
            << ",\"jerk_deg_s3\":null"
            << ",\"max_speed_deg_s\":null"
            << ",\"max_accel_deg_s2\":null"
            << ",\"max_jerk_deg_s3\":null"
            << ",\"total_abs_delta_deg\":0"
            << ",\"speed_limit_deg_s\":null"
            << ",\"accel_limit_deg_s2\":null"
            << ",\"jerk_limit_deg_s3\":null"
            << ",\"violations\":[]"
            << '}';
        return;
    }

    constexpr float kRadToDeg = 57.29577951308232f;
    const auto& latest = samples.back();
    float maxSpeed = 0.0f;
    float maxAccel = 0.0f;
    float maxJerk = 0.0f;
    float totalAbsDeltaDeg = 0.0f;
    for (const auto& sample : samples) {
        maxSpeed = (std::max)(maxSpeed, std::fabs(sample.speedDegS));
        maxAccel = (std::max)(maxAccel, std::fabs(sample.accelDegS2));
        maxJerk = (std::max)(maxJerk, std::fabs(sample.jerkDegS3));
        totalAbsDeltaDeg += std::sqrt(
            sample.deltaPitchRad * sample.deltaPitchRad +
            sample.deltaYawRad * sample.deltaYawRad) * kRadToDeg;
    }

    out << ",\"latest_sequence\":" << latest.sequence
        << ",\"latest_at_ms\":" << latest.capturedAtMs
        << ",\"latest_age_ms\":" << (capturedAtMs >= latest.capturedAtMs ? capturedAtMs - latest.capturedAtMs : 0)
        << ",\"delta_x\":";
    AppendNumberOrNull(out, latest.deltaYawRad);
    out << ",\"delta_y\":";
    AppendNumberOrNull(out, latest.deltaPitchRad);
    out << ",\"delta_pitch_rad\":";
    AppendNumberOrNull(out, latest.deltaPitchRad);
    out << ",\"delta_yaw_rad\":";
    AppendNumberOrNull(out, latest.deltaYawRad);
    // pixel_x/y are compatibility aliases; all four values are device counts.
    out << ",\"movement_unit\":\"relative_device_counts\""
        << ",\"count_x\":" << latest.countX
        << ",\"count_y\":" << latest.countY
        << ",\"pixel_x\":" << latest.countX
        << ",\"pixel_y\":" << latest.countY
        << ",\"automove_runtime_ms\":" << latest.automoveRuntimeMs
        << ",\"status\":" << latest.status
        << ",\"split\":" << (latest.split ? "true" : "false")
        << ",\"steps\":" << latest.steps
        << ",\"speed_deg_s\":";
    AppendNumberOrNull(out, latest.speedDegS);
    out << ",\"accel_deg_s2\":";
    AppendNumberOrNull(out, latest.accelDegS2);
    out << ",\"jerk_deg_s3\":";
    AppendNumberOrNull(out, latest.jerkDegS3);
    out << ",\"max_speed_deg_s\":";
    AppendNumberOrNull(out, maxSpeed);
    out << ",\"max_accel_deg_s2\":";
    AppendNumberOrNull(out, maxAccel);
    out << ",\"max_jerk_deg_s3\":";
    AppendNumberOrNull(out, maxJerk);
    out << ",\"total_abs_delta_deg\":";
    AppendNumberOrNull(out, totalAbsDeltaDeg);
    out << ",\"speed_limit_deg_s\":null"
        << ",\"accel_limit_deg_s2\":null"
        << ",\"jerk_limit_deg_s3\":null"
        << ",\"violations\":[]"
        << '}';
}

void PushTargetHistorySample()
{
    std::ostringstream targetOut;
    targetOut.imbue(std::locale::classic());
    AppendTargetObjectJson(targetOut, nullptr);

    std::lock_guard<std::mutex> lock(g_targetHistoryMutex);
    TargetHistorySample sample{};
    sample.sequence = ++g_targetHistorySequence;
    sample.capturedAtMs = TimestampMs();
    sample.targetJson = targetOut.str();
    g_targetHistory.push_back(std::move(sample));
    if (g_targetHistory.size() > kTargetHistoryCapacity)
        g_targetHistory.erase(g_targetHistory.begin(),
            g_targetHistory.begin() + static_cast<std::ptrdiff_t>(g_targetHistory.size() - kTargetHistoryCapacity));
}

void TargetHistoryLoop(std::shared_ptr<std::atomic<bool>> runFlag)
{
    Diagnostics::Info("UNDMA CN target history sampler started at ~%d Hz.",
        1000 / kTargetHistoryPeriodMs);
    while (runFlag && runFlag->load(std::memory_order_acquire)) {
        const auto started = std::chrono::steady_clock::now();
        PushTargetHistorySample();
        const auto elapsed = std::chrono::steady_clock::now() - started;
        const auto period = std::chrono::milliseconds(kTargetHistoryPeriodMs);
        if (elapsed < period)
            std::this_thread::sleep_for(period - elapsed);
    }
    Diagnostics::Info("UNDMA CN target history sampler stopped.");
}

std::string BuildTargetHistoryJson(const std::unordered_map<std::string, std::string>& rawQuery)
{
    std::vector<std::string> warnings;
    const int limit = std::clamp(ParseIntQuery(rawQuery, "limit", 256, warnings), 0, 1024);
    const int maxAgeMs = std::clamp(ParseIntQuery(rawQuery, "max_age_ms", 1500, warnings), 1, 60000);
    const uint64_t nowMs = TimestampMs();

    std::vector<TargetHistorySample> samples;
    {
        std::lock_guard<std::mutex> lock(g_targetHistoryMutex);
        samples.reserve(g_targetHistory.size());
        for (const TargetHistorySample& sample : g_targetHistory) {
            if (nowMs >= sample.capturedAtMs && nowMs - sample.capturedAtMs <= static_cast<uint64_t>(maxAgeMs))
                samples.push_back(sample);
        }
    }
    if (limit >= 0 && static_cast<int>(samples.size()) > limit) {
        samples.erase(samples.begin(),
            samples.begin() + static_cast<std::ptrdiff_t>(samples.size() - static_cast<size_t>(limit)));
    }

    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out, warnings);
    out << ",\"server_time_ms\":" << nowMs
        << ",\"sample_hz\":";
    AppendNumberOrNull(out, 1000.0f / static_cast<float>(kTargetHistoryPeriodMs));
    out << ",\"capacity\":" << kTargetHistoryCapacity
        << ",\"query\":{\"limit\":" << limit
        << ",\"max_age_ms\":" << maxAgeMs
        << "},\"samples\":[";
    for (size_t index = 0; index < samples.size(); ++index) {
        if (index != 0)
            out << ',';
        const TargetHistorySample& sample = samples[index];
        out << "{\"sequence\":" << sample.sequence
            << ",\"captured_at_ms\":" << sample.capturedAtMs
            << ",\"target\":" << sample.targetJson
            << ",\"output_motion\":";
        AppendOutputMotionJson(out, sample.capturedAtMs);
        out << '}';
    }
    out << "]}";
    return out.str();
}

std::string BuildOutputMotionHistoryJson(const RequestTarget& target, int& statusCode)
{
    uint64_t after = 0;
    if (const auto it = target.query.find("after"); it != target.query.end()) {
        const auto& cursor = it->second;
        const auto end = cursor.data() + cursor.size();
        const auto parsed = std::from_chars(cursor.data(), end, after);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            statusCode = 400;
            std::ostringstream error;
            AppendErrorBody(error, statusCode, "after must be an unsigned sequence number");
            return error.str();
        }
    }

    const auto history = OW::OutputMotionTelemetry::SnapshotAfter(after);
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out);
    out << ",\"timestamp_semantics\":\"output_enqueue_observation_not_device_delivery\""
        << ",\"qpc_hz\":" << frequency.QuadPart
        << ",\"oldest_sequence\":" << history.oldestSequence
        << ",\"latest_sequence\":" << history.latestSequence
        << ",\"history_gap\":" << (history.oldestSequence > 0 && after < history.oldestSequence - 1 ? "true" : "false")
        << ",\"cursor_ahead\":" << (after > history.latestSequence ? "true" : "false")
        << ",\"samples\":[";
    bool first = true;
    for (const auto& sample : history.samples) {
        if (!first) out << ',';
        first = false;
        out << "{\"sequence\":" << sample.sequence << ",\"qpc\":" << sample.qpc
            << ",\"captured_at_ms\":" << sample.capturedAtMs
            << ",\"count_x\":" << sample.countX << ",\"count_y\":" << sample.countY
            << ",\"runtime_ms\":" << sample.automoveRuntimeMs << ",\"status\":" << sample.status
            << ",\"split\":" << (sample.split ? "true" : "false") << ",\"steps\":" << sample.steps
            << ",\"delta_pitch_rad\":";
        AppendNumberOrNull(out, sample.deltaPitchRad);
        out << ",\"delta_yaw_rad\":";
        AppendNumberOrNull(out, sample.deltaYawRad);
        out << '}';
    }
    out << "]}";
    return out.str();
}

std::string BuildExtrapolationJson()
{
    const OW::Config::ExtrapolationSettings cfg = OW::Config::ReadExtrapolationSettings();
    const OW::Extrapolation::Config extCfg = OW::ReadRuntimeExtrapolationConfig();
    const OW::SimulationClock::Snapshot sim = OW::SimulationClock::Global().Read();
    const OW::ExtrapolationRuntime::TelemetryReadout tele = OW::ExtrapolationRuntime::Global().ReadTelemetry();

    // Also run a read-only probe evaluation across live entities in a dedicated observer engine
    // (never touches aimbot's runtime engine) so automated live verification can inspect
    // per-entity extrapolation & online MAE even while no aim key is held.
    static std::mutex probeMutex;
    static OW::Extrapolation::KinematicEngine probeEngine;
    const auto frame = OW::SnapshotFrame();
    const uint64_t nowUs = OW::TargetingDetail::MonotonicNowUs();
    const bool useEmbree = UI::Preferences::ActiveUsesEmbree();
    const auto embreeSnap = useEmbree ? OW::RayRuntime::SnapshotEmbreeScene() : OW::EmbreeWorld::CompiledScenePtr{};
    const bool embreeReady = embreeSnap && embreeSnap->Valid();

    std::ostringstream out;
    out.imbue(std::locale::classic());
    AppendCommonStart(out);
    JsonObj root(out, false); root.first = false;
    root.Obj("config", [&](JsonObj& j) {
        j.B("enabled", cfg.enabled).F("mode", cfg.mode).S("mode_name", OW::Extrapolation::ModeName(extCfg.mode))
         .N("pipeline_latency_ms", cfg.pipelineLatencyMs).N("max_horizon_ms", cfg.maxHorizonMs)
         .N("max_displacement_m", cfg.maxDisplacementM).N("accel_weight", cfg.accelWeight)
         .N("reversal_damp_ms", cfg.reversalDampMs).N("stationary_deadband_mps", cfg.stationaryDeadbandMps)
         .B("ballistic_gravity", cfg.ballisticGravity).B("embree_world_clip", cfg.embreeWorldClip)
         .B("sim_clock_sync", cfg.simClockSync).B("apply_to_triggerbot", cfg.applyToTriggerbot)
         .B("visual_debug_overlay", cfg.visualDebugOverlay);
    }).Obj("simulation_clock", [&](JsonObj& j) {
        j.S("status", OW::SimulationClock::StatusName(sim.status)).B("valid", sim.valid)
         .H("level_context", sim.levelContext).H("server_system_manager", sim.serverSystemManager).H("interp_context", sim.interpContext)
         .F("current_tick", sim.currentTick).F("subtick_us", sim.subtickUs)
         .N("base_delay_ms", sim.baseDelayMs).N("cached_ind_ms", sim.cachedIndMs).N("measured_tick_hz", sim.measuredTickHz)
         .F("tick_advance_count", sim.tickAdvanceCount).F("read_count", sim.readCount).F("reject_count", sim.rejectCount);
    }).Obj("runtime_telemetry", [&](JsonObj& j) {
        j.B("active", tele.active).S("regime", OW::Extrapolation::RegimeName(tele.lastRegime))
         .N("sample_age_ms", tele.lastSampleAgeMs).N("pipeline_lead_ms", tele.lastPipelineLeadMs)
         .N("applied_horizon_ms", tele.lastAppliedHorizonMs).N("displacement_cm", tele.lastDisplacementCm)
         .N("confidence", tele.lastConfidence).F("eval_count", tele.evalCount).F("validation_samples", tele.validationSamples)
         .N("raw_mae_cm", tele.rawMaeCm).N("extrap_mae_cm", tele.extrapMaeCm);
    });
    OW::Extrapolation::OnlineValidationStats probeStats{};
    root.Arr("probe_entities", [&] {
        std::lock_guard<std::mutex> lock(probeMutex);
        bool first = true;
        for (const auto& entity : frame->entities) {
            if (!entity.Alive || entity.address == 0 || !entity.body_valid) continue;
            const OW::Vector3 rootPos = entity.pos;
            const OW::Vector3 bone = (entity.head_pos != OW::Vector3{}) ? entity.head_pos : entity.chest_pos;
            if (rootPos == OW::Vector3{} || bone == OW::Vector3{}) continue;
            OW::Extrapolation::Input in{};
            in.actorKey = OW::TargetingDetail::StableTargetKey(entity);
            in.actorGeneration = entity.actor_generation;
            in.bodyAuthorityRevision = entity.body_authority_revision;
            in.nowUs = nowUs;
            in.sampleTimeUs = entity.sample_time_us;
            in.positionChangedTimeUs = entity.position_changed_time_us;
            in.simTick = entity.sim_tick;
            in.simSubtickUs = entity.sim_subtick_us;
            in.simClockValid = entity.sim_clock_valid;
            in.rootPos = rootPos;
            in.aimBonePos = bone;
            in.reportedVelocity = entity.velocity;
            in.motionState = OW::TargetingDetail::EstimateMotionState(entity, OW::Vector2{});
            in.horizonKind = OW::Extrapolation::WeaponHorizonKind::HitscanOrBeam;
            in.allowWorldClip = embreeReady;
            const auto res = probeEngine.Evaluate(
                in, extCfg, embreeReady ? &OW::ExtrapolationRuntime::EmbreeWorldClipTrampoline : nullptr, embreeSnap.get());
            if (!first) out << ',';
            first = false;
            JsonObj pe(out);
            pe.H("key", in.actorKey).S("hero_name", HeroName(entity.HeroID, entity.LinkBase))
              .S("regime", OW::Extrapolation::RegimeName(res.regime)).N("speed_mps", res.filteredVelocity.Size())
              .N("sample_age_ms", res.sampleAgeMs).N("applied_horizon_ms", res.appliedHorizonMs)
              .N("displacement_cm", res.displacement.Size() * 100.0f).N("confidence", res.confidence)
              .B("used_sim_clock", res.usedSimClock).B("clipped_by_world", res.clippedByWorld).B("reversal", res.reversalDetected);
            pe.Close();
        }
        probeStats = probeEngine.Stats();
    }).Obj("probe_validation", [&](JsonObj& j) {
        j.F("eval_count", probeStats.evalCount).F("validation_samples", probeStats.validationSamples)
         .N("raw_mae_cm", probeStats.rawMaeMeters * 100.0f).N("extrap_mae_cm", probeStats.extrapMaeMeters * 100.0f)
         .F("reversal_damp_count", probeStats.reversalDampCount).F("strafe_damp_count", probeStats.strafeDampCount)
         .F("world_clip_count", probeStats.worldClipCount).F("wall_push_suppressed_count", probeStats.wallPushSuppressedCount)
         .F("airborne_ballistic_count", probeStats.airborneBallisticCount).F("teleport_reset_count", probeStats.teleportResetCount);
    });
    out << '}';
    return out.str();
}

void AppendVec3ArrayOrNull(std::ostringstream& out, const OW::Vector3& value)
{
    if (!IsFiniteVector(value)) {
        out << "null";
        return;
    }
    out << '[';
    AppendNumberOrNull(out, value.X);
    out << ',';
    AppendNumberOrNull(out, value.Y);
    out << ',';
    AppendNumberOrNull(out, value.Z);
    out << ']';
}

const char* SimDmaFormName(OW::SkeletonSemantics::Form form)
{
    switch (form) {
    case OW::SkeletonSemantics::Form::Standard: return "standard";
    case OW::SkeletonSemantics::Form::DvaMech: return "mech";
    case OW::SkeletonSemantics::Form::DvaPilot: return "baby";
    default: return "";
    }
}

std::atomic<uint64_t> g_simDmaRayCursor{ 0 };

std::string BuildSimDmaJson()
{
    const uint64_t qpcUs = ecs_sim::QueryQpcUs();
    const uint64_t nowSteadyUs = RuntimeTrace::NowUs();
    const uint64_t nowMs = TimestampMs();
    const uint32_t nowTick = GetTickCount();

    const auto frame = OW::SnapshotFrame();
    const Diagnostics::StatusSnapshot diag = Diagnostics::Snapshot();
    const OW::MapData::Snapshot mapSnap = V2::Maps::Snapshot();
    const OW::RayRuntime::ProbeStatus probeStatus = OW::RayRuntime::ProbeStatusSnapshot();
    const OW::RayRuntime::SimTraceStats traceStats = OW::RayRuntime::SimTraceStatsSnapshot();
    const auto embreeSnap = OW::RayRuntime::SnapshotEmbreeScene();
    const OW::TargetingDetail::TargetLockRuntime targetLock =
        OW::TargetingDetail::SnapshotTargetLockRuntime();
    const OW::TargetCandidate lastCandidate =
        OW::TargetingDetail::SnapshotLastTargetCandidate();

    const uint64_t connEpoch = OW::ProcessConnection::ConnectionEpoch();
    const uint64_t sceneGen = OW::EntitySceneGeneration();
    const int connectedPid = OW::ProcessConnection::ConnectedPid();
    const bool isSimDma = mem.IsSimDma();
    const SimDmaClient* simClient = isSimDma ? mem.SimClient() : nullptr;
    const ecs_sim::SimBusStatsSnapshot busStats =
        simClient ? simClient->SnapshotBusStats() : ecs_sim::SimBusStatsSnapshot{};
    const char* busProfileName =
        simClient ? simClient->ActiveProfile().name : "live";

    static const std::vector<OW::c_entity> kEmptyEntities{};
    static const std::vector<OW::hpanddy> kEmptyDynamic{};
    const OW::c_entity local = frame ? frame->local : OW::c_entity{};
    const std::vector<OW::c_entity>& frameEntities = frame ? frame->entities : kEmptyEntities;
    const std::vector<OW::hpanddy>& frameDynamic = frame ? frame->dynamic : kEmptyDynamic;

    bool isFfa = (local.team_known && (local.team_key & (1u << 0x1B)) != 0u);
    if (!isFfa) {
        for (const auto& entity : frameEntities) {
            if (entity.team_known && (entity.team_key & (1u << 0x1B)) != 0u) {
                isFfa = true;
                break;
            }
        }
    }

    const uint64_t activeMapId =
        OW::MapData::ValidId(mapSnap.id) ? mapSnap.id : probeStatus.mapId;
    const uint64_t rayMapId = probeStatus.mapId ? probeStatus.mapId : activeMapId;

    OW::Vector3 camStart{};
    bool camStartValid = false;
    if (frame) {
        const auto camLoc = frame->camera.get_location();
        const OW::Vector3 candidateCam(camLoc.x, camLoc.y, camLoc.z);
        if (IsFiniteVector(candidateCam) &&
            (candidateCam.X != 0.0f || candidateCam.Y != 0.0f || candidateCam.Z != 0.0f)) {
            camStart = candidateCam;
            camStartValid = true;
        }
    }
    if (!camStartValid && local.address != 0 && IsFiniteVector(local.pos)) {
        camStart = OW::Vector3(local.pos.X, local.pos.Y + 1.65f, local.pos.Z);
        camStartValid = true;
    }

    std::vector<const OW::c_entity*> players;
    players.reserve(frameEntities.size() + 1);
    bool localInList = false;
    for (const auto& entity : frameEntities) {
        if (entity.address == 0 && entity.LinkParent == 0 && entity.match_id == 0)
            continue;
        const bool isLocal =
            (local.address != 0 && entity.address == local.address) ||
            (local.match_id != 0 && entity.match_id == local.match_id && entity.AngleBase != 0);
        if (isLocal)
            localInList = true;
        players.push_back(&entity);
    }
    if (!localInList && local.address != 0) {
        players.push_back(&local);
    }

    struct PlayerRayInfo {
        bool hasVerdict = false;
        bool visible = false;
        bool needSubmit = false;
        OW::EngineTrace::RayQueryBroker::Query query{};
    };
    std::vector<PlayerRayInfo> playerRays(players.size());
    const bool canQueryRay =
        isSimDma && camStartValid && probeStatus.active && probeStatus.bound &&
        probeStatus.sceneEpoch != 0 && diag.processAttached;
    if (canQueryRay) {
        for (size_t i = 0; i < players.size(); ++i) {
            const OW::c_entity& entity = *players[i];
            const bool isLocal =
                (local.address != 0 && entity.address == local.address) ||
                (local.match_id != 0 && entity.match_id == local.match_id && entity.AngleBase != 0);
            const bool alive = EntityFreshAndAlive(entity) && !entity.is_dead &&
                (sceneGen == 0 || entity.scene_generation == sceneGen);
            if (isLocal || !alive || !IsFiniteVector(entity.pos))
                continue;

            OW::Vector3 targetPt(entity.pos.X, entity.pos.Y + 1.25f, entity.pos.Z);
            if (IsFiniteVector(entity.chest_pos) &&
                (entity.chest_pos.X != 0.0f || entity.chest_pos.Y != 0.0f || entity.chest_pos.Z != 0.0f)) {
                targetPt = entity.chest_pos;
            }

            OW::EngineTrace::Request req{};
            req.start = { camStart.X, camStart.Y, camStart.Z };
            req.end = { targetPt.X, targetPt.Y, targetPt.Z };
            req.sceneEpoch = probeStatus.sceneEpoch;

            const uint64_t eKey = EntityKey(entity);
            const uint64_t queryFrame = frame ? frame->sequence : 0;
            const auto cached = OW::RayRuntime::Broker().Latest(
                req, (std::numeric_limits<uint64_t>::max)(), entity.connection_epoch,
                probeStatus.sceneEpoch, eKey, entity.actor_generation, -1, 300, 2.0f);
            if (cached.has_value()) {
                if (cached->world == OW::RayDecisionStatus::Clear) {
                    playerRays[i].hasVerdict = true;
                    playerRays[i].visible = true;
                } else if (cached->world == OW::RayDecisionStatus::Occluded) {
                    playerRays[i].hasVerdict = true;
                    playerRays[i].visible = false;
                }
                if (cached->ageMs >= 80u ||
                    (cached->world != OW::RayDecisionStatus::Clear &&
                     cached->world != OW::RayDecisionStatus::Occluded)) {
                    playerRays[i].needSubmit = true;
                }
            } else {
                playerRays[i].needSubmit = true;
            }

            if (playerRays[i].needSubmit) {
                auto& q = playerRays[i].query;
                q.request = req;
                q.frame = queryFrame;
                q.connectionEpoch = entity.connection_epoch;
                q.sceneEpoch = probeStatus.sceneEpoch;
                q.entityKey = eKey;
                q.actorGeneration = entity.actor_generation;
                q.boneId = -1;
                q.sampleTick = nowTick;
            }
        }

        const size_t playerCount = players.size();
        if (playerCount > 0) {
            constexpr size_t kMaxSubmitsPerPoll = 4;
            const size_t startOffset =
                static_cast<size_t>(g_simDmaRayCursor.fetch_add(kMaxSubmitsPerPoll, std::memory_order_relaxed)) %
                playerCount;
            size_t submitted = 0;
            for (size_t step = 0; step < playerCount && submitted < kMaxSubmitsPerPoll; ++step) {
                const size_t idx = (startOffset + step) % playerCount;
                if (playerRays[idx].needSubmit) {
                    OW::RayRuntime::Broker().Submit(std::move(playerRays[idx].query));
                    ++submitted;
                }
            }
        }
    }

    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "{\"ok\":true"
        << ",\"schema_version\":" << kSchemaVersion
        << ",\"qpc_us\":" << qpcUs
        << ",\"timestamp_ms\":" << nowMs;

    out << ",\"session\":{"
        << "\"dma_ready\":" << (diag.dmaReady ? "true" : "false")
        << ",\"process_attached\":" << (diag.processAttached ? "true" : "false")
        << ",\"target_pid\":" << (connectedPid > 0 ? connectedPid : 0)
        << ",\"connection_epoch\":" << connEpoch
        << ",\"scene_generation\":" << sceneGen
        << ",\"profile\":";
    AppendJsonString(out, busProfileName ? busProfileName : "live");
    out << ",\"runtime_profile\":";
    AppendJsonString(out, OW::offset::Active().name);
    out << ",\"map_id\":";
    AppendHexString(out, activeMapId);
    out << ",\"mode\":";
    AppendJsonString(out, isFfa ? "ffa8" : "");
    out << ",\"is_ffa\":" << (isFfa ? "true" : "false")
        << '}';

    out << ",\"bus\":{"
        << "\"total_reads\":" << busStats.totalReads
        << ",\"total_scatters\":" << busStats.totalScatters
        << ",\"total_writes\":" << busStats.totalWrites
        << ",\"total_bytes\":" << busStats.totalBytes
        << ",\"unique_pages_4k\":" << busStats.uniquePages4k
        << ",\"total_bus_busy_us\":" << busStats.totalBusBusyUs
        << ",\"total_queue_wait_us\":" << busStats.totalQueueWaitUs
        << ",\"max_queue_wait_us\":" << busStats.maxQueueWaitUs
        << ",\"ray_ops\":" << busStats.rayOps
        << ",\"ray_bus_wait_us\":" << busStats.rayBusWaitUs
        << ",\"ray_pages_4k\":" << busStats.rayPages4k
        << ",\"fault_injected_count\":" << busStats.faultInjectedCount
        << ",\"cancelled_ops\":" << busStats.cancelledOps
        << '}';

    const bool embreeLoaded = embreeSnap && embreeSnap->Valid();
    out << ",\"trace\":{"
        << "\"bound\":" << (probeStatus.bound ? "true" : "false")
        << ",\"scene_epoch\":" << probeStatus.sceneEpoch
        << ",\"level_context\":";
    AppendHexString(out, probeStatus.levelContext);
    out << ",\"map_id\":";
    AppendHexString(out, rayMapId);
    out << ",\"traces\":" << traceStats.traces
        << ",\"cold_page_reads\":" << traceStats.coldPageReads
        << ",\"warm_cache_hits\":" << traceStats.warmCacheHits
        << ",\"timeouts\":" << traceStats.timeouts
        << ",\"occluded_count\":" << traceStats.occludedCount
        << ",\"clear_count\":" << traceStats.clearCount
        << ",\"last_latency_us\":" << traceStats.lastLatencyUs
        << ",\"max_latency_us\":" << traceStats.maxLatencyUs
        << ",\"embree_loaded\":" << (embreeLoaded ? "true" : "false")
        << ",\"embree_map_index\":";
    AppendHexString(out, embreeLoaded ? embreeSnap->Metadata().mapIndex : 0u);
    out << ",\"embree_triangles\":" << (embreeLoaded ? embreeSnap->Metadata().triangleCount : 0u)
        << ",\"embree_map_name\":";
    AppendJsonString(out, embreeLoaded ? embreeSnap->Metadata().mapName : "");
    out << '}';

    double lastFullScanDurationMs = diag.entityPipelineScan.getOwEntitiesMs;
    if (lastFullScanDurationMs <= 0.0) {
        const auto& sd = diag.entityScanDetail;
        lastFullScanDurationMs =
            sd.scanRootMs +
            sd.scanListReadMs +
            sd.scanSlotWalkMs +
            sd.scanRecordBuildMs +
            sd.scanMatchLinkMs +
            sd.scanCnTargetMapMs +
            sd.scanCnSelfValidationMs +
            sd.scanComponentOnlyValidationMs +
            sd.scanDynamicPairMs +
            sd.scanFinalizeMs;
    }
    size_t noiseSlotsEmptyCount = diag.entityPipelineScan.topologyCandidateCount;
    if (noiseSlotsEmptyCount == 0 && diag.entityScanDetail.records > 0) {
        const size_t totalRecs = diag.entityScanDetail.records;
        const size_t matchedPairs = diag.entityScanDetail.totalPairs;
        noiseSlotsEmptyCount = totalRecs > matchedPairs ? (totalRecs - matchedPairs) : 0;
    }

    out << ",\"pipeline\":{"
        << "\"hot_read_hz\":";
    AppendNumberOrNull(out, static_cast<float>(diag.entityProcessHz));
    out << ",\"entity_process_hz\":";
    AppendNumberOrNull(out, static_cast<float>(diag.entityProcessHz));
    out << ",\"entity_publish_hz\":";
    AppendNumberOrNull(out, static_cast<float>(diag.entityPublish.hz));
    out << ",\"entity_scan_hz\":";
    AppendNumberOrNull(out, static_cast<float>(diag.entityScanHz));
    out << ",\"last_full_scan_duration_ms\":";
    AppendNumberOrNull(out, static_cast<float>(lastFullScanDurationMs));
    out << ",\"ray_active\":" << (probeStatus.active ? "true" : "false")
        << ",\"ray_bound\":" << (probeStatus.bound ? "true" : "false")
        << ",\"ray_level_context\":";
    AppendHexString(out, probeStatus.levelContext);
    out << ",\"ray_map_id\":";
    AppendHexString(out, rayMapId);
    out << ",\"ray_queries_total\":" << traceStats.traces
        << ",\"killcam_rejected_count\":"
        << diag.entityPipelineProcess.lifecycle.staleSceneRejectedCount
        << ",\"retired_body_rejected_count\":"
        << diag.entityPipelineProcess.lifecycle.entityRecordExpiredCount
        << ",\"noise_slots_empty_count\":"
        << noiseSlotsEmptyCount
        << '}';

    const bool localAlive = local.address != 0 && EntityFreshAndAlive(local) && !local.is_dead &&
        (sceneGen == 0 || local.scene_generation == sceneGen);
    out << ",\"local\":{"
        << "\"address\":";
    AppendHexString(out, local.address);
    out << ",\"actor_parent\":";
    AppendHexString(out, local.address);
    out << ",\"link_parent\":";
    AppendHexString(out, local.LinkParent);
    out << ",\"match_id\":" << local.match_id
        << ",\"hero_id\":";
    AppendHexString(out, local.HeroID);
    out << ",\"hero_name\":";
    AppendJsonString(out, HeroName(local.HeroID, local.LinkBase));
    out << ",\"team\":";
    AppendHexString(out, local.team_key);
    out << ",\"team_flags\":";
    AppendHexString(out, local.team_key);
    out << ",\"pos\":";
    AppendVec3ArrayOrNull(out, local.pos);
    out << ",\"alive\":" << (localAlive ? "true" : "false")
        << ",\"weapon_charge_known\":" << (local.hero_skill_signals.weaponChargeKnown ? "true" : "false")
        << ",\"weapon_charge\":";
    AppendNumberOrNull(out, local.hero_skill_signals.weaponCharge);
    out << '}';

    out << ",\"players\":[";
    for (size_t i = 0; i < players.size(); ++i) {
        if (i != 0)
            out << ',';
        const OW::c_entity& entity = *players[i];
        const bool isLocal =
            (local.address != 0 && entity.address == local.address) ||
            (local.match_id != 0 && entity.match_id == local.match_id && entity.AngleBase != 0);
        const bool alive = EntityFreshAndAlive(entity) && !entity.is_dead &&
            (sceneGen == 0 || entity.scene_generation == sceneGen);
        const bool isEnemy = !isLocal &&
            (entity.Team || (entity.team_known && local.team_known && !entity.SameTeamAs(local)));
        const bool targetable = isEnemy && alive && !entity.SameTeamAs(local);
        const int skelBones = SkeletonValidCount(entity);
        const bool skelValid = skelBones > 0;
        const size_t hitboxCount = entity.native_hitboxes.shapes.size();
        const bool hitboxValid = hitboxCount > 0;
        uint64_t sampleQpcUs = 0;
        if (entity.sample_time_us != 0 && nowSteadyUs >= entity.sample_time_us) {
            const uint64_t ageUs = nowSteadyUs - entity.sample_time_us;
            if (ageUs <= 5'000'000ULL && qpcUs >= ageUs)
                sampleQpcUs = qpcUs - ageUs;
        }

        out << "{\"key\":";
        AppendHexString(out, EntityKey(entity));
        out << ",\"match_id\":" << entity.match_id
            << ",\"address\":";
        AppendHexString(out, entity.address);
        out << ",\"actor_parent\":";
        AppendHexString(out, entity.address);
        out << ",\"link_parent\":";
        AppendHexString(out, entity.LinkParent);
        out << ",\"name\":";
        AppendJsonString(out, entity.battletag);
        out << ",\"hero_id\":";
        AppendHexString(out, entity.HeroID);
        out << ",\"hero_name\":";
        AppendJsonString(out, HeroName(entity.HeroID, entity.LinkBase));
        out << ",\"form\":";
        AppendJsonString(out, SimDmaFormName(entity.skeleton_form));
        out << ",\"team\":";
        AppendHexString(out, entity.team_key);
        out << ",\"team_flags\":";
        AppendHexString(out, entity.team_key);
        out << ",\"is_local\":" << (isLocal ? "true" : "false")
            << ",\"is_enemy\":" << (isEnemy ? "true" : "false")
            << ",\"targetable\":" << (targetable ? "true" : "false")
            << ",\"alive\":" << (alive ? "true" : "false")
            << ",\"health\":";
        AppendNumberOrNull(out, entity.PlayerHealth);
        out << ",\"hp\":";
        AppendNumberOrNull(out, entity.PlayerHealth);
        out << ",\"max_hp\":";
        AppendNumberOrNull(out, entity.PlayerHealthMax);
        out << ",\"pos\":";
        AppendVec3ArrayOrNull(out, entity.pos);
        out << ",\"head\":";
        AppendVec3ArrayOrNull(out, entity.head_pos);
        out << ",\"vel\":";
        AppendVec3ArrayOrNull(out, entity.velocity);
        out << ",\"visible\":" << (entity.Vis ? "true" : "false")
            << ",\"ray_visible\":";
        if (playerRays[i].hasVerdict)
            out << (playerRays[i].visible ? "true" : "false");
        else
            out << "null";
        out << ",\"skeleton_valid\":" << (skelValid ? "true" : "false")
            << ",\"skeleton_bone_count\":" << skelBones
            << ",\"hitbox_valid\":" << (hitboxValid ? "true" : "false")
            << ",\"native_hitbox_count\":" << hitboxCount;
        if (sampleQpcUs != 0)
            out << ",\"sample_qpc_us\":" << sampleQpcUs;
        out << '}';
    }
    out << ']';

    out << ",\"world_objects\":[";
    bool firstObj = true;
    for (const auto& obj : frameDynamic) {
        const int typeIdx = V2::WorldObjects::ObjectIndex(obj.entityid);
        if (typeIdx < 0)
            continue;
        if (sceneGen != 0 && obj.scene_generation != sceneGen)
            continue;
        if (obj.position_tick_ms == 0 || static_cast<uint32_t>(nowTick - obj.position_tick_ms) > 10000u)
            continue;
        if (!firstObj)
            out << ',';
        firstObj = false;
        const auto& objType = V2::WorldObjects::kObjects[static_cast<size_t>(typeIdx)];
        const OW::Vector3 objPos(obj.POS.x, obj.POS.y, obj.POS.z);
        out << "{\"pool_id\":";
        AppendHexString(out, V2::WorldObjects::NormalizeId(obj.entityid));
        out << ",\"name\":";
        AppendJsonString(out, objType.name);
        out << ",\"parent\":";
        AppendHexString(out, obj.object_parent);
        out << ",\"pos\":";
        AppendVec3ArrayOrNull(out, objPos);
        out << '}';
    }
    out << ']';

    OW::BarrierGeometry::PreparedEnemyBarriers preparedBarriers{};
    preparedBarriers.Prepare(local, frameEntities, frameDynamic, nowTick, sceneGen);
    out << ",\"enemy_barriers_count\":" << preparedBarriers.Count();

    const auto selectedTarget = FindTargetEntity(frameEntities, targetLock);
    const OW::c_entity* targetEntity =
        selectedTarget ? &selectedTarget->second
                       : (lastCandidate.valid ? &lastCandidate.entitySnapshot : nullptr);
    const bool worldOccluded = lastCandidate.valid &&
        lastCandidate.ray.world == OW::RayDecisionStatus::Occluded;
    const bool actorHit = lastCandidate.valid &&
        lastCandidate.ray.actor == OW::RayDecisionStatus::Hit;
    const float rayFraction = worldOccluded ? 0.0f : 1.0f;
    const uint64_t raySceneEpoch =
        (lastCandidate.valid && lastCandidate.ray.sceneEpoch != 0)
            ? lastCandidate.ray.sceneEpoch
            : probeStatus.sceneEpoch;

    out << ",\"target\":{"
        << "\"address\":";
    AppendHexOrNull(out, targetEntity ? targetEntity->address : 0);
    out << ",\"match_id\":" << (targetEntity ? targetEntity->match_id : 0u)
        << ",\"hero_id\":";
    AppendHexOrNull(out, targetEntity ? targetEntity->HeroID : 0);
    out << ",\"ray_verdict\":{"
        << "\"world\":" << (worldOccluded ? "true" : "false")
        << ",\"actor\":" << (actorHit ? "true" : "false")
        << ",\"fraction\":";
    AppendNumberOrNull(out, rayFraction);
    out << ",\"scene_epoch\":" << raySceneEpoch
        << "}}}";

    return out.str();
}

std::string BuildJsonForTarget(const RequestTarget& target, int& statusCode)
{
    statusCode = 200;
    if (target.path == "/api/test-input")
        return BuildTestInputJson(target, statusCode);
    if (target.path == "__method_not_allowed__" || target.method != "GET") {
        statusCode = 405;
        std::ostringstream out;
        AppendErrorBody(out, statusCode, "Only GET is supported");
        return out.str();
    }
    if (target.path == "/api/health")
        return BuildHealthJson();
    if (target.path == "/api/diagnostics")
        return BuildDiagnosticsJson();
    if (target.path == "/api/simdma")
        return BuildSimDmaJson();
    if (target.path == "/api/local")
        return BuildLocalJson();
    if (target.path == "/api/entities")
        return BuildEntitiesJson(target.query);
    if (target.path == "/api/projection-debug")
        return BuildProjectionDebugJson(target.query);
    if (target.path == "/api/target")
        return BuildTargetJson();
    if (target.path == "/api/output/motion")
        return BuildOutputMotionHistoryJson(target, statusCode);
    if (target.path == "/api/target/history")
        return BuildTargetHistoryJson(target.query);
    if (target.path == "/api/extrapolation")
        return BuildExtrapolationJson();

    statusCode = 404;
    std::ostringstream out;
    AppendErrorBody(out, statusCode, "Unknown endpoint");
    return out.str();
}

const char* StatusText(int statusCode)
{
    switch (statusCode) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 429: return "Too Many Requests";
    case 503: return "Service Unavailable";
    default: return "Internal Server Error";
    }
}

bool SendAll(SOCKET socketHandle, const std::string& data)
{
    const char* cursor = data.data();
    int remaining = static_cast<int>(data.size());
    while (remaining > 0) {
        const int sent = send(socketHandle, cursor, remaining, 0);
        if (sent <= 0)
            return false;
        cursor += sent;
        remaining -= sent;
    }
    return true;
}

bool EncodeVisionFrameBmp(const V2::Vision::Frame& frame, std::string& body)
{
    body.clear();
    if (frame.width <= 0 || frame.height <= 0 || frame.width > 8192 || frame.height > 8192)
        return false;
    const auto pixelCount = static_cast<size_t>(frame.width) * frame.height;
    if (pixelCount > 33554432 || frame.pixels.size() != pixelCount * 4)
        return false;
    constexpr size_t headerBytes = 54;
    body.assign(headerBytes + frame.pixels.size(), '\0');
    const auto put16 = [&](size_t at, uint16_t value) {
        for (size_t i = 0; i < 2; ++i) body[at + i] = static_cast<char>(value >> (i * 8));
    };
    const auto put32 = [&](size_t at, uint32_t value) {
        for (size_t i = 0; i < 4; ++i) body[at + i] = static_cast<char>(value >> (i * 8));
    };
    body[0] = 'B'; body[1] = 'M';
    put32(2, static_cast<uint32_t>(body.size()));
    put32(10, headerBytes);
    put32(14, 40); // BITMAPINFOHEADER, uncompressed 32-bit BGRA.
    put32(18, static_cast<uint32_t>(frame.width));
    put32(22, static_cast<uint32_t>(-frame.height)); // Source rows are top-down.
    put16(26, 1);
    put16(28, 32);
    put32(34, static_cast<uint32_t>(frame.pixels.size()));
    std::copy(frame.pixels.begin(), frame.pixels.end(), body.begin() + headerBytes);
    return true;
}

std::string BuildVisionFrameResponse(int& statusCode, std::string& contentType, std::string& headers)
{
    contentType = "application/json; charset=utf-8";
    headers.clear();
    const auto unavailable = [&](const char* message) {
        statusCode = 503;
        std::ostringstream out;
        AppendErrorBody(out, statusCode, message);
        return out.str();
    };
    V2::Vision::Settings settings;
    const auto frame = V2::Vision::GetService().Snapshot(settings);
    if (!frame)
        return unavailable("Capture is stopped, starting, failed, or has no fresh frame; start capture in UN or use --capture-screen");
    std::string body;
    if (!EncodeVisionFrameBmp(*frame, body))
        return unavailable("Capture frame dimensions or pixel storage are invalid");
    const double sampledAtMs = V2::Vision::MonotonicMs();
    if (!V2::Vision::IsFresh(*frame, settings, sampledAtMs))
        return unavailable("Capture frame expired while preparing the response");
    std::ostringstream metadata;
    metadata.imbue(std::locale::classic());
    metadata << std::fixed << std::setprecision(3)
        << "X-UN-Frame-Sequence: " << frame->sequence << "\r\n"
        << "X-UN-Frame-Epoch: " << frame->epoch << "\r\n"
        << "X-UN-Frame-Arrival-Ms: " << frame->arrivalMs << "\r\n"
        << "X-UN-Frame-Age-Ms: " << sampledAtMs - frame->arrivalMs << "\r\n"
        << "X-UN-Frame-Sampled-At-Ms: " << sampledAtMs << "\r\n"
        << "X-UN-Frame-Settings-Revision: " << frame->settingsRevision << "\r\n";
    headers = metadata.str();
    contentType = "image/bmp";
    statusCode = 200;
    return body;
}

void SendHttpResponse(SOCKET clientSocket, int statusCode, const std::string& body,
    const std::string& contentType = "application/json; charset=utf-8", const std::string& extraHeaders = {})
{
    std::ostringstream response;
    response.imbue(std::locale::classic());
    response << "HTTP/1.1 " << statusCode << ' ' << StatusText(statusCode) << "\r\n"
        << "Content-Type: " << contentType << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n"
        << "Cache-Control: no-store\r\n";
    if (g_allowWildcardCors.load(std::memory_order_acquire))
        response << "Access-Control-Allow-Origin: *\r\n";
    response << extraHeaders << "\r\n";
    if (SendAll(clientSocket, response.str()))
        SendAll(clientSocket, body);
}

void HandleClient(SOCKET clientSocket, const std::shared_ptr<std::atomic<bool>>& runFlag)
{
    DWORD timeoutMs = 1000;
    setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO,
        reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO,
        reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    std::string request;
    request.reserve(2048);
    char buffer[1024] = {};
    while (runFlag->load(std::memory_order_acquire) && request.size() < kMaxRequestBytes) {
        const int received = recv(clientSocket, buffer, sizeof(buffer), 0);
        if (received <= 0)
            break;
        request.append(buffer, static_cast<size_t>(received));
        if (request.find("\r\n\r\n") != std::string::npos)
            break;
    }

    if (!runFlag->load(std::memory_order_acquire))
        return;

    int statusCode = 200;
    std::string body;
    std::string contentType = "application/json; charset=utf-8", extraHeaders;
    std::unique_lock<std::mutex> visionRequestLock;
    const std::optional<RequestTarget> target = ParseRequestTarget(request);
    if (!target) {
        statusCode = 400;
        std::ostringstream out;
        AppendErrorBody(out, statusCode, "Malformed HTTP request");
        body = out.str();
    } else if (target->path == "/api/vision/frame.bmp" && target->method == "GET") {
        // Keep at most one large frame encoding/transmission alive. A slow
        // image reader must not multiply full-resolution buffers or block the
        // acquisition thread; other telemetry workers remain independent.
        visionRequestLock = std::unique_lock<std::mutex>(g_visionFrameRequestMutex, std::try_to_lock);
        const auto now = std::chrono::steady_clock::now();
        if (!visionRequestLock.owns_lock() ||
            now - g_lastVisionFrameRequest < kVisionFrameRequestInterval) {
            statusCode = 429;
            std::ostringstream out;
            AppendErrorBody(out, statusCode, "Capture frame export is busy or polled faster than 16 ms");
            body = out.str();
        } else {
            g_lastVisionFrameRequest = now;
            body = BuildVisionFrameResponse(statusCode, contentType, extraHeaders);
        }
    } else {
        body = BuildJsonForTarget(*target, statusCode);
    }

    SendHttpResponse(clientSocket, statusCode, body, contentType, extraHeaders);
}

void HandleClientAndClose(SOCKET clientSocket, std::shared_ptr<std::atomic<bool>> runFlag,
    std::shared_ptr<std::atomic<bool>> done)
{
    try {
        HandleClient(clientSocket, runFlag);
    } catch (const std::exception& error) {
        Diagnostics::Warn("Test server request failed: %s", error.what());
    }
    std::lock_guard<std::mutex> lock(g_clientsMutex);
    closesocket(clientSocket);
    done->store(true, std::memory_order_release);
}

void ServerLoop(SOCKET listenSocket, std::shared_ptr<std::atomic<bool>> runFlag, uint16_t port)
{
    Diagnostics::Info("UNDMA CN test server listening on %s:%u.", kBindAddress, port);
    while (runFlag && runFlag->load(std::memory_order_acquire)) {
        sockaddr_in clientAddress{};
        int clientAddressLen = sizeof(clientAddress);
        const SOCKET clientSocket = accept(
            listenSocket,
            reinterpret_cast<sockaddr*>(&clientAddress),
            &clientAddressLen);
        if (clientSocket == INVALID_SOCKET) {
            if (runFlag && runFlag->load(std::memory_order_acquire)) {
                Diagnostics::Warn("UNDMA CN test server accept failed: %d.", WSAGetLastError());
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            continue;
        }

        std::lock_guard<std::mutex> lock(g_clientsMutex);
        for (auto it = g_clients.begin(); it != g_clients.end();) {
            if (it->done->load(std::memory_order_acquire)) {
                it->thread.join();
                it = g_clients.erase(it);
            } else {
                ++it;
            }
        }
        if (!runFlag->load(std::memory_order_acquire)) {
            closesocket(clientSocket);
            break;
        }
        if (g_clients.size() >= kMaxClientWorkers) {
            // Accepted sockets have no request worker or large buffers yet.
            // Closing here bounds slow-header clients as well as image polls.
            closesocket(clientSocket);
            continue;
        }
        auto done = std::make_shared<std::atomic<bool>>(false);
        g_clients.push_back({clientSocket, done,
            std::thread(HandleClientAndClose, clientSocket, runFlag, done)});
    }
    Diagnostics::Info("UNDMA CN test server stopped.");
}

} // namespace

bool IsCompiledIn()
{
    return true;
}

bool Start(const Options& options)
{
    std::lock_guard<std::mutex> lock(g_lifecycleMutex);
    if (g_running.load(std::memory_order_acquire)) {
        const uint16_t currentPort = g_port.load(std::memory_order_acquire);
        const bool currentCors = g_allowWildcardCors.load(std::memory_order_acquire);
        if (options.port != currentPort || options.allowWildcardCors != currentCors) {
            Diagnostics::Warn("UNDMA CN test server already running on %s:%u; refused restart with different options.",
                kBindAddress,
                currentPort);
            return false;
        }
        return true;
    }

    if (options.port == 0) {
        Diagnostics::Error("UNDMA CN test server port 0 is not supported.");
        return false;
    }

    WSADATA wsaData{};
    const int startupResult = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (startupResult != 0) {
        Diagnostics::Error("UNDMA CN test server WSAStartup failed: %d.", startupResult);
        return false;
    }

    SOCKET listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET) {
        Diagnostics::Error("UNDMA CN test server socket failed: %d.", WSAGetLastError());
        WSACleanup();
        return false;
    }

    BOOL reuseAddress = TRUE;
    setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR,
        reinterpret_cast<const char*>(&reuseAddress), sizeof(reuseAddress));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(options.port);
    inet_pton(AF_INET, kBindAddress, &address.sin_addr);

    if (bind(listenSocket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
        Diagnostics::Error("UNDMA CN test server bind failed on %s:%u: %d.",
            kBindAddress,
            options.port,
            WSAGetLastError());
        closesocket(listenSocket);
        WSACleanup();
        return false;
    }

    if (listen(listenSocket, SOMAXCONN) == SOCKET_ERROR) {
        Diagnostics::Error("UNDMA CN test server listen failed: %d.", WSAGetLastError());
        closesocket(listenSocket);
        WSACleanup();
        return false;
    }

    g_port.store(options.port, std::memory_order_release);
    g_allowWildcardCors.store(options.allowWildcardCors, std::memory_order_release);
    ArmTestInputFromEnvironment(options.allowWildcardCors);
    g_listenSocket = listenSocket;
    g_runFlag = std::make_shared<std::atomic<bool>>(true);
    {
        std::lock_guard<std::mutex> historyLock(g_targetHistoryMutex);
        g_targetHistory.clear();
        g_targetHistorySequence = 0;
    }
    g_running.store(true, std::memory_order_release);
    g_targetHistoryThread = std::thread(TargetHistoryLoop, g_runFlag);
    g_serverThread = std::thread(ServerLoop, listenSocket, g_runFlag, options.port);
    return true;
}

void Stop()
{
    // Serialize restart with the entire drain, including the client workers.
    std::lock_guard<std::mutex> lifecycleLock(g_lifecycleMutex);
    std::thread threadToJoin;
    std::thread historyThreadToJoin;
    {
        if (!g_running.exchange(false, std::memory_order_acq_rel))
            return;

        DisarmTestInput();

        if (g_runFlag)
            g_runFlag->store(false, std::memory_order_release);

        if (g_listenSocket != INVALID_SOCKET) {
            shutdown(g_listenSocket, SD_BOTH);
            closesocket(g_listenSocket);
            g_listenSocket = INVALID_SOCKET;
        }

        if (g_serverThread.joinable())
            threadToJoin = std::move(g_serverThread);
        if (g_targetHistoryThread.joinable())
            historyThreadToJoin = std::move(g_targetHistoryThread);
        g_runFlag.reset();
        g_allowWildcardCors.store(false, std::memory_order_release);
    }

    if (threadToJoin.joinable())
        threadToJoin.join();
    if (historyThreadToJoin.joinable())
        historyThreadToJoin.join();
    std::vector<ClientWorker> clients;
    {
        std::lock_guard<std::mutex> lock(g_clientsMutex);
        for (const auto& client : g_clients)
            if (!client.done->load(std::memory_order_acquire))
                shutdown(client.socket, SD_BOTH);
        clients = std::move(g_clients);
    }
    for (auto& client : clients)
        if (client.thread.joinable())
            client.thread.join();
    WSACleanup();
}

bool IsRunning()
{
    return g_running.load(std::memory_order_acquire);
}

#ifdef UNLEASHED_SELF_TESTS
int RunLifecycleSelfTest()
{
    // Decode the exported BMP fields and compare row bytes against a known
    // two-row image; no capture device is opened by these boundary checks.
    {
        V2::Vision::Frame frame;
        frame.width = frame.height = 2;
        frame.pixels = {0,0,255,255, 0,255,0,255, 255,0,0,255, 255,255,255,255};
        std::string bmp;
        if (!EncodeVisionFrameBmp(frame, bmp) || bmp.size() != 70 || bmp.substr(0,2) != "BM") return 1;
        const auto u32 = [&](size_t at) {
            uint32_t value = 0;
            for (size_t i = 0; i < 4; ++i)
                value |= uint32_t(static_cast<unsigned char>(bmp[at + i])) << (i * 8);
            return value;
        };
        if (u32(2) != 70 || u32(10) != 54 || u32(14) != 40 || u32(18) != 2 ||
            u32(22) != static_cast<uint32_t>(-2) || bmp[26] != 1 || bmp[28] != 32 || u32(34) != 16) return 1;
        for (size_t i = 0; i < frame.pixels.size(); ++i)
            if (static_cast<unsigned char>(bmp[54 + i]) != frame.pixels[i]) return 1;
        frame.pixels.pop_back();
        if (EncodeVisionFrameBmp(frame, bmp) || !bmp.empty()) return 1;
        frame.width = 0;
        if (EncodeVisionFrameBmp(frame, bmp)) return 1;
        frame.width = frame.height = 8192;
        if (EncodeVisionFrameBmp(frame, bmp)) return 1;
        int statusCode = 0;
        std::string contentType, headers;
        (void)BuildVisionFrameResponse(statusCode, contentType, headers);
        if (statusCode != 503 || contentType != "application/json; charset=utf-8" || !headers.empty()) return 1;
        (void)BuildJsonForTarget(RequestTarget{"/api/vision/frame.bmp", {}, "POST"}, statusCode);
        if (statusCode != 405) return 1;
        std::printf("TestServer capture export: BMP layout, pixels, bounds, unavailable frame and method checks passed (no capture).\n");
    }
    // Exercise the HTTP method/authentication/bounds policy without scheduling
    // any output or opening DMA/serial devices. Valid cases are dry-runs only.
    {
        const std::string testToken(32, 'a');
        struct InputPolicyReset { ~InputPolicyReset() { DisarmTestInput(); } } reset;
        g_testInputToken = testToken;
        g_testInputArmed.store(true, std::memory_order_release);
        struct Case { const char* method; const char* query; int expected; };
        constexpr Case cases[] = {
            {"GET", "action=left-hold&duration_ms=1", 405},
            {"PUT", "action=left-hold&duration_ms=1", 405},
            {"POST", "action=left-hold&duration_ms=1&dry_run=1", 200},
            {"POST", "action=left-hold&duration_ms=3000&dry_run=1", 200},
            {"POST", "action=left-hold&duration_ms=0&dry_run=1", 400},
            {"POST", "action=left-hold&duration_ms=3001&dry_run=1", 400},
            {"POST", "action=left-hold&duration_ms=999999999999&dry_run=1", 400},
            {"POST", "action=left-hold&duration_ms=1.5&dry_run=1", 400},
            {"POST", "action=left-hold&duration_ms=1&dry_run=yes", 400},
            {"POST", "action=mouse-hold&button=0&duration_ms=1&dry_run=1", 200},
            {"POST", "action=mouse-hold&button=3&duration_ms=3000&dry_run=1", 200},
            {"POST", "action=mouse-hold&button=4&duration_ms=3000&dry_run=1", 200},
            {"POST", "action=mouse-hold&button=1&duration_ms=1&dry_run=1", 400},
            {"POST", "action=mouse-hold&button=2&duration_ms=1&dry_run=1", 400},
            {"POST", "action=mouse-hold&button=-1&duration_ms=1&dry_run=1", 400},
            {"POST", "action=mouse-hold&button=5&duration_ms=1&dry_run=1", 400},
            {"POST", "action=mouse-hold&duration_ms=1&dry_run=1", 400},
            {"POST", "action=mouse-hold&button=3.0&duration_ms=1&dry_run=1", 400},
            {"POST", "action=mouse-hold&button=3&duration_ms=0&dry_run=1", 400},
            {"POST", "action=mouse-hold&button=4&duration_ms=3001&dry_run=1", 400},
            {"POST", "action=move&dx=-100&dy=100&dry_run=1", 200},
            {"POST", "action=move&dx=101&dy=0&dry_run=1", 400},
            {"POST", "action=move&dx=0&dry_run=1", 400},
            {"POST", "action=release&dry_run=1", 200},
            {"POST", "action=unknown&dry_run=1", 400},
        };
        for (const auto& item : cases) {
            const auto parsed = ParseRequestTarget(std::string(item.method) +
                " /api/test-input?token=" + testToken + "&" + item.query + " HTTP/1.1\r\n\r\n");
            int statusCode = 0;
            if (!parsed) return 1;
            (void)BuildJsonForTarget(*parsed, statusCode);
            if (statusCode != item.expected || g_testInputOwnerUsed) return 1;
        }
        int statusCode = 0;
        RequestTarget request{"/api/test-input", {{"action", "release"}, {"dry_run", "1"}}, "POST"};
        (void)BuildJsonForTarget(request, statusCode);
        if (statusCode != 403) return 1;
        request.query["token"] = "wrong";
        (void)BuildJsonForTarget(request, statusCode);
        if (statusCode != 403) return 1;
        request.query["token"] = testToken;
        g_testInputArmed.store(false, std::memory_order_release);
        (void)BuildJsonForTarget(request, statusCode);
        if (statusCode != 403) return 1;
        (void)BuildJsonForTarget(RequestTarget{"/api/health", {}, "POST"}, statusCode);
        if (statusCode != 405) return 1;
        std::printf("TestServer bounded input policy: 29 checks passed (no device output).\n");
    }
    // Legacy environment toggles must not misreport the fixed production policy.
    const auto profileBefore = OW::offset::ActiveProfile();
    for (const char* flag : {"0", "1"}) {
        for (const char* name : {"UN_DMA_ENTITY_PIPELINE_V2", "UN_DMA_SCAN_LATEST_WINS",
                "UN_DMA_COLD_TOPOLOGY_SCAN", "UN_DMA_STEADY_ENTITY_SCHEDULER"})
            SetEnvironmentVariableA(name, flag);
        for (const auto& profile : V2::Profiles::profiles) {
            OW::offset::SetActiveProfile(profile.runtime);
            const auto json = BuildDiagnosticsJson();
            for (const char* expected : {"\"entity_pipeline_v2_enabled\":true", "\"scan_latest_wins_enabled\":true",
                    "\"cold_topology_scan_enabled\":true", "\"steady_entity_scheduler_enabled\":true",
                    "\"viewmatrix_effective_poll_period_us\":3333", "\"acquisition_target_hz\":300",
                    "\"serialized_priority_mode\":", "\"dual_thread_split_active\":",
                    "\"phase3\":{", "\"hot_wait_us\":{", "\"cold_quantum_us\":{",
                    "\"cold_max_wait_ms\":", "\"ray_max_wait_ms\":",
                    "\"cold_queue_depth\":", "\"handoff_read_us_p99\":",
                    "\"hot_deadline_miss_pct\":", "\"stale_epoch_drops\":"}) {
                if (json.find(expected) == std::string::npos) {
                    std::fprintf(stderr, "Missing effective diagnostic: %s\n", expected);
                    return 1;
                }
            }
        }
    }
    OW::offset::SetActiveProfile(profileBefore);
    // This test only uses local sockets and empty snapshots; it never starts DMA.
    for (const char* path : { "/api/world-offset-probe", "/api/world-matrix-sweep" }) {
        int statusCode = 0;
        (void)BuildJsonForTarget(RequestTarget{path, {}}, statusCode);
        if (statusCode != 404)
            return 1;
    }
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return 1;
    SOCKET probe = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    inet_pton(AF_INET, kBindAddress, &address.sin_addr);
    int addressSize = sizeof(address);
    const bool portReady = probe != INVALID_SOCKET &&
        bind(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
        getsockname(probe, reinterpret_cast<sockaddr*>(&address), &addressSize) == 0;
    if (probe != INVALID_SOCKET)
        closesocket(probe);
    bool ok = portReady;
    Options options{};
    options.port = ntohs(address.sin_port);
    for (int cycle = 0; ok && cycle < 3; ++cycle) {
        ok = Start(options);
        SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        const bool connected = ok && client != INVALID_SOCKET &&
            connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
        ok = connected;
        if (connected) {
            const std::string partial = "GET /api/health HTTP/1.1\r\n";
            ok = SendAll(client, partial);
            bool accepted = false;
            for (int attempt = 0; attempt < 100 && !accepted; ++attempt) {
                {
                    std::lock_guard<std::mutex> lock(g_clientsMutex);
                    accepted = !g_clients.empty();
                }
                if (!accepted)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            ok = ok && accepted;
        }
        Stop();
        if (client != INVALID_SOCKET)
            closesocket(client);
        {
            std::lock_guard<std::mutex> lock(g_clientsMutex);
            ok = ok && g_clients.empty() && !g_serverThread.joinable() &&
                !g_targetHistoryThread.joinable() && !IsRunning();
        }
    }
    // A complete request after repeated stops proves the restarted server works.
    if (ok) {
        ok = Start(options);
        SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        const bool connected = ok && client != INVALID_SOCKET &&
            connect(client, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
        ok = connected;
        if (connected) {
            DWORD timeout = 2000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            ok = SendAll(client, "GET /api/health HTTP/1.1\r\nHost: localhost\r\n\r\n");
            char response[256]{};
            const int received = recv(client, response, sizeof(response), 0);
            ok = ok && received > 0 &&
                std::string(response, static_cast<size_t>(std::max(received, 0))).find("HTTP/1.1 200 OK") == 0;
        }
        if (client != INVALID_SOCKET)
            closesocket(client);
    }
    Stop();
    WSACleanup();
    std::printf("Test server lifecycle selftest: %s\n", ok ? "passed" : "failed");
    return ok ? 0 : 1;
}
#endif

} // namespace TestServer

#else

#include "Utils/Diagnostics.hpp"

namespace TestServer {

bool IsCompiledIn()
{
    return false;
}

bool Start(const Options&)
{
    Diagnostics::Error("UNDMA CN test server was not compiled in. Reconfigure with UNLEASHED_TEST_SERVER=ON.");
    return false;
}

void Stop()
{
}

bool IsRunning()
{
    return false;
}

#ifdef UNLEASHED_SELF_TESTS
int RunLifecycleSelfTest()
{
    return 1;
}
#endif

} // namespace TestServer

#endif
