#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

#if defined(ARDUINO) || defined(MEMORY_INSTRUMENTATION_ENABLED)
#include <freertos/task.h>
#endif

namespace RNS { namespace Instrumentation {

// ESP-IDF 4.4 on ESP32-S3 returns bytes from uxTaskGetStackHighWaterMark().
static const uint32_t STACK_LOW_THRESHOLD_BYTES = 256;
static const char STACK_BYTES_KEY[] = "stack_bytes";
static const char STACK_LEGACY_KEY[] = "stack";

struct StackTelemetrySample {
    uint32_t bytes;
    bool low;
};

struct StackTelemetryRecord {
    uint32_t bytes;
    bool legacy_scaled;
};

template <typename Task, typename HighWaterMarkReader>
StackTelemetrySample sampleStackTelemetry(Task task, HighWaterMarkReader reader) {
    const uint32_t bytes = static_cast<uint32_t>(reader(task));
    StackTelemetrySample sample = {bytes, bytes < STACK_LOW_THRESHOLD_BYTES};
    return sample;
}

inline int formatStackTelemetry(char* buffer, std::size_t size, const char* task_name,
                                const StackTelemetrySample& sample) {
    return std::snprintf(buffer, size, "%s=%u bytes", task_name, sample.bytes);
}

template <typename Store, typename Task, typename HighWaterMarkReader>
StackTelemetrySample storeStackTelemetry(Store& store, Task task,
                                         HighWaterMarkReader reader) {
    const StackTelemetrySample sample = sampleStackTelemetry(task, reader);
    store.putUInt(STACK_BYTES_KEY, sample.bytes);
    return sample;
}

template <typename Store>
StackTelemetryRecord readStackTelemetry(Store& store) {
    StackTelemetryRecord record = {0, false};
    if (store.isKey(STACK_BYTES_KEY)) {
        record.bytes = store.getUInt(STACK_BYTES_KEY, 0);
    } else if (store.isKey(STACK_LEGACY_KEY)) {
        // The old writer multiplied the API's byte reading by four.
        record.bytes = store.getUInt(STACK_LEGACY_KEY, 0);
        record.legacy_scaled = true;
    }
    return record;
}

#if defined(ARDUINO) || defined(MEMORY_INSTRUMENTATION_ENABLED)
inline uint32_t stackHighWaterMarkBytes(TaskHandle_t task) {
    return static_cast<uint32_t>(uxTaskGetStackHighWaterMark(task));
}
#endif

}} // namespace RNS::Instrumentation
