#include "../../lib/microreticulum-shim/Instrumentation/StackTelemetry.h"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

using RNS::Instrumentation::StackTelemetryRecord;
using RNS::Instrumentation::StackTelemetrySample;
using RNS::Instrumentation::formatStackTelemetry;
using RNS::Instrumentation::readStackTelemetry;
using RNS::Instrumentation::sampleStackTelemetry;
using RNS::Instrumentation::storeStackTelemetry;

static int g_pass = 0;
static int g_fail = 0;

static void expect_true(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

#define RUN(name)                                                              \
    do {                                                                       \
        try {                                                                  \
            name();                                                            \
            ++g_pass;                                                          \
            std::printf("PASS %s\n", #name);                                 \
        } catch (const std::exception& error) {                                \
            ++g_fail;                                                          \
            std::printf("FAIL %s: %s\n", #name, error.what());               \
        }                                                                      \
    } while (0)

struct FakeStore {
    bool has_bytes = false;
    bool has_legacy = false;
    uint32_t bytes = 0;
    uint32_t legacy = 0;
    std::string written_key;
    uint32_t written_value = 0;
    int writes = 0;

    bool isKey(const char* key) const {
        if (std::strcmp(key, "stack_bytes") == 0) return has_bytes;
        if (std::strcmp(key, "stack") == 0) return has_legacy;
        return false;
    }

    uint32_t getUInt(const char* key, uint32_t fallback) const {
        if (std::strcmp(key, "stack_bytes") == 0) return has_bytes ? bytes : fallback;
        if (std::strcmp(key, "stack") == 0) return has_legacy ? legacy : fallback;
        return fallback;
    }

    void putUInt(const char* key, uint32_t value) {
        written_key = key;
        written_value = value;
        ++writes;
    }
};

static void raw_byte_samples_and_threshold() {
    const uint32_t values[] = {0, 128, 255, 256, 257};
    for (uint32_t value : values) {
        int calls = 0;
        auto reader = [&](int) -> uint32_t {
            ++calls;
            return value;
        };
        const StackTelemetrySample sample = sampleStackTelemetry(0, reader);
        expect_true(sample.bytes == value, "raw high-water mark was changed");
        expect_true(calls == 1, "high-water mark was sampled more than once");
        expect_true(sample.low == (value < 256), "low-stack threshold changed");
    }
}

static void formatted_output_labels_bytes() {
    const uint32_t values[] = {0, 128, 255, 256, 257};
    for (uint32_t value : values) {
        int calls = 0;
        auto reader = [&](int) -> uint32_t {
            ++calls;
            return value;
        };
        const StackTelemetrySample sample = sampleStackTelemetry(0, reader);
        char actual[64];
        char expected[64];
        formatStackTelemetry(actual, sizeof(actual), "task", sample);
        std::snprintf(expected, sizeof(expected), "task=%u bytes", value);
        expect_true(std::strcmp(actual, expected) == 0, "telemetry units are not bytes");
    }
}

static void stored_output_uses_raw_bytes_and_new_key() {
    const uint32_t values[] = {0, 128, 255, 256, 257};
    for (uint32_t value : values) {
        FakeStore store;
        int calls = 0;
        auto reader = [&](int) -> uint32_t {
            ++calls;
            return value;
        };
        const StackTelemetrySample sample = storeStackTelemetry(store, 0, reader);
        expect_true(sample.bytes == value, "stored sample was scaled");
        expect_true(calls == 1, "stored sample was read more than once");
        expect_true(store.writes == 1, "breadcrumb did not store one value");
        expect_true(store.written_key == "stack_bytes", "corrected value uses legacy key");
        expect_true(store.written_value == value, "stored value is not raw bytes");
    }
}

static void persisted_records_distinguish_legacy_scaled_values() {
    FakeStore corrected;
    corrected.has_bytes = true;
    corrected.bytes = 128;
    corrected.has_legacy = true;
    corrected.legacy = 512;
    const StackTelemetryRecord corrected_record = readStackTelemetry(corrected);
    expect_true(!corrected_record.legacy_scaled, "corrected record marked as legacy");
    expect_true(corrected_record.bytes == 128, "corrected record did not win");

    FakeStore legacy;
    legacy.has_legacy = true;
    legacy.legacy = 512;
    const StackTelemetryRecord legacy_record = readStackTelemetry(legacy);
    expect_true(legacy_record.legacy_scaled, "old scaled record was not identified");
    expect_true(legacy_record.bytes == 512, "legacy value was changed");

    FakeStore empty;
    const StackTelemetryRecord empty_record = readStackTelemetry(empty);
    expect_true(!empty_record.legacy_scaled && empty_record.bytes == 0,
                "empty breadcrumb is not a corrected zero reading");
}

int main() {
    RUN(raw_byte_samples_and_threshold);
    RUN(formatted_output_labels_bytes);
    RUN(stored_output_uses_raw_bytes_and_new_key);
    RUN(persisted_records_distinguish_legacy_scaled_values);
    std::printf("%d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
