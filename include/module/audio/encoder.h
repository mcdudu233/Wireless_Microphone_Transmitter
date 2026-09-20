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

// 自动增益
#define AGC_GAIN_TARGET -30       // 目标增益 dB
#define AGC_GAIN_PEAK -5          // 峰值不超过多少 dB
#define AGC_GAIN_MAX 50           // 最大增益 dB
#define AGC_GAIN_MIN 0            // 最小增益 dB
#define AGC_NOISE_GATE -75.0f     // 噪声门限 dBFS 低于该电平不提升增益,防止放大底噪;
                                  // 必须低于麦克风正常语音电平(实测约-72dBFS),否则语音被门限吞掉
#define AGC_SPEED_ATTACK 0.03f    // 快增加(每5ms帧收敛剩余差值3%,起音时间常数约165ms)
#define AGC_SPEED_RELEASE 0.0025f // 慢减少
// 峰值减少模式:输出峰值上限 dBFS,输入峰值叠加当前增益超过该上限时下调增益(只降不升)
#define AGC_PEEK_CEILING (-3.0f)

namespace audio::encoder
{
  void setup();
  void on(AudioChannel channel, AudioRate rate, AudioBit bit, AudioCodec codec, AudioMode mode, AudioGain gain);
  void off();
  bool isOn();

  // 设置增益模式
  void setMode(AudioMode mode);
  // 设置增益(dB)
  void setGain(AudioGain gain);
  // 获取当前实际生效增益(dB):自动增益/峰值减少模式下随算法动态变化
  AudioGain getGain();
  bool getCodecInfo(AudioCodecInfo &info, uint32_t &revision);

  // 默认采用 Linear phase filters ，可以设置为 Low latency filters
  void setLowLatencyFilter(bool on);
  // 设置 Dynamic Range Enhancer
  void setDRE(bool on);
}
