#include "logger.h"
#include "config.h"
#include "sys.h"
#include "module/led.h"
#include "module/power.h"
#include "module/audio/power.h"
#include "module/audio/buffer.h"
#include "module/audio/encoder.h"
#include "module/rf.h"
#include "hal/usb_serial_jtag_ll.h"

extern "C" void app_main()
{
  logger::setup();
  // 保持上电即启用的 USB Serial/JTAG 引脚，供下载、调试及串口日志使用。
  usb_serial_jtag_ll_phy_enable_pad(true);
  config::setup();
  led::setup();
  power::setup();
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
  // debug构建启用系统监控任务,每秒串口输出CPU/内存/电池汇总(见sys.cpp)
  sys::setup();
#endif
  audio::power::setup();
  audio::buffer::setup();
  audio::encoder::setup();
  // USB Serial/JTAG 由 ROM/启动配置保持启用，不切换到 OTG 设备模式。
  rf::setup();

  LOGGER_INFO("All modules are started now!");
}
