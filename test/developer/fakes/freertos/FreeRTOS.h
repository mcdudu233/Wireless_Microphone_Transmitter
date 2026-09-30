#pragma once
#include <cassert>
#include <cstdint>
using SemaphoreHandle_t=unsigned *;
using portMUX_TYPE=int;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) (++*(x))
#define portEXIT_CRITICAL(x) (--*(x))
#define portMAX_DELAY UINT32_MAX
#define pdTRUE 1
inline SemaphoreHandle_t xSemaphoreCreateMutex() { return new unsigned(0); }
inline bool xSemaphoreTake(SemaphoreHandle_t lock,unsigned) { assert(*lock==0);++*lock;return true; }
inline void xSemaphoreGive(SemaphoreHandle_t lock) { assert(*lock==1);--*lock; }
