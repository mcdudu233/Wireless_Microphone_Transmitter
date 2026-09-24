#include "logger.h"
#include "module/led.h"

#include "LiteLED.h"
#include <atomic>

static LiteLED strip(LED_STRIP_WS2812, false);
static rgb_t lastRGB;
static std::atomic<uint32_t> handoverSequence{0};

enum class LinkEffect : uint8_t
{
  NONE,
  CONNECTED,
  LOST_PENDING,
  LOST,
};

static bool statusInitialized = false;
static bool lastConnected = false;
static bool handoverPending = false;
static uint32_t seenHandoverSequence = 0;
static uint32_t handoverTime = 0;
static uint32_t linkEffectTime = 0;
static uint32_t lastStatusRenderTime = 0;
static LinkEffect linkEffect = LinkEffect::NONE;

// 平方曲线让单颗灯珠在低亮度区停留更久，不会像线性三角波那样刺眼。
static uint8_t breathe(uint32_t elapsed, uint32_t period, uint8_t minimum, uint8_t maximum)
{
  const uint32_t half = period / 2;
  const uint32_t phase = elapsed % period;
  const uint32_t ramp = phase < half ? phase : period - phase;
  return minimum + (maximum - minimum) * ramp * ramp / (half * half);
}

void led::setup()
{
  LOGGER_INFO("LED is starting...");
  strip.begin(LED_IO, LED_NUM);
  brightness(50);
  black();
  LOGGER_INFO("LED is started!");
}

void led::black()
{
  rgb(0x000000);
}

void led::red()
{
  rgb(0xff0000);
}

void led::green()
{
  rgb(0x00ff00);
}

void led::blue()
{
  rgb(0x0000ff);
}

void led::rgb(uint8_t r, uint8_t g, uint8_t b)
{
  led::rgb(rgb_from_values(r, g, b));
}

void led::rgb(uint32_t color)
{
  led::rgb(rgb_from_code(color));
}

void led::rgb(rgb_t rgb)
{
  if (rgb_to_code(lastRGB) == rgb_to_code(rgb))
    return;
  strip.setPixel(0, rgb);
  strip.show();
  lastRGB = rgb;
}

void led::brightness(float v)
{
  strip.brightness((uint8_t)(v * 255.0 / 100.0));
  strip.show();
}

void led::notifyHandover()
{
  handoverSequence.fetch_add(1, std::memory_order_relaxed);
}

void led::updateStatus(bool connected, bool batteryLow, bool batteryCritical,
                       bool shutdownHeld, uint8_t shutdownProgress, uint32_t nowMs)
{
  const uint32_t handover = handoverSequence.load(std::memory_order_relaxed);
  if (handover != seenHandoverSequence)
  {
    seenHandoverSequence = handover;
    handoverPending = true;
    handoverTime = nowMs;
  }
  // 若模式切换在旧链路尚未断开时失败，不让标记掩盖之后真正的掉线。
  if (handoverPending && nowMs - handoverTime > 5000)
    handoverPending = false;

  if (!statusInitialized)
  {
    statusInitialized = true;
    lastConnected = connected;
    linkEffectTime = nowMs;
  }
  else if (connected != lastConnected)
  {
    if (connected)
    {
      // 瞬断在 250ms 内恢复时不播放提示，避免无线抖动造成频繁闪烁。
      linkEffect = linkEffect == LinkEffect::LOST_PENDING ? LinkEffect::NONE : LinkEffect::CONNECTED;
      handoverPending = false;
    }
    else
    {
      linkEffect = handoverPending ? LinkEffect::NONE : LinkEffect::LOST_PENDING;
      handoverPending = false;
    }
    linkEffectTime = nowMs;
    lastConnected = connected;
  }

  if (!connected && linkEffect == LinkEffect::LOST_PENDING && nowMs - linkEffectTime >= 250)
  {
    linkEffect = LinkEffect::LOST;
    linkEffectTime = nowMs;
  }

  // 限制 WS2812 刷新频率，给同核音频采集任务留下处理时间。
  if (nowMs - lastStatusRenderTime < 30)
    return;
  lastStatusRenderTime = nowMs;

  // 优先级：长按关机 > 严重低电量 > 低电量 > 链路提示。
  if (shutdownHeld)
  {
    rgb(shutdownProgress, 0, 0);
    return;
  }
  if (batteryCritical)
  {
    rgb(breathe(nowMs, 1400, 8, 120), 0, 0);
    return;
  }
  if (batteryLow)
  {
    rgb(55, 0, 0);
    return;
  }

  const uint32_t elapsed = nowMs - linkEffectTime;
  if (connected)
  {
    // 双闪确认连接，此后每 4 秒极短低亮心跳，避免录音时持续发光。
    if (linkEffect == LinkEffect::CONNECTED &&
        (elapsed < 120 || (elapsed >= 220 && elapsed < 340)))
      rgb(0, 110, 38);
    else if (linkEffect == LinkEffect::CONNECTED && elapsed < 340)
      black();
    else if (elapsed % 4000 >= 3920)
      rgb(0, 24, 8);
    else
      black();
    return;
  }

  // 非预期断线先用琥珀色双闪告知，再回到蓝色缓慢呼吸的等待状态。
  if (linkEffect == LinkEffect::LOST && elapsed < 540)
  {
    if (elapsed < 180 || (elapsed >= 360 && elapsed < 540))
      rgb(100, 35, 0);
    else
      black();
  }
  else if (linkEffect == LinkEffect::LOST_PENDING)
    black();
  else
    rgb(0, 0, breathe(linkEffect == LinkEffect::LOST ? elapsed - 540 : elapsed,
                      2400, 4, 64));
}
