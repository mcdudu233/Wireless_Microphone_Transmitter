#include "logger.h"
#include "config.h"
#include "module/power.h"
#include "module/led.h"
#include "module/rf.h"

#include "driver/rtc_io.h"
#include "driver/temperature_sensor.h"
#include "esp_sleep.h"
#include <algorithm>
#include <atomic>
#include <cmath>

static temperature_sensor_handle_t cpuTemperatureSensor = nullptr;
static std::atomic<int8_t> cpuTemperatureCelsius{INT8_MIN};

static void power_handle(void *arg)
{
  // 按钮状态
  bool buttonDown = false;
  unsigned long buttonLastTime;
  uint32_t buttonLastRGB;

  // 电池状态
  bool batterySupply = false;
  bool batteryCharging = false;
  double batteryPercent = 100.0;
  uint8_t lowBatterySamples = 0;
  unsigned long batterySampleLastTime = millis() - 1000;
  bool batteryNotify = false;
  uint32_t batteryNotifyLastRGB;
  bool batteryAlert = false;
  uint32_t batteryAlertLastRGB;
  uint8_t batteryAlertNumber = 0;
  bool batteryAlertBool = 0;

  // 待机状态
  unsigned long waitLastTime = millis();

  // 等待一会才启动
  delay(1000);

  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(TASK_POWER_PERIOD);
  while (true)
  {
    xTaskDelayUntil(&xLastWakeTime, xFrequency);

    // 与接收器保持连接期间(含音频传输)不计入自动睡眠计时;
    // 仅从断开时刻起计时,超时仍未重连才深睡
    unsigned long nowTime = millis();
    if (rf::isConnected())
    {
      waitLastTime = nowTime;
    }
    else if (nowTime - waitLastTime > SLEEP_WAIT_TIME)
    {
      power::deepSleep();
    }

    // 长按关机
    if (digitalRead(BUTTON_IO) == LOW)
    {
      if (buttonDown)
      {
        if (nowTime - buttonLastTime > BUTTON_SHUTDOWN_TIME)
        {
          power::deepSleep();
        }
        else
        {
          // 颜色渐亮
          uint8_t tmp = (uint8_t)((nowTime - buttonLastTime) * 1.0 / BUTTON_SHUTDOWN_TIME * 255);
          led::rgb(tmp, 0, 0);
        }
      }
      else
      {
        buttonDown = true;
        buttonLastTime = millis();
        // 显示按钮被按下的颜色
        buttonLastRGB = led::getLastColor();
      }
    }
    else
    {
      if (buttonDown)
      {
        buttonDown = false;
        led::rgb(buttonLastRGB);
      }
    }

    // ADC 与温度按秒采样；充电时电量允许回升，避免一直锁在历史最低值。
    if (nowTime - batterySampleLastTime >= 1000)
    {
      batterySampleLastTime = nowTime;
      batterySupply = power::isBATSupply();
      batteryCharging = !batterySupply && digitalRead(CHARGING_IO) == LOW;
      batteryPercent = power::getBATPercent();
      lowBatterySamples = batterySupply && !batteryCharging &&
                                  batteryPercent <= BATTERY_LOW_PERCENT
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

    // 电量过低提示或者关机
    if (batterySupply && !batteryCharging)
    {
      if (lowBatterySamples >= 3)
      {
        // 太低关机
        power::deepSleep();
      }
      else if (batteryPercent <= BATTERY_ALERT_LOW_PERCENT)
      {
        // 太低警告
        if (batteryAlert)
        {
          led::rgb(batteryAlertNumber, 0, 0);
          if (batteryAlertBool)
          {
            batteryAlertNumber += BATTERY_ALERT_LOW_FREQUENCY;
            if (batteryAlertNumber == 0xFF)
            {
              batteryAlertBool = false;
            }
          }
          else
          {
            batteryAlertNumber -= BATTERY_ALERT_LOW_FREQUENCY;
            if (batteryAlertNumber == 0x00)
            {
              batteryAlertBool = true;
            }
          }
        }
        else
        {
          if (batteryNotify)
          {
            led::rgb(batteryNotifyLastRGB);
            batteryNotify = false;
          }
          batteryAlertLastRGB = led::getLastColor();
          batteryAlertBool = true;
          batteryAlertNumber = 0x00;
          batteryAlert = true;
        }
      }
      else if (batteryPercent <= BATTERY_NOTIFY_LOW_PERCENT)
      {
        // 太低提示
        if (!batteryNotify)
        {
          if (batteryAlert)
          {
            led::rgb(batteryAlertLastRGB);
            batteryAlert = false;
          }
          batteryNotifyLastRGB = led::getLastColor();
          led::red();
          batteryNotify = true;
        }
      }
      else
      {
        if (batteryAlert)
        {
          led::rgb(batteryAlertLastRGB);
          batteryAlert = false;
        }
        if (batteryNotify)
        {
          led::rgb(batteryNotifyLastRGB);
          batteryNotify = false;
        }
      }
    }
    else
    {
      if (batteryAlert)
      {
        led::rgb(batteryAlertLastRGB);
        batteryAlert = false;
      }
      if (batteryNotify)
      {
        led::rgb(batteryNotifyLastRGB);
        batteryNotify = false;
      }
    }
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
      if (power::getBATPercent() <= BATTERY_LOW_PERCENT)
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
        uint8_t tmp = (i * 1.0 / BUTTON_POWERON_TIME) * 255;
        led::rgb(0, tmp, 0);
      }
      else
      {
        led::black();
        power::deepSleep(false);
      }
      delay(1);
    }
    // 闪烁提示并深睡
    for (uint8_t i = 0; i < 2; i++)
    {
      led::black();
      delay(100);
      led::green();
      delay(100);
    }
    led::green();
    LOGGER_INFO("Power wake up from button.");
    break;
  }

  case ESP_SLEEP_WAKEUP_UNDEFINED:
  {
    led::green();
    LOGGER_INFO("Power is normal started.");
    break;
  }

  default:
  {
    led::red();
    delay(3000);
    LOGGER_WARN("Power unknow wake up for %d.", esp_sleep_get_wakeup_cause());
    break;
  }
  }
}

void power::deepSleep(bool withLight)
{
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
  return analogReadMilliVolts(ADC_VCC_IO) / 1000.0 * 3.0;
}

double power::getBATVoltage()
{
  return analogReadMilliVolts(ADC_BAT_IO) / 1000.0 * 2.0;
}

bool power::isUSBSupply()
{
  return (getVCCVoltage() > ADC_POWER_SUPPLY);
}

bool power::isBATSupply()
{
  return (getVCCVoltage() <= ADC_POWER_SUPPLY);
}

bool power::isCharging()
{
  return isUSBSupply() && digitalRead(CHARGING_IO) == LOW;
}

double power::getBATPercent()
{
  double vol = getBATVoltage();
  // 如果进行了电压校准
  // 旧固件可能在未充满时将电压强行校准到 4.2V，只接受合理的小偏移。
  if (config::config.battery.isCorrected && std::isfinite(config::config.battery.bias) &&
      std::fabs(config::config.battery.bias) <= 0.15f)
  {
    vol += config::config.battery.bias;
  }

  double percent;
  if (vol > BATTERY_MAX)
  {
    percent = 1.0;
  }
  else if (vol < BATTERY_MIN)
  {
    percent = 0.0;
  }
  else
  {
    percent = (vol - BATTERY_MIN) / (BATTERY_MAX - BATTERY_MIN);
  }
  return percent * 100.0;
}

int8_t power::getCpuTemperatureCelsius()
{
  return cpuTemperatureCelsius.load();
}
