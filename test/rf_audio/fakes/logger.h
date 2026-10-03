#pragma once
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_32BIT 2
#define MALLOC_CAP_8BIT 4
inline void *heap_caps_malloc(size_t size, unsigned) { return std::malloc(size); }
inline void heap_caps_free(void *value) { std::free(value); }
#define LOGGER_INFO(...) ((void)0)
#define LOGGER_WARN(...) ((void)0)
#define LOGGER_ERROR(...) assert(false)
