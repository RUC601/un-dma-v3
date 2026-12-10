#pragma once
#include "Smoothing.hpp"
#include "Features/aim/UnifiedAimExecutor.hpp"
#include "Game/AimHybridController.hpp"
#include <chrono>
#include <vector>

namespace OW {
namespace AimSmoothingDetail {

constexpr float kDefaultDeltaTime = OW::Remake::AimExecutorInstanceState::kDefaultDeltaTimeSec;
constexpr float kMinDeltaTime = OW::Remake::AimExecutorInstanceState::kMinDeltaTimeSec;
constexpr float kMaxDeltaTime = OW::Remake::AimExecutorInstanceState::kMaxDeltaTimeSec;

OW::Remake::AimExecutorInstanceState& GetAimExecutorState();
std::chrono::steady_clock::time_point& LastSmoothingTick();
float ComputeDeltaTime();

} // namespace AimSmoothingDetail
} // namespace OW
