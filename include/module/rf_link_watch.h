#pragma once

#include <cstdint>

// 两端保持一致：5 次心跳均未到达才判失联，首次建链/协议迁移使用独立宽限。
#define RF_LINK_HEARTBEAT_PERIOD_MS 200
#define RF_LINK_TIMEOUT_MS 1000
#define RF_LINK_STARTUP_TIMEOUT_MS 10000
#define RF_LINK_POLL_PERIOD_MS 50
#define RF_LINK_RECONNECT_GRACE_MS 3000
#define RF_CODEC_INFO_PERIOD_MS 1000

namespace rf
{
  struct LinkWatch
  {
    bool active = false;
    bool confirmed = false;
    uint32_t lastReceiveMs = 0;
  };

  constexpr void link_watch_start(LinkWatch &watch, uint32_t now)
  {
    watch = {true, false, now};
  }

  constexpr void link_watch_stop(LinkWatch &watch)
  {
    watch = {};
  }

  // 只能由经过长度、来源和类型校验的接收包调用；发送成功不能证明对端存活。
  constexpr void link_watch_receive(LinkWatch &watch, uint32_t now)
  {
    if (watch.active)
    {
      watch.confirmed = true;
      watch.lastReceiveMs = now;
    }
  }

  constexpr bool link_watch_expired(const LinkWatch &watch, uint32_t now,
                                    uint32_t timeout = RF_LINK_TIMEOUT_MS)
  {
    return watch.active && static_cast<uint32_t>(now - watch.lastReceiveMs) >=
        (watch.confirmed ? timeout : RF_LINK_STARTUP_TIMEOUT_MS);
  }

  enum class WifiRecoveryAction : uint8_t { NONE, WAIT_FOR_RETRY, RECONNECT, PAIR };

  constexpr WifiRecoveryAction wifi_recovery_action(const LinkWatch &watch, uint32_t now,
                                                    bool connected, bool recoveryPending)
  {
    if (link_watch_expired(watch, now, RF_LINK_TIMEOUT_MS + RF_LINK_RECONNECT_GRACE_MS))
      return WifiRecoveryAction::PAIR;
    if (!recoveryPending && link_watch_expired(watch, now))
      return connected ? WifiRecoveryAction::RECONNECT : WifiRecoveryAction::WAIT_FOR_RETRY;
    return WifiRecoveryAction::NONE;
  }
}
