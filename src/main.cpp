#include "logger.h"
#include "config.h"
#include "sys.h"
#include "module/led.h"
#include "module/power.h"
#include "module/audio/power.h"
#include "module/audio/buffer.h"
#include "module/audio/encoder.h"
#include "module/usb/usb.h"
#include "module/rf.h"

extern "C" void app_main()
{
  logger::setup();
  config::setup();
  led::setup();
  power::setup();
#ifdef BUILD_DEBUG
  // debug构建启用系统监控任务,每秒串口输出CPU/内存/电池汇总(见sys.cpp)
  sys::setup();
#endif
  audio::power::setup();
  audio::buffer::setup();
  audio::encoder::setup();
  // TODO: usb::setup();
  rf::setup();

  LOGGER_INFO("All modules are started now!");
}