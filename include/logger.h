#pragma once

#include "Arduino.h"
#include "esp_log.h"

#define LOGGER_TAG (__FILE_NAME__)

#define LOGGER_DEBUG(msg, ...) ESP_LOGD(LOGGER_TAG, msg, ##__VA_ARGS__)
#define LOGGER_INFO(msg, ...) ESP_LOGI(LOGGER_TAG, msg, ##__VA_ARGS__)
#define LOGGER_WARN(msg, ...) ESP_LOGW(LOGGER_TAG, msg, ##__VA_ARGS__)
#define LOGGER_ERROR(msg, ...) ESP_LOGE(LOGGER_TAG, msg, ##__VA_ARGS__)

namespace logger
{
  void setup();
}
