#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#define _SILENCE_CXX17_ITERATOR_BASE_CLASS_DEPRECATION_WARNING
#endif

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "Game/HeroSettings.hpp"
#include "Game/HeroSkills.hpp"
#include "Game/Overwatch.hpp"
#include "Utils/Config.hpp"
#include "output/DeviceRegistry.hpp"
#include "output/settings/OutputProfilesJson.hpp"

// Minimal offline stubs so no DMA hardware or output backend is needed.
Memory::~Memory() {}
bool Memory::Read(uint64_t, void*, size_t) const { return false; }
namespace V2::Output {
int NormalizeLegacyDeviceId(int id) { return id < 0 ? 0 : id; }
}

namespace {

int g_failures = 0;

void Check(bool ok, const char* label) {
    if (!ok) {
        std::cerr << "[FAIL] " << label << "\n";
        ++g_failures;
    }
}

using Clock = std::chrono::steady_clock;
double ElapsedMs(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

std::string ReadFileBytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void PopulateHeavyHeroRoster() {
    using namespace OW::Config;
    const uint64_t heroes[] = {
        OW::eHero::HERO_ANA, OW::eHero::HERO_ASHE, OW::eHero::HERO_BAPTISTE,
        OW::eHero::HERO_BASTION, OW::eHero::HERO_BRIGITTE, OW::eHero::HERO_CASSIDY,
        OW::eHero::HERO_DVA, OW::eHero::HERO_DOOMFIST, OW::eHero::HERO_ECHO,
        OW::eHero::HERO_GENJI, OW::eHero::HERO_HANJO, OW::eHero::HERO_HAZARD,
        OW::eHero::HERO_ILLARI, OW::eHero::HERO_JUNKERQUEEN, OW::eHero::HERO_JUNKRAT,
        OW::eHero::HERO_JUNO, OW::eHero::HERO_KIRIKO, OW::eHero::HERO_LIFEWEAVER,
        OW::eHero::HERO_LUCIO, OW::eHero::HERO_MAUGA, OW::eHero::HERO_MEI,
        OW::eHero::HERO_MERCY, OW::eHero::HERO_MOIRA, OW::eHero::HERO_ORISA,
        OW::eHero::HERO_PHARAH, OW::eHero::HERO_RAMATTRA, OW::eHero::HERO_REAPER,
        OW::eHero::HERO_REINHARDT, OW::eHero::HERO_ROADHOG, OW::eHero::HERO_SIGMA,
        OW::eHero::HERO_SOJOURN, OW::eHero::HERO_SOLDIER76, OW::eHero::HERO_SOMBRA,
        OW::eHero::HERO_SYMMETRA, OW::eHero::HERO_TORBJORN, OW::eHero::HERO_TRACER,
        OW::eHero::HERO_VENTURE, OW::eHero::HERO_WIDOWMAKER, OW::eHero::HERO_WINSTON,
        OW::eHero::HERO_WRECKINGBALL, OW::eHero::HERO_ZARYA, OW::eHero::HERO_ZENYATTA
    };
    for (uint64_t heroId : heroes) {
        for (int slot = 0; slot < 4; ++slot) {
            HeroPreset p{};
            p.fov = 5.0f + static_cast<float>(slot);
            p.smooth = 18.0f + static_cast<float>(slot);
            p.hitbox = 80.0f;
            SetHeroAimPreset(heroId, slot, p);
            SetHeroTriggerPreset(heroId, slot, p);
        }
        HeroSkillSettings skill{};
        skill.enabled = true;
        skill.drawSkillFov = true;
        skill.tracking.fov = 7.5f;
        SetHeroSkillSettings(heroId, "test-skill", skill);
    }
}

bool WaitForAsyncCompletion(OW::Config::AsyncPersistenceCompletion& out, int timeoutMs = 5000) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        if (OW::Config::ConsumeAsyncPersistenceCompletion(out))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

} // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path tempDir = fs::temp_directory_path() /
        ("undma_v3_cfg_stall_test_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tempDir, ec);
    fs::create_directories(tempDir, ec);

    const std::string cfgPath = (tempDir / "config.ini").string();
    const std::string heroPath = OW::Config::HeroConfigPath(cfgPath);

    PopulateHeavyHeroRoster();

    // 1. Baseline SaveAllConfig & verify large hero JSON is produced.
    Check(OW::Config::SaveAllConfig(cfgPath), "baseline SaveAllConfig succeeds");
    const std::string baselineIni = ReadFileBytes(cfgPath);
    const std::string baselineHero = ReadFileBytes(heroPath);
    Check(!baselineIni.empty(), "baseline config.ini written");
    Check(baselineHero.size() > 500000, "baseline config.heroes.json is substantial (>500KB)");

    // 2. Async auto-save poll returns immediately (<5ms) and respects 4s debounce.
    Check(OW::Config::PollAutoSave(cfgPath, 1000, false) == OW::Config::AutoSaveResult::Idle,
          "initial sync PollAutoSave is Idle");
    {
        OW::Config::ScopedConfigEdit edit;
        OW::Config::View_Fov() = 11.5f;
    }
    {
        const auto t0 = Clock::now();
        OW::Config::RequestAsyncAutoSavePoll(cfgPath, 2000);
        const double enqueueMs = ElapsedMs(t0, Clock::now());
        Check(enqueueMs < 5.0, "RequestAsyncAutoSavePoll returns non-blocking (<5ms)");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    {
        OW::Config::AsyncPersistenceCompletion comp;
        Check(!OW::Config::ConsumeAsyncPersistenceCompletion(comp),
              "debounce window (<4000ms) does not emit completion");
    }
    {
        const auto t0 = Clock::now();
        OW::Config::RequestAsyncAutoSavePoll(cfgPath, 6500);
        const double enqueueMs = ElapsedMs(t0, Clock::now());
        Check(enqueueMs < 5.0, "due RequestAsyncAutoSavePoll returns non-blocking (<5ms)");
    }
    {
        OW::Config::AsyncPersistenceCompletion comp;
        const bool got = WaitForAsyncCompletion(comp, 5000);
        Check(got && comp.result == OW::Config::AutoSaveResult::Saved && !comp.isManual,
              "async auto-save completes with Saved and isManual=false");
        Check(ReadFileBytes(cfgPath) != baselineIni,
              "async auto-save persisted updated config.ini");
    }

    // 3. Async manual SaveAllConfig returns immediately (<5ms) and emits isManual=true.
    {
        OW::Config::ScopedConfigEdit edit;
        OW::Config::View_Fov() = 14.25f;
    }
    {
        const auto t0 = Clock::now();
        OW::Config::RequestAsyncSaveAllConfig(cfgPath);
        const double enqueueMs = ElapsedMs(t0, Clock::now());
        Check(enqueueMs < 5.0, "RequestAsyncSaveAllConfig returns non-blocking (<5ms)");
    }
    {
        OW::Config::AsyncPersistenceCompletion comp;
        const bool got = WaitForAsyncCompletion(comp, 5000);
        Check(got && comp.result == OW::Config::AutoSaveResult::Saved && comp.isManual && comp.error.empty(),
              "async manual save completes with Saved and isManual=true");
    }

    // 4. Error propagation on read-only hero sidecar preserves file and reports error text.
    const std::string beforeReadOnlyHero = ReadFileBytes(heroPath);
    Check(SetFileAttributesA(heroPath.c_str(), FILE_ATTRIBUTE_READONLY) != 0,
          "mark hero sidecar read-only");
    {
        OW::Config::RequestAsyncSaveAllConfig(cfgPath);
        OW::Config::AsyncPersistenceCompletion comp;
        const bool got = WaitForAsyncCompletion(comp, 5000);
        Check(got && comp.result == OW::Config::AutoSaveResult::Failed && comp.isManual && !comp.error.empty(),
              "async manual save reports Failed with non-empty error on read-only file");
        Check(ReadFileBytes(heroPath) == beforeReadOnlyHero,
              "failed save preserves read-only hero sidecar");
    }
    Check(SetFileAttributesA(heroPath.c_str(), FILE_ATTRIBUTE_NORMAL) != 0,
          "restore hero sidecar attributes");

    // 5. Concurrent stall regression: heavy SaveAllConfig + SaveConfigForHero must NOT block
    //    Canvas readers (ScopedConfigRead + TryGetHeroAimSlot + GetHeroSkillSettings) or
    //    Menu editors (ScopedConfigEdit) behind Config::mutex.
    std::atomic<bool> stopReaders{false};
    std::atomic<double> maxCanvasReadMs{0.0};
    std::atomic<double> maxMenuEditMs{0.0};
    std::atomic<uint64_t> canvasIters{0};
    std::atomic<uint64_t> menuIters{0};
    std::atomic<bool> skillReadOk{true};

    std::thread canvasReader([&]() {
        while (!stopReaders.load(std::memory_order_acquire)) {
            const auto t0 = Clock::now();
            OW::Config::ScopedConfigRead readScope;
            OW::Config::HeroSlotPreset slot{};
            (void)OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_ZARYA, 0, slot);
            const auto skill = OW::Config::GetHeroSkillSettings(OW::eHero::HERO_ZARYA, "test-skill");
            if (!skill.enabled || !skill.drawSkillFov)
                skillReadOk.store(false, std::memory_order_release);
            const double dt = ElapsedMs(t0, Clock::now());
            double prev = maxCanvasReadMs.load(std::memory_order_relaxed);
            while (dt > prev && !maxCanvasReadMs.compare_exchange_weak(prev, dt)) {}
            canvasIters.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });

    std::thread menuEditor([&]() {
        float v = 9.0f;
        while (!stopReaders.load(std::memory_order_acquire)) {
            const auto t0 = Clock::now();
            {
                OW::Config::ScopedConfigEdit editScope;
                OW::Config::View_Fov2() = v;
            }
            const double dt = ElapsedMs(t0, Clock::now());
            double prev = maxMenuEditMs.load(std::memory_order_relaxed);
            while (dt > prev && !maxMenuEditMs.compare_exchange_weak(prev, dt)) {}
            menuIters.fetch_add(1, std::memory_order_relaxed);
            v = (v > 20.0f) ? 9.0f : (v + 0.1f);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    double totalSaveMs = 0.0;
    for (int i = 0; i < 4; ++i) {
        const auto s0 = Clock::now();
        Check(OW::Config::SaveConfigForHero(cfgPath, OW::eHero::HERO_HAZARD, 0),
              "concurrent SaveConfigForHero succeeds");
        Check(OW::Config::SaveAllConfig(cfgPath),
              "concurrent SaveAllConfig succeeds");
        totalSaveMs += ElapsedMs(s0, Clock::now());
    }

    stopReaders.store(true, std::memory_order_release);
    canvasReader.join();
    menuEditor.join();

    std::cout << "Concurrent persistence stats: totalSaveMs=" << totalSaveMs
              << " canvasIters=" << canvasIters.load()
              << " maxCanvasReadMs=" << maxCanvasReadMs.load()
              << " menuIters=" << menuIters.load()
              << " maxMenuEditMs=" << maxMenuEditMs.load() << "\n";

    Check(skillReadOk.load(), "lock-free GetHeroSkillSettings reads consistent values under concurrent save");
    Check(canvasIters.load() > 100, "canvas reader made rapid progress during disk saves");
    Check(menuIters.load() > 10, "menu editor made progress during disk saves");
    // Before the fix, SaveConfigForHero/SaveAllConfig held Config::mutex across 50-150ms disk I/O.
    // Give generous headroom for Windows scheduler jitter while still catching any lock-held-across-IO regression.
    Check(maxCanvasReadMs.load() < 25.0, "canvas ScopedConfigRead + GetHeroSkillSettings not stalled by disk I/O (<25ms)");
    Check(maxMenuEditMs.load() < 35.0, "menu ScopedConfigEdit not stalled by disk I/O (<35ms)");

    // 6. FlushAndShutdownAsyncPersistence catches final pending edit without waiting 4s,
    //    and returns Idle when already clean.
    {
        OW::Config::ScopedConfigEdit edit;
        OW::Config::View_Fov() = 19.75f;
    }
    const auto flush1 = OW::Config::FlushAndShutdownAsyncPersistence(cfgPath, 20000);
    Check(flush1 == OW::Config::AutoSaveResult::Saved,
          "FlushAndShutdownAsyncPersistence flushes pending edit immediately");
    const auto flush2 = OW::Config::FlushAndShutdownAsyncPersistence(cfgPath, 20001);
    Check(flush2 == OW::Config::AutoSaveResult::Idle,
          "FlushAndShutdownAsyncPersistence returns Idle when clean");

    // 7. Verify round-trip reload of flushed value.
    {
        OW::Config::ScopedConfigEdit edit;
        OW::Config::View_Fov() = 3.0f;
    }
    Check(OW::Config::LoadConfig(cfgPath) == OW::Config::ConfigLoadResult::Loaded,
          "LoadConfig reloads flushed profile");
    {
        OW::Config::ScopedConfigRead readScope;
        Check(std::abs(OW::Config::View_Fov() - 19.75f) < 0.01f,
              "Reloaded Fov matches final flushed value (19.75)");
        const auto skill = OW::Config::GetHeroSkillSettings(OW::eHero::HERO_ZARYA, "test-skill");
        Check(skill.enabled && skill.drawSkillFov && std::abs(skill.tracking.fov - 7.5f) < 0.01f,
              "Reloaded heroSkillPresets accessible lock-free via ScopedConfigRead");
    }

    // 8. Reverted edit does not save; concurrent edit during async save is never lost.
    Check(OW::Config::PollAutoSave(cfgPath, 30000, false) == OW::Config::AutoSaveResult::Idle,
          "post-reload PollAutoSave starts Idle");
    {
        OW::Config::ScopedConfigEdit edit;
        OW::Config::View_Fov() = 23.0f;
    }
    Check(OW::Config::PollAutoSave(cfgPath, 31000, false) == OW::Config::AutoSaveResult::Idle,
          "edit observed without immediate save");
    {
        OW::Config::ScopedConfigEdit edit;
        OW::Config::View_Fov() = 19.75f;
    }
    Check(OW::Config::PollAutoSave(cfgPath, 32000, false) == OW::Config::AutoSaveResult::Idle,
          "revert observed");
    Check(OW::Config::PollAutoSave(cfgPath, 37000, false) == OW::Config::AutoSaveResult::Idle,
          "reverted edit does not trigger auto-save");

    // Trigger an async save and immediately mutate overlayFrameLimit (INI) + Zarya preset (JSON)
    // while disk I/O is in flight; verify both later edits are still detected and flushed.
    {
        std::lock_guard<std::mutex> lock(OW::Config::mutex);
        OW::Config::overlayFrameLimit = 144;
    }
    OW::Config::RequestAsyncSaveAllConfig(cfgPath);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    {
        std::lock_guard<std::mutex> lock(OW::Config::mutex);
        OW::Config::overlayFrameLimit = 240;
    }
    {
        OW::Config::HeroPreset p = OW::Config::GetHeroAimPresetOrDefault(OW::eHero::HERO_ZARYA, 0);
        p.fov = 27.5f;
        OW::Config::SetHeroAimPreset(OW::eHero::HERO_ZARYA, 0, p);
    }
    {
        OW::Config::AsyncPersistenceCompletion comp;
        Check(WaitForAsyncCompletion(comp, 5000) && comp.result == OW::Config::AutoSaveResult::Saved,
              "in-flight async save completes");
    }
    const auto postConcurrentFlush = OW::Config::FlushAndShutdownAsyncPersistence(cfgPath, 40000);
    Check(postConcurrentFlush == OW::Config::AutoSaveResult::Saved ||
          postConcurrentFlush == OW::Config::AutoSaveResult::Idle,
          "post-concurrent flush succeeds without error");
    {
        std::lock_guard<std::mutex> lock(OW::Config::mutex);
        OW::Config::overlayFrameLimit = 60;
    }
    {
        OW::Config::HeroPreset p = OW::Config::GetHeroAimPresetOrDefault(OW::eHero::HERO_ZARYA, 0);
        p.fov = 4.0f;
        OW::Config::SetHeroAimPreset(OW::eHero::HERO_ZARYA, 0, p);
    }
    Check(OW::Config::LoadConfig(cfgPath) == OW::Config::ConfigLoadResult::Loaded,
          "reload after concurrent edit succeeds");
    {
        OW::Config::ScopedConfigRead readScope;
        Check(OW::Config::overlayFrameLimit == 240,
              "concurrent INI edit during async save is preserved on disk (240)");
        OW::Config::HeroSlotPreset zaryaSlot{};
        Check(OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_ZARYA, 0, zaryaSlot) &&
              std::abs(zaryaSlot.preset.fov - 27.5f) < 0.01f,
              "concurrent hero JSON edit during async save is preserved on disk (27.5)");
    }

    // 9. Profile switch clobber protection: queued/in-flight async save or auto-save poll targeting
    //    Profile A must NEVER overwrite Profile A with Profile B's settings after LoadConfig(profileB).
    {
        const std::string profA = (tempDir / "profile_a.ini").string();
        const std::string profB = (tempDir / "profile_b.ini").string();

        {
            std::lock_guard<std::mutex> lock(OW::Config::mutex);
            OW::Config::overlayFrameLimit = 100;
        }
        {
            OW::Config::HeroPreset p = OW::Config::GetHeroAimPresetOrDefault(OW::eHero::HERO_ZARYA, 0);
            p.fov = 11.0f;
            OW::Config::SetHeroAimPreset(OW::eHero::HERO_ZARYA, 0, p);
        }
        Check(OW::Config::SaveAllConfig(profA), "save profile A baseline");

        {
            std::lock_guard<std::mutex> lock(OW::Config::mutex);
            OW::Config::overlayFrameLimit = 222;
        }
        {
            OW::Config::HeroPreset p = OW::Config::GetHeroAimPresetOrDefault(OW::eHero::HERO_ZARYA, 0);
            p.fov = 22.0f;
            OW::Config::SetHeroAimPreset(OW::eHero::HERO_ZARYA, 0, p);
        }
        Check(OW::Config::SaveAllConfig(profB), "save profile B baseline");

        Check(OW::Config::LoadConfig(profA) == OW::Config::ConfigLoadResult::Loaded,
              "load profile A before switch race");
        OW::Config::RequestAsyncSaveAllConfig(profA);
        OW::Config::RequestAsyncAutoSavePoll(profA, 50000);
        Check(OW::Config::LoadConfig(profB) == OW::Config::ConfigLoadResult::Loaded,
              "switch to profile B immediately after queueing profile A async jobs");
        (void)OW::Config::FlushAndShutdownAsyncPersistence(profB, 55000);

        Check(OW::Config::LoadConfig(profA) == OW::Config::ConfigLoadResult::Loaded,
              "reload profile A after switch race");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::overlayFrameLimit == 100,
                  "profile A INI not clobbered by profile B (overlayFrameLimit==100)");
            OW::Config::HeroSlotPreset zaryaSlot{};
            Check(OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_ZARYA, 0, zaryaSlot) &&
                  std::abs(zaryaSlot.preset.fov - 11.0f) < 0.01f,
                  "profile A hero JSON not clobbered by profile B (Zarya fov==11.0)");
        }
    }

    // 10. Revert-during-async-SaveAll debounce protection: reverting an edit while SaveAllConfig
    //     is in flight must start a fresh 4s debounce window instead of saving immediately on stale changedMs.
    {
        Check(OW::Config::LoadConfig(cfgPath) == OW::Config::ConfigLoadResult::Loaded,
              "reload cfgPath before revert-during-SaveAll test");
        const int baselineLimit = OW::Config::overlayFrameLimit;
        {
            std::lock_guard<std::mutex> lock(OW::Config::mutex);
            OW::Config::overlayFrameLimit = (baselineLimit == 144) ? 165 : 144;
        }
        OW::Config::RequestAsyncSaveAllConfig(cfgPath);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        {
            std::lock_guard<std::mutex> lock(OW::Config::mutex);
            OW::Config::overlayFrameLimit = baselineLimit;
        }
        OW::Config::AsyncPersistenceCompletion comp;
        Check(WaitForAsyncCompletion(comp, 5000) && comp.result == OW::Config::AutoSaveResult::Saved,
              "revert-during-SaveAll async save completes");
        Check(OW::Config::PollAutoSave(cfgPath, 60000, false) == OW::Config::AutoSaveResult::Idle,
              "first PollAutoSave after revert-during-SaveAll observes change without immediate save");
        Check(OW::Config::PollAutoSave(cfgPath, 63999, false) == OW::Config::AutoSaveResult::Idle,
              "revert-during-SaveAll respects full 4000ms debounce window");
        Check(OW::Config::PollAutoSave(cfgPath, 64000, false) == OW::Config::AutoSaveResult::Saved,
              "revert-during-SaveAll saves once 4000ms debounce elapses");
    }

    // 11. Concurrent StopAndJoin / FlushAndShutdownAsyncPersistence vs RequestAsyncAutoSavePoll
    //     must never deadlock or spawn duplicate workers.
    {
        std::atomic<bool> stopSpam{false};
        std::thread spammer([&]() {
            uint64_t ts = 70000;
            while (!stopSpam.load(std::memory_order_acquire)) {
                OW::Config::RequestAsyncAutoSavePoll(cfgPath, ts++);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        for (int i = 0; i < 6; ++i) {
            const auto res = OW::Config::FlushAndShutdownAsyncPersistence(cfgPath, 80000 + i);
            Check(res == OW::Config::AutoSaveResult::Idle || res == OW::Config::AutoSaveResult::Saved,
                  "concurrent FlushAndShutdownAsyncPersistence completes cleanly");
        }
        stopSpam.store(true, std::memory_order_release);
        spammer.join();
    }

    // 12. Dynamic FOV presets (curve id=1 + worldDiameterM=3.75m id=5) and hero slot bindings
    //     persist cleanly across SaveAllConfig -> clear -> LoadConfig, and invalid/empty preset
    //     references coerce safely back to Fixed mode without corrupting state.
    {
        const std::string dynCfgPath = (tempDir / "dynamic_fov_roundtrip.ini").string();
        {
            OW::Config::ScopedConfigEdit edit;
            OW::Config::DynamicFovPreset curve{};
            curve.id = 1;
            curve.name = "ssz dynamic fov";
            curve.smooth = true;
            curve.worldDiameterM = 0.0f;
            curve.pointCount = 5;
            curve.points[0] = { 0.0f, 180.0f };
            curve.points[1] = { 5.0588f, 112.0f };
            curve.points[2] = { 10.0f, 30.0f };
            curve.points[3] = { 20.0f, 8.0f };
            curve.points[4] = { 30.0f, 5.0f };

            OW::Config::DynamicFovPreset fiveWidths{};
            fiveWidths.id = 5;
            fiveWidths.name = "ssz five body widths";
            fiveWidths.smooth = true;
            fiveWidths.worldDiameterM = 3.75f;
            fiveWidths.pointCount = 5;
            fiveWidths.points[0] = { 0.0f, 90.0f };
            fiveWidths.points[1] = { 5.0f, 90.0f };
            fiveWidths.points[2] = { 10.0f, 90.0f };
            fiveWidths.points[3] = { 30.0f, 90.0f };
            fiveWidths.points[4] = { 500.0f, 90.0f };

            OW::Config::View_dynamicFovPresets() = { curve, fiveWidths };
            OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
            OW::Config::View_aimbotDynamicFovPresetId() = 1;
        }
        {
            OW::Config::HeroPreset sysPreset = OW::Config::GetSystemHeroPreset();
            sysPreset.fovMode = OW::Config::kFovModeDynamicPreset;
            sysPreset.dynamicFovPresetId = 1;
            OW::Config::SetSystemAimPreset(sysPreset);

            OW::Config::HeroPreset cassidy = OW::Config::GetHeroAimPresetOrDefault(OW::eHero::HERO_CASSIDY, 0);
            cassidy.fovMode = OW::Config::kFovModeDynamicPreset;
            cassidy.dynamicFovPresetId = 5;
            OW::Config::SetHeroAimPreset(OW::eHero::HERO_CASSIDY, 0, cassidy);

            OW::Config::HeroPreset ana = OW::Config::GetHeroAimPresetOrDefault(OW::eHero::HERO_ANA, 0);
            ana.fovMode = OW::Config::kFovModeDynamicPreset;
            ana.dynamicFovPresetId = 1;
            OW::Config::SetHeroAimPreset(OW::eHero::HERO_ANA, 0, ana);
        }
        Check(OW::Config::SaveAllConfig(dynCfgPath), "Dynamic FOV SaveAllConfig succeeds");

        {
            OW::Config::ScopedConfigEdit edit;
            OW::Config::View_dynamicFovPresets().clear();
            OW::Config::View_aimbotFovMode() = OW::Config::kFovModeFixed;
            OW::Config::View_aimbotDynamicFovPresetId() = -1;
        }
        Check(OW::Config::LoadConfig(dynCfgPath) == OW::Config::ConfigLoadResult::Loaded,
              "Dynamic FOV LoadConfig succeeds");
        {
            OW::Config::ScopedConfigRead readScope;
            const auto& presets = OW::Config::Read_dynamicFovPresets();
            Check(presets.size() == 2, "Reloaded dynamicFovPresets has 2 entries");
            const auto* p1 = OW::Config::FindDynamicFovPreset(1);
            const auto* p5 = OW::Config::FindDynamicFovPreset(5);
            Check(p1 != nullptr && p1->name == "ssz dynamic fov" && std::abs(p1->worldDiameterM) < 0.001f,
                  "Reloaded preset id=1 matches ssz dynamic fov");
            Check(p5 != nullptr && p5->name == "ssz five body widths" && std::abs(p5->worldDiameterM - 3.75f) < 0.001f,
                  "Reloaded preset id=5 matches ssz five body widths (3.75m)");
            Check(OW::Config::View_aimbotFovMode() == OW::Config::kFovModeDynamicPreset &&
                  OW::Config::View_aimbotDynamicFovPresetId() == 1,
                  "Reloaded active global FOV mode retains dynamic preset id=1");
            OW::Config::HeroSlotPreset cassidySlot{};
            OW::Config::HeroSlotPreset anaSlot{};
            Check(OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_CASSIDY, 0, cassidySlot) &&
                  cassidySlot.preset.fovMode == OW::Config::kFovModeDynamicPreset &&
                  cassidySlot.preset.dynamicFovPresetId == 5,
                  "Cassidy slot 0 retains dynamic preset id=5 after reload");
            Check(OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_ANA, 0, anaSlot) &&
                  anaSlot.preset.fovMode == OW::Config::kFovModeDynamicPreset &&
                  anaSlot.preset.dynamicFovPresetId == 1,
                  "Ana slot 0 retains dynamic preset id=1 after reload");
        }
        {
            const OW::Config::HeroPreset sysReloaded = OW::Config::GetSystemHeroPreset();
            Check(sysReloaded.fovMode == OW::Config::kFovModeDynamicPreset &&
                  sysReloaded.dynamicFovPresetId == 1,
                  "GetSystemHeroPreset retains dynamic preset id=1 after reload");
        }

        // Delete preset id=1 (matching DrawMiscDynamicFovPage Delete path) and verify
        // gSystemHeroFallback, active globals, Ana slot, and persisted globalDefaultsJson
        // all coerce back to Fixed (-1) while Cassidy's id=5 binding stays intact.
        {
            OW::Config::ScopedConfigEdit edit;
            auto& presets = OW::Config::View_dynamicFovPresets();
            presets.erase(
                std::remove_if(presets.begin(), presets.end(),
                               [](const OW::Config::DynamicFovPreset& p) { return p.id == 1; }),
                presets.end());
        }
        {
            const OW::Config::HeroPreset sysAfterDelete = OW::Config::GetSystemHeroPreset();
            Check(sysAfterDelete.fovMode == OW::Config::kFovModeFixed &&
                  sysAfterDelete.dynamicFovPresetId == -1,
                  "GetSystemHeroPreset coerces dangling deleted preset id=1 to Fixed (-1)");
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::View_aimbotFovMode() == OW::Config::kFovModeFixed &&
                  OW::Config::View_aimbotDynamicFovPresetId() == -1,
                  "Active aimbotFovMode coerces to Fixed (-1) after preset id=1 deletion");
            OW::Config::HeroSlotPreset cassidySlot{};
            OW::Config::HeroSlotPreset anaSlot{};
            Check(OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_ANA, 0, anaSlot) &&
                  anaSlot.preset.fovMode == OW::Config::kFovModeFixed &&
                  anaSlot.preset.dynamicFovPresetId == -1,
                  "Ana slot 0 coerces to Fixed (-1) after preset id=1 deletion");
            Check(OW::Config::TryGetHeroAimSlot(OW::eHero::HERO_CASSIDY, 0, cassidySlot) &&
                  cassidySlot.preset.fovMode == OW::Config::kFovModeDynamicPreset &&
                  cassidySlot.preset.dynamicFovPresetId == 5,
                  "Cassidy slot 0 keeps preset id=5 after preset id=1 deletion");
        }
        // Also verify ValidateAimCustomPresetsUnlocked coerces dangling aimbotFovMode=1/id=999
        // back to Fixed (0) during SaveAllConfig -> reload.
        {
            OW::Config::ScopedConfigEdit edit;
            OW::Config::View_aimbotFovMode() = OW::Config::kFovModeDynamicPreset;
            OW::Config::View_aimbotDynamicFovPresetId() = 999;
        }
        Check(OW::Config::SaveAllConfig(dynCfgPath), "SaveAllConfig after preset id=1 deletion succeeds");
        {
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::View_aimbotFovMode() == OW::Config::kFovModeFixed &&
                  OW::Config::View_aimbotDynamicFovPresetId() == -1,
                  "ValidateAimCustomPresetsUnlocked coerces dangling id=999 to Fixed (-1)");
        }
        Check(OW::Config::LoadConfig(dynCfgPath) == OW::Config::ConfigLoadResult::Loaded,
              "Reload after preset id=1 deletion succeeds");
        {
            const OW::Config::HeroPreset sysReloadedAfterDelete = OW::Config::GetSystemHeroPreset();
            Check(sysReloadedAfterDelete.fovMode == OW::Config::kFovModeFixed &&
                  sysReloadedAfterDelete.dynamicFovPresetId == -1,
                  "Persisted globalDefaultsJson reloads as Fixed (-1) after preset id=1 deletion");
            OW::Config::ScopedConfigRead readScope;
            Check(OW::Config::Read_dynamicFovPresets().size() == 1 &&
                  OW::Config::FindDynamicFovPreset(5) != nullptr,
                  "Only preset id=5 remains after deletion roundtrip");
        }
    }

    // Final clean shutdown before temp dir removal.
    (void)OW::Config::FlushAndShutdownAsyncPersistence(cfgPath, 90000);
    fs::remove_all(tempDir, ec);

    if (g_failures == 0) {
        std::cout << "PASS V3ConfigPersistenceStallSelfTest\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "FAIL V3ConfigPersistenceStallSelfTest (" << g_failures << " failures)\n";
    return EXIT_FAILURE;
}
