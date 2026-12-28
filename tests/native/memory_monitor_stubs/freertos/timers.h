#pragma once
#include "FreeRTOS.h"
inline TimerHandle_t xTimerCreate(const char*, uint32_t, int, void*, void (*)(TimerHandle_t)) { return nullptr; }
inline int xTimerStart(TimerHandle_t, uint32_t) { return pdPASS; }
inline int xTimerDelete(TimerHandle_t, uint32_t) { return pdPASS; }
inline int xTimerStop(TimerHandle_t, uint32_t) { return pdPASS; }
