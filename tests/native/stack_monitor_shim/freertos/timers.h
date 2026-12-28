#pragma once

#include "FreeRTOS.h"

using TimerCallbackFunction_t = void (*)(TimerHandle_t);

inline TimerHandle_t xTimerCreate(const char*, uint32_t, int, void*,
                                  TimerCallbackFunction_t) {
    return nullptr;
}
inline int xTimerStart(TimerHandle_t, uint32_t) { return pdPASS; }
inline int xTimerDelete(TimerHandle_t, uint32_t) { return pdPASS; }
inline int xTimerStop(TimerHandle_t, uint32_t) { return pdPASS; }
