#include "module/rf.h"

using rf::LinkWatch;
using rf::link_watch_start;
using rf::link_watch_stop;
using rf::link_watch_receive;
using rf::link_watch_expired;

constexpr bool silence_and_packet_loss()
{
  LinkWatch watch;
  link_watch_start(watch, 0);
  // 无音频时单靠心跳维持在线；丢掉连续四次心跳后，及时到达的第五次仍可恢复。
  for (uint32_t now = 200; now <= 2000; now += RF_LINK_HEARTBEAT_PERIOD_MS)
  {
    if (link_watch_expired(watch, now))
      return false;
    link_watch_receive(watch, now);
  }
  if (link_watch_expired(watch, 2999))
    return false;
  link_watch_receive(watch, 2999);
  return !link_watch_expired(watch, 3998) && link_watch_expired(watch, 3999);
}

constexpr bool initial_pairing_and_handover()
{
  LinkWatch watch;
  link_watch_start(watch, 500);
  if (link_watch_expired(watch, 10499) || !link_watch_expired(watch, 10500))
    return false;
  link_watch_receive(watch, 10499);
  if (link_watch_expired(watch, 11498) || !link_watch_expired(watch, 11499))
    return false;
  // 切换或重新建立连接会开启新的首次建链宽限，旧链路的超时不能沿用。
  link_watch_start(watch, 11500);
  return !watch.confirmed && !link_watch_expired(watch, 21499) &&
         link_watch_expired(watch, 21500);
}

constexpr bool reconnect_and_pairing_deadlines()
{
  LinkWatch watch;
  link_watch_start(watch, 0);
  link_watch_receive(watch, 200);
  const uint32_t fallback = RF_LINK_TIMEOUT_MS + RF_LINK_RECONNECT_GRACE_MS;
  const uint32_t deadline = 200 + fallback;
  if (!link_watch_expired(watch, 1200) || link_watch_expired(watch, deadline - 1, fallback) ||
      !link_watch_expired(watch, deadline, fallback))
    return false;
  // 在回退前收到有效回执应结束恢复；仅本地发送/重试不会调用 receive。
  link_watch_receive(watch, deadline - 1);
  return !link_watch_expired(watch, deadline, fallback) &&
         !link_watch_expired(watch, deadline + RF_LINK_TIMEOUT_MS - 2) &&
         link_watch_expired(watch, deadline + RF_LINK_TIMEOUT_MS - 1);
}

constexpr bool stop_and_late_packet()
{
  LinkWatch watch;
  link_watch_start(watch, 0);
  link_watch_receive(watch, 100);
  link_watch_stop(watch);
  link_watch_receive(watch, 9000);
  return !watch.active && !watch.confirmed &&
         !link_watch_expired(watch, 100000);
}

constexpr bool independent_peers_and_transports()
{
  LinkWatch ble, wifi, other;
  link_watch_start(ble, 0);
  link_watch_start(wifi, 0);
  link_watch_start(other, 0);
  link_watch_receive(ble, 100);
  link_watch_receive(wifi, 100);
  link_watch_receive(other, 100);
  link_watch_receive(wifi, 1099);
  link_watch_receive(other, 1099);
  return link_watch_expired(ble, 1100) && !link_watch_expired(wifi, 1100) &&
         !link_watch_expired(other, 1100);
}

constexpr bool millis_rollover()
{
  LinkWatch watch;
  constexpr uint32_t last = UINT32_MAX - 499;
  link_watch_start(watch, last);
  link_watch_receive(watch, last);
  if (link_watch_expired(watch, 499) || !link_watch_expired(watch, 500))
    return false;
  link_watch_start(watch, UINT32_MAX - 999);
  return !link_watch_expired(watch, 8999) && link_watch_expired(watch, 9000);
}

constexpr bool driver_disconnect_before_heartbeat_timeout()
{
  using Action = rf::WifiRecoveryAction;
  LinkWatch watch;
  link_watch_start(watch, 0);
  link_watch_receive(watch, 100);
  // 驱动先断开，再跨过心跳期限：标记恢复但不取消正在进行的关联。
  if (rf::wifi_recovery_action(watch, 1100, false, false) != Action::WAIT_FOR_RETRY)
    return false;
  // 延迟的关联刚成功还未收到回执时，不应马上再次断开。
  if (rf::wifi_recovery_action(watch, 2100, true, true) != Action::NONE ||
      rf::wifi_recovery_action(watch, 2100, true, false) != Action::RECONNECT)
    return false;
  if (rf::wifi_recovery_action(watch, 100 + RF_LINK_TIMEOUT_MS + RF_LINK_RECONNECT_GRACE_MS, true, true) != Action::PAIR)
    return false;
  link_watch_receive(watch, 2200);
  return rf::wifi_recovery_action(watch, 2201, true, false) == Action::NONE;
}

static_assert(driver_disconnect_before_heartbeat_timeout(), "A delayed WiFi association is disconnected again");
static_assert(silence_and_packet_loss(), "Silence or short packet loss causes false disconnect");
static_assert(initial_pairing_and_handover(), "Initial link grace is shortened or not renewed");
static_assert(reconnect_and_pairing_deadlines(), "Fast reconnect or sustained-loss fallback is broken");
static_assert(stop_and_late_packet(), "A late packet revives a closed link");
static_assert(independent_peers_and_transports(), "Traffic masks another peer or transport's failure");
static_assert(millis_rollover(), "Detection fails after millis wraps");
static_assert(RF_LINK_TIMEOUT_MS == 5 * RF_LINK_HEARTBEAT_PERIOD_MS, "Heartbeat loss tolerance changed");
static_assert(RF_LINK_POLL_PERIOD_MS <= 50, "UI disconnect polling is slow");
static_assert(RF_LINK_RECONNECT_GRACE_MS == 6000 && rf_link_settings_default().reconnectMs == 6000,
              "Default reconnect grace must be six seconds");

constexpr bool intentional_shutdown(uint32_t start)
{
  rf::ShutdownWatch shutdown, other;
  shutdown.receive(start);
  shutdown.receive(start + 300); // 丢失确认后的重发不能延长关闭等待。
  if (shutdown.sinceMs != start || shutdown.releaseDue(start + 399) ||
      !shutdown.releaseDue(start + 400) || !shutdown.blocksReconnect(start + 1999) ||
      shutdown.blocksReconnect(start + 2000) || other.requested)
    return false;
  shutdown.released = true;
  if (shutdown.releaseDue(start + 401)) return false;
  shutdown = {}; // 新建连接允许恢复正常收发。
  return !shutdown.blocksReconnect(start + 2100) && !shutdown.requested;
}
static_assert(intentional_shutdown(0) && intentional_shutdown(UINT32_MAX - 299),
              "Shutdown retries, release, restart, peer isolation or rollover failed");
static_assert(PACKET_TYPE_CLIENT_SHUTDOWN == 12 && PACKET_TYPE_SERVER_SHUTDOWN_ACK == 13,
              "Shutdown notice and dedicated confirmation differ between peers");
static_assert(RF_CODEC_INFO_PERIOD_MS >= 1000, "Heartbeat change floods codec reconfiguration");
static_assert(rf_mode_uses_wifi(RF_MODE_WIFI) && rf_mode_uses_wifi(RF_MODE_WIFI_LR) &&
              rf_mode_uses_wifi(RF_MODE_AUTO) && !rf_mode_uses_wifi(RF_MODE_BLE),
              "A transport bypasses WiFi liveness monitoring");
#ifdef RF_MAX_CONNECTION
static_assert(BLE_SUPERVISION_TIMEOUT * 10 == 300, "BLE supervision timeout unit is wrong");
static_assert(RF_RECONNECT_TIMEOUT_MS == RF_LINK_RECONNECT_GRACE_MS, "Receiver fallback drifted");
static_assert(RF_AUTO_CONNECT_TIMEOUT_MS < RF_RECONNECT_TIMEOUT_MS, "BLE connect request blocks retry");
#else
static_assert(RF_CLIENT_STATUS_PERIOD == RF_LINK_HEARTBEAT_PERIOD_MS, "Heartbeats are not accelerated");
static_assert(RF_RECEIVER_LOST_TIMEOUT_MS == RF_LINK_TIMEOUT_MS + RF_LINK_RECONNECT_GRACE_MS,
              "Transmitter fallback no longer matches receiver grace");
#endif

constexpr bool configurable_deadlines()
{
  using Action = rf::WifiRecoveryAction;
  constexpr uint32_t start = UINT32_MAX - 499;
  for (uint16_t detection : RF_LINK_DETECT_CHOICES_MS)
    for (uint16_t grace : RF_LINK_RECONNECT_CHOICES_MS)
      for (uint16_t startup : RF_LINK_STARTUP_CHOICES_MS)
      {
        RFLinkSettings settings = rf_link_settings_default();
        settings.disconnectMs = detection;
        settings.reconnectMs = grace;
        settings.startupMs = startup;
        if (!rf_link_settings_valid(settings)) return false;
        LinkWatch watch;
        link_watch_start(watch, start);
        if (link_watch_expired(watch, start + uint32_t(startup) - 1U, settings) ||
            !link_watch_expired(watch, start + uint32_t(startup), settings)) return false;
        link_watch_receive(watch, start);
        if (link_watch_expired(watch, start + uint32_t(detection) - 1U, settings) ||
            !link_watch_expired(watch, start + uint32_t(detection), settings)) return false;
        if (rf::wifi_recovery_action(watch, start + uint32_t(detection), true, false, settings) != Action::RECONNECT)
          return false;
        const uint32_t fallback = uint32_t(detection) + grace;
        if (rf::wifi_recovery_action(watch, start + fallback - 1U, true, true, settings) != Action::NONE ||
            rf::wifi_recovery_action(watch, start + fallback, true, true, settings) != Action::PAIR) return false;
      }
  return true;
}
constexpr bool timing_validation()
{
  RFLinkSettings value = rf_link_settings_default();
  for (uint16_t retry : RF_LINK_RETRY_CHOICES_MS)
    for (uint16_t ble : RF_LINK_BLE_CHOICES_MS)
    {
      value.retryMs = retry; value.bleTimeoutMs = ble;
      if (!rf_link_settings_valid(value) || ble % 10 != 0) return false;
    }
  value.disconnectMs = 0; if (rf_link_settings_valid(value)) return false;
  value = rf_link_settings_default(); value.retryMs = 251; if (rf_link_settings_valid(value)) return false;
  value = rf_link_settings_default(); value.startupMs = UINT16_MAX; if (rf_link_settings_valid(value)) return false;
  value = rf_link_settings_default(); value.bleTimeoutMs = 301; return !rf_link_settings_valid(value);
}
static_assert(configurable_deadlines(), "Configured deadlines or wrap-around are ignored");
static_assert(timing_validation(), "Unsafe RF timing can be accepted");
static_assert(PACKET_CLIENT_STATUS_SIZE == 16 && PACKET_SERVER_CONTROL_RF_SIZE == 76,
              "Timing command and status acknowledgement disagree on the wire");
static_assert(offsetof(ServerControlRFPacket, timing) == 65 && offsetof(ClientStatusPacket, timing) == 5,
              "Legacy fields moved on the wire");
