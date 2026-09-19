#pragma once

#include "cinttypes"

// 需要逐任务CPU/栈明细表时再启用(每秒多行,会刷屏);debug构建的汇总单行见sys.cpp
// #define SYSTEM_PRINT_INFORMATION

struct SystemInfo
{
  float cpu0Usage;
  float cpu1Usage;
  size_t iramUsedSize;
  size_t iramTotalSize;
  size_t psramUsedSize;
  size_t psramTotalSize;
};

extern SystemInfo systemInfo;

namespace sys
{
  void setup();
}