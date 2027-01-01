#include <iostream>
#include <stdexcept>
#include <vector>

#include "esp_task_wdt.h"

namespace {

struct FakeWatchdogAdapter {
    esp_err_t status_result = ESP_OK;
    esp_err_t add_result = ESP_OK;
    int status_calls = 0;
    int add_calls = 0;
    TaskHandle_t status_task = nullptr;
    TaskHandle_t add_task = nullptr;
};

FakeWatchdogAdapter fake;
std::vector<esp_err_t> checked_errors;

struct FakeError : std::runtime_error {
    explicit FakeError(esp_err_t error)
        : std::runtime_error("ESP_ERROR_CHECK"), error(error) {}
    esp_err_t error;
};

void fake_error_check(esp_err_t error) {
    checked_errors.push_back(error);
    if (error != ESP_OK) {
        throw FakeError(error);
    }
}

void reset_fake(esp_err_t status, esp_err_t add) {
    fake = FakeWatchdogAdapter{};
    fake.status_result = status;
    fake.add_result = add;
    checked_errors.clear();
}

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

} // namespace

esp_err_t esp_task_wdt_status(TaskHandle_t task_handle) {
    ++fake.status_calls;
    fake.status_task = task_handle;
    return fake.status_result;
}

esp_err_t esp_task_wdt_add(TaskHandle_t task_handle) {
    ++fake.add_calls;
    fake.add_task = task_handle;
    return fake.add_result;
}

#define ESP_ERROR_CHECK(error) fake_error_check(error)
#include "../../lib/tdeck_ui/UI/LVGL/LVGLWatchdog.h"

int main() {
    reset_fake(ESP_ERR_NOT_FOUND, ESP_OK);
    UI::LVGL::subscribe_to_watchdog();
    expect(fake.status_calls == 1, "unsubscribed task queries status");
    expect(fake.add_calls == 1, "unsubscribed task is added");
    expect(fake.status_task == nullptr && fake.add_task == nullptr,
           "registration uses the current task");
    expect(checked_errors == std::vector<esp_err_t>{ESP_OK},
           "successful add is checked");

    reset_fake(ESP_OK, ESP_FAIL);
    UI::LVGL::subscribe_to_watchdog();
    expect(fake.status_calls == 1, "subscribed task queries status");
    expect(fake.add_calls == 0, "already-subscribed task is not added twice");
    expect(checked_errors == std::vector<esp_err_t>{ESP_OK},
           "already-subscribed status is accepted");

    reset_fake(ESP_ERR_INVALID_STATE, ESP_OK);
    bool status_failed = false;
    try {
        UI::LVGL::subscribe_to_watchdog();
    } catch (const FakeError& error) {
        status_failed = error.error == ESP_ERR_INVALID_STATE;
    }
    expect(status_failed, "status failure follows startup error policy");
    expect(fake.add_calls == 0, "status failure does not attempt registration");

    reset_fake(ESP_ERR_NOT_FOUND, ESP_FAIL);
    bool add_failed = false;
    try {
        UI::LVGL::subscribe_to_watchdog();
    } catch (const FakeError& error) {
        add_failed = error.error == ESP_FAIL;
    }
    expect(add_failed, "add failure follows startup error policy");
    expect(fake.add_calls == 1, "failed add is attempted once");
    expect(checked_errors == std::vector<esp_err_t>{ESP_FAIL},
           "failed add result reaches ESP_ERROR_CHECK");

    std::cout << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
