// Copyright (c) 2024 microReticulum contributors
// SPDX-License-Identifier: MIT

#ifndef UI_LVGL_LVGLWATCHDOG_H
#define UI_LVGL_LVGLWATCHDOG_H

#include "esp_task_wdt.h"

namespace UI {
namespace LVGL {

// Subscribe the current task without treating an existing subscription as an
// error. Status and registration failures use the same ESP_ERROR_CHECK policy
// as the other startup watchdog registration paths.
inline void subscribe_to_watchdog() {
    const esp_err_t status = esp_task_wdt_status(nullptr);
    if (status == ESP_ERR_NOT_FOUND) {
        ESP_ERROR_CHECK(esp_task_wdt_add(nullptr));
    } else {
        ESP_ERROR_CHECK(status);
    }
}

} // namespace LVGL
} // namespace UI

#endif // UI_LVGL_LVGLWATCHDOG_H
