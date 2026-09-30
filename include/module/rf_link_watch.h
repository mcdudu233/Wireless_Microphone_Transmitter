#pragma once

#include "module/rf_link_settings.h"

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
                                    uint32_t timeout = RF_LINK_TIMEOUT_MS,
                                    uint32_t startupTimeout = RF_LINK_STARTUP_TIMEOUT_MS)
  {
    return watch.active && static_cast<uint32_t>(now - watch.lastReceiveMs) >=
        (watch.confirmed ? timeout : startupTimeout);
  }

  constexpr bool link_watch_expired(const LinkWatch &watch, uint32_t now,
                                    RFLinkSettings settings, uint32_t grace = 0)
  {
    return link_watch_expired(watch, now, uint32_t(settings.disconnectMs) + grace, settings.startupMs);
  }

  enum class WifiRecoveryAction : uint8_t { NONE, WAIT_FOR_RETRY, RECONNECT, PAIR };

  constexpr WifiRecoveryAction wifi_recovery_action(const LinkWatch &watch, uint32_t now,
                                                    bool connected, bool recoveryPending,
                                                    RFLinkSettings settings = rf_link_settings_default())
  {
    if (link_watch_expired(watch, now, settings, settings.reconnectMs))
      return WifiRecoveryAction::PAIR;
    if (!recoveryPending && link_watch_expired(watch, now, settings))
      return connected ? WifiRecoveryAction::RECONNECT : WifiRecoveryAction::WAIT_FOR_RETRY;
    return WifiRecoveryAction::NONE;
  }
}
