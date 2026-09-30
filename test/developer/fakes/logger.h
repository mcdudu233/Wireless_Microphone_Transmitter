#pragma once
#include <cassert>
#include "module/developer_settings.h"
namespace logger { void apply_developer(const DeveloperSettings &); }
#define LOGGER_INFO(...) ((void)0)
#define LOGGER_WARN(...) ((void)0)
#define LOGGER_ERROR(...) assert(false)
