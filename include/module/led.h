#pragma once

#include "stdint.h"
#include "llrgb.h"
#include "config.h"

#define LED_NUM 1
#define LED_IO GPIO_NUM_8

namespace led
{
  enum class LinkPhase : uint8_t
  {
    WAITING,
    CONNECTING,
    CONNECTED,
  };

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

  // RF 回调只发布状态，不直接驱动灯珠；电源任务是唯一的常规灯光写入者。
  void setRadioState(RFMode mode, LinkPhase phase);
  void setRadioPhase(LinkPhase phase);
  // 开机/异常复位提示由灯光任务播放，不延后 RF 初始化。
  void queuePowerOnCue();
  void queueBootWarningCue();
  void updateStatus(bool batteryLow, bool batteryCritical,
                    bool shutdownHeld, uint8_t shutdownProgress, uint32_t nowMs);
  // RF 模式主动切换时忽略预期的旧链路断开（可从 RF 任务调用）。
  void notifyHandover();
}
