#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include "Game/Offsets.hpp"

namespace V2::Profiles {
struct Profile {
    const char* region;
    const char* build;
    OW::offset::RuntimeProfile runtime;

    constexpr const auto& Offsets() const { return OW::offset::ForProfile(runtime); }
};
inline constexpr std::array<Profile,3> profiles{{
    {"CN", "2.25.1.0.155284N", OW::offset::RuntimeProfile::Cn},
    {"World", "2.25.1.0.155284", OW::offset::RuntimeProfile::World155284},
    {"Nexon", "2.25.1.0.155284KB", OW::offset::RuntimeProfile::Nexon155284},
}};
inline constexpr int FindImageProfile(uint32_t timestamp, uint32_t imageSize)
{
    for (size_t i = 0; i < profiles.size(); ++i) {
        const auto& offsets = profiles[i].Offsets();
        if (offsets.imageTimestamp == timestamp && offsets.imageSize == imageSize)
            return static_cast<int>(i);
    }
    return -1;
}
enum class ProbeStatus { Match, NotReady, ReadFailed, InvalidPointer, InvalidMatrix, Stale, InvalidBackend };
enum class DetectionStatus { Matched, NotReady, NoMatch, Ambiguous, Stale };
enum class RenderBackendProbeStatus : uint8_t {
    NotConnected = 0,
    Reading = 1,
    DeviceNotReady = 2,
    ReadFailed = 3,
    UnknownValue = 4,
    MatrixMismatch = 5,
    IdentityChanged = 6,
    Detected = 7,
    ManualApplied = 8,
};
inline const char* ProbeStatusName(ProbeStatus status) {
    switch (status) {
    case ProbeStatus::Match: return "Match";
    case ProbeStatus::NotReady: return "NotReady";
    case ProbeStatus::ReadFailed: return "ReadFailed";
    case ProbeStatus::InvalidPointer: return "InvalidPointer";
    case ProbeStatus::InvalidMatrix: return "InvalidMatrix";
    case ProbeStatus::Stale: return "Stale";
    case ProbeStatus::InvalidBackend: return "InvalidBackend";
    }
    return "Unknown";
}
inline const char* RenderBackendProbeStatusName(RenderBackendProbeStatus status) {
    switch (status) {
    case RenderBackendProbeStatus::NotConnected: return "NotConnected";
    case RenderBackendProbeStatus::Reading: return "Reading";
    case RenderBackendProbeStatus::DeviceNotReady: return "DeviceNotReady";
    case RenderBackendProbeStatus::ReadFailed: return "ReadFailed";
    case RenderBackendProbeStatus::UnknownValue: return "UnknownValue";
    case RenderBackendProbeStatus::MatrixMismatch: return "MatrixMismatch";
    case RenderBackendProbeStatus::IdentityChanged: return "IdentityChanged";
    case RenderBackendProbeStatus::Detected: return "Detected";
    case RenderBackendProbeStatus::ManualApplied: return "ManualApplied";
    }
    return "Unknown";
}
inline const char* ProbeStepName(uint8_t step) {
    switch (step) {
    case 0: return "ok";
    case 1: return "encoded_root";
    case 2: return "decode_p1";
    case 3: return "read_p2";
    case 4: return "read_p3";
    case 5: return "read_matrices";
    case 6: return "matrix_nonfinite";
    case 7: return "matrix_degenerate";
    case 8: return "read_backend";
    case 9: return "unknown_backend";
    case 10: return "camera_basis_invalid";
    case 11: return "projection_invalid";
    case 12: return "identity_changed";
    }
    return "unknown";
}
struct Probe {
    ProbeStatus status = ProbeStatus::NotReady;
    uint64_t camera = 0;
    uint64_t encoded = 0;
    uint64_t p1 = 0;
    uint64_t p2 = 0; // device pointer (p1 + VM_P1)
    uint64_t p3 = 0; // view pointer   (p2 + VM_P2)
    uint8_t failedStep = 0;
    OW::offset::RenderBackend backend = OW::offset::RenderBackend::Unknown;
    RenderBackendProbeStatus backendStatus = RenderBackendProbeStatus::DeviceNotReady;
    uint32_t rawBackendValue = 0;
    bool rawBackendRead = false;
    bool manualOverride = false;
    std::array<float,16> combined{};
};
struct Detection {
    DetectionStatus status = DetectionStatus::NotReady;
    int selected = -1, matches = 0;
    std::array<Probe,profiles.size()> evidence{};
};
inline bool UserPointer(uint64_t p) { return p > 0x10000 && p < 0x800000000000ULL; }

inline bool ValidateCameraAndProjectionPair(
    const std::array<float, 16>& view,
    const std::array<float, 16>& proj,
    std::array<float, 16>& combinedOut,
    uint8_t& failedStepOut)
{
    combinedOut = {};
    for (float v : view) {
        if (!std::isfinite(v) || std::abs(v) > 1e7f) {
            failedStepOut = 6;
            return false;
        }
    }
    for (float v : proj) {
        if (!std::isfinite(v) || std::abs(v) > 1e7f) {
            failedStepOut = 6;
            return false;
        }
    }

    // Camera view matrix check: column 3 must be ~(0, 0, 0, 1) and the 3x3 upper-left
    // rotation basis must have near-unit, mutually orthogonal rows. This cleanly rejects
    // AlternateProjection data at DX12's +0x140 (where view[3]~=1, view[15]~=0, row2~=0).
    if (std::abs(view[3]) > 0.05f || std::abs(view[7]) > 0.05f ||
        std::abs(view[11]) > 0.05f || std::abs(view[15] - 1.0f) > 0.05f) {
        failedStepOut = 10;
        return false;
    }
    const auto rowNorm = [&](size_t r) {
        const float x = view[r * 4 + 0];
        const float y = view[r * 4 + 1];
        const float z = view[r * 4 + 2];
        return std::sqrt(x * x + y * y + z * z);
    };
    const auto rowDot = [&](size_t r0, size_t r1) {
        return view[r0 * 4 + 0] * view[r1 * 4 + 0] +
               view[r0 * 4 + 1] * view[r1 * 4 + 1] +
               view[r0 * 4 + 2] * view[r1 * 4 + 2];
    };
    const float n0 = rowNorm(0), n1 = rowNorm(1), n2 = rowNorm(2);
    if (n0 < 0.85f || n0 > 1.15f || n1 < 0.85f || n1 > 1.15f || n2 < 0.85f || n2 > 1.15f ||
        std::abs(rowDot(0, 1)) > 0.12f || std::abs(rowDot(0, 2)) > 0.12f || std::abs(rowDot(1, 2)) > 0.12f) {
        failedStepOut = 10;
        return false;
    }

    // Projection matrix shape check: non-zero X/Y focal scales and perspective W term (m34).
    if (std::abs(proj[0]) <= 0.01f || std::abs(proj[5]) <= 0.01f || std::abs(proj[11]) <= 0.1f) {
        failedStepOut = 11;
        return false;
    }

    // Preserve existing local m14 normalization before composing view * projection.
    std::array<float, 16> normalizedProj = proj;
    if (std::abs(normalizedProj[3]) > 0.5f &&
        std::abs(normalizedProj[7]) < 0.01f &&
        std::abs(normalizedProj[11] - 1.0f) < 0.05f &&
        std::abs(normalizedProj[14]) > 0.001f &&
        std::abs(normalizedProj[15]) < 0.01f) {
        normalizedProj[3] = 0.0f;
    }

    for (size_t row = 0; row < 4; ++row)
        for (size_t col = 0; col < 4; ++col)
            for (size_t k = 0; k < 4; ++k)
                combinedOut[row * 4 + col] += view[row * 4 + k] * normalizedProj[k * 4 + col];

    for (float value : combinedOut) {
        if (!std::isfinite(value) || std::abs(value) > 1e7f) {
            failedStepOut = 6;
            return false;
        }
    }

    // Check full basis-column L1 norms instead of single diagonal entries [0]/[5]:
    // combined[0] vanishes along +-X yaw and combined[5] vanishes near +-90 deg pitch.
    const float col0Norm = std::abs(combinedOut[0]) + std::abs(combinedOut[4]) + std::abs(combinedOut[8]);
    const float col1Norm = std::abs(combinedOut[1]) + std::abs(combinedOut[5]) + std::abs(combinedOut[9]);
    const float col3Norm = std::abs(combinedOut[3]) + std::abs(combinedOut[7]) + std::abs(combinedOut[11]);
    if (col0Norm <= 1e-4f || col1Norm <= 1e-4f || col3Norm <= 1e-4f) {
        failedStepOut = 7;
        return false;
    }
    failedStepOut = 0;
    return true;
}

template<class Read, class Current>
Probe ProbeCamera(const Profile& profile, uint64_t module, Read&& read, Current&& current,
                  OW::offset::RenderBackend forcedBackend = OW::offset::RenderBackend::Unknown) {
    Probe result;
    result.manualOverride = forcedBackend != OW::offset::RenderBackend::Unknown;
    auto exact = [&](uint64_t at, void* out, size_t n, uint8_t step) {
        if (!current()) {
            result.failedStep = step;
            result.status = ProbeStatus::Stale;
            result.backendStatus = RenderBackendProbeStatus::IdentityChanged;
            return false;
        }
        if (!read(at, out, n)) {
            result.failedStep = step;
            result.status = ProbeStatus::ReadFailed;
            result.backendStatus = RenderBackendProbeStatus::ReadFailed;
            return false;
        }
        return true;
    };

    uint64_t encoded = 0, p2 = 0, p3 = 0;
    const auto& offsets = profile.Offsets();
    if (!exact(module + offsets.Address_viewmatrix_base, &encoded, 8, 1)) return result;
    result.encoded = encoded;
    if (!encoded) {
        result.failedStep = 1;
        result.status = ProbeStatus::NotReady;
        result.backendStatus = RenderBackendProbeStatus::DeviceNotReady;
        return result;
    }
    const auto p1 = OW::offset::DecodeCameraRoot(offsets, encoded);
    result.p1 = p1;
    if (!UserPointer(p1)) {
        result.failedStep = 2;
        result.status = ProbeStatus::InvalidPointer;
        result.backendStatus = RenderBackendProbeStatus::DeviceNotReady;
        return result;
    }
    if (!exact(p1 + offsets.VM_P1, &p2, 8, 3)) return result;
    result.p2 = p2;
    if (!UserPointer(p2)) {
        result.failedStep = 3;
        result.status = p2 == 0 ? ProbeStatus::NotReady : ProbeStatus::InvalidPointer;
        result.backendStatus = RenderBackendProbeStatus::DeviceNotReady;
        return result;
    }
    if (!exact(p2 + offsets.VM_P2, &p3, 8, 4)) return result;
    result.p3 = p3;
    if (!UserPointer(p3)) {
        result.failedStep = 4;
        result.status = p3 == 0 ? ProbeStatus::NotReady : ProbeStatus::InvalidPointer;
        result.backendStatus = RenderBackendProbeStatus::DeviceNotReady;
        return result;
    }

    // Resolve render backend layout:
    // - Auto mode (forcedBackend == Unknown): read device+VM_BackendTypeOffset (0x2C on 155284).
    //   Never silently default to DX11 on read failure or unknown value.
    // - Manual mode: still attempt to read raw backend for diagnostics, but use forcedBackend's
    //   offsets and still require full matrix validation before accepting.
    OW::offset::RenderBackend resolvedBackend = forcedBackend;
    if (offsets.VM_BackendTypeOffset != 0) {
        uint32_t rawBackend = 0;
        if (!current()) {
            result.failedStep = 8;
            result.status = ProbeStatus::Stale;
            result.backendStatus = RenderBackendProbeStatus::IdentityChanged;
            return result;
        }
        const bool backendReadOk = read(p2 + offsets.VM_BackendTypeOffset, &rawBackend, sizeof(rawBackend));
        if (backendReadOk) {
            result.rawBackendValue = rawBackend;
            result.rawBackendRead = true;
        }
        if (forcedBackend == OW::offset::RenderBackend::Unknown) {
            if (!backendReadOk) {
                result.failedStep = 8;
                result.status = ProbeStatus::ReadFailed;
                result.backendStatus = RenderBackendProbeStatus::ReadFailed;
                return result;
            }
            resolvedBackend = OW::offset::RenderBackendFromDeviceValue(offsets, rawBackend);
            if (resolvedBackend == OW::offset::RenderBackend::Unknown) {
                result.failedStep = 9;
                result.status = ProbeStatus::InvalidBackend;
                result.backendStatus = RenderBackendProbeStatus::UnknownValue;
                return result;
            }
        }
    } else if (resolvedBackend == OW::offset::RenderBackend::Unknown) {
        // Legacy profile without a backend discriminator field (DX11-only).
        resolvedBackend = OW::offset::RenderBackend::DirectX11;
    }

    const auto matrixOffsets = OW::offset::CameraOffsetsForBackend(offsets, resolvedBackend);
    if (!matrixOffsets.valid) {
        result.failedStep = 9;
        result.status = ProbeStatus::InvalidBackend;
        result.backendStatus = RenderBackendProbeStatus::UnknownValue;
        return result;
    }

    std::array<float, 16> a{}, b{};
    if (!exact(p3 + matrixOffsets.viewMatrix, a.data(), 64, 5) ||
        !exact(p3 + matrixOffsets.projMatrix, b.data(), 64, 5)) {
        return result;
    }

    uint8_t matrixFailStep = 0;
    if (!ValidateCameraAndProjectionPair(a, b, result.combined, matrixFailStep)) {
        result.failedStep = matrixFailStep;
        result.status = ProbeStatus::InvalidMatrix;
        result.backendStatus = RenderBackendProbeStatus::MatrixMismatch;
        return result;
    }

    // Re-verify session and object identity (device/view/backend) to prevent accepting
    // torn matrices read across a device rebuild or process swap.
    uint64_t p2Verify = 0, p3Verify = 0;
    if (!current()) {
        result.failedStep = 12;
        result.status = ProbeStatus::Stale;
        result.backendStatus = RenderBackendProbeStatus::IdentityChanged;
        return result;
    }
    if (!read(p1 + offsets.VM_P1, &p2Verify, 8) || !read(p2 + offsets.VM_P2, &p3Verify, 8)) {
        result.failedStep = 12;
        result.status = ProbeStatus::ReadFailed;
        result.backendStatus = RenderBackendProbeStatus::ReadFailed;
        return result;
    }
    if (p2Verify != p2 || p3Verify != p3) {
        result.failedStep = 12;
        result.status = ProbeStatus::Stale;
        result.backendStatus = RenderBackendProbeStatus::IdentityChanged;
        return result;
    }
    if (offsets.VM_BackendTypeOffset != 0 && result.rawBackendRead) {
        uint32_t rawVerify = 0;
        if (!read(p2 + offsets.VM_BackendTypeOffset, &rawVerify, sizeof(rawVerify))) {
            result.failedStep = 12;
            result.status = ProbeStatus::ReadFailed;
            result.backendStatus = RenderBackendProbeStatus::ReadFailed;
            return result;
        }
        if (rawVerify != result.rawBackendValue) {
            result.failedStep = 12;
            result.status = ProbeStatus::Stale;
            result.backendStatus = RenderBackendProbeStatus::IdentityChanged;
            return result;
        }
    }
    if (!current()) {
        result.failedStep = 12;
        result.status = ProbeStatus::Stale;
        result.backendStatus = RenderBackendProbeStatus::IdentityChanged;
        return result;
    }

    result.failedStep = 0;
    result.camera = p1;
    result.backend = resolvedBackend;
    result.backendStatus = result.manualOverride
        ? RenderBackendProbeStatus::ManualApplied
        : RenderBackendProbeStatus::Detected;
    result.status = ProbeStatus::Match;
    return result;
}

template<class Read, class Current>
Detection Detect(uint64_t module, Read&& read, Current&& current, int manual = -1,
                 OW::offset::RenderBackend forcedBackend = OW::offset::RenderBackend::Unknown) {
    Detection result;
    bool pending = false;
    for (size_t i = 0; i < profiles.size(); ++i) {
        if (manual >= 0 && int(i) != manual) continue;
        auto& probe = result.evidence[i];
        probe = ProbeCamera(profiles[i], module, read, current, forcedBackend);
        if (probe.status == ProbeStatus::Stale) {
            result.status = DetectionStatus::Stale;
            return result;
        }
        if (probe.status == ProbeStatus::Match) {
            ++result.matches;
            result.selected = int(i);
        }
        pending |= probe.status == ProbeStatus::NotReady || probe.status == ProbeStatus::ReadFailed;
    }
    result.status = result.matches > 1 ? DetectionStatus::Ambiguous
        : result.matches == 1 ? DetectionStatus::Matched
        : pending ? DetectionStatus::NotReady
        : DetectionStatus::NoMatch;
    if (result.matches != 1) result.selected = -1;
    return result;
}
}
