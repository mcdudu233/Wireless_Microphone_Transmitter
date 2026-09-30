#pragma once

#include <cstdint>
#include <cstddef>

#define RF_LINK_HEARTBEAT_PERIOD_MS 200
#define RF_LINK_TIMEOUT_MS 1000
#define RF_LINK_STARTUP_TIMEOUT_MS 10000
#define RF_LINK_POLL_PERIOD_MS 50
#define RF_LINK_RECONNECT_GRACE_MS 6000
#define RF_LINK_RETRY_PERIOD_MS 500
#define RF_LINK_BLE_TIMEOUT_MS 300
#define RF_CODEC_INFO_PERIOD_MS 1000
#define RF_LINK_SETTINGS_RETRY_MS 500

// Keep this header identical in both independent firmware projects.
struct __attribute__((packed)) RFLinkSettings
{
  uint16_t disconnectMs;
  uint16_t reconnectMs;
  uint16_t startupMs;
  uint16_t retryMs;
  uint16_t bleTimeoutMs;
};
static_assert(sizeof(RFLinkSettings) == 10, "RF timing wire format changed");

inline constexpr uint16_t RF_LINK_DETECT_CHOICES_MS[] = {500, 1000, 2000, 3000, 5000, 10000};
inline constexpr uint16_t RF_LINK_RECONNECT_CHOICES_MS[] = {1000, 3000, 5000, 6000, 10000, 20000, 30000};
inline constexpr uint16_t RF_LINK_STARTUP_CHOICES_MS[] = {5000, 10000, 15000, 20000, 30000};
inline constexpr uint16_t RF_LINK_RETRY_CHOICES_MS[] = {250, 500, 1000};
inline constexpr uint16_t RF_LINK_BLE_CHOICES_MS[] = {300, 500, 1000, 2000, 5000, 10000};

inline constexpr RFLinkSettings rf_link_settings_default()
{
  return {RF_LINK_TIMEOUT_MS, RF_LINK_RECONNECT_GRACE_MS, RF_LINK_STARTUP_TIMEOUT_MS,
          RF_LINK_RETRY_PERIOD_MS, RF_LINK_BLE_TIMEOUT_MS};
}

template <size_t N>
inline constexpr bool rf_link_time_allowed(uint16_t value, const uint16_t (&choices)[N])
{
  for (uint16_t choice : choices)
    if (value == choice)
      return true;
  return false;
}

inline constexpr bool rf_link_settings_valid(RFLinkSettings settings)
{
  return rf_link_time_allowed(settings.disconnectMs, RF_LINK_DETECT_CHOICES_MS) &&
         rf_link_time_allowed(settings.reconnectMs, RF_LINK_RECONNECT_CHOICES_MS) &&
         rf_link_time_allowed(settings.startupMs, RF_LINK_STARTUP_CHOICES_MS) &&
         rf_link_time_allowed(settings.retryMs, RF_LINK_RETRY_CHOICES_MS) &&
         rf_link_time_allowed(settings.bleTimeoutMs, RF_LINK_BLE_CHOICES_MS);
}

inline constexpr bool rf_link_settings_equal(RFLinkSettings a, RFLinkSettings b)
{
  return a.disconnectMs == b.disconnectMs && a.reconnectMs == b.reconnectMs &&
         a.startupMs == b.startupMs && a.retryMs == b.retryMs && a.bleTimeoutMs == b.bleTimeoutMs;
}
