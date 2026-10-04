#pragma once

#include "module/battery_monitor.h"

#define SLEEP_WAIT_TIME (10 * 60 * 1000) // 自动睡眠时间 10分钟

#define BUTTON_IO GPIO_NUM_9
#define BUTTON_SHUTDOWN_TIME (2 * 1000) // 长按2秒钟关机
#define BUTTON_POWERON_TIME (1 * 1000)  // 长按1秒钟开机
#define BUTTON_WAIT_TIME (1 * 1000)     // 防止唤醒时间
#define BUTTON_RELEASE_DEBOUNCE_TIME 30 // 开机后稳定松开，再接受关机长按

#define CHARGING_IO GPIO_NUM_21
#define BATTERY_MAX 4.2                 // 电池最高电压
#define BATTERY_MIN 3.6                 // 电池最低电压
#define BATTERY_NOTIFY_LOW_PERCENT 20.0 // 电量提示过低百分比
#define BATTERY_ALERT_LOW_PERCENT 5.0   // 电量警告过低百分比
#define BATTERY_LOW_PERCENT 3.0         // 电量过低百分比

#define ADC_BAT_IO GPIO_NUM_1
#define ADC_VCC_IO GPIO_NUM_4
#define ADC_POWER_SUPPLY 4.3 // 判断USB还是电池供电的分界线 4.3V

namespace power
{
  using BatteryStatus = battery::Status;
  void setup();

  // 深度睡眠
  void deepSleep(bool withLight = true);

  // 获取电压
  double getVCCVoltage();
  double getBATVoltage();
  // 获取供电方式
  bool isUSBSupply();
  bool isBATSupply();
  // 单次原子读取稳定状态；RF 两条路径都必须从同一个快照取电量和充电标志。
  BatteryStatus getBatteryStatus();
  // 是否正在充电（已去抖，并排除 TP4057 的无电池脉冲）
  bool isCharging();
  // 获取电量
  double getBATPercent();
  // 最近一次片上温度采样；INT8_MIN 表示传感器不可用。
  int8_t getCpuTemperatureCelsius();
}
