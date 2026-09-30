#include "module/battery_monitor.h"
#include <cassert>
#include <cstdio>

struct Supply
{
  power::battery::Monitor monitor;
  uint32_t now = 0;
  uint32_t edges = 0;
  uint16_t vcc = 4700;
  uint16_t bat = 3900;
  bool low = true;
  power::battery::Status state;
  void step(uint32_t newEdges = 0, int16_t bias = 0)
  {
    edges += newEdges;
    state = monitor.update(now, vcc, bat, low, edges, bias);
    now += 100;
    assert(state.percent <= 100 || state.percent == UINT8_MAX);
    assert(!state.charging || (state.usbSupply && state.hasBattery()));
    assert(state.wirePercent() == (state.hasBattery() ? state.percent :
                                  state.usbSupply ? power::battery::USB_ONLY : UINT8_MAX));
  }
  void run(unsigned ms)
  {
    assert(ms % 100 == 0);
    for (unsigned elapsed = 0; elapsed < ms; elapsed += 100)
      step();
  }
};

static void charging_and_completion()
{
  Supply supply;
  supply.run(3000);
  assert(!supply.state.hasBattery() && !supply.state.charging);
  supply.run(400);
  assert(supply.state.percent == 50 && supply.state.charging);
  // 短暂高电平不能撤掉已确认的闪电；少量边沿也不能误判无电池。
  supply.low = false;
  supply.step(1);
  assert(supply.state.charging);
  supply.low = true;
  supply.step(1);
  supply.run(2000);
  assert(supply.state.charging && supply.state.hasBattery());
  supply.low = false;
  supply.run(1500);
  assert(supply.state.charging);
  supply.step();
  assert(!supply.state.charging && supply.state.hasBattery());
  supply.low = true;
  supply.run(200);
  assert(!supply.state.charging);
  supply.step();
  assert(supply.state.charging);
  // 充电电量允许回升；满电不会因固定历史最低值而一直低电。
  supply.bat = 4200;
  supply.run(6000);
  assert(supply.state.percent >= 99);
}

static void no_battery_and_hotplug(uint32_t start = 0, uint32_t edges = 0)
{
  Supply supply;
  supply.now = start;
  supply.edges = edges;
  supply.step();
  for (unsigned i = 0; i < 200; ++i)
  {
    // 20Hz 可刚好混叠到同一 GPIO/ADC 采样相位；ISR 仍能捕捉四个边沿。
    supply.bat = i % 2 ? 4200 : 3500;
    supply.step(4);
    assert(supply.state.percent == UINT8_MAX && !supply.state.charging);
  }
  // 插入真实电池，稳定窗口内继续保持未知，确认后再显示电量/充电。
  supply.bat = 3900;
  supply.run(2900);
  assert(!supply.state.hasBattery());
  supply.run(600);
  assert(supply.state.percent == 50 && supply.state.charging);
  // 拔除后脉冲立即清除电量/充电；合并的边沿不能被当成一次毛刺。
  supply.bat = 4200;
  supply.step(40);
  assert(!supply.state.hasBattery() && !supply.state.charging);
  for (unsigned i = 0; i < 60; ++i)
  {
    supply.bat = i % 2 ? 0 : 4200;
    supply.step(4);
    assert(supply.state.percent == UINT8_MAX && !supply.state.charging);
  }
  supply.bat = 4200;
  supply.low = false;
  supply.run(3500);
  assert(supply.state.percent == 100 && !supply.state.charging);
}

static void voltage_dropout_and_noise()
{
  Supply supply;
  supply.run(3500);
  for (unsigned i = 0; i < 100; ++i)
  {
    supply.bat = i % 2 ? 3882 : 3918;
    supply.step();
    assert(supply.state.percent >= 48 && supply.state.percent <= 52);
  }
  supply.bat = 0;
  supply.run(200);
  assert(supply.state.hasBattery());
  supply.bat = 3900;
  supply.step();
  assert(supply.state.hasBattery());
  supply.bat = 0;
  supply.run(400);
  assert(!supply.state.hasBattery() && !supply.state.charging);
  // 3.6V 以下的真实电池仍能在 USB 下被确认并充电。
  supply.bat = 2700;
  supply.run(3500);
  assert(supply.state.percent == 0 && supply.state.charging);
}

static void supply_hysteresis_and_battery_boot()
{
  Supply supply;
  supply.run(3500);
  supply.vcc = 4150;
  supply.run(100);
  assert(supply.state.usbSupply && supply.state.charging);
  supply.vcc = 4350;
  supply.run(2000);
  assert(supply.state.usbSupply && supply.state.charging);
  supply.vcc = 4000;
  supply.run(300);
  assert(!supply.state.usbSupply && !supply.state.charging && supply.state.percent == 50);
  supply.vcc = 4350;
  supply.run(1000);
  assert(!supply.state.usbSupply);
  supply.vcc = 4700;
  supply.run(300);
  assert(supply.state.usbSupply && supply.state.percent == 50 && !supply.state.charging);
  supply.run(3500);
  assert(supply.state.charging);

  Supply battery;
  battery.vcc = 3800;
  battery.bat = 3618;
  battery.step();
  assert(battery.state.percent == 3 && !battery.state.usbSupply && !battery.state.charging);
  battery.bat = 3900;
  for (unsigned i = 0; i < 80; ++i)
    battery.step(0, 30);
  assert(battery.state.percent >= 54 && battery.state.percent <= 55);
}

static void charger_attach_retains_battery(uint32_t start)
{
  Supply supply;
  supply.now = start;
  supply.vcc = 3900;
  supply.step();
  assert(supply.state.percent == 50);
  supply.vcc = 4700;
  // 覆盖插入充电器的每次采样；不能先上报空电池或 USB 无电池。
  for (unsigned i = 0; i < 40; ++i)
  {
    supply.step(i == 2 ? 1 : 0);
    assert(supply.state.percent == 50 && supply.state.wirePercent() == 50);
  }
  assert(supply.state.charging);
  supply.vcc = 3900;
  supply.run(400);
  assert(!supply.state.usbSupply && supply.state.percent == 50 && !supply.state.charging);
  // 保留电量不能掩盖真实拔除：CHRG 脉冲仍切到 USB 标识。
  supply.vcc = 4700;
  supply.run(400);
  supply.step(40);
  assert(!supply.state.hasBattery() && supply.state.wirePercent() == power::battery::USB_ONLY);
}

int main()
{
  charging_and_completion();
  no_battery_and_hotplug();
  no_battery_and_hotplug(UINT32_MAX - 1500U, UINT32_MAX - 5U);
  voltage_dropout_and_noise();
  supply_hysteresis_and_battery_boot();
  charger_attach_retains_battery(0);
  charger_attach_retains_battery(UINT32_MAX - 399U);
  std::puts("PASS: battery boot, stable charging, completion, 20Hz aliasing, no battery, hotplug, ADC noise/dropout, low battery, USB hysteresis and time/edge rollover");
}
