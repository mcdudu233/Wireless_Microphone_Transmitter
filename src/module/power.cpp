#include "logger.h"
#include "config.h"
#include "module/power.h"
#include "module/led.h"
#include "module/rf.h"

#include "driver/rtc_io.h"
#include "driver/temperature_sensor.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include <algorithm>
#include <atomic>
#include <cmath>

static temperature_sensor_handle_t cpuTemperatureSensor = nullptr;
static std::atomic<int8_t> cpuTemperatureCelsius{INT8_MIN};
static power::battery::Monitor batteryMonitor;
static portMUX_TYPE chargingEdgeMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t chargingEdges = 0;
static std::atomic<uint32_t> batteryStatus{power::battery::UNAVAILABLE};
static std::atomic<uint32_t> batteryVoltages{0};

static void ARDUINO_ISR_ATTR charging_edge()
{
  portENTER_CRITICAL_ISR(&chargingEdgeMux);
  ++chargingEdges;
  portEXIT_CRITICAL_ISR(&chargingEdgeMux);
}

static void battery_sample(uint32_t now)
{
  uint32_t vccMv = 0;
  uint32_t batMv = 0;
  for (uint8_t i = 0; i < 4; ++i)
  {
    vccMv += analogReadMilliVolts(ADC_VCC_IO);
    batMv += analogReadMilliVolts(ADC_BAT_IO);
  }
  vccMv = vccMv * 3 / 4;
  batMv = batMv * 2 / 4;
  // 旧固件可能在未充满时强行校准到 4.2V；只接受合理的小偏移。
  const float bias = config::config.battery.bias;
  const int16_t biasMv = config::config.battery.isCorrected && std::isfinite(bias) && std::fabs(bias) <= 0.15f
                            ? static_cast<int16_t>(std::lround(bias * 1000)) : 0;
  portENTER_CRITICAL(&chargingEdgeMux);
  const uint32_t edges = chargingEdges;
  portEXIT_CRITICAL(&chargingEdgeMux);
  const power::BatteryStatus state = batteryMonitor.update(
      now, static_cast<uint16_t>(vccMv), static_cast<uint16_t>(batMv),
      digitalRead(CHARGING_IO) == LOW, edges, biasMv,
      static_cast<uint16_t>(BATTERY_MIN * 1000), static_cast<uint16_t>(BATTERY_MAX * 1000));
  batteryVoltages.store((vccMv << 16) | batMv, std::memory_order_relaxed);
  batteryStatus.store(uint32_t(state.percent) | (uint32_t(state.usbSupply) << 8) |
                          (uint32_t(state.charging) << 9), std::memory_order_release);
}

static void power_handle(void *arg)
{
  // 按钮状态
  bool buttonDown = false;
  unsigned long buttonLastTime = 0;
  bool buttonReady = false;
  bool buttonReleasePending = false;
  unsigned long buttonReleaseTime = 0;

  // 电池状态
  uint8_t lowBatterySamples = 0;
  unsigned long batterySampleLastTime = millis() - 100;
  unsigned long temperatureSampleLastTime = millis() - 1000;

  // 待机状态
  unsigned long waitLastTime = millis();

  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(TASK_POWER_PERIOD);
  while (true)
  {
    xTaskDelayUntil(&xLastWakeTime, xFrequency);

    // 与接收器保持连接期间(含音频传输)不计入自动睡眠计时;
    // 仅从断开时刻起计时,超时仍未重连才深睡
    unsigned long nowTime = millis();
    const DeveloperSettings tuning = config::developer_snapshot();
    if (rf::isConnected())
    {
      waitLastTime = nowTime;
    }
    else if (tuning.sleepMinutes != 0 && nowTime - waitLastTime > uint32_t(tuning.sleepMinutes) * 60000U)
    {
      power::deepSleep();
    }

    // 开机长按必须先稳定松开，避免同一次按住立即显示红灯并触发关机。
    // 只屏蔽关机手势，不阻塞 RF 初始化、电池保护或状态灯刷新。
    const bool buttonPressed = digitalRead(BUTTON_IO) == LOW;
    if (!buttonReady)
    {
      if (buttonPressed)
        buttonReleasePending = false;
      else if (!buttonReleasePending)
      {
        buttonReleasePending = true;
        buttonReleaseTime = nowTime;
      }
      else if (nowTime - buttonReleaseTime >= BUTTON_RELEASE_DEBOUNCE_TIME)
        buttonReady = true;
    }

    // 重新按住才开始关机计时。
    if (buttonReady && buttonPressed)
    {
      if (!buttonDown)
        buttonLastTime = nowTime;
      buttonDown = true;
      if (nowTime - buttonLastTime > BUTTON_SHUTDOWN_TIME)
        power::deepSleep();
    }
    else
      buttonDown = false;

    // 只有电源任务读 ADC。RF/系统监控读取缓存，不再并发采样和拼接瞬时状态。
    if (nowTime - batterySampleLastTime >= 100)
    {
      batterySampleLastTime = nowTime;
      battery_sample(nowTime);
    }
    const power::BatteryStatus battery = power::getBatteryStatus();
    if (nowTime - temperatureSampleLastTime >= 1000)
    {
      temperatureSampleLastTime = nowTime;
      lowBatterySamples = battery.hasBattery() && !battery.usbSupply &&
                                  battery.percent <= BATTERY_LOW_PERCENT
                              ? (uint8_t)std::min<int>(lowBatterySamples + 1, 3)
                              : 0;
      if (cpuTemperatureSensor != nullptr)
      {
        float celsius = 0;
        cpuTemperatureCelsius.store(temperature_sensor_get_celsius(cpuTemperatureSensor, &celsius) == ESP_OK &&
                                            std::isfinite(celsius) && celsius >= -10 && celsius <= 100
                                        ? static_cast<int8_t>(std::lround(celsius))
                                        : INT8_MIN);
      }
    }

    // 电池过低时关机；灯效按当前状态统一计算，不再恢复可能过期的旧颜色。
    if (!battery.usbSupply && battery.hasBattery() && lowBatterySamples >= 3)
      power::deepSleep();

    const bool onBattery = !battery.usbSupply && battery.hasBattery();
    const uint32_t heldMs = buttonDown ? std::min<uint32_t>(nowTime - buttonLastTime, BUTTON_SHUTDOWN_TIME) : 0;
    const uint8_t shutdownProgress = static_cast<uint8_t>(heldMs * 255 / BUTTON_SHUTDOWN_TIME);
    led::updateStatus(onBattery && battery.percent <= BATTERY_NOTIFY_LOW_PERCENT,
                      onBattery && battery.percent <= BATTERY_ALERT_LOW_PERCENT,
                      buttonDown, shutdownProgress, nowTime);
  }
}

static void wakeUp()
{
  // 判断是怎么被唤醒的
  switch (esp_sleep_get_wakeup_cause())
  {
  case ESP_SLEEP_WAKEUP_TIMER:
  {
    LOGGER_INFO("Power wake up from timer.");
    break;
  }

  case ESP_SLEEP_WAKEUP_EXT0:
  {
    if (power::isBATSupply())
    {
      // 检测电量是否充足
      const power::BatteryStatus battery = power::getBatteryStatus();
      if (battery.hasBattery() && battery.percent <= BATTERY_LOW_PERCENT)
      {
        for (uint8_t i = 0; i < 2; i++)
        {
          led::black();
          delay(100);
          led::red();
          delay(100);
        }
        led::black();
        power::deepSleep();
      }
    }
    // 长按才能启动
    for (uint16_t i = 0; i < BUTTON_POWERON_TIME; i++)
    {
      if (digitalRead(BUTTON_IO) == LOW)
      {
        uint8_t tmp = static_cast<uint8_t>(uint32_t(i) * 255U / BUTTON_POWERON_TIME);
        led::rgb(0, tmp, 0);
      }
      else
      {
        led::black();
        power::deepSleep(false);
      }
      delay(1);
    }
    // 开机确认由电源任务异步播放，让 RF 立即开始初始化。
    led::black();
    led::queuePowerOnCue();
    LOGGER_INFO("Power wake up from button.");
    break;
  }

  case ESP_SLEEP_WAKEUP_UNDEFINED:
  {
    // 自动上电直接显示等待配对灯效；绿色确认只用于按键开机。
    LOGGER_INFO("Power is normal started.");
    break;
  }

  default:
  {
    led::red();
    led::queueBootWarningCue();
    LOGGER_WARN("Power unknow wake up for %d.", esp_sleep_get_wakeup_cause());
    break;
  }
  }
}

void power::deepSleep(bool withLight)
{
  // 利用现有灯效和防唤醒等待完成关机通知，不在电源任务直接调用无线栈。
  rf::requestShutdown();
  if (withLight)
  {
    // 闪烁提示并深睡
    for (uint8_t i = 0; i < 2; i++)
    {
      led::black();
      delay(100);
      led::red();
      delay(100);
    }
  }
  // 关闭所有灯光
  led::black();

  // // 关闭所有无用引脚
  // for (uint8_t gpio = 0; gpio <= 21; gpio++)
  // {
  //   if (gpio != BUTTON_IO)
  //   {
  //     rtc_gpio_isolate((gpio_num_t)gpio);
  //   }
  // }

  // 设置按钮触发唤醒
  esp_sleep_enable_ext0_wakeup(BUTTON_IO, LOW);
  rtc_gpio_pulldown_dis(BUTTON_IO);
  rtc_gpio_pullup_en(BUTTON_IO);

  // 等待一会 防止马上唤醒
  delay(BUTTON_WAIT_TIME);
  // 开始深睡
  esp_deep_sleep_start();
}

void power::setup()
{
  LOGGER_INFO("Power is starting...");
  // 初始化按钮和充电指示
  pinMode(BUTTON_IO, INPUT_PULLUP);
  pinMode(CHARGING_IO, INPUT_PULLUP);

  // 初始化 ADC
  // 分辨率
  analogReadResolution(16);
  // 衰减 0~3100mV
  analogSetAttenuation(ADC_11db);

  attachInterrupt(CHARGING_IO, charging_edge, CHANGE);
  battery_sample(millis());

  // 检查唤醒状态
  wakeUp();

  // ESP32-S3 片上温度。20~100°C 档覆盖过热阈值；不可用时上报未知。
  const temperature_sensor_config_t temperature_config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
  esp_err_t temperature_result = temperature_sensor_install(&temperature_config, &cpuTemperatureSensor);
  if (temperature_result == ESP_OK)
  {
    temperature_result = temperature_sensor_enable(cpuTemperatureSensor);
    if (temperature_result != ESP_OK)
    {
      temperature_sensor_uninstall(cpuTemperatureSensor);
      cpuTemperatureSensor = nullptr;
    }
  }
  if (temperature_result != ESP_OK)
    LOGGER_WARN("CPU temperature sensor unavailable: %s", esp_err_to_name(temperature_result));

  xTaskCreatePinnedToCore(power_handle, "power_handle", TASK_POWER_STACK, NULL, TASK_POWER_PRIORITY, NULL, TASK_POWER_CORE);
  LOGGER_INFO("Power is started!");
}

double power::getVCCVoltage()
{
  return (batteryVoltages.load(std::memory_order_relaxed) >> 16) / 1000.0;
}

double power::getBATVoltage()
{
  return (batteryVoltages.load(std::memory_order_relaxed) & 0xFFFFU) / 1000.0;
}

bool power::isUSBSupply()
{
  return getBatteryStatus().usbSupply;
}

bool power::isBATSupply()
{
  return !getBatteryStatus().usbSupply;
}

power::BatteryStatus power::getBatteryStatus()
{
  const uint32_t state = batteryStatus.load(std::memory_order_acquire);
  return {static_cast<uint8_t>(state), (state & (1U << 8)) != 0, (state & (1U << 9)) != 0};
}

bool power::isCharging()
{
  return getBatteryStatus().charging;
}

double power::getBATPercent()
{
  const BatteryStatus state = getBatteryStatus();
  return state.hasBattery() ? state.percent : 0.0;
}

int8_t power::getCpuTemperatureCelsius()
{
  return cpuTemperatureCelsius.load();
}
