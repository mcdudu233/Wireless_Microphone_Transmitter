#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// Identical in both firmwares. Packed fields are copied, never referenced as
// aligned integers; this is also the versioned developer-control wire payload.
struct __attribute__((packed)) DeveloperSettings
{
  bool enabled = false;
  int8_t agcTarget = -30;
  int8_t agcPeak = -8;
  int8_t agcMin = -50;
  int8_t agcMax = 50;
  int8_t noiseGate = -120;
  uint16_t gainRisePermille = 5;
  uint16_t gainFallPermille = 50;
  int8_t peakCeiling = -5;
  uint8_t prebufferFrames = 50;
  uint8_t rebufferFrames = 2;
  uint8_t lossFadeMs = 2;
  uint8_t wifiChannel = 8;
  int8_t enterRssi = -78;
  int8_t exitRssi = -68;
  uint8_t enterSamples = 3;
  uint8_t exitSamples = 5;
  uint8_t logLevel = 0; // 0=build default, 1=off, 2=warning, 3=info, 4=debug
  bool diagnostics = true;
  uint16_t peakHoldMs = 1000;
  uint8_t peakFallDb = 24;
  uint16_t alertHoldMs = 3000;
  uint16_t repeatDelayMs = 300;
  uint16_t sliderRepeatMs = 80;
  uint16_t navRepeatMs = 180;
  uint16_t sleepMinutes = 10;
  uint8_t ledBrightness = 50;
};

enum class DeveloperKey : uint8_t
{
  enabled, agcTarget, agcPeak, agcMin, agcMax, noiseGate,
  gainRisePermille, gainFallPermille, peakCeiling,
  prebufferFrames, rebufferFrames, lossFadeMs, wifiChannel,
  enterRssi, exitRssi, enterSamples, exitSamples, logLevel, diagnostics,
  peakHoldMs, peakFallDb, alertHoldMs, repeatDelayMs, sliderRepeatMs,
  navRepeatMs, sleepMinutes,
  ledBrightness, COUNT
};

struct DeveloperField
{
  const char *name;
  uint8_t offset;
  uint8_t width;
  int32_t minimum;
  int32_t maximum;
};
#define DEVELOPER_FIELD(name, lo, hi) \
  {#name, offsetof(DeveloperSettings, name), sizeof(DeveloperSettings::name), lo, hi}
inline constexpr DeveloperField DEVELOPER_FIELDS[] = {
  DEVELOPER_FIELD(enabled, 0, 1),
  DEVELOPER_FIELD(agcTarget, -48, -12), DEVELOPER_FIELD(agcPeak, -12, -1),
  DEVELOPER_FIELD(agcMin, -64, 0), DEVELOPER_FIELD(agcMax, 0, 63),
  DEVELOPER_FIELD(noiseGate, -120, -30),
  DEVELOPER_FIELD(gainRisePermille, 1, 200), DEVELOPER_FIELD(gainFallPermille, 1, 500),
  DEVELOPER_FIELD(peakCeiling, -18, -1),
  DEVELOPER_FIELD(prebufferFrames, 2, 100), DEVELOPER_FIELD(rebufferFrames, 1, 20),
  DEVELOPER_FIELD(lossFadeMs, 0, 5), DEVELOPER_FIELD(wifiChannel, 1, 11),
  DEVELOPER_FIELD(enterRssi, -95, -55), DEVELOPER_FIELD(exitRssi, -90, -40),
  DEVELOPER_FIELD(enterSamples, 1, 10), DEVELOPER_FIELD(exitSamples, 1, 10),
  DEVELOPER_FIELD(logLevel, 0, 4), DEVELOPER_FIELD(diagnostics, 0, 1),
  DEVELOPER_FIELD(peakHoldMs, 0, 5000), DEVELOPER_FIELD(peakFallDb, 6, 60),
  DEVELOPER_FIELD(alertHoldMs, 0, 10000), DEVELOPER_FIELD(repeatDelayMs, 150, 1000),
  DEVELOPER_FIELD(sliderRepeatMs, 40, 300), DEVELOPER_FIELD(navRepeatMs, 80, 500),
  DEVELOPER_FIELD(sleepMinutes, 0, 60),
  DEVELOPER_FIELD(ledBrightness, 0, 100)
};
#undef DEVELOPER_FIELD
static_assert(sizeof(DEVELOPER_FIELDS) / sizeof(DEVELOPER_FIELDS[0]) ==
              static_cast<size_t>(DeveloperKey::COUNT), "Developer field mapping changed");

inline int32_t developer_read(const DeveloperSettings &settings, DeveloperKey key)
{
  const auto index = static_cast<size_t>(key);
  if (index >= static_cast<size_t>(DeveloperKey::COUNT)) return 0;
  const auto &field = DEVELOPER_FIELDS[index];
  const auto *bytes = reinterpret_cast<const uint8_t *>(&settings) + field.offset;
  if (field.width == 1) return field.minimum < 0 ? static_cast<int8_t>(*bytes) : *bytes;
  uint16_t value;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}

inline bool developer_write(DeveloperSettings &settings, DeveloperKey key, int32_t value)
{
  const auto index = static_cast<size_t>(key);
  if (index >= static_cast<size_t>(DeveloperKey::COUNT)) return false;
  const auto &field = DEVELOPER_FIELDS[index];
  if (value < field.minimum || value > field.maximum) return false;
  auto *bytes = reinterpret_cast<uint8_t *>(&settings) + field.offset;
  if (field.width == 1) *bytes = static_cast<uint8_t>(value);
  else { const uint16_t word = static_cast<uint16_t>(value); std::memcpy(bytes, &word, sizeof(word)); }
  return true;
}

inline bool developer_settings_valid(const DeveloperSettings &settings)
{
  // Validate raw boolean bytes before reading potentially malformed wire bools.
  for (const auto &field : DEVELOPER_FIELDS)
  {
    if (field.minimum == 0 && field.maximum == 1 &&
        *(reinterpret_cast<const uint8_t *>(&settings) + field.offset) > 1) return false;
  }
  for (size_t i = 0; i < static_cast<size_t>(DeveloperKey::COUNT); ++i)
  {
    const int32_t value = developer_read(settings, static_cast<DeveloperKey>(i));
    if (value < DEVELOPER_FIELDS[i].minimum || value > DEVELOPER_FIELDS[i].maximum) return false;
  }
  return settings.agcTarget <= settings.agcPeak && settings.agcMin <= settings.agcMax &&
         settings.enterRssi + 5 <= settings.exitRssi &&
         settings.rebufferFrames <= settings.prebufferFrames;
}

inline uint32_t developer_fingerprint(const DeveloperSettings &settings)
{
  uint32_t hash = 2166136261U;
  const auto *bytes = reinterpret_cast<const uint8_t *>(&settings);
  for (size_t i = 0; i < sizeof(settings); ++i) hash = (hash ^ bytes[i]) * 16777619U;
  return hash;
}

inline bool developer_settings_equal(const DeveloperSettings &a, const DeveloperSettings &b)
{
  return std::memcmp(&a, &b, sizeof(a)) == 0;
}

struct __attribute__((packed)) DeveloperControlPacket
{
  uint8_t type = 10;
  uint8_t version = 1;
  DeveloperSettings settings;
};
struct __attribute__((packed)) DeveloperAckPacket
{
  uint8_t type = 11;
  uint32_t fingerprint;
};
static_assert(sizeof(DeveloperControlPacket) == sizeof(DeveloperSettings) + 2,
              "Developer control packing changed");
static_assert(sizeof(DeveloperAckPacket) == 5, "Developer ACK packing changed");

inline bool developer_decode_control(const uint8_t *data, size_t size, DeveloperSettings &settings)
{
  if (!data || size != sizeof(DeveloperControlPacket) || data[0] != 10 || data[1] != 1) return false;
  DeveloperSettings candidate{};
  std::memcpy(&candidate, data + 2, sizeof(candidate));
  if (!developer_settings_valid(candidate)) return false;
  settings = candidate;
  return true;
}

inline bool developer_decode_ack(const uint8_t *data, size_t size, uint32_t &fingerprint)
{
  if (!data || size != sizeof(DeveloperAckPacket) || data[0] != 11) return false;
  std::memcpy(&fingerprint, data + 1, sizeof(fingerprint));
  return true;
}
