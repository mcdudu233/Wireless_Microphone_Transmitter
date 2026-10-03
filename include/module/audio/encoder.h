#pragma once

#include "config.h"
#include "module/rf.h"

#define AUDIO_ENCODER_WS GPIO_NUM_17
#define AUDIO_ENCODER_CLK GPIO_NUM_16
#define AUDIO_ENCODER_SD GPIO_NUM_15

#define AUDIO_ENCODER_MD0 GPIO_NUM_14
#define AUDIO_ENCODER_MD1 GPIO_NUM_13

#define AUDIO_ENCODER_POLLING_CYCLE 5 // ms；与OPUS最短实用帧长保持一致
#define AUDIO_ENCODER_RATE 192000     // 最大频率
#define AUDIO_ENCODER_BIT 32          // 固定的比特数
#define AUDIO_ENCODER_CHANNEL 2       // 固定的通道数

// AGC、噪声门限及峰值减少的默认值和运行参数见 DeveloperSettings。

namespace audio::encoder
{
  void setup();
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
  void debug_log_snapshot();
#endif
  // 仅在全部 I2S/转换器/编码器资源就绪后返回 true。
  bool on(AudioChannel channel, AudioRate rate, AudioBit bit, AudioCodec codec, AudioMode mode, AudioGain gain,
          bool lowLatency, bool dre, OpusSettings opus);
  void off();
  bool isOn();

  // 设置增益模式
  void setMode(AudioMode mode);
  // 设置增益(dB)
  void setGain(AudioGain gain);
  // 获取当前实际生效增益(dB):自动增益/峰值减少模式下随算法动态变化
  AudioGain getGain();
  bool getCodecInfo(AudioCodecInfo &info, uint32_t &revision);
}
