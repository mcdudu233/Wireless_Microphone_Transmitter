#pragma once

#include "cinttypes"
#include "module/rf_link_settings.h"
#include "module/developer_settings.h"

// 配置文件名
#define CONFIG_NAME "config"
#define CONFIG_DATA_NAME "config"
#define CONFIG_VERSION_NAME "version"
#define CONFIG_VERSION_VALUE 0x0202 // 前两位大版本号 后两位小版本号（V2.2）

// USB bcdDevice 用的 BCD 编码版本号，由 CONFIG_VERSION_VALUE 自动派生（大/小版本均限 0~99）
// 修改版本号时只需修改 CONFIG_VERSION_VALUE，请勿单独改动此处
#define CONFIG_VERSION_BCD                              \
  ((((CONFIG_VERSION_VALUE >> 8) / 10) << 12) |         \
   (((CONFIG_VERSION_VALUE >> 8) % 10) << 8) |          \
   ((((CONFIG_VERSION_VALUE & 0xFF) / 10) % 10) << 4) | \
   ((CONFIG_VERSION_VALUE & 0xFF) % 10))

#define TASK_SYSTEM_CORE 1
#define TASK_SYSTEM_PERIOD 1000
#define TASK_SYSTEM_PRIORITY 1
// 调试构建统一输出系统、编码器和RF诊断，保留原rf_debug长日志格式化所需栈余量。
#define TASK_SYSTEM_STACK 4096

#define TASK_POWER_CORE 1
#define TASK_POWER_PERIOD 10
#define TASK_POWER_PRIORITY 10
#define TASK_POWER_STACK 3072

#define TASK_AUDIO_ENCODER_CORE 1
#define TASK_AUDIO_ENCODER_PERIOD 5 // 这里必须和编码器轮询周期一样！
#define TASK_AUDIO_ENCODER_PRIORITY 5
#define TASK_AUDIO_ENCODER_STACK 40960

#define TASK_RF_CORE 0
#define TASK_RF_PERIOD 1
#define TASK_RF_PRIORITY 8
// 模式切换会在本任务内联调用WiFi/NimBLE的关闭与初始化(调用链很深),加大栈深防止溢出
#define TASK_RF_STACK 6144

// 射频模式
enum RFMode : uint8_t
{
  RF_MODE_BLE = 1,
  RF_MODE_WIFI = 2,
  RF_MODE_WIFI_LR = 3,
  RF_MODE_AUTO = 4
};

inline constexpr bool rf_mode_uses_wifi(RFMode mode)
{
  return mode == RF_MODE_WIFI || mode == RF_MODE_WIFI_LR || mode == RF_MODE_AUTO;
}

inline constexpr bool rf_mode_uses_lr(RFMode mode)
{
  return mode == RF_MODE_WIFI_LR || mode == RF_MODE_AUTO;
}

inline constexpr bool rf_mode_locks_audio(RFMode mode)
{
  return mode == RF_MODE_BLE || mode == RF_MODE_WIFI_LR;
}

// 射频文本
typedef char RFText[32];

// 音频声道
enum AudioChannel : uint8_t
{
  AUDIO_CHANNEL_SINGLE = 1, // 单声道
  AUDIO_CHANNEL_STEREO = 2  // 立体声
};

// 音频采样率
enum AudioRate : uint32_t
{
  AUDIO_RATE_48000 = 48000,
  AUDIO_RATE_96000 = 96000,
  AUDIO_RATE_192000 = 192000
};

// 音频比特
enum AudioBit : uint8_t
{
  AUDIO_BIT_16 = 16,
  AUDIO_BIT_24 = 24,
  AUDIO_BIT_32 = 32
};

// 无线音频压缩方式
enum AudioCodec : uint8_t
{
  AUDIO_CODEC_NONE = 0,
  AUDIO_CODEC_ALAC = 1,
  AUDIO_CODEC_OPUS = 2
};

enum OpusApplication : uint8_t
{
  OPUS_APPLICATION_AUDIO = 0,
  OPUS_APPLICATION_VOIP = 1,
  OPUS_APPLICATION_LOWDELAY = 2
};

struct __attribute__((packed)) OpusSettings
{
  uint32_t bitrate;
  uint8_t complexity;
  OpusApplication application;
};

inline constexpr OpusSettings opus_settings_default()
{
  return {128000, 2, OPUS_APPLICATION_AUDIO};
}

inline constexpr bool opus_settings_valid(OpusSettings settings)
{
  const uint32_t bitrate = settings.bitrate;
  return (bitrate == 64000 || bitrate == 96000 || bitrate == 128000 ||
          bitrate == 160000 || bitrate == 192000 || bitrate == 256000) &&
         settings.complexity <= 5 && settings.application <= OPUS_APPLICATION_LOWDELAY;
}

inline constexpr bool audio_codec_supported(AudioCodec codec, AudioRate rate, AudioBit bit,
                                            AudioChannel channel)
{
  const bool valid_channel = channel == AUDIO_CHANNEL_SINGLE || channel == AUDIO_CHANNEL_STEREO;
  const bool valid_rate = rate == AUDIO_RATE_48000 || rate == AUDIO_RATE_96000 || rate == AUDIO_RATE_192000;
  const bool valid_bit = bit == AUDIO_BIT_16 || bit == AUDIO_BIT_24 || bit == AUDIO_BIT_32;
  if (!valid_channel || !valid_rate || !valid_bit)
    return false;
  if (codec == AUDIO_CODEC_NONE)
    return true;
  // ESP32-S3单核ALAC的稳定上限为96kHz/32bit/双声道；192kHz不提供压缩。
  if (codec == AUDIO_CODEC_ALAC)
    return rate <= AUDIO_RATE_96000;
  return codec == AUDIO_CODEC_OPUS && rate == AUDIO_RATE_48000 && bit == AUDIO_BIT_16;
}

inline constexpr AudioCodec audio_codec_fallback(AudioCodec codec, AudioRate rate, AudioBit bit,
                                                 AudioChannel channel)
{
  if (audio_codec_supported(codec, rate, bit, channel))
    return codec;
  return codec == AUDIO_CODEC_OPUS && audio_codec_supported(AUDIO_CODEC_ALAC, rate, bit, channel)
             ? AUDIO_CODEC_ALAC
             : AUDIO_CODEC_NONE;
}

// 音频模式
enum AudioMode : uint8_t
{
  AUDIO_MODE_AUTO = 0,
  AUDIO_MODE_PEEK = 1,
  AUDIO_MODE_MANUAL = 2
};

// 音频增益 [-64, 63] 单位: dB
typedef int8_t AudioGain;

namespace config
{
  enum TransmitMode
  {
    TRANSMIT_MODE_BLE = 0,
    TRANSMIT_MODE_WIFI = 1,
  };

  // 全局配置
  struct StatusValue
  {
    // 设备信息
    struct
    {
      RFMode mode = RF_MODE_BLE;
      RFLinkSettings timing = rf_link_settings_default();
      RFText ssid = "";
      RFText password = "";
    } rf;
    // 音频信息
    struct
    {
      bool start = false;
      AudioChannel channel = AUDIO_CHANNEL_SINGLE;
      AudioRate rate = AUDIO_RATE_48000;
      AudioBit bit = AUDIO_BIT_16;
      AudioCodec codec = AUDIO_CODEC_NONE;
      AudioMode mode = AUDIO_MODE_AUTO;
      AudioGain gain = 0;
      // PCM1822 MD0:低延迟滤波器(芯片仅支持96kHz及以下,超限自动按关闭应用)
      bool lowLatency = false;
      // PCM1822 MD1:动态范围增强DRE(芯片仅支持48kHz及以下,超限自动按关闭应用)
      bool dre = false;
    } audio;
    OpusSettings opus = opus_settings_default();
  };
  extern StatusValue status;

  // 储存的配置
  struct ConfigValue
  {
    struct
    {
      bool isCorrected = false;
      float bias = 0;
    } battery;
    DeveloperSettings developer;
  };
  extern ConfigValue config;

  void setup();
  void save();
  DeveloperSettings developer_snapshot();
  bool apply_developer(const DeveloperSettings &value);
}
