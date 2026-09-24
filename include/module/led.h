#pragma once

#include "stdint.h"
#include "llrgb.h"

#define LED_NUM 1
#define LED_IO GPIO_NUM_8

namespace led
{
  void setup();

  // 设置灯珠颜色
  void black();
  void red();
  void green();
  void blue();
  void rgb(uint8_t r, uint8_t g, uint8_t b);
  void rgb(uint32_t color);
  void rgb(rgb_t rgb);
  // 设置亮度 0~100%
  void brightness(float v);

  // 仅由电源任务刷新灯效；连接状态来自 RF，关机和低电量优先显示。
  void updateStatus(bool connected, bool batteryLow, bool batteryCritical,
                    bool shutdownHeld, uint8_t shutdownProgress, uint32_t nowMs);
  // RF 模式主动切换时忽略预期的旧链路断开（可从 RF 任务调用）。
  void notifyHandover();
}
