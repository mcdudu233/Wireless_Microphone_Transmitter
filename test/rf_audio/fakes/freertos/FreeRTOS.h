#pragma once
#include <mutex>
using SemaphoreHandle_t = std::mutex *;
constexpr unsigned portMAX_DELAY = UINT32_MAX;
constexpr int pdTRUE = 1;
