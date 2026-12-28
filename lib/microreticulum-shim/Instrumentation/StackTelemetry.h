#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace RNS { namespace Instrumentation {

// ESP-IDF 4.4.7 returns the task stack high-water mark in bytes.
// Keep the existing warning policy separate from any future safety margin.
constexpr uint32_t STACK_LOW_WARNING_BYTES = 256U;

// Corrected NVS breadcrumbs use the stack_bytes key. Older breadcrumbs only
// have stack, whose value was raw bytes multiplied by four. Key presence lets
// boot diagnostics distinguish them without reinterpreting old data.
constexpr uint8_t STACK_UNITS_LEGACY_X4 = 0U;
constexpr uint8_t STACK_UNITS_BYTES = 1U;

template <typename TaskHandle, typename StackApi>
uint32_t stackHighWaterMarkBytes(TaskHandle task, StackApi&& api) {
    return static_cast<uint32_t>(api(task));
}

template <typename Sample>
void sampleStackHighWaterMarksBytes(uint32_t* bytes, std::size_t count, Sample&& sample) {
    for (std::size_t i = 0; i < count; ++i) {
        bytes[i] = static_cast<uint32_t>(sample(i));
    }
}

inline bool stackLowWarning(uint32_t bytes) {
    return bytes < STACK_LOW_WARNING_BYTES;
}

inline int formatStackTelemetry(char* output, std::size_t size,
                                const char* task_name, uint32_t bytes) {
    return std::snprintf(output, size, "%s=%u bytes ", task_name, bytes);
}

inline int formatStackPersisted(char* output, std::size_t size,
                                uint32_t stored, uint8_t units) {
    if (units == STACK_UNITS_BYTES) {
        return std::snprintf(output, size, "stack_bytes=%u", stored);
    }
    return std::snprintf(output, size, "stack_legacy_x4=%u", stored);
}

}}  // namespace RNS::Instrumentation
