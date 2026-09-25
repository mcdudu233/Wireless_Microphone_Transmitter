#include "logger.h"
#include "module/led.h"

#include "LiteLED.h"
#include <atomic>

static LiteLED strip(LED_STRIP_WS2812, false);
static rgb_t lastRGB;
static std::atomic<uint32_t> handoverSequence{0};
static std::atomic<uint8_t> radioState{static_cast<uint8_t>(RF_MODE_BLE) << 2};

enum class LinkEffect : uint8_t
{
  NONE,
  CONNECTED,
  LOST_PENDING,
  LOST,
};

static bool statusInitialized = false;
static RFMode lastMode = RF_MODE_BLE;
static led::LinkPhase lastPhase = led::LinkPhase::WAITING;
static bool handoverPending = false;
static uint32_t seenHandoverSequence = 0;
static uint32_t handoverTime = 0;
static uint32_t linkEffectTime = 0;
static uint32_t phaseTime = 0;
static uint32_t lastStatusRenderTime = 0;
static LinkEffect linkEffect = LinkEffect::NONE;

// 四种模式均使用固定色相；状态只改变节奏与亮度，避免同一颜色表示不同模式。
static rgb_t modeColor(RFMode mode, uint8_t intensity)
{
  rgb_t base;
  switch (mode)
  {
  case RF_MODE_WIFI:
    base = rgb_from_values(0, 170, 32); // 翠绿
    break;
  case RF_MODE_WIFI_LR:
    base = rgb_from_values(210, 72, 0); // 琥珀橙
    break;
  case RF_MODE_AUTO:
    base = rgb_from_values(145, 0, 185); // 紫罗兰
    break;
  case RF_MODE_BLE:
  default:
    base = rgb_from_values(0, 78, 195); // 湛蓝
    break;
  }
  return rgb_from_values(static_cast<uint16_t>(base.r) * intensity / 255,
                         static_cast<uint16_t>(base.g) * intensity / 255,
                         static_cast<uint16_t>(base.b) * intensity / 255);
}

static void showMode(RFMode mode, uint8_t intensity)
{
  led::rgb(modeColor(mode, intensity));
}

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

void led::setRadioState(RFMode mode, LinkPhase phase)
{
  radioState.store((static_cast<uint8_t>(mode) << 2) | static_cast<uint8_t>(phase),
                   std::memory_order_release);
}

void led::setRadioPhase(LinkPhase phase)
{
  uint8_t state = radioState.load(std::memory_order_relaxed);
  uint8_t desired;
  do
  {
    desired = (state & 0xFC) | static_cast<uint8_t>(phase);
  } while (!radioState.compare_exchange_weak(state, desired, std::memory_order_release,
                                             std::memory_order_relaxed));
}

void led::updateStatus(bool batteryLow, bool batteryCritical,
                       bool shutdownHeld, uint8_t shutdownProgress, uint32_t nowMs)
{
  const uint8_t state = radioState.load(std::memory_order_acquire);
  const RFMode mode = static_cast<RFMode>(state >> 2);
  const LinkPhase phase = static_cast<LinkPhase>(state & 0x03);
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
    lastMode = mode;
    lastPhase = phase;
    linkEffectTime = nowMs;
    phaseTime = nowMs;
  }
  else if (mode != lastMode)
  {
    // 主动切换协议时直接显示目标模式的连接灯效，不报告旧链路丢失。
    lastMode = mode;
    lastPhase = phase;
    linkEffect = phase == LinkPhase::CONNECTED ? LinkEffect::CONNECTED : LinkEffect::NONE;
    handoverPending = false;
    linkEffectTime = nowMs;
    phaseTime = nowMs;
  }
  else if (phase != lastPhase)
  {
    if (phase == LinkPhase::CONNECTED)
    {
      // 250ms 内恢复的瞬断保持正常灯效，不重复播放成功双闪。
      linkEffect = linkEffect == LinkEffect::LOST_PENDING ? LinkEffect::NONE : LinkEffect::CONNECTED;
      handoverPending = false;
    }
    else if (lastPhase == LinkPhase::CONNECTED)
    {
      linkEffect = handoverPending ? LinkEffect::NONE : LinkEffect::LOST_PENDING;
      handoverPending = false;
    }
    else
      linkEffect = LinkEffect::NONE;
    lastPhase = phase;
    linkEffectTime = nowMs;
    phaseTime = nowMs;
  }

  if (phase != LinkPhase::CONNECTED && linkEffect == LinkEffect::LOST_PENDING &&
      nowMs - linkEffectTime >= 250)
  {
    linkEffect = LinkEffect::LOST;
    linkEffectTime = nowMs;
  }
  if (linkEffect == LinkEffect::LOST && nowMs - linkEffectTime >= 550)
  {
    linkEffect = LinkEffect::NONE;
    phaseTime = nowMs;
  }
  if (linkEffect == LinkEffect::CONNECTED && nowMs - linkEffectTime >= 340)
  {
    linkEffect = LinkEffect::NONE;
    phaseTime = nowMs;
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

  const uint32_t effectElapsed = nowMs - linkEffectTime;
  if (linkEffect == LinkEffect::CONNECTED)
  {
    // 连接成功双闪，沿用对应模式的色相。
    showMode(mode, effectElapsed < 120 || effectElapsed >= 220 ? 210 : 20);
    return;
  }
  if (linkEffect == LinkEffect::LOST)
  {
    // 掉线双闪比成功提示更慢，结束后接续当前等待或重连节奏。
    showMode(mode, effectElapsed < 200 || effectElapsed >= 350 ? 230 : 15);
    return;
  }
  if (linkEffect == LinkEffect::LOST_PENDING)
  {
    showMode(mode, 48);
    return;
  }

  const uint32_t phaseElapsed = nowMs - phaseTime;
  switch (phase)
  {
  case LinkPhase::WAITING:
    showMode(mode, breathe(phaseElapsed, 2400, 15, 170));
    break;
  case LinkPhase::CONNECTING:
  {
    // 每 1.5 秒三次短闪，和缓慢呼吸、已连接常亮明显不同。
    const uint32_t pulse = phaseElapsed % 1500;
    showMode(mode, pulse < 140 || (pulse >= 240 && pulse < 380) ||
                           (pulse >= 480 && pulse < 620) ? 210 : 22);
    break;
  }
  case LinkPhase::CONNECTED:
    // 低亮常亮可直接辨认模式，每 4 秒短暂提亮一次。
    showMode(mode, phaseElapsed % 4000 >= 3910 ? 135 : 48);
    break;
  }
}
