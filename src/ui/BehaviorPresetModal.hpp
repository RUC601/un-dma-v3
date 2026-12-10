#pragma once

#include <cstdint>

#include "Game/BehaviorPreset.hpp"

namespace UI {

inline constexpr uint32_t kBehaviorMaskTracking        = 1u << static_cast<uint32_t>(OW::Remake::BehaviorKind::Tracking);
inline constexpr uint32_t kBehaviorMaskFlick           = 1u << static_cast<uint32_t>(OW::Remake::BehaviorKind::Flick);
inline constexpr uint32_t kBehaviorMaskFlick2nd        = 1u << static_cast<uint32_t>(OW::Remake::BehaviorKind::Flick2nd);
inline constexpr uint32_t kBehaviorMaskMagneticTrigger = 1u << static_cast<uint32_t>(OW::Remake::BehaviorKind::MagneticTrigger);
inline constexpr uint32_t kBehaviorMaskAll =
    kBehaviorMaskTracking | kBehaviorMaskFlick | kBehaviorMaskFlick2nd | kBehaviorMaskMagneticTrigger;

// Integrated Behavior Preset inline selector + split-pane workbench modal.
// Shared directly across Aim, Skill, and Sequence pages.
// All speed/firePolicy/motion parameters live strictly inside BehaviorPreset.
// Returns true when `ref` was modified or when changes were saved to the referenced preset.
bool UIBehaviorPresetSelectorAndModal(
    const char* id,
    OW::Remake::BehaviorPresetRef& ref,
    uint32_t allowedBehaviorsMask = kBehaviorMaskAll);

} // namespace UI
