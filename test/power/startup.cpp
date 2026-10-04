#include "config.h"
#include "module/power.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

constexpr int GPIO_NUM_9 = 9;
constexpr int LOW = 0;
constexpr int HIGH = 1;
constexpr int ESP_OK = 0;
enum WakeCause { ESP_SLEEP_WAKEUP_UNDEFINED, ESP_SLEEP_WAKEUP_EXT0, ESP_SLEEP_WAKEUP_TIMER };
#define LOGGER_INFO(...) ((void)0)
#define LOGGER_WARN(...) ((void)0)

struct Step { uint32_t now; bool pressed; };
struct Render { uint32_t now; bool low; bool critical; bool held; uint8_t progress; };
struct EndTrace {};
struct Sleeping {};
static uint32_t nowMs = 0;
static bool pressed = false;
static WakeCause wakeCause = ESP_SLEEP_WAKEUP_UNDEFINED;
static power::BatteryStatus fakeBattery{80, false, false};
static DeveloperSettings fakeTuning;
static std::vector<Step> steps;
static size_t nextStep = 0;
static std::vector<Render> renders;
static int batterySamples = 0;
static int radioPolls = 0;
static int greenCalls = 0;
static int redCalls = 0;
static int powerOnCues = 0;
static int warningCues = 0;
static bool greenRamp = false;
static bool sleeping = false;
static bool sleepWithLight = false;
static uint32_t sleptAt = 0;
static void *cpuTemperatureSensor = nullptr;
// Only temperature hardware is stubbed; preserve the production conditional/store.
static std::atomic<int> cpuTemperatureCelsius{INT8_MIN};

static void require(bool condition, const char *message)
{
  if (!condition)
  {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
  }
}

static unsigned long millis() { return nowMs; }
static void delay(unsigned long ms) { nowMs += static_cast<uint32_t>(ms); }
static int digitalRead(int pin)
{
  require(pin == BUTTON_IO, "unexpected GPIO read");
  return pressed ? LOW : HIGH;
}
static WakeCause esp_sleep_get_wakeup_cause() { return wakeCause; }
using TickType_t = uint32_t;
static TickType_t xTaskGetTickCount() { return nowMs; }
static TickType_t pdMS_TO_TICKS(uint32_t ms) { return ms; }
static void xTaskDelayUntil(TickType_t *, TickType_t period)
{
  require(period == TASK_POWER_PERIOD, "power-task cadence changed");
  if (nextStep == steps.size())
    throw EndTrace{};
  nowMs = steps[nextStep].now;
  pressed = steps[nextStep++].pressed;
}
static void battery_sample(uint32_t) { ++batterySamples; }
static int temperature_sensor_get_celsius(void *, float *)
{
  require(false, "temperature hardware should be unavailable");
  return ESP_OK;
}
namespace config { DeveloperSettings developer_snapshot() { return fakeTuning; } }
namespace rf { bool isConnected() { ++radioPolls; return false; } }
namespace power
{
  BatteryStatus getBatteryStatus() { return fakeBattery; }
  bool isBATSupply() { return !fakeBattery.usbSupply; }
  void deepSleep(bool withLight)
  {
    sleeping = true;
    sleepWithLight = withLight;
    sleptAt = nowMs;
    throw Sleeping{};
  }
}
namespace led
{
  void black() {}
  void green() { ++greenCalls; }
  void red() { ++redCalls; }
  void rgb(uint8_t r, uint8_t g, uint8_t b) { greenRamp |= r == 0 && g > 0 && b == 0; }
  void queuePowerOnCue() { ++powerOnCues; }
  void queueBootWarningCue() { ++warningCues; }
  void updateStatus(bool low, bool critical, bool held, uint8_t progress, uint32_t now)
  {
    renders.push_back({now, low, critical, held, progress});
  }
}
#include "power_production.h"

static void reset(uint32_t start = 0)
{
  nowMs = start;
  pressed = true;
  wakeCause = ESP_SLEEP_WAKEUP_UNDEFINED;
  fakeBattery = {80, false, false};
  fakeTuning = DeveloperSettings{};
  fakeTuning.sleepMinutes = 0;
  steps.clear();
  nextStep = 0;
  renders.clear();
  batterySamples = radioPolls = greenCalls = redCalls = powerOnCues = warningCues = 0;
  greenRamp = sleeping = sleepWithLight = false;
  sleptAt = 0;
}
static void range(uint32_t first, uint32_t last, bool down, uint32_t start = 0)
{
  for (uint32_t elapsed = first; elapsed <= last; elapsed += TASK_POWER_PERIOD)
    steps.push_back({start + elapsed, down});
}
static void run()
{
  try { power_handle(nullptr); }
  catch (const EndTrace &) {}
  catch (const Sleeping &) {}
}
static void no_shutdown(const char *message)
{
  require(!sleeping, message);
  for (const Render &render : renders)
    require(!render.held && render.progress == 0, message);
}

static void boot_hold()
{
  reset();
  wakeCause = ESP_SLEEP_WAKEUP_EXT0;
  wakeUp();
  require(powerOnCues == 1 && greenRamp && redCalls == 0, "button wake lost its green confirmation");
  const uint32_t start = nowMs;
  range(0, 6000, true, start);
  run();
  no_shutdown("boot hold armed shutdown before release");
  require(renders.size() == steps.size() && batterySamples >= 60 && radioPolls == int(steps.size()),
          "release gate blocked status, battery or RF servicing");
}
static void release_bounce()
{
  reset();
  range(0, 90, true);
  range(100, 120, false); // Only 20 ms of observed release.
  range(130, 190, true);
  range(200, 220, false);
  range(230, 5000, true);
  run();
  no_shutdown("short release bounce armed shutdown");
}
static void new_shutdown_press(uint32_t start)
{
  reset(start);
  range(0, 0, true, start);
  range(10, 40, false, start); // Stable release for the full 30 ms.
  range(50, 2060, true, start);
  run();
  require(sleeping && sleepWithLight && sleptAt == start + 2060U,
          "new long press must use a fresh two-second shutdown timer");
  require(!renders[4].held && renders[5].held && renders[5].progress == 0,
          "shutdown feedback began before the fresh press");
  require(renders.back().now == start + 2050U && renders.back().progress == 255,
          "shutdown progress did not reach its existing threshold");
}
static void cancelled_shutdown()
{
  reset();
  range(0, 40, false);
  range(50, 900, true);
  range(910, 990, false);
  range(1000, 3010, true);
  run();
  require(sleeping && sleptAt == 3010, "cancelled press leaked time into the next shutdown");
  for (const Render &render : renders)
    if (render.now >= 910 && render.now <= 1000)
      require(render.progress == 0 && (render.now == 1000 || !render.held),
              "release failed to cancel shutdown feedback");
}
static void automatic_boot()
{
  for (bool hasBattery : {false, true})
  {
    reset();
    fakeBattery = {hasBattery ? uint8_t{80} : power::battery::UNAVAILABLE, true, false};
    pressed = false;
    wakeUp();
    require(greenCalls == 0 && !greenRamp && powerOnCues == 0 && warningCues == 0 && redCalls == 0,
            "automatic USB boot played a green or warning cue");
    range(0, 500, false);
    run();
    no_shutdown("automatic USB boot requested shutdown");
    require(!renders.empty(), "automatic boot never reached link-status rendering");
    for (const Render &render : renders)
      require(!render.low && !render.critical, "USB boot incorrectly showed a battery warning");
  }
}
static void battery_protection()
{
  reset();
  fakeBattery = {2, false, false};
  range(0, 3000, true);
  run();
  require(sleeping && sleptAt == 2000, "waiting for release disabled critical-battery shutdown");
  for (const Render &render : renders)
    require(render.low && render.critical && !render.held, "boot hold masked real battery warnings");
}

int main()
{
  boot_hold();
  release_bounce();
  new_shutdown_press(0);
  new_shutdown_press(UINT32_MAX - 25U); // Release confirmation crosses millis() rollover.
  new_shutdown_press(UINT32_MAX - 100U); // Shutdown timing crosses millis() rollover.
  cancelled_shutdown();
  automatic_boot();
  battery_protection();
  std::puts("PASS: production button wake, held boot, release bounce, new/cancelled shutdown, USB boot with/without battery, battery protection and millis rollover");
}
