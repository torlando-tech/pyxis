#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
using UBaseType_t = uint32_t;
using StackType_t = uint32_t;
using TaskHandle_t = void*;
using TimerHandle_t = void*;
#define configMAX_TASK_NAME_LEN 16
#define pdMS_TO_TICKS(value) (value)
#define pdTRUE 1
#define pdPASS 1
