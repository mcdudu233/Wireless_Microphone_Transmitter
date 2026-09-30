#pragma once

#include <cmath>
#include <cstdint>

namespace audio::meter
{
    constexpr uint8_t MAX_LEVEL = 100;
    constexpr uint8_t WARNING_LEVEL = 67; // -20 dBFS rounded to the 0..100 scale
    constexpr uint8_t HOT_LEVEL = 87;     // -8 dBFS rounded to the 0..100 scale
    constexpr uint8_t ALERT_LEVEL = HOT_LEVEL; // -8 dBFS
    constexpr uint32_t PEAK_HOLD_MS = 1000;
    constexpr uint32_t PEAK_RELEASE_PER_SECOND = 40; // 24 dB/s

    // 仅在 RF 的 40 ms 发布周期调用；不在逐采样热路径中计算对数。
    inline uint8_t peak_to_level(uint64_t peak, uint8_t bits)
    {
        if (peak == 0 || bits < 2 || bits > 32)
            return 0;
        const uint64_t full_scale = 1ULL << (bits - 1);
        if (peak >= full_scale)
            return MAX_LEVEL;
        const float dbfs = 20.0f * std::log10(static_cast<float>(peak) / static_cast<float>(full_scale));
        const float level = (dbfs + 60.0f) * (MAX_LEVEL / 60.0f);
        if (level <= 0.0f)
            return 0;
        return static_cast<uint8_t>(level + 0.5f);
    }

    struct PeakState
    {
        uint8_t level = 0;
        uint32_t updated_at = 0;
    };

    inline uint8_t update_peak(PeakState &state, uint8_t level, uint32_t now)
    {
        const uint32_t age = now - state.updated_at;
        const uint32_t release_ms = age > PEAK_HOLD_MS ? age - PEAK_HOLD_MS : 0;
        const uint32_t fall = release_ms >= MAX_LEVEL * 1000U / PEAK_RELEASE_PER_SECOND
                                  ? MAX_LEVEL
                                  : release_ms * PEAK_RELEASE_PER_SECOND / 1000U;
        const uint8_t held = state.level > fall ? static_cast<uint8_t>(state.level - fall) : 0;
        if (level >= held)
        {
            state.level = level;
            state.updated_at = now;
            return level;
        }
        return held;
    }
}
