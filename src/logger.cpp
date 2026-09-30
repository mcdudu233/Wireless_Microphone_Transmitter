#include "logger.h"
#include "esp_log.h"
#include <atomic>

static std::atomic<bool> diagnostic_logging{true};

bool logger::diagnostics_enabled() { return diagnostic_logging.load(std::memory_order_relaxed); }

void logger::apply_developer(const DeveloperSettings &settings)
{
  diagnostic_logging.store(settings.diagnostics, std::memory_order_relaxed);
#if defined(BUILD_RELEASE)
  const esp_log_level_t default_level = ESP_LOG_WARN;
#else
  const esp_log_level_t default_level = ESP_LOG_INFO;
#endif
  const esp_log_level_t levels[] = {default_level, ESP_LOG_NONE, ESP_LOG_WARN, ESP_LOG_INFO, ESP_LOG_DEBUG};
  esp_log_level_set("*", levels[settings.logLevel <= 4 ? settings.logLevel : 0]);
}


#include "esp_system.h"

static const char *reset_reason_name(esp_reset_reason_t reason)
{
  switch (reason)
  {
  case ESP_RST_POWERON:
    return "power-on";
  case ESP_RST_EXT:
    return "external-pin";
  case ESP_RST_SW:
    return "software";
  case ESP_RST_PANIC:
    return "panic";
  case ESP_RST_INT_WDT:
    return "interrupt-watchdog";
  case ESP_RST_TASK_WDT:
    return "task-watchdog";
  case ESP_RST_WDT:
    return "watchdog";
  case ESP_RST_DEEPSLEEP:
    return "deep-sleep-wakeup";
  case ESP_RST_BROWNOUT:
    return "brownout";
  case ESP_RST_SDIO:
    return "sdio";
  case ESP_RST_USB:
    return "usb";
  case ESP_RST_JTAG:
    return "jtag";
  case ESP_RST_EFUSE:
    return "efuse";
  case ESP_RST_PWR_GLITCH:
    return "power-glitch";
  case ESP_RST_CPU_LOCKUP:
    return "cpu-lockup";
  case ESP_RST_UNKNOWN:
  default:
    return "unknown";
  }
}

void logger::setup()
{
  // 根据构建类型设置日志级别
#if defined(BUILD_RELEASE)
  esp_log_level_set("*", ESP_LOG_WARN);
#elif defined(BUILD_DEBUG)
  esp_log_level_set("*", ESP_LOG_INFO);
#endif

  // 重定向 ESP-IDF 日志输出
  // esp_log_set_vprintf(esp_apptrace_vprintf);
  // Log.begin(LOG_LEVEL_VERBOSE, &USBCDCSerial);

  LOGGER_INFO("Logger is started!");
  const esp_reset_reason_t reason = esp_reset_reason();
  LOGGER_INFO("Boot reset reason: %s (%d).", reset_reason_name(reason), static_cast<int>(reason));
}
