#pragma once
#include <cassert>
#include <cstdint>
#include <vector>
namespace fake {
  inline unsigned allocation_call = 0, fail_at = 0, live_buffers = 0;
  inline void (*allocation_hook)() = nullptr;
  inline bool fail() { return ++allocation_call == fail_at; }
}
struct netbuf { std::vector<uint8_t> bytes; };
inline netbuf *netbuf_new() {
  if (fake::fail()) return nullptr;
  ++fake::live_buffers;
  return new netbuf;
}
inline void *netbuf_alloc(netbuf *buffer, uint16_t size) {
  assert(buffer && size > 0 && size <= 1480);
  if (fake::fail()) return nullptr;
  if (fake::allocation_hook) fake::allocation_hook();
  buffer->bytes.resize(size);
  return buffer->bytes.data();
}
inline void netbuf_delete(netbuf *buffer) {
  assert(buffer && fake::live_buffers > 0);
  --fake::live_buffers;
  delete buffer;
}
