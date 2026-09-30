#pragma once

#include <cstdint>

namespace rf
{
  constexpr uint32_t SHUTDOWN_RETRY_MS = 50;
  constexpr uint32_t SHUTDOWN_FLUSH_MS = 400;
  constexpr uint32_t SHUTDOWN_RESTART_GUARD_MS = 2000;

  // 每个连接单独保存；重复通知不延长关闭时间，新连接才清除状态。
  struct ShutdownWatch
  {
    bool requested = false;
    bool released = false;
    uint32_t sinceMs = 0;

    constexpr void receive(uint32_t now)
    {
      if (!requested)
      {
        requested = true;
        sinceMs = now;
      }
    }
    constexpr bool releaseDue(uint32_t now) const
    {
      return requested && !released && uint32_t(now - sinceMs) >= SHUTDOWN_FLUSH_MS;
    }
    constexpr bool blocksReconnect(uint32_t now) const
    {
      return requested && uint32_t(now - sinceMs) < SHUTDOWN_RESTART_GUARD_MS;
    }
  };
}
