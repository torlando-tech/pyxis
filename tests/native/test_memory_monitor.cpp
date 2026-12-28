#include "../../lib/microreticulum-shim/Instrumentation/MemoryMonitor.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

std::vector<std::string> notices;
std::vector<std::string> warnings;
std::vector<uint32_t> stack_values;
std::size_t stack_calls = 0;
int passed = 0;
int failed = 0;

void expect(bool condition, const char* name) {
    if (condition) {
        ++passed;
    } else {
        ++failed;
        std::fprintf(stderr, "FAIL: %s\n", name);
    }
}

}  // namespace

void stack_test_log(const char* kind, const char* format, ...) {
    char buffer[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (std::string(kind) == "warning") {
        warnings.emplace_back(buffer);
    } else {
        notices.emplace_back(buffer);
    }
}

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t) {
    const uint32_t value = stack_calls < stack_values.size()
        ? stack_values[stack_calls]
        : 999;
    ++stack_calls;
    return value;
}

int main() {
    // A second value makes an accidental warning-path re-sample visible.
    stack_values = {128, 999};
    RNS::Instrumentation::MemoryMonitor::registerTask(
        reinterpret_cast<TaskHandle_t>(0x1), "main");
    RNS::Instrumentation::MemoryMonitor::logNow();

    std::string stack_report;
    for (const auto& line : notices) {
        if (line.find("[STACK]") != std::string::npos) {
            stack_report = line;
        }
    }
    std::string stack_warning;
    for (const auto& line : warnings) {
        if (line.find("[STACK]") != std::string::npos) {
            stack_warning = line;
        }
    }

    expect(stack_calls == 1, "MemoryMonitor samples once for report and warning");
    expect(stack_report.find("main=128 bytes") != std::string::npos,
           "MemoryMonitor report uses the raw sampled bytes");
    expect(stack_warning.find("main' stack low: 128 bytes remaining") != std::string::npos,
           "MemoryMonitor warning uses the same raw sample");

    std::printf("%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
