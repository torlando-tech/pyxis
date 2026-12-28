#include "../../lib/microreticulum-shim/Instrumentation/StackTelemetry.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>

namespace {

int passed = 0;
int failed = 0;

void expect(bool condition, const char* name) {
    if (condition) {
        ++passed;
    } else {
        ++failed;
        std::cerr << "FAIL: " << name << '\n';
    }
}

struct FakeStackApi {
    const uint32_t* values;
    std::size_t count;
    std::size_t calls = 0;

    uint32_t operator()(void*) {
        return values[calls++];
    }
};

}  // namespace

int main() {
    const uint32_t raw_values[] = {0, 128, 255, 256, 257};
    const char* formatted_values[] = {
        "task=0 bytes ", "task=128 bytes ", "task=255 bytes ",
        "task=256 bytes ", "task=257 bytes ",
    };
    const char* stored_values[] = {
        "stack_bytes=0", "stack_bytes=128", "stack_bytes=255",
        "stack_bytes=256", "stack_bytes=257",
    };
    const bool warning_values[] = {true, true, true, false, false};

    char stored[64];
    FakeStackApi api{raw_values, 5};
    for (std::size_t i = 0; i < 5; ++i) {
        const uint32_t sampled = RNS::Instrumentation::stackHighWaterMarkBytes(nullptr, api);
        expect(sampled == raw_values[i], "fake API bytes are returned without scaling");

        char formatted[64];
        RNS::Instrumentation::formatStackTelemetry(formatted, sizeof(formatted), "task", sampled);
        expect(std::strcmp(formatted, formatted_values[i]) == 0,
               "formatted telemetry labels raw bytes");
        RNS::Instrumentation::formatStackPersisted(
            stored, sizeof(stored), sampled, RNS::Instrumentation::STACK_UNITS_BYTES);
        expect(std::strcmp(stored, stored_values[i]) == 0,
               "stored output preserves each raw byte count");
        expect(RNS::Instrumentation::stackLowWarning(sampled) == warning_values[i],
               "256-byte warning threshold remains unchanged");
    }
    expect(api.calls == 5, "each requested sample calls the fake API once");

    uint32_t sampled[5] = {};
    FakeStackApi batch_api{raw_values, 5};
    RNS::Instrumentation::sampleStackHighWaterMarksBytes(
        sampled, 5, [&batch_api](std::size_t) { return batch_api(nullptr); });
    expect(batch_api.calls == 5, "batch sampling calls the fake API once per task");
    for (std::size_t i = 0; i < 5; ++i) {
        expect(sampled[i] == raw_values[i], "batch sampling preserves each raw byte count");
    }

    RNS::Instrumentation::formatStackPersisted(
        stored, sizeof(stored), 1028, RNS::Instrumentation::STACK_UNITS_LEGACY_X4);
    expect(std::strcmp(stored, "stack_legacy_x4=1028") == 0,
           "old persisted output remains explicitly labeled as legacy x4");

    std::cout << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
