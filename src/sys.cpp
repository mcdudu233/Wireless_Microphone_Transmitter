#include "logger.h"
#include "config.h"
#include "sys.h"

#include "module/audio/encoder.h"
#include "module/power.h"
#include "module/rf.h"

SystemInfo systemInfo;

/* 每秒定时任务 */
static void system_handle(void *arg)
{
  // 记录CPU信息
  TaskStatus_t *tasks = NULL;
  UBaseType_t tasks_size;
  uint32_t tasktime;

  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(TASK_SYSTEM_PERIOD);
  while (true)
  {
    // 精准延时
    xTaskDelayUntil(&xLastWakeTime, xFrequency);

#ifdef SYSTEM_PRINT_INFORMATION
    // 显示电池信息
    LOGGER_INFO("Battery Information:");
    LOGGER_INFO("USB_SUPPLY=%d, VCC=%F, BAT=%F, BAT=%F%, BAT_CHARGING=%d", power::isUSBSupply(), power::getVCCVoltage(), power::getBATVoltage(), power::getBATPercent(), power::isCharging());
#endif

    // 写入系统信息
    // CPU信息
    tasks_size = uxTaskGetNumberOfTasks();
    tasks = (TaskStatus_t *)malloc(sizeof(TaskStatus_t) * tasks_size);
    tasks_size = uxTaskGetSystemState(tasks, tasks_size, &tasktime);
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
    UBaseType_t minStack = UINT32_MAX;
    char minStackTask[configMAX_TASK_NAME_LEN] = "-";
#endif
#ifdef SYSTEM_PRINT_INFORMATION
    LOGGER_INFO("CPU info:");
    LOGGER_INFO("  | Task | Percentage | Stack High |");
#endif
    for (int i = 0; i < tasks_size; i++)
    {
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
      // 全任务最小栈余量(字节),逼近0即有溢出风险
      // 必须使用快照自带水位:uxTaskGetSystemState已在临界区内计算;
      // 快照后若有任务退出,再经句柄查询会悬空(use-after-free)导致崩溃重启
      if (tasks[i].usStackHighWaterMark < minStack)
      {
        minStack = tasks[i].usStackHighWaterMark;
        strlcpy(minStackTask, tasks[i].pcTaskName, sizeof(minStackTask));
      }
#endif
#ifdef SYSTEM_PRINT_INFORMATION
      LOGGER_INFO("  | %s | %F | %uB |\n", tasks[i].pcTaskName,
                  tasks[i].ulRunTimeCounter * 100.0 / tasktime,
                  static_cast<unsigned int>(tasks[i].usStackHighWaterMark));
#endif
      // 找到空闲任务
      if (strcmp(tasks[i].pcTaskName, "IDLE0") == 0)
      {
        systemInfo.cpu0Usage = 100.0 - (tasks[i].ulRunTimeCounter * 100.0 / tasktime);
      }
      else if (strcmp(tasks[i].pcTaskName, "IDLE1") == 0)
      {
        systemInfo.cpu1Usage = 100.0 - (tasks[i].ulRunTimeCounter * 100.0 / tasktime);
      }
    }
    free(tasks);
#ifdef SYSTEM_PRINT_INFORMATION
    LOGGER_INFO("  CPU0:%F%, CPU1:%F%", systemInfo.cpu0Usage, systemInfo.cpu1Usage);
#endif

    // IRAM内存信息
    multi_heap_info_t heapInfo;
    heap_caps_get_info(&heapInfo, MALLOC_CAP_INTERNAL);
    systemInfo.iramUsedSize = heapInfo.total_allocated_bytes;
    systemInfo.iramTotalSize = heapInfo.total_allocated_bytes + heapInfo.total_free_bytes;

    // PSRAM内存信息
    heap_caps_get_info(&heapInfo, MALLOC_CAP_SPIRAM);
    systemInfo.psramUsedSize = heapInfo.total_allocated_bytes;
    systemInfo.psramTotalSize = heapInfo.total_allocated_bytes + heapInfo.total_free_bytes;

#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
    // 调试汇总:每秒一行,双核CPU占用/内存用量与最大空闲块/全任务最小栈余量/电池
    if (logger::diagnostics_enabled())
    {
    const power::BatteryStatus battery = power::getBatteryStatus();
    LOGGER_INFO("System CPU0:%.1f%% CPU1:%.1f%% IRAM:%u/%uKB(blk%uKB) PSRAM:%u/%uKB(blk%uKB) minStack:%s/%uB BAT:%.2fV(%u%%) BAT_VALID:%d VCC:%.2fV USB:%d CHG:%d",
                systemInfo.cpu0Usage, systemInfo.cpu1Usage,
                (unsigned)(systemInfo.iramUsedSize / 1024), (unsigned)(systemInfo.iramTotalSize / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                (unsigned)(systemInfo.psramUsedSize / 1024), (unsigned)(systemInfo.psramTotalSize / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024),
                minStackTask, (unsigned)minStack,
                power::getBATVoltage(), static_cast<unsigned>(battery.percent), battery.hasBattery() ? 1 : 0,
                power::getVCCVoltage(), battery.usbSupply ? 1 : 0, battery.charging ? 1 : 0);
    audio::encoder::debug_log_snapshot();
    rf::debug_log_snapshot();
    }
#endif

#ifdef SYSTEM_PRINT_INFORMATION
    LOGGER_INFO("Memory Info:");
    LOGGER_INFO("  IRAM: %d/%dKB", systemInfo.iramUsedSize / 1024, systemInfo.iramTotalSize / 1024);
    LOGGER_INFO("  PSRAM: %d/%dKB", systemInfo.psramUsedSize / 1024, systemInfo.psramTotalSize / 1024);
#endif
  }
}

void sys::setup()
{
  xTaskCreatePinnedToCore(system_handle, "system_handle", TASK_SYSTEM_STACK, NULL, TASK_SYSTEM_PRIORITY, NULL, TASK_SYSTEM_CORE);
}
