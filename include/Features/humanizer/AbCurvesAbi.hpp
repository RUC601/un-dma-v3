#pragma once

#include <cstddef>
#include <cstdint>

// ============================================================================
// Verified C ABI v1.5 for dexmEl/ABCurves-Lib (abcurves.dll)
// Source reference:
//   - https://github.com/dexmEl/ABCurves-Lib (API/c/include/abcurves.h)
//   - https://github.com/optima-manent/ABCurves (Continuous / Static Planner +
//     1kHz GRU Delta-Sigma Global Renderer)
//
// Runtime DLL placement:
//   Place `abcurves.dll` (x64, ABI 1.4/1.5, embedded 8/16/32ms models +
//   embedded global 1kHz renderer) next to `UNDMA_V3.exe`.
//   `AbCurvesLoader` loads it dynamically via `LoadLibraryW`/`GetProcAddress`
//   with zero link-time dependency and automatic fallback to traditional
//   smoothers when the DLL is absent.
//
// Coordinate & unit conventions:
//   - ABCurves Planner operates in common angular counts:
//       1 common count = ABC_COMMON_RADIANS_PER_COUNT (0.0003509487083280618 rad)
//       +X = right, +Y = UP.
//   - V3 mouse counts use +X = right, +Y = DOWN (Win32 / HID convention).
//     Conversion at the ABCurves boundary MUST invert Y both going into
//     ABCurves (planner observations, A->B history, renderer texture profile)
//     and coming out of ABCurves (renderer reports / planner displacements).
//   - Planner commitment intervals embedded in Windows `abcurves.dll`:
//       8 ms, 16 ms (default), 32 ms.
//   - Renderer texture profile (`abc_renderer_set_profile`):
//       EXACTLY 256 chronological 1kHz `abc_report` samples (0.256s window,
//       native hardware counts in X-right / Y-up convention).
//   - Human A->B prefix (`abc_prepare_history` -> `abc_planner_reinitialize`):
//       EXACTLY 164 raw 1ms common-count displacements -> 160 prepared samples
//       + filtered anchor position.
// ============================================================================

#if defined(_WIN32)
#define ABC_V3_CALL __cdecl
#else
#define ABC_V3_CALL
#endif

namespace OW::Humanizer::Abi {

inline constexpr std::uint32_t kAbiMajor = 1u;
inline constexpr std::uint32_t kAbiMinMinor = 4u;
inline constexpr std::uint32_t kAbiTargetMinor = 5u;
inline constexpr std::uint32_t kApiVersion = 0x00010005u;

// Exact common angular count scale from ABCurves-Lib abcurves.h.
inline constexpr double kCommonRadiansPerCount = 0.0003509487083280618;

// Exact buffer sizes mandated by ABCurves-Lib C ABI v1.5.
inline constexpr std::size_t kRendererProfileSampleCount = 256;
inline constexpr std::size_t kRawHistorySampleCount = 164;
inline constexpr std::size_t kPreparedHistorySampleCount = 160;
inline constexpr std::size_t kMaxSegmentSamples = 32;

inline constexpr std::uint32_t kCommitment8Ms = 8u;
inline constexpr std::uint32_t kCommitment16Ms = 16u;
inline constexpr std::uint32_t kCommitment32Ms = 32u;

using abc_model_handle = std::uint64_t;
using abc_planner_handle = std::uint64_t;
using abc_renderer_handle = std::uint64_t;
using abc_segment_handle = std::uint64_t;
using abc_observation_handle = std::uint64_t;
using abc_status = std::int32_t;

enum StatusCode : std::int32_t {
    ABC_OK = 0,
    ABC_INVALID_ARGUMENT = 1,
    ABC_INVALID_HANDLE = 2,
    ABC_NULL_POINTER = 3,
    ABC_INVALID_STATE = 4,
    ABC_MODEL_NOT_FOUND = 5,
    ABC_CORRUPT_MODEL = 6,
    ABC_UNSUPPORTED_VERSION = 7,
    ABC_ARCHITECTURE_MISMATCH = 8,
    ABC_TIMESTAMP_RANGE = 9,
    ABC_INSUFFICIENT_CAPACITY = 10,
    ABC_ALLOCATION_FAILURE = 11,
    ABC_RENDERER_FAILURE = 12,
    ABC_INTERNAL_ERROR = 13,
    ABC_RESOURCE_LIMIT = 14,
    ABC_STALE_OBSERVATION = 15,
    ABC_DUPLICATE_OBSERVATION = 16,
    ABC_OBSERVATION_ORDER = 17
};

enum CapabilityBits : std::uint64_t {
    ABC_CAP_PLANNER = 1,
    ABC_CAP_RENDERER = 2,
    ABC_CAP_BATCH = 4,
    ABC_CAP_HISTORY = 8,
    ABC_CAP_OBSERVATION = 16,
    ABC_CAP_SEGMENTS = 32,
    ABC_CAP_SEGMENT_RECOVERY = 64,
    ABC_CAP_API_HARDENING = 128
};

enum PlannerMode : std::uint32_t {
    ABC_MODE_MOVING = 0,
    ABC_MODE_BRAKING = 1,
    ABC_MODE_HOLDING = 2
};

enum ObservationOrdering : std::uint32_t {
    ABC_ORDER_STRICT = 0,
    ABC_ORDER_LATEST = 1,
    ABC_ORDER_CALLER = 2
};

enum TargetAvailability : std::uint32_t {
    ABC_TARGET_AVAILABLE = 0,
    ABC_TARGET_UNAVAILABLE = 1,
    ABC_TARGET_INVALIDATED = 2
};

enum TargetKind : std::uint32_t {
    ABC_TARGET_ABSOLUTE = 0,
    ABC_TARGET_RELATIVE = 1
};

struct abc_vec2 {
    double x;
    double y;
};

struct abc_sample {
    std::int64_t timestamp_us;
    abc_vec2 position;
    abc_vec2 displacement;
};

struct abc_report {
    std::int16_t dx;
    std::int16_t dy;
};

struct abc_version_info {
    std::uint32_t struct_size;
    std::uint32_t api_version;
    std::uint32_t abi_major;
    std::uint32_t abi_minor;
    std::uint32_t engine_major;
    std::uint32_t engine_minor;
    std::uint32_t engine_patch;
    std::uint32_t model_format_version;
    std::uint32_t sample_size;
    std::uint32_t vec2_size;
    std::uint32_t report_size;
    std::uint32_t options_size;
    std::uint32_t model_info_size;
    std::uint32_t state_size;
    std::uint32_t tensor_info_size;
    std::uint32_t reserved;
    std::uint64_t capabilities;
};

struct abc_model_info {
    std::uint32_t struct_size;
    std::uint32_t model_format_version;
    std::uint32_t commitment_ms;
    std::uint32_t history_samples;
    std::uint32_t prefix_samples;
    std::uint32_t forecast_samples;
    std::uint32_t coarse_tokens;
    std::uint32_t coarse_features;
    std::uint32_t hidden_units;
    std::uint32_t heads;
    std::uint32_t basis_coefficients;
    std::uint32_t tensor_count;
    std::uint64_t capabilities;
    char variant[32];
    char sha256[65];
    char reserved[7];
};

struct abc_planner_options {
    std::uint32_t struct_size;
    std::uint32_t flags;
    std::uint64_t seed;
    abc_vec2 initial_position;
    const abc_vec2* history;
    std::uint64_t history_count;
};

struct abc_planner_state {
    std::uint32_t struct_size;
    std::uint32_t mode;
    std::int64_t numerical_time_us;
    std::int64_t requested_time_us;
    std::int64_t last_decision_us;
    std::int64_t last_target_receipt_us;
    std::uint64_t decision_count;
    std::uint64_t motor_evaluations;
    std::uint64_t samples_emitted;
    std::int32_t selected_head;
    std::int32_t selected_brake_head;
    std::uint32_t pending_samples;
    std::uint32_t failed;
    abc_vec2 position;
};

struct abc_target_observation {
    std::uint32_t struct_size;
    std::uint32_t kind;
    std::uint32_t availability;
    std::uint32_t reserved;
    std::int64_t capture_time_us;
    std::int64_t receipt_time_us;
    abc_vec2 value;
};

struct abc_segment_options {
    std::uint32_t struct_size;
    std::uint32_t ordering;
    std::uint32_t flags;
    std::uint32_t reserved;
    std::int64_t max_age_us;
    std::int64_t inactivity_timeout_us;
    std::uint32_t observation_capacity;
    std::uint32_t reserved2;
};

struct abc_segment_metadata {
    std::uint32_t struct_size;
    std::uint32_t mode;
    std::uint32_t sample_count;
    std::uint32_t fresh_planning_decision;
    std::uint32_t variant_ms;
    std::uint32_t motor_inference;
    std::int32_t selected_head;
    std::int32_t selected_brake_head;
    std::uint64_t segment_id;
    std::int64_t start_timestamp_us;
    std::int64_t end_timestamp_us;
    std::int64_t first_sample_timestamp_us;
    std::int64_t last_sample_timestamp_us;
    std::int64_t duration_us;
    abc_vec2 initial_position;
    abc_vec2 final_position;
};

struct abc_segment_diagnostics {
    std::uint32_t struct_size;
    std::uint32_t availability;
    std::uint32_t last_rejection;
    std::uint32_t pending_observations;
    std::uint64_t total_segments;
    std::uint64_t fresh_planning_decisions;
    std::uint64_t decisions_with_new_observation;
    std::uint64_t decisions_without_new_observation;
    std::uint64_t stale_observations;
    std::uint64_t duplicate_observations;
    std::uint64_t out_of_order_observations;
    std::uint64_t target_unavailable_events;
    std::uint64_t target_timeout_events;
    std::uint64_t segment_generation_errors;
    std::uint64_t missed_generation_deadlines;
    std::uint64_t accepted_observations;
    std::uint64_t rejected_observations;
    std::uint64_t queue_full_observations;
    std::int64_t last_observation_age_us;
    std::int64_t last_observation_receipt_us;
    std::int64_t last_capture_us;
    std::int64_t last_receipt_us;
    std::int64_t last_apply_us;
    double last_planning_latency_us;
    abc_vec2 resolved_target;
    abc_vec2 reference_position;
};

struct abc_segment_state {
    std::uint32_t struct_size;
    std::uint32_t failure_category;
    std::uint32_t failure_reason;
    std::uint32_t reset_required;
    std::int32_t failure_status;
    std::uint32_t reserved;
    std::uint64_t generation_attempts;
    std::uint64_t last_segment_id;
    std::int64_t numerical_time_us;
    std::int64_t requested_time_us;
    std::int64_t last_attempt_start_us;
    std::int64_t last_attempt_end_us;
    std::int64_t last_segment_start_us;
    std::int64_t last_segment_end_us;
    std::int64_t relative_origin_earliest_us;
    std::int64_t relative_origin_latest_us;
    std::int64_t last_origin_error_receipt_us;
    char error_message[256];
};

static_assert(sizeof(abc_vec2) == 16, "abc_vec2 ABI layout mismatch");
static_assert(sizeof(abc_sample) == 40, "abc_sample ABI layout mismatch");
static_assert(sizeof(abc_report) == 4, "abc_report ABI layout mismatch");
static_assert(sizeof(abc_planner_options) == 48, "abc_planner_options ABI layout mismatch");
static_assert(sizeof(abc_target_observation) == 48, "abc_target_observation ABI layout mismatch");

// C ABI function pointer signatures exported by `abcurves.dll`.
using FnGetVersion = abc_status(ABC_V3_CALL*)(abc_version_info* out);
using FnCheckAbi = abc_status(ABC_V3_CALL*)(std::uint32_t major, std::uint32_t minimum_minor);
using FnStatusMessage = const char*(ABC_V3_CALL*)(abc_status status);
using FnLastError = const char*(ABC_V3_CALL*)(void);

using FnModelLoad = abc_status(ABC_V3_CALL*)(const char* utf8_directory, abc_model_handle* out);
using FnModelLoadEmbedded = abc_status(ABC_V3_CALL*)(std::uint32_t commitment_ms, abc_model_handle* out);
using FnModelGetInfo = abc_status(ABC_V3_CALL*)(abc_model_handle model, abc_model_info* out);
using FnModelRelease = abc_status(ABC_V3_CALL*)(abc_model_handle model);

using FnPlannerOptionsInit = abc_status(ABC_V3_CALL*)(abc_planner_options* out, std::uint32_t struct_size);
using FnPlannerCreate = abc_status(ABC_V3_CALL*)(abc_model_handle model, const abc_planner_options* options, abc_planner_handle* out);
using FnPlannerDestroy = abc_status(ABC_V3_CALL*)(abc_planner_handle planner);
using FnPlannerReset = abc_status(ABC_V3_CALL*)(abc_planner_handle planner, std::uint64_t seed);
using FnPlannerResetSession = abc_status(ABC_V3_CALL*)(abc_planner_handle planner);
using FnPlannerReinitialize = abc_status(ABC_V3_CALL*)(abc_planner_handle planner, const abc_planner_options* options);
using FnPrepareHistory = abc_status(ABC_V3_CALL*)(const abc_vec2* raw, std::uint64_t raw_count,
                                                  abc_vec2 current_position, abc_vec2* prepared,
                                                  std::uint64_t capacity, abc_vec2* filtered_anchor);

using FnSegmentOptionsInit = abc_status(ABC_V3_CALL*)(abc_segment_options* out, std::uint32_t size);
using FnSegmentCreate = abc_status(ABC_V3_CALL*)(abc_planner_handle planner, const abc_segment_options* options, abc_segment_handle* out);
using FnSegmentDestroy = abc_status(ABC_V3_CALL*)(abc_segment_handle controller);
using FnSegmentSubmitObservation = abc_status(ABC_V3_CALL*)(abc_segment_handle controller, const abc_target_observation* observation);
using FnSegmentRequiredCapacity = abc_status(ABC_V3_CALL*)(abc_segment_handle controller, std::uint64_t* out);
using FnSegmentNext = abc_status(ABC_V3_CALL*)(abc_segment_handle controller, abc_sample* output,
                                               std::uint64_t capacity, std::uint64_t* written,
                                               abc_segment_metadata* metadata);
using FnSegmentGetState = abc_status(ABC_V3_CALL*)(abc_segment_handle controller, abc_segment_state* out);
using FnSegmentResetSession = abc_status(ABC_V3_CALL*)(abc_segment_handle controller);
using FnSegmentClearPendingObservations = abc_status(ABC_V3_CALL*)(abc_segment_handle controller);

using FnRendererCreate = abc_status(ABC_V3_CALL*)(const char* utf8_model_file, abc_renderer_handle* out);
using FnRendererCreateEmbedded = abc_status(ABC_V3_CALL*)(abc_renderer_handle* out);
using FnRendererDestroy = abc_status(ABC_V3_CALL*)(abc_renderer_handle renderer);
using FnRendererSetProfile = abc_status(ABC_V3_CALL*)(abc_renderer_handle renderer, const abc_report* profile, std::uint64_t count);
using FnRendererReset = abc_status(ABC_V3_CALL*)(abc_renderer_handle renderer, std::uint64_t seed);
using FnRendererStep = abc_status(ABC_V3_CALL*)(abc_renderer_handle renderer, abc_vec2 native_count_intent, abc_report* out);
using FnRendererStepBatch = abc_status(ABC_V3_CALL*)(abc_renderer_handle renderer, const abc_vec2* intents,
                                                     std::uint64_t count, abc_report* output,
                                                     std::uint64_t capacity, std::uint64_t* written);
using FnSegmentRender = abc_status(ABC_V3_CALL*)(abc_renderer_handle renderer, const abc_sample* samples,
                                                 std::uint64_t count, const abc_segment_metadata* metadata,
                                                 double radians_per_native_count, abc_report* output,
                                                 std::uint64_t capacity, std::uint64_t* written);

} // namespace OW::Humanizer::Abi
