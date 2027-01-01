#include <Instrumentation/MemoryMonitor.h>

#include <cstdarg>
#include <cstdio>
#include <stdexcept>
#include <string>

static uint32_t fake_hwm = 0;
static int hwm_calls = 0;
static std::string output;

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t) {
    ++hwm_calls;
    return fake_hwm;
}

void fake_log(const char* level, const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    output += level;
    output += ":";
    output += buffer;
    output += "\n";
}

static void expect_true(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static void check_monitor_value(uint32_t value) {
    fake_hwm = value;
    hwm_calls = 0;
    output.clear();

    RNS::Instrumentation::MemoryMonitor::logNow();

    expect_true(hwm_calls == 1, "monitor did not sample exactly once per task");
    char report[64];
    std::snprintf(report, sizeof(report), "[STACK] fake=%u bytes", value);
    expect_true(output.find(report) != std::string::npos,
                "monitor report does not contain the raw byte reading");

    const bool expect_warning = value < 256;
    expect_true((output.find("stack low") != std::string::npos) == expect_warning,
                "monitor warning threshold changed");
    if (expect_warning) {
        char warning[96];
        std::snprintf(warning, sizeof(warning),
                      "[STACK] Task 'fake' stack low: %u bytes remaining", value);
        expect_true(output.find(warning) != std::string::npos,
                    "monitor warning does not use the same raw byte reading");
    }
}

int main() {
    RNS::Instrumentation::MemoryMonitor::registerTask(
        reinterpret_cast<TaskHandle_t>(1), "fake");

    const uint32_t values[] = {0, 128, 255, 256, 257};
    int passed = 0;
    int failed = 0;
    for (uint32_t value : values) {
        try {
            check_monitor_value(value);
            ++passed;
            std::printf("PASS fake=%u\n", value);
        } catch (const std::exception& error) {
            ++failed;
            std::printf("FAIL fake=%u: %s\nOutput:\n%s\n",
                        value, error.what(), output.c_str());
        }
    }
    std::printf("%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
