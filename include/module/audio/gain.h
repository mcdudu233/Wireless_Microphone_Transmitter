#pragma once

#include "config.h"
#include <algorithm>
#include <cmath>

namespace audio::gain
{
  struct State
  {
    float automatic = 0;
    AudioMode mode = AUDIO_MODE_MANUAL;
  };

  // Inspect the unmodified 32-bit capture before choosing THIS frame's gain.
  // Both channels share one gain; an impulse in either channel must limit it.
  inline float select(const uint32_t *input, size_t samples, AudioMode mode,
                      AudioGain &requested, State &state, const DeveloperSettings &tuning)
  {
    if (state.mode != mode)
    {
      state.automatic = 0;
      state.mode = mode;
    }
    if (mode == AUDIO_MODE_MANUAL || samples == 0) return static_cast<float>(requested);
    uint64_t peak = 0, sum = 0;
    for (size_t i = 0; i < samples; ++i)
    {
      const int64_t sample = static_cast<int32_t>(input[i]);
      const uint64_t magnitude = static_cast<uint64_t>(sample < 0 ? -sample : sample);
      peak = std::max(peak, magnitude);
      sum += magnitude;
    }
    if (!peak) return mode == AUDIO_MODE_AUTO ? state.automatic : static_cast<float>(requested);
    constexpr double full_scale = 2147483648.0;
    const float peak_db = static_cast<float>(20.0 * std::log10(static_cast<double>(peak) / full_scale));
    const float ceiling = mode == AUDIO_MODE_AUTO ? tuning.agcPeak : tuning.peakCeiling;
    const float safe_gain = ceiling - peak_db;
    if (mode == AUDIO_MODE_PEEK)
    {
      // Round DOWN, including negative dB. Truncating -5.7 to -5 exceeds the
      // ceiling. Safety takes precedence over the normal AGC gain bounds.
      if (safe_gain < requested) requested = static_cast<AudioGain>(std::floor(safe_gain));
      return static_cast<float>(requested);
    }
    if (peak_db > tuning.noiseGate && sum != 0)
    {
      const double mean = static_cast<double>(sum) / static_cast<double>(samples);
      const float mean_db = static_cast<float>(20.0 * std::log10(mean / full_scale));
      const float target = std::clamp(std::min(tuning.agcTarget - mean_db, safe_gain),
                                      static_cast<float>(tuning.agcMin), static_cast<float>(tuning.agcMax));
      const float difference = target - state.automatic;
      const float rate = (difference > 0 ? tuning.gainRisePermille : tuning.gainFallPermille) / 1000.0f;
      state.automatic += rate * difference;
    }
    // Smooth normal adaptation, but never defer peak protection to a later
    // frame. A loud onset after quiet high-gain capture must not be clipped.
    state.automatic = std::min(state.automatic, safe_gain);
    return state.automatic;
  }
}
