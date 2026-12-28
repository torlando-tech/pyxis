#pragma once

#include <cstdint>

using TaskHandle_t = void*;
using TimerHandle_t = void*;
using UBaseType_t = unsigned int;

#define configMAX_TASK_NAME_LEN 16
#define pdMS_TO_TICKS(value) (value)
#define pdTRUE 1
#define pdPASS 1
