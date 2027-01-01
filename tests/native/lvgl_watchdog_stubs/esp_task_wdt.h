#ifndef ESP_TASK_WDT_H
#define ESP_TASK_WDT_H

using esp_err_t = int;
using TaskHandle_t = void*;

constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
constexpr esp_err_t ESP_ERR_INVALID_STATE = 0x103;
constexpr esp_err_t ESP_ERR_NOT_FOUND = 0x105;

esp_err_t esp_task_wdt_status(TaskHandle_t task_handle);
esp_err_t esp_task_wdt_add(TaskHandle_t task_handle);

#endif
