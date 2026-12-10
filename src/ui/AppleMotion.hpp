#pragma once

#include <imgui.h>
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace UI::Apple {

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kTwoPi = 6.28318530717958647692f;
inline constexpr float kMaxSpringDt = 0.05f;          // Clamp huge hitch frames to 50ms
inline constexpr float kMaxSubstepDt = 1.0f / 240.0f; // Sub-step budget for stability across 60..2800 FPS

// ============================================================================
// Optical Typography Tracking Constants (Apple WWDC 2020 §15)
// Negative tracking tightens large display titles; body stays 0; captions open up.
// ============================================================================
inline constexpr float kTrackingDisplay = -0.45f; // 22px+ display / modal titles
inline constexpr float kTrackingSection = -0.15f; // 16px section / card headings
inline constexpr float kTrackingBody    =  0.00f; // 14-15px body text
inline constexpr float kTrackingCaption =  0.35f; // 12px captions, pills, uppercase labels

// ============================================================================
// Spring Parameters (Apple WWDC 2018 §3, §4, §5)
// Designer-friendly (dampingRatio, response) parameterization.
//   dampingRatio = 1.0 : critically damped, smooth settle, zero overshoot
//   dampingRatio < 1.0 : under-damped bounce (reserve for momentum/flick release)
//   response (seconds) : lower = snappier, not a fixed duration
// ============================================================================
struct SpringParams {
    float dampingRatio = 1.0f;
    float response = 0.32f;
};

inline constexpr SpringParams kSpringDefault     { 1.00f, 0.34f }; // Critically damped smooth UI settle
inline constexpr SpringParams kSpringSnappy      { 1.00f, 0.22f }; // Instant press/toggle/hover response
inline constexpr SpringParams kSpringPress       { 1.00f, 0.12f }; // Pointer-down tactile scale 0.97
inline constexpr SpringParams kSpringMomentum    { 0.80f, 0.32f }; // Slight physical bounce on flick/drag release
inline constexpr SpringParams kSpringDrawer      { 0.82f, 0.30f }; // Drawer / sheet release
inline constexpr SpringParams kSpringMove        { 1.00f, 0.40f }; // Reposition / layout shift (Apple shipped)
inline constexpr SpringParams kSpringReducedFade { 1.00f, 0.19f }; // Gentle ~190ms opacity/color cross-fade

// ============================================================================
// Runtime Accessibility & Motion Context (§14)
// Synced every frame by UI::Theme::Apply() from UI::Preferences::values.
// ============================================================================
struct AppleUiContext {
    bool reducedMotion = false;
    bool reducedTransparency = false;
    bool highContrast = false;
    bool isLightTheme = false;
    float uiScale = 1.0f;
    float themeTransitionProgress = 1.0f; // 0 -> 1 eased over ~220ms on theme switch
    float themeTransitionDuration = 0.22f;

    float EffectiveAlpha(float baseAlpha) const noexcept {
        const float clamped = (std::clamp)(baseAlpha, 0.0f, 1.0f);
        if (highContrast) return 1.0f;
        if (reducedTransparency) return (std::max)(clamped, 0.985f);
        return clamped;
    }

    float BorderThickness(float baseThickness = 1.0f) const noexcept {
        return highContrast ? (std::max)(1.5f, baseThickness) : baseThickness;
    }

    float ShadowAlphaScale() const noexcept {
        if (highContrast) return 0.25f;
        return isLightTheme ? 0.68f : 1.0f;
    }

    // Scalable spacing unit (rem-equivalent per §15)
    float Sp(float basePx) const noexcept {
        const float s = (std::isfinite(uiScale) && uiScale > 0.5f) ? uiScale : 1.0f;
        return basePx * s;
    }
};

inline AppleUiContext& Context() noexcept {
    static AppleUiContext g_ctx{};
    return g_ctx;
}

// ============================================================================
// Color & Geometry Helpers
// ============================================================================
inline ImVec4 LerpColor(const ImVec4& a, const ImVec4& b, float t) noexcept {
    const float k = (std::clamp)(t, 0.0f, 1.0f);
    return ImVec4(
        a.x + (b.x - a.x) * k,
        a.y + (b.y - a.y) * k,
        a.z + (b.z - a.z) * k,
        a.w + (b.w - a.w) * k);
}

inline ImU32 LerpColorU32(ImU32 a, ImU32 b, float t) noexcept {
    return ImGui::ColorConvertFloat4ToU32(
        LerpColor(ImGui::ColorConvertU32ToFloat4(a), ImGui::ColorConvertU32ToFloat4(b), t));
}

inline ImU32 WithAlpha(ImU32 col, float alphaScale) noexcept {
    ImVec4 c = ImGui::ColorConvertU32ToFloat4(col);
    c.w = (std::clamp)(c.w * alphaScale, 0.0f, 1.0f);
    return ImGui::ColorConvertFloat4ToU32(c);
}

inline ImU32 SetAlpha(ImU32 col, uint8_t alpha) noexcept {
    return (col & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT);
}

inline ImVec2 ScalePointFromAnchor(ImVec2 pt, ImVec2 anchor, float scale) noexcept {
    return ImVec2(anchor.x + (pt.x - anchor.x) * scale,
                  anchor.y + (pt.y - anchor.y) * scale);
}

inline void ScaleRectFromAnchor(ImVec2& minPt, ImVec2& maxPt, ImVec2 anchor, float scale) noexcept {
    minPt = ScalePointFromAnchor(minPt, anchor, scale);
    maxPt = ScalePointFromAnchor(maxPt, anchor, scale);
}

inline float ResolveFrameDt(float dt) noexcept {
    if (dt >= 0.0f && std::isfinite(dt))
        return (std::clamp)(dt, 0.0f, kMaxSpringDt);
    if (ImGui::GetCurrentContext() != nullptr) {
        const float ioDt = ImGui::GetIO().DeltaTime;
        if (std::isfinite(ioDt) && ioDt > 0.0f)
            return (std::clamp)(ioDt, 0.0f, kMaxSpringDt);
    }
    return 1.0f / 60.0f;
}

inline float SmoothExpFactor(float dt, float durationSec) noexcept {
    if (dt <= 0.0f) return 0.0f;
    if (durationSec <= 1e-4f) return 1.0f;
    // Reaches ~95% at durationSec (e^-3 ~= 0.0498)
    return 1.0f - std::exp(-3.0f * dt / durationSec);
}

// ============================================================================
// Interruptible 1D & 2D Spring Physics (§3, §4, §5)
// Exact analytical closed-form damped harmonic oscillator solution:
// - Frame-rate invariant from 1 FPS to 2800+ FPS (zero drift or blow-up)
// - Always animates from the live presentation value
// - Preserves continuous velocity across mid-flight target reversals
// ============================================================================
struct Spring1D {
    float value = 0.0f;
    float velocity = 0.0f;
    float target = 0.0f;
    bool initialized = false;

    void Snap(float v) noexcept {
        value = std::isfinite(v) ? v : 0.0f;
        target = value;
        velocity = 0.0f;
        initialized = true;
    }

    void SetTarget(float t) noexcept {
        if (!std::isfinite(t)) return;
        if (!initialized) {
            Snap(t);
            return;
        }
        target = t;
    }

    void SetVelocity(float v) noexcept {
        if (std::isfinite(v))
            velocity = v;
    }

    void AddVelocity(float dv) noexcept {
        if (std::isfinite(dv))
            velocity += dv;
    }

    // Apple §5 helper: converts normalized relative velocity into absolute velocity
    void SetRelativeVelocity(float relativeVel, float targetValue) noexcept {
        if (!std::isfinite(relativeVel) || !std::isfinite(targetValue)) return;
        velocity = relativeVel * (targetValue - value);
    }

    bool IsSettled(float posEps = 1e-4f, float velEps = 1e-3f) const noexcept {
        return initialized &&
               std::fabs(value - target) <= posEps &&
               std::fabs(velocity) <= velEps;
    }

    float Step(float targetValue, SpringParams params, float dt, float settleEps = 1e-4f) noexcept {
        if (!std::isfinite(targetValue))
            return value;
        if (!initialized) {
            Snap(targetValue);
            return value;
        }

        target = targetValue;
        const float h = (std::clamp)(std::isfinite(dt) ? dt : 0.0f, 0.0f, kMaxSpringDt);
        if (h <= 0.0f)
            return value;

        const float d0 = value - target;
        const float v0 = velocity;
        if (std::fabs(d0) <= settleEps && std::fabs(v0) <= settleEps * 10.0f) {
            value = target;
            velocity = 0.0f;
            return value;
        }

        // Exact closed-form analytical damped harmonic oscillator:
        // Unconditionally stable and frame-rate invariant across 1..2800+ FPS in a single step.
        const float response = (std::max)(params.response, 0.005f);
        const float zeta = (std::max)(params.dampingRatio, 0.05f);
        const float omega = kTwoPi / response;

        float dNext = 0.0f;
        float vNext = 0.0f;

        if (std::fabs(zeta - 1.0f) < 1e-4f) {
            // Critically damped (exact analytical)
            const float e = std::exp(-omega * h);
            const float c1 = d0;
            const float c2 = v0 + omega * d0;
            const float linear = c1 + c2 * h;
            dNext = linear * e;
            vNext = (c2 - omega * linear) * e;
        } else if (zeta < 1.0f) {
            // Under-damped (exact analytical)
            const float omegaD = omega * std::sqrt((std::max)(1e-6f, 1.0f - zeta * zeta));
            const float e = std::exp(-zeta * omega * h);
            const float c1 = d0;
            const float c2 = (v0 + zeta * omega * d0) / omegaD;
            const float angle = omegaD * h;
            const float s = std::sin(angle);
            const float co = std::cos(angle);
            dNext = e * (c1 * co + c2 * s);
            vNext = e * ((c2 * omegaD - zeta * omega * c1) * co -
                         (c1 * omegaD + zeta * omega * c2) * s);
        } else {
            // Over-damped (exact analytical)
            const float root = std::sqrt((std::max)(1e-6f, zeta * zeta - 1.0f));
            const float r1 = -omega * (zeta - root);
            const float r2 = -omega * (zeta + root);
            const float denom = r1 - r2;
            const float c2 = (std::fabs(denom) > 1e-6f) ? ((r1 * d0 - v0) / denom) : 0.0f;
            const float c1 = d0 - c2;
            const float e1 = std::exp(r1 * h);
            const float e2 = std::exp(r2 * h);
            dNext = c1 * e1 + c2 * e2;
            vNext = c1 * r1 * e1 + c2 * r2 * e2;
        }

        if (!std::isfinite(dNext) || !std::isfinite(vNext)) {
            value = target;
            velocity = 0.0f;
            return value;
        }
        value = target + dNext;
        velocity = vNext;

        if (std::fabs(value - target) <= settleEps && std::fabs(velocity) <= settleEps * 10.0f) {
            value = target;
            velocity = 0.0f;
        }
        return value;
    }

    int lastUsedFrame = 0;
};

// Independent X and Y springs per Apple WWDC 2018 §3
struct Spring2D {
    Spring1D x;
    Spring1D y;
    int lastUsedFrame = 0;

    void Snap(ImVec2 v) noexcept {
        x.Snap(v.x);
        y.Snap(v.y);
    }

    void SetVelocity(ImVec2 v) noexcept {
        x.SetVelocity(v.x);
        y.SetVelocity(v.y);
    }

    ImVec2 Value() const noexcept { return ImVec2(x.value, y.value); }
    ImVec2 Velocity() const noexcept { return ImVec2(x.velocity, y.velocity); }

    bool IsSettled(float posEps = 1e-4f, float velEps = 1e-3f) const noexcept {
        return x.IsSettled(posEps, velEps) && y.IsSettled(posEps, velEps);
    }

    ImVec2 Step(ImVec2 targetValue, SpringParams params, float dt, float settleEps = 1e-4f) noexcept {
        return ImVec2(
            x.Step(targetValue.x, params, dt, settleEps),
            y.Step(targetValue.y, params, dt, settleEps));
    }

    ImVec2 Step(ImVec2 targetValue, SpringParams paramsX, SpringParams paramsY, float dt, float settleEps = 1e-4f) noexcept {
        return ImVec2(
            x.Step(targetValue.x, paramsX, dt, settleEps),
            y.Step(targetValue.y, paramsY, dt, settleEps));
    }
};

struct ColorSpring {
    ImVec4 value{ 0.0f, 0.0f, 0.0f, 0.0f };
    bool initialized = false;
    bool settled = true;
    int lastUsedFrame = 0;

    void Snap(const ImVec4& c) noexcept {
        value = c;
        initialized = true;
        settled = true;
    }

    bool IsSettled() const noexcept {
        return !initialized || settled;
    }

    ImVec4 Step(const ImVec4& target, float dt, float durationSec = 0.18f) noexcept {
        if (!initialized) {
            Snap(target);
            return value;
        }
        constexpr float kEps = 1.0f / 512.0f;
        if (std::fabs(value.x - target.x) <= kEps &&
            std::fabs(value.y - target.y) <= kEps &&
            std::fabs(value.z - target.z) <= kEps &&
            std::fabs(value.w - target.w) <= kEps) {
            value = target;
            settled = true;
            return value;
        }
        const float k = SmoothExpFactor(ResolveFrameDt(dt), durationSec);
        value = LerpColor(value, target, k);
        if (std::fabs(value.x - target.x) <= kEps &&
            std::fabs(value.y - target.y) <= kEps &&
            std::fabs(value.z - target.z) <= kEps &&
            std::fabs(value.w - target.w) <= kEps) {
            value = target;
            settled = true;
        } else {
            settled = false;
        }
        return value;
    }

    ImU32 StepU32(ImU32 target, float dt, float durationSec = 0.18f) noexcept {
        return ImGui::ColorConvertFloat4ToU32(Step(ImGui::ColorConvertU32ToFloat4(target), dt, durationSec));
    }
};

// ============================================================================
// Keyed Spring Store (ImGuiID-indexed, Reduced-Motion Aware)
// ============================================================================
enum class MotionChannel : uint8_t {
    Spatial = 0, // Translation / slide / layout offset (collapsed in Reduced Motion)
    Scale   = 1, // Press / materialize scale (collapsed in Reduced Motion)
    Opacity = 2, // Cross-fade opacity (kept as smooth ~190ms fade in Reduced Motion)
    Color   = 3, // Tint / highlight cross-fade (kept smooth in Reduced Motion)
};

class AppleSpringStore {
public:
    void BeginFrame(int frameCount) {
        if (frameCount != currentFrame_) {
            activePrevFrame_ = activeThisFrame_;
            activeThisFrame_ = 0;
            currentFrame_ = frameCount;
        }
        // Periodically reclaim springs for long-closed transient widgets/popups
        if (frameCount - lastPruneFrame_ >= 300 &&
            (springs1D_.size() + springs2D_.size() + colors_.size()) > 256) {
            lastPruneFrame_ = frameCount;
            auto pruneMap = [frameCount](auto& map) {
                for (auto it = map.begin(); it != map.end(); ) {
                    if (frameCount - it->second.lastUsedFrame > 600) {
                        it = map.erase(it);
                    } else {
                        ++it;
                    }
                }
            };
            pruneMap(springs1D_);
            pruneMap(springs2D_);
            pruneMap(colors_);
        }
    }

    // Returns true if any 1D, 2D, or Color spring moved this frame or last frame.
    // Used by Overlay::Run() to keep menu frame pacing at full high-refresh rate while animating.
    bool IsAnySpringActive() const noexcept {
        return activeThisFrame_ > 0 || activePrevFrame_ > 0;
    }

    size_t ActiveSpringCount() const noexcept {
        return (std::max)(activeThisFrame_, activePrevFrame_);
    }

    float Step(ImGuiID id, float target, SpringParams params = kSpringDefault, float dt = -1.0f) {
        auto& s = springs1D_[id];
        s.lastUsedFrame = FrameNow();
        const float out = s.Step(target, params, ResolveFrameDt(dt));
        if (!s.IsSettled()) ++activeThisFrame_;
        return out;
    }

    // Starts from an explicit initial value on first access (useful for enter transitions 0 -> 1)
    float StepFrom(ImGuiID id, float initialValue, float target, SpringParams params = kSpringDefault, float dt = -1.0f) {
        auto& s = springs1D_[id];
        s.lastUsedFrame = FrameNow();
        if (!s.initialized)
            s.Snap(initialValue);
        const float out = s.Step(target, params, ResolveFrameDt(dt));
        if (!s.IsSettled()) ++activeThisFrame_;
        return out;
    }

    // §14 Reduced-Motion aware step:
    // - Opacity / Color channels keep a calm ~190ms cross-fade (zero overshoot)
    // - Spatial / Scale channels snap cleanly without vestibular displacement
    float StepReducedMotionAware(ImGuiID id,
                                 float target,
                                 SpringParams params = kSpringDefault,
                                 float dt = -1.0f,
                                 MotionChannel channel = MotionChannel::Spatial) {
        auto& s = springs1D_[id];
        s.lastUsedFrame = FrameNow();
        const float frameDt = ResolveFrameDt(dt);
        if (!Context().reducedMotion) {
            const float out = s.Step(target, params, frameDt);
            if (!s.IsSettled()) ++activeThisFrame_;
            return out;
        }

        if (channel == MotionChannel::Opacity || channel == MotionChannel::Color) {
            const float out = s.Step(target, kSpringReducedFade, frameDt);
            if (!s.IsSettled()) ++activeThisFrame_;
            return out;
        }
        s.Snap(target);
        return s.value;
    }

    float StepFromReducedMotionAware(ImGuiID id,
                                     float initialValue,
                                     float target,
                                     SpringParams params = kSpringDefault,
                                     float dt = -1.0f,
                                     MotionChannel channel = MotionChannel::Spatial) {
        auto& s = springs1D_[id];
        s.lastUsedFrame = FrameNow();
        const bool reduced = Context().reducedMotion;
        if (!s.initialized) {
            s.Snap(reduced && (channel == MotionChannel::Spatial || channel == MotionChannel::Scale)
                       ? target
                       : initialValue);
        }
        const float frameDt = ResolveFrameDt(dt);
        if (!reduced) {
            const float out = s.Step(target, params, frameDt);
            if (!s.IsSettled()) ++activeThisFrame_;
            return out;
        }
        if (channel == MotionChannel::Opacity || channel == MotionChannel::Color) {
            const float out = s.Step(target, kSpringReducedFade, frameDt);
            if (!s.IsSettled()) ++activeThisFrame_;
            return out;
        }
        s.Snap(target);
        return s.value;
    }

    ImVec2 Step2D(ImGuiID id, ImVec2 target, SpringParams params = kSpringDefault, float dt = -1.0f) {
        auto& s = springs2D_[id];
        s.lastUsedFrame = FrameNow();
        const ImVec2 out = s.Step(target, params, ResolveFrameDt(dt));
        if (!s.IsSettled()) ++activeThisFrame_;
        return out;
    }

    ImVec2 Step2DReducedMotionAware(ImGuiID id, ImVec2 target, SpringParams params = kSpringDefault, float dt = -1.0f) {
        auto& s = springs2D_[id];
        s.lastUsedFrame = FrameNow();
        if (Context().reducedMotion) {
            s.Snap(target);
            return s.Value();
        }
        const ImVec2 out = s.Step(target, params, ResolveFrameDt(dt));
        if (!s.IsSettled()) ++activeThisFrame_;
        return out;
    }

    ImVec4 StepColor(ImGuiID id, const ImVec4& target, float durationSec = 0.18f, float dt = -1.0f) {
        auto& c = colors_[id];
        c.lastUsedFrame = FrameNow();
        const ImVec4 out = c.Step(target, ResolveFrameDt(dt), durationSec);
        if (!c.IsSettled()) ++activeThisFrame_;
        return out;
    }

    ImU32 StepColorU32(ImGuiID id, ImU32 target, float durationSec = 0.18f, float dt = -1.0f) {
        auto& c = colors_[id];
        c.lastUsedFrame = FrameNow();
        const ImU32 out = c.StepU32(target, ResolveFrameDt(dt), durationSec);
        if (!c.IsSettled()) ++activeThisFrame_;
        return out;
    }

    void Snap(ImGuiID id, float value) {
        auto& s = springs1D_[id];
        s.lastUsedFrame = FrameNow();
        s.Snap(value);
    }

    void Snap2D(ImGuiID id, ImVec2 value) {
        auto& s = springs2D_[id];
        s.lastUsedFrame = FrameNow();
        s.Snap(value);
    }

    void SetVelocity(ImGuiID id, float velocity) {
        auto& s = springs1D_[id];
        s.lastUsedFrame = FrameNow();
        s.SetVelocity(velocity);
        if (std::fabs(velocity) > 1e-3f) ++activeThisFrame_;
    }

    void SetVelocity2D(ImGuiID id, ImVec2 velocity) {
        auto& s = springs2D_[id];
        s.lastUsedFrame = FrameNow();
        s.SetVelocity(velocity);
        if (std::fabs(velocity.x) > 1e-3f || std::fabs(velocity.y) > 1e-3f) ++activeThisFrame_;
    }

    Spring1D* Find1D(ImGuiID id) noexcept {
        const auto it = springs1D_.find(id);
        return it != springs1D_.end() ? &it->second : nullptr;
    }

    Spring2D* Find2D(ImGuiID id) noexcept {
        const auto it = springs2D_.find(id);
        return it != springs2D_.end() ? &it->second : nullptr;
    }

    void Clear() {
        springs1D_.clear();
        springs2D_.clear();
        colors_.clear();
        activeThisFrame_ = 0;
        activePrevFrame_ = 0;
    }

private:
    int FrameNow() noexcept {
        if (currentFrame_ == 0 && ImGui::GetCurrentContext() != nullptr)
            currentFrame_ = ImGui::GetFrameCount();
        return currentFrame_;
    }

    std::unordered_map<ImGuiID, Spring1D> springs1D_;
    std::unordered_map<ImGuiID, Spring2D> springs2D_;
    std::unordered_map<ImGuiID, ColorSpring> colors_;
    int currentFrame_ = 0;
    int lastPruneFrame_ = 0;
    size_t activeThisFrame_ = 0;
    size_t activePrevFrame_ = 0;
};

inline AppleSpringStore& Springs() {
    static AppleSpringStore g_store;
    return g_store;
}

// ============================================================================
// Momentum Projection & Soft Rubber-Band Boundaries (§2, §5, §6, §9)
// ============================================================================

// Apple WWDC 2018 exact exponential-decay projection:
//   project(v, d) = (v / 1000) * d / (1 - d)
//   decelerationRate = 0.998f (normal UIScrollView feel), 0.990f (snappier)
inline float ProjectMomentum(float velocityPxPerSec, float decelerationRate = 0.998f) noexcept {
    if (!std::isfinite(velocityPxPerSec)) return 0.0f;
    const float d = (std::clamp)(decelerationRate, 0.50f, 0.9999f);
    return (velocityPxPerSec / 1000.0f) * d / (1.0f - d);
}

inline ImVec2 ProjectMomentum2D(ImVec2 velocityPxPerSec, float decelerationRate = 0.998f) noexcept {
    return ImVec2(
        ProjectMomentum(velocityPxPerSec.x, decelerationRate),
        ProjectMomentum(velocityPxPerSec.y, decelerationRate));
}

// Apple WWDC 2018 exact rubber-banding resistance:
//   rubberband(x, dim, c) = (x * dim * c) / (dim + c * |x|)
inline float Rubberband(float overshoot, float dimension, float constant = 0.55f) noexcept {
    if (!std::isfinite(overshoot) || !std::isfinite(dimension) || dimension <= 1e-4f)
        return 0.0f;
    const float c = (std::max)(constant, 0.01f);
    const float denom = dimension + c * std::fabs(overshoot);
    return (denom > 1e-6f) ? ((overshoot * dimension * c) / denom) : 0.0f;
}

inline float RubberbandClamp(float value, float minVal, float maxVal, float dimension, float constant = 0.55f) noexcept {
    if (value < minVal)
        return minVal + Rubberband(value - minVal, dimension, constant);
    if (value > maxVal)
        return maxVal + Rubberband(value - maxVal, dimension, constant);
    return value;
}

inline float RelativeSpringVelocity(float gestureVelocity, float currentValue, float targetValue) noexcept {
    const float dist = targetValue - currentValue;
    if (std::fabs(dist) < 1e-4f || !std::isfinite(gestureVelocity))
        return 0.0f;
    return gestureVelocity / dist;
}

// ============================================================================
// VelocityTracker (8-sample rolling ring buffer for release velocity, §2 & §5)
// ============================================================================
class VelocityTracker {
public:
    static constexpr int kCapacity = 8;

    struct Sample {
        ImVec2 pos{ 0.0f, 0.0f };
        double timeSec = 0.0;
    };

    void Reset() noexcept {
        count_ = 0;
        writeIdx_ = 0;
    }

    void AddSample(ImVec2 pos, double timeSec) noexcept {
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(timeSec))
            return;
        samples_[static_cast<size_t>(writeIdx_)] = Sample{ pos, timeSec };
        writeIdx_ = (writeIdx_ + 1) % kCapacity;
        if (count_ < kCapacity)
            ++count_;
    }

    ImVec2 Velocity(double maxAgeSec = 0.12) const noexcept {
        if (count_ < 2) return ImVec2(0.0f, 0.0f);

        const int newestIdx = (writeIdx_ + kCapacity - 1) % kCapacity;
        const Sample& newest = samples_[static_cast<size_t>(newestIdx)];

        // Walk backward to gather recent samples within maxAgeSec and estimate smooth velocity
        double sumW = 0.0;
        double sumVx = 0.0;
        double sumVy = 0.0;

        Sample prev = newest;
        for (int i = 1; i < count_; ++i) {
            const int idx = (newestIdx + kCapacity - i) % kCapacity;
            const Sample& cur = samples_[static_cast<size_t>(idx)];
            const double age = newest.timeSec - cur.timeSec;
            if (age > maxAgeSec)
                break;
            const double dt = prev.timeSec - cur.timeSec;
            if (dt > 1e-5) {
                const double vx = static_cast<double>(prev.pos.x - cur.pos.x) / dt;
                const double vy = static_cast<double>(prev.pos.y - cur.pos.y) / dt;
                // Newer intervals carry more weight
                const double weight = 1.0 / static_cast<double>(i);
                sumVx += vx * weight;
                sumVy += vy * weight;
                sumW += weight;
                prev = cur;
            }
        }
        if (sumW <= 0.0) return ImVec2(0.0f, 0.0f);
        return ImVec2(static_cast<float>(sumVx / sumW), static_cast<float>(sumVy / sumW));
    }

    float VelocityX(double maxAgeSec = 0.12) const noexcept { return Velocity(maxAgeSec).x; }
    float VelocityY(double maxAgeSec = 0.12) const noexcept { return Velocity(maxAgeSec).y; }
    int SampleCount() const noexcept { return count_; }

private:
    std::array<Sample, kCapacity> samples_{};
    int count_ = 0;
    int writeIdx_ = 0;
};

// ============================================================================
// HysteresisPressState (§1 Instant Pointer-Down + §10 ~10px Cancel Hysteresis)
// Highlights immediately on pointer-down; dragging >10px away cancels visual
// press, dragging back inside re-engages; commits only on release inside pad.
// ============================================================================
struct HysteresisPressState {
    struct Result {
        bool pressedVisual = false; // True immediately on pointer-down while inside padded bounds
        bool committed = false;     // True on the single frame pointer releases inside padded bounds
        bool hovered = false;       // True when pointer is over the unpadded rect
        bool justPressed = false;   // True on initial pointer-down frame
    };

    bool tracking = false;
    bool inside = false;
    ImVec2 downPos{ 0.0f, 0.0f };

    Result Update(ImVec2 rectMin, ImVec2 rectMax, bool allowInput = true, float hysteresisPx = 10.0f) noexcept {
        Result res{};
        if (ImGui::GetCurrentContext() == nullptr) {
            tracking = false;
            inside = false;
            return res;
        }
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const bool inRect = (mouse.x >= rectMin.x && mouse.x <= rectMax.x &&
                             mouse.y >= rectMin.y && mouse.y <= rectMax.y);
        const float pad = (std::max)(0.0f, hysteresisPx);
        const bool inPadded = (mouse.x >= rectMin.x - pad && mouse.x <= rectMax.x + pad &&
                               mouse.y >= rectMin.y - pad && mouse.y <= rectMax.y + pad);

        res.hovered = allowInput && inRect;

        if (!allowInput) {
            tracking = false;
            inside = false;
            return res;
        }

        if (!tracking) {
            if (inRect && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                tracking = true;
                inside = true;
                downPos = mouse;
                res.justPressed = true;
                res.pressedVisual = true;
            }
        } else {
            inside = inPadded;
            if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                res.pressedVisual = inside;
            } else {
                res.committed = inside;
                tracking = false;
                inside = false;
            }
        }
        return res;
    }
};

inline HysteresisPressState& PressState(ImGuiID id) {
    static std::unordered_map<ImGuiID, HysteresisPressState> g_pressStates;
    return g_pressStates[id];
}

inline HysteresisPressState::Result UpdateHysteresisPress(ImGuiID id,
                                                          ImVec2 rectMin,
                                                          ImVec2 rectMax,
                                                          bool allowInput = true,
                                                          float hysteresisPx = 10.0f) {
    return PressState(id).Update(rectMin, rectMax, allowInput, hysteresisPx);
}

// ============================================================================
// Apple Material & Depth Drawing Primitives (§12)
// ============================================================================

// Smooth multi-ring feathered drop shadow scaled by elevation:
//   elevation ~0.5 : small chip / pill
//   elevation ~1.0 : elevated card
//   elevation ~2.0-3.0 : floating popover / modal sheet
inline void DrawSoftShadow(ImDrawList* dl,
                           ImVec2 minPt,
                           ImVec2 maxPt,
                           float rounding,
                           float elevation = 1.0f,
                           float alphaScale = 1.0f) {
    if (!dl || elevation <= 0.01f || alphaScale <= 0.001f)
        return;

    const auto& ctx = Context();
    const float effectiveAlphaScale = alphaScale * ctx.ShadowAlphaScale();
    if (effectiveAlphaScale <= 0.001f)
        return;

    const float elev = (std::clamp)(elevation, 0.1f, 4.0f);
    const int rings = ctx.highContrast ? 2 : (elev >= 1.8f ? 6 : 4);
    const float maxSpread = (ctx.highContrast ? 2.5f : 5.5f) * elev * ctx.Sp(1.0f);
    const float yOffset = (ctx.highContrast ? 1.5f : 3.2f) * elev * ctx.Sp(1.0f);
    const float baseAlpha = (ctx.isLightTheme ? 0.085f : 0.165f) * effectiveAlphaScale;

    for (int i = rings; i >= 1; --i) {
        const float frac = static_cast<float>(i) / static_cast<float>(rings);
        const float spread = maxSpread * frac;
        const float ringY = yOffset * (0.45f + 0.55f * frac);
        // Quadratic falloff produces a soft Gaussian-like penumbra
        const float falloff = (1.0f - frac) * (1.0f - frac) * 0.75f + 0.25f * (1.0f / static_cast<float>(rings));
        const uint8_t a = static_cast<uint8_t>((std::clamp)(baseAlpha * falloff * 255.0f, 0.0f, 95.0f));
        if (a == 0) continue;
        const ImU32 shadowCol = IM_COL32(0, 0, 0, a);
        dl->AddRectFilled(
            ImVec2(minPt.x - spread, minPt.y - spread * 0.35f + ringY),
            ImVec2(maxPt.x + spread, maxPt.y + spread + ringY),
            shadowCol,
            rounding + spread * 0.65f);
    }
}

// Apple translucent/elevated glass material:
// - Optional elevation shadow
// - Translucent or Reduced-Transparency-hardened fill
// - Subtle top-to-bottom vertical sheen
// - Crisp 1px top specular light-catching highlight
// - Refined 1px hairline border (1.5px in High Contrast)
inline void DrawGlassSurface(ImDrawList* dl,
                             ImVec2 minPt,
                             ImVec2 maxPt,
                             float rounding,
                             ImU32 fillCol,
                             ImU32 topSpecularCol,
                             ImU32 borderCol,
                             float elevation = 0.0f,
                             bool reducedTransparency = false,
                             bool highContrast = false) {
    if (!dl || maxPt.x <= minPt.x || maxPt.y <= minPt.y)
        return;

    const auto& ctx = Context();
    const bool effReducedTrans = reducedTransparency || ctx.reducedTransparency;
    const bool effHighContrast = highContrast || ctx.highContrast;

    if (elevation > 0.01f) {
        const float fillAlpha = ImGui::ColorConvertU32ToFloat4(fillCol).w;
        DrawSoftShadow(dl, minPt, maxPt, rounding, elevation, fillAlpha);
    }

    // Raise fill opacity when Reduced Transparency or High Contrast is enabled (§14)
    ImVec4 fillF = ImGui::ColorConvertU32ToFloat4(fillCol);
    if (effHighContrast) {
        fillF.w = 1.0f;
    } else if (effReducedTrans) {
        fillF.w = (std::max)(fillF.w, 0.985f);
    }
    const ImU32 effectiveFill = ImGui::ColorConvertFloat4ToU32(fillF);

    dl->AddRectFilled(minPt, maxPt, effectiveFill, rounding);

    // Subtle top specular sheen & light-catching 1px top edge (§12)
    if (!effHighContrast && (topSpecularCol & IM_COL32_A_MASK) != 0) {
        const float width = maxPt.x - minPt.x;
        const float height = maxPt.y - minPt.y;
        const float inset = (std::min)(rounding * 0.72f, width * 0.35f);
        if (width > inset * 2.0f + 2.0f) {
            const float yTop = minPt.y + 0.5f;
            dl->AddLine(
                ImVec2(minPt.x + inset, yTop),
                ImVec2(maxPt.x - inset, yTop),
                topSpecularCol,
                1.0f);
        }
        // Very delicate top-half luminance bloom for larger glass surfaces (cards/popovers)
        if (!effReducedTrans && height >= 40.0f) {
            const ImU32 sheenTop = WithAlpha(topSpecularCol, 0.24f);
            const ImU32 sheenBot = SetAlpha(topSpecularCol, 0);
            const float sheenH = (std::min)(height * 0.42f, 34.0f);
            const float rInset = (std::min)(rounding * 0.35f, 4.0f);
            if (maxPt.x - rInset > minPt.x + rInset) {
                dl->AddRectFilledMultiColor(
                    ImVec2(minPt.x + rInset, minPt.y + 1.0f),
                    ImVec2(maxPt.x - rInset, minPt.y + 1.0f + sheenH),
                    sheenTop, sheenTop, sheenBot, sheenBot);
            }
        }
    }

    // Refined hairline border (or crisp 1.5px border in High Contrast)
    if ((borderCol & IM_COL32_A_MASK) != 0) {
        const float thickness = effHighContrast ? 1.5f : 1.0f;
        dl->AddRect(minPt, maxPt, borderCol, rounding, 0, thickness);
    }
}

// Smooth scroll-under edge gradient mask replacing harsh 1px dividers (§12)
inline void DrawScrollEdgeFade(ImDrawList* dl,
                               ImVec2 minPt,
                               ImVec2 maxPt,
                               ImU32 bgCol,
                               bool topEdge,
                               float fadeHeight = 20.0f) {
    if (!dl || fadeHeight <= 0.5f || maxPt.x <= minPt.x || maxPt.y <= minPt.y)
        return;

    const float h = (std::min)(fadeHeight, maxPt.y - minPt.y);
    const uint8_t baseAlpha = static_cast<uint8_t>((bgCol >> IM_COL32_A_SHIFT) & 0xFFu);
    const uint8_t solidAlpha = (baseAlpha == 255u) ? static_cast<uint8_t>(245u) : baseAlpha;
    const ImU32 solid = SetAlpha(bgCol, solidAlpha);
    const ImU32 clear = SetAlpha(bgCol, 0);

    if (topEdge) {
        dl->AddRectFilledMultiColor(
            ImVec2(minPt.x, minPt.y),
            ImVec2(maxPt.x, minPt.y + h),
            solid, solid, clear, clear);
    } else {
        dl->AddRectFilledMultiColor(
            ImVec2(minPt.x, maxPt.y - h),
            ImVec2(maxPt.x, maxPt.y),
            clear, clear, solid, solid);
    }
}

// Automatically applies scroll-edge fades ONLY where content actually scrolls under chrome (§12)
inline void DrawScrollEdgeFades(ImDrawList* dl,
                                ImVec2 minPt,
                                ImVec2 maxPt,
                                ImU32 bgCol,
                                float scrollY,
                                float scrollMaxY,
                                float fadeHeight = 20.0f) {
    if (!dl || scrollMaxY <= 1.0f) return;
    const float topFactor = (std::clamp)(scrollY / 14.0f, 0.0f, 1.0f);
    if (topFactor > 0.01f) {
        DrawScrollEdgeFade(dl, minPt, maxPt, WithAlpha(bgCol, topFactor), true, fadeHeight);
    }
    const float botFactor = (std::clamp)((scrollMaxY - scrollY) / 14.0f, 0.0f, 1.0f);
    if (botFactor > 0.01f) {
        DrawScrollEdgeFade(dl, minPt, maxPt, WithAlpha(bgCol, botFactor), false, fadeHeight);
    }
}

// ============================================================================
// UTF-8 Aware Tracked Typography (§15 Optical Tracking)
// Uses Dear ImGui 1.92.9 ImFont::GetFontBaked(size) + RenderChar.
// ============================================================================
namespace Detail {
inline const char* DecodeUtf8Codepoint(const char* p, const char* end, unsigned int& outCp) noexcept {
    const unsigned char c0 = static_cast<unsigned char>(*p);
    if (c0 < 0x80u) {
        outCp = c0;
        return p + 1;
    }
    if ((c0 & 0xE0u) == 0xC0u && p + 1 < end && (static_cast<unsigned char>(p[1]) & 0xC0u) == 0x80u) {
        outCp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(p[1]) & 0x3Fu);
        return p + 2;
    }
    if ((c0 & 0xF0u) == 0xE0u && p + 2 < end &&
        (static_cast<unsigned char>(p[1]) & 0xC0u) == 0x80u &&
        (static_cast<unsigned char>(p[2]) & 0xC0u) == 0x80u) {
        outCp = ((c0 & 0x0Fu) << 12) |
                ((static_cast<unsigned char>(p[1]) & 0x3Fu) << 6) |
                (static_cast<unsigned char>(p[2]) & 0x3Fu);
        return p + 3;
    }
    if ((c0 & 0xF8u) == 0xF0u && p + 3 < end &&
        (static_cast<unsigned char>(p[1]) & 0xC0u) == 0x80u &&
        (static_cast<unsigned char>(p[2]) & 0xC0u) == 0x80u &&
        (static_cast<unsigned char>(p[3]) & 0xC0u) == 0x80u) {
        outCp = ((c0 & 0x07u) << 18) |
                ((static_cast<unsigned char>(p[1]) & 0x3Fu) << 12) |
                ((static_cast<unsigned char>(p[2]) & 0x3Fu) << 6) |
                (static_cast<unsigned char>(p[3]) & 0x3Fu);
        return p + 4;
    }
    outCp = 0xFFFDu;
    return p + 1;
}
} // namespace Detail

inline ImVec2 CalcTrackedTextSize(ImFont* font,
                                  float fontSize,
                                  const char* text,
                                  float trackingPx,
                                  const char* textEnd = nullptr) {
    if (!text || !*text) return ImVec2(0.0f, 0.0f);
    ImFont* f = font ? font : ImGui::GetFont();
    const float sz = (fontSize > 0.0f) ? fontSize : ImGui::GetFontSize();
    if (!f) return ImVec2(0.0f, sz);

    if (std::fabs(trackingPx) < 0.01f)
        return f->CalcTextSizeA(sz, FLT_MAX, 0.0f, text, textEnd);

    ImFontBaked* baked = f->GetFontBaked(sz);
    if (!baked)
        return f->CalcTextSizeA(sz, FLT_MAX, 0.0f, text, textEnd);

    const char* end = textEnd;
    if (!end) {
        end = text;
        while (*end) ++end;
    }

    float maxW = 0.0f;
    float lineW = 0.0f;
    int lineGlyphs = 0;
    float totalH = sz;
    const float lineStep = sz * (sz >= 20.0f ? 1.12f : 1.32f);

    const char* p = text;
    while (p < end) {
        unsigned int cp = 0;
        p = Detail::DecodeUtf8Codepoint(p, end, cp);
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (lineGlyphs > 0) lineW -= trackingPx;
            if (lineW > maxW) maxW = lineW;
            lineW = 0.0f;
            lineGlyphs = 0;
            totalH += lineStep;
            continue;
        }
        if constexpr (sizeof(ImWchar) == 2) {
            if (cp > 0xFFFFu) cp = 0xFFFDu;
        }
        const float adv = baked->GetCharAdvance(static_cast<ImWchar>(cp));
        lineW += adv + trackingPx;
        ++lineGlyphs;
    }
    if (lineGlyphs > 0) lineW -= trackingPx;
    if (lineW > maxW) maxW = lineW;
    return ImVec2((std::max)(0.0f, maxW), totalH);
}

inline void DrawTrackedText(ImDrawList* dl,
                            ImFont* font,
                            float fontSize,
                            ImVec2 pos,
                            ImU32 col,
                            const char* text,
                            float trackingPx,
                            const char* textEnd = nullptr) {
    if (!dl || !text || !*text || (col & IM_COL32_A_MASK) == 0)
        return;

    ImFont* f = font ? font : ImGui::GetFont();
    const float sz = (fontSize > 0.0f) ? fontSize : ImGui::GetFontSize();
    if (!f) return;

    if (std::fabs(trackingPx) < 0.01f) {
        dl->AddText(f, sz, pos, col, text, textEnd);
        return;
    }

    ImFontBaked* baked = f->GetFontBaked(sz);
    if (!baked) {
        dl->AddText(f, sz, pos, col, text, textEnd);
        return;
    }

    const char* end = textEnd;
    if (!end) {
        end = text;
        while (*end) ++end;
    }

    const float lineStep = sz * (sz >= 20.0f ? 1.12f : 1.32f);
    ImVec2 cursor = pos;
    const char* p = text;
    while (p < end) {
        unsigned int cp = 0;
        p = Detail::DecodeUtf8Codepoint(p, end, cp);
        if (cp == '\r') continue;
        if (cp == '\n') {
            cursor.x = pos.x;
            cursor.y += lineStep;
            continue;
        }
        if constexpr (sizeof(ImWchar) == 2) {
            if (cp > 0xFFFFu) cp = 0xFFFDu;
        }
        const ImWchar wc = static_cast<ImWchar>(cp);
        if (wc != ' ' && wc != '\t')
            f->RenderChar(dl, sz, cursor, col, wc);
        cursor.x += baked->GetCharAdvance(wc) + trackingPx;
    }
}

} // namespace UI::Apple
