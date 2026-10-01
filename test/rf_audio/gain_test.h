#pragma once
#include "module/audio/gain.h"
#include "module/audio/meter.h"
#define AUDIO_ENCODER_CHANNEL 2
#include "encoder_gain_functions.h"

static void gain_and_meter()
{
  using Words = std::vector<uint32_t>;
  auto output_peak = [](const Words &samples) {
    uint32_t left = 0, right = 0;
    getPcmPeaks(reinterpret_cast<const uint8_t *>(samples.data()), samples.size() * 4,
                AUDIO_BIT_32, AUDIO_CHANNEL_STEREO, left, right);
    return std::max(left, right);
  };
  DeveloperSettings tuning{};
  audio::gain::State state;
  AudioGain requested = 0;
  Words quiet(64, 8192), loud(64, 0), output(64);
  for (unsigned i = 0; i < 4000; ++i)
    audio::gain::select(quiet.data(), quiet.size(), AUDIO_MODE_AUTO, requested, state, tuning);
  assert(state.automatic > 49);
  // A one-sample onset in either channel must be safe on its FIRST frame,
  // even when the normal gain-fall setting and minimum gain would be unsafe.
  tuning.agcMin = 0;
  tuning.gainFallPermille = 1;
  for (size_t position : {size_t(0), size_t(1), size_t(63)})
  {
    std::fill(loud.begin(), loud.end(), 0);loud[position] = 0x80000000U;
    state.automatic = 50;state.mode = AUDIO_MODE_AUTO;
    const float gain = audio::gain::select(loud.data(), loud.size(), AUDIO_MODE_AUTO, requested, state, tuning);
    applyGain(loud.data(), output.data(), loud.size() / 2, gain);
    const double ceiling = 2147483648.0 * std::pow(10.0, -8.0 / 20.0);
    assert(output_peak(output) <= ceiling + 128);
    assert(audio::meter::peak_to_level(output_peak(output), 32) == 87);
  }
  // A negative fractional allowed gain must round down; peak mode never rises.
  loud.assign(64, static_cast<uint32_t>(2147483648.0 * std::pow(10.0, -0.3 / 20.0)));
  requested = 30;
  const float reduced = audio::gain::select(loud.data(), loud.size(), AUDIO_MODE_PEEK, requested, state, tuning);
  assert(reduced == -5 && requested == -5); // -5 - (-0.3) = -4.7 -> -5
  applyGain(loud.data(), output.data(), loud.size() / 2, reduced);
  assert(output_peak(output) < 2147483648.0 * std::pow(10.0, -5.0 / 20.0));
  assert(audio::gain::select(quiet.data(), quiet.size(), AUDIO_MODE_PEEK, requested, state, tuning) == -5);
  // Manual gain remains literal; 0 dB is bit exact and overload saturates.
  requested = 0;loud[0] = 0x80000000U;loud[1] = 0x7fffffffU;
  assert(audio::gain::select(loud.data(), loud.size(), AUDIO_MODE_MANUAL, requested, state, tuning) == 0);
  applyGain(loud.data(), output.data(), loud.size() / 2, 0);assert(output == loud);
  applyGain(loud.data(), output.data(), loud.size() / 2, 63);
  assert(output[0] == 0x80000000U && output[1] == 0x7fffffffU);
  // Independent dBFS anchors and impulses across every actual PCM format.
  for (AudioBit bit : {AUDIO_BIT_16, AUDIO_BIT_24, AUDIO_BIT_32})
    for (AudioChannel channels : {AUDIO_CHANNEL_SINGLE, AUDIO_CHANNEL_STEREO})
      for (AudioRate rate : {AUDIO_RATE_48000, AUDIO_RATE_96000, AUDIO_RATE_192000})
      {
        const size_t bytes = unsigned(bit) / 8;
        const size_t frames = unsigned(rate) / 200;
        Bytes pcm(frames * bytes * unsigned(channels), 0);
        const uint64_t full_scale = 1ULL << (unsigned(bit) - 1);
        const int64_t negative = -static_cast<int64_t>(full_scale / 10);
        const uint32_t packed = static_cast<uint32_t>(negative);
        for (size_t i = 0; i < bytes; ++i) pcm[i] = static_cast<uint8_t>(packed >> (8 * i));
        if (channels == AUDIO_CHANNEL_STEREO)
          for (size_t i = 0; i < bytes; ++i) pcm[pcm.size() - bytes + i] = static_cast<uint8_t>(full_scale >> (8 * i));
        uint32_t left = 0, right = 0;
        getPcmPeaks(pcm.data(), pcm.size(), bit, channels, left, right);
        assert(left == full_scale / 10 && audio::meter::peak_to_level(left, static_cast<uint8_t>(bit)) == 67);
        assert(channels == AUDIO_CHANNEL_SINGLE ? right == left : right == full_scale);
        if (channels == AUDIO_CHANNEL_STEREO) assert(audio::meter::peak_to_level(right, static_cast<uint8_t>(bit)) == 100);
      }
  puts("PASS: first-frame peak protection, negative gain rounding, manual saturation, and exact peaks/dBFS in all 18 PCM formats");
}
