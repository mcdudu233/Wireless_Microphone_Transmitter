#pragma once

#include <cstdint>

namespace power::battery
{
  // 沿用电量字节：254 表示 USB 供电但未确认电池，255 表示电量未知。
  constexpr uint8_t USB_ONLY = 254;
  constexpr uint8_t UNAVAILABLE = UINT8_MAX;

  struct Status
  {
    uint8_t percent = UNAVAILABLE;
    bool usbSupply = false;
    bool charging = false;
    bool hasBattery() const { return percent <= 100; }
    uint8_t wirePercent() const { return hasBattery() ? percent : usbSupply ? USB_ONLY : UNAVAILABLE; }
  };

  // 仅由电源任务更新。GPIO ISR 的累计边沿数可捕捉窄脉冲，避免 ADC 采样混叠。
  // UMW TP4057 无电池时 CHRG 约 20Hz 闪烁；正常充电是持续低电平。
  class Monitor
  {
  public:
    Status update(uint32_t now, uint16_t vccMv, uint16_t batMv,
                  bool chargeLow, uint32_t chargeEdges, int16_t biasMv = 0,
                  uint16_t minMv = 3600, uint16_t maxMv = 4200)
    {
      const bool voltageValid = batMv >= 1500 && batMv <= 4500;
      if (!initialized)
      {
        initialized = true;
        status.usbSupply = vccMv > 4300;
        previousEdges = chargeEdges;
        edgeWindowAt = now;
        usbCandidate = status.usbSupply;
        if (!status.usbSupply && voltageValid)
          confirmBattery(batMv);
      }

      // 供电判定留出 200mV 迟滞，再确认 200ms，短暂 VCC 压降不会撤掉闪电。
      const bool usb = vccMv >= 4400 ? true : vccMv <= 4200 ? false : status.usbSupply;
      if (usb != usbCandidate)
      {
        usbCandidate = usb;
        usbCandidateAt = now;
      }
      if (usb != status.usbSupply && now - usbCandidateAt >= 200)
      {
        status.usbSupply = usb;
        // 供电来源变化不代表电池被拔除；保留已有电量，仍由脉冲/无效电压检测拔除。
        stableVoltage = false;
        pulseDetected = false;
        windowEdges = 0;
        edgeWindowAt = now;
      }

      const uint32_t edges = chargeEdges - previousEdges;
      previousEdges = chargeEdges;
      if (now - edgeWindowAt >= 1000)
      {
        edgeWindowAt = now;
        windowEdges = 0;
      }
      if (status.usbSupply && edges != 0)
      {
        // 少量毛刺只影响去抖；一秒内至少三次脉冲才判定无电池。
        windowEdges += edges > 6 ? 6 : edges;
        if (!status.hasBattery())
          stableVoltageAt = now;
        if (windowEdges >= 6)
        {
          pulseDetected = true;
          lastPulseAt = now;
          invalidateBattery();
          stableVoltage = false;
          edgeWindowAt = now;
          windowEdges = 0;
        }
      }

      if (!voltageValid)
      {
        stableVoltage = false;
        if (!invalidVoltage)
        {
          invalidVoltage = true;
          invalidVoltageAt = now;
        }
        if (now - invalidVoltageAt >= 300)
          invalidateBattery();
      }
      else
      {
        invalidVoltage = false;
        const int delta = int(batMv) - int(stableVoltageMv);
        if (!stableVoltage || delta > 120 || delta < -120)
        {
          stableVoltage = true;
          stableVoltageMv = batMv;
          stableVoltageAt = now;
        }
        if (!status.hasBattery() &&
            (!status.usbSupply ||
             (now - stableVoltageAt >= 3000 &&
              (!pulseDetected || now - lastPulseAt >= 3000))))
        {
          confirmBattery(batMv);
          pulseDetected = false;
        }
        if (status.hasBattery())
        {
          filteredMv = static_cast<uint16_t>((uint32_t(filteredMv) * 7 + batMv + 4) / 8);
          const int corrected = int(filteredMv) + biasMv;
          const uint8_t percent = corrected <= minMv ? 0 : corrected >= maxMv ? 100 :
                                  static_cast<uint8_t>(((corrected - minMv) * 100 + (maxMv - minMv) / 2) /
                                                       (maxMv - minMv));
          const int difference = int(percent) - int(status.percent);
          if (status.percent == UNAVAILABLE || difference >= 2 || difference <= -2 ||
              percent == 0 || percent == 100)
            status.percent = percent;
        }
      }

      if (!status.usbSupply || !status.hasBattery())
      {
        status.charging = false;
        chargeCandidate = false;
        chargeCandidateAt = now;
      }
      else
      {
        if (chargeLow != chargeCandidate)
        {
          chargeCandidate = chargeLow;
          chargeCandidateAt = now;
        }
        // 启动确认 200ms；结束确认 1500ms，滤掉充电中偶发的短暂高电平。
        if (chargeLow != status.charging &&
            now - chargeCandidateAt >= (chargeLow ? 200U : 1500U))
          status.charging = chargeLow;
      }
      return status;
    }

  private:
    void confirmBattery(uint16_t batMv)
    {
      filteredMv = batMv;
      status.percent = 0;
    }
    void invalidateBattery()
    {
      status.percent = UNAVAILABLE;
      status.charging = false;
      chargeCandidate = false;
    }

    Status status;
    bool initialized = false;
    bool usbCandidate = false;
    uint32_t usbCandidateAt = 0;
    bool chargeCandidate = false;
    uint32_t chargeCandidateAt = 0;
    bool stableVoltage = false;
    uint16_t stableVoltageMv = 0;
    uint32_t stableVoltageAt = 0;
    bool invalidVoltage = false;
    uint32_t invalidVoltageAt = 0;
    bool pulseDetected = false;
    uint32_t lastPulseAt = 0;
    uint32_t previousEdges = 0;
    uint32_t edgeWindowAt = 0;
    uint32_t windowEdges = 0;
    uint16_t filteredMv = 0;
  };
}
