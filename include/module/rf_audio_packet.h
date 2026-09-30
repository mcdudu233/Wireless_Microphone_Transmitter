#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

// 两端共享的紧凑音频协议。长度取自 IP/CoC SDU，不在每个分片内重复发送。
namespace rf::audio_packet
{
  constexpr uint8_t WIFI_TYPE = 8;
  constexpr uint8_t BLE_TYPE = 9;
  constexpr uint16_t WIFI_MTU = 1500;
  constexpr uint16_t IP_HEADER_SIZE = 20;
  constexpr uint16_t WIFI_PACKET_SIZE = WIFI_MTU - IP_HEADER_SIZE;
  // 一个 CoC SDU + 4B L2CAP 头 + 2B SDU 长度恰好装入两个 251B 链路包。
  // 4096B CoC MTU 保留信用窗口；应用 SDU 不必达到该上限。
  constexpr uint16_t BLE_PACKET_SIZE = 2 * 251 - 4 - 2;
  constexpr uint16_t HEADER_SIZE = 10;
  constexpr uint8_t LEVEL_SIZE = 2;
  constexpr uint16_t WIFI_PAYLOAD_CAPACITY = WIFI_PACKET_SIZE - HEADER_SIZE;
  constexpr uint16_t BLE_PAYLOAD_CAPACITY = BLE_PACKET_SIZE - HEADER_SIZE;
  constexpr uint16_t MAX_FRAME_SIZE = 12288;
  constexpr uint8_t PART_MASK = 0x1f;
  constexpr uint8_t CODEC_MASK = 0x60;
  constexpr uint8_t LEVEL_FLAG = 0x80;

  constexpr uint8_t part_count(uint16_t frame_size, uint16_t capacity, uint8_t first_overhead = LEVEL_SIZE)
  {
    return frame_size == 0 || capacity <= first_overhead
               ? 0
               : static_cast<uint8_t>((static_cast<uint32_t>(frame_size) + first_overhead + capacity - 1) / capacity);
  }

  constexpr uint32_t part_offset(uint8_t part, uint16_t capacity, uint8_t first_overhead = LEVEL_SIZE)
  {
    return part == 0 ? 0 : static_cast<uint32_t>(part) * capacity - first_overhead;
  }

  constexpr uint16_t part_size(uint16_t frame_size, uint8_t part, uint16_t capacity,
                               uint8_t first_overhead = LEVEL_SIZE)
  {
    const uint32_t offset = part_offset(part, capacity, first_overhead);
    const uint16_t available = capacity - (part == 0 ? first_overhead : 0);
    return offset >= frame_size ? 0 : static_cast<uint16_t>(
        frame_size - offset < available ? frame_size - offset : available);
  }

  constexpr uint8_t level_size(uint8_t part) { return part == 0 ? LEVEL_SIZE : 0; }
  constexpr uint8_t flags(uint8_t part, uint8_t codec)
  {
    return part | (codec << 5) | (part == 0 ? LEVEL_FLAG : 0);
  }

  constexpr uint16_t packet_size(uint16_t frame_size, uint8_t part, uint16_t capacity)
  {
    return HEADER_SIZE + level_size(part) + part_size(frame_size, part, capacity);
  }

  constexpr uint8_t MAX_WIFI_PARTS = part_count(MAX_FRAME_SIZE, WIFI_PAYLOAD_CAPACITY);

  struct Fragment
  {
    uint32_t number;
    uint16_t frame_size;
    uint16_t pcm_size;
    uint16_t payload_capacity;
    uint16_t size;
    uint8_t part;
    uint8_t codec;
    uint8_t expected_parts;
    uint8_t level_l;
    uint8_t level_r;
    const uint8_t *data;
  };
}

struct __attribute__((packed)) CompactAudioPacket
{
  uint8_t type;
  uint32_t number;
  uint16_t frame_size;
  uint16_t pcm_size;
  uint8_t part_codec;
  // 首分片前两个字节为 0..100 的音量表电平，其余字节才是音频数据。
  uint8_t data[rf::audio_packet::WIFI_PAYLOAD_CAPACITY];
};

static_assert(offsetof(CompactAudioPacket, data) == rf::audio_packet::HEADER_SIZE,
              "Compact audio header wire format changed");
static_assert(sizeof(CompactAudioPacket) + rf::audio_packet::IP_HEADER_SIZE == rf::audio_packet::WIFI_MTU,
              "Compact WiFi audio must fit the IP MTU");
static_assert(rf::audio_packet::BLE_PACKET_SIZE <= 512, "Compact BLE audio must fit the receive buffer");
static_assert(rf::audio_packet::part_count(rf::audio_packet::MAX_FRAME_SIZE,
                                         rf::audio_packet::BLE_PAYLOAD_CAPACITY) <= 32,
              "Audio fragments must fit the reassembly mask");

namespace rf::audio_packet
{
  inline bool ipv4_payload(const uint8_t *data, size_t size, const uint8_t *&payload, size_t &payload_size)
  {
    if (data == nullptr || size < IP_HEADER_SIZE || size > WIFI_MTU || (data[0] >> 4) != 4 || data[9] != 0xe9)
      return false;
    const size_t header_size = (data[0] & 0x0f) * 4;
    const size_t total_size = (static_cast<size_t>(data[2]) << 8) | data[3];
    if (header_size < IP_HEADER_SIZE || header_size > size || total_size != size)
      return false;
    payload = data + header_size;
    payload_size = size - header_size;
    return true;
  }

  // 在读任何变长字段前验证包长；不直接解引用可能未对齐的无线数据。
  inline bool decode(const uint8_t *data, size_t size, bool wifi, Fragment &fragment)
  {
    const uint16_t packet_limit = wifi ? WIFI_PACKET_SIZE : BLE_PACKET_SIZE;
    if (data == nullptr || size < HEADER_SIZE || size > packet_limit ||
        data[0] != (wifi ? WIFI_TYPE : BLE_TYPE))
      return false;
    uint32_t number;
    uint16_t frame_size;
    uint16_t pcm_size;
    std::memcpy(&number, data + 1, sizeof(number));
    std::memcpy(&frame_size, data + 5, sizeof(frame_size));
    std::memcpy(&pcm_size, data + 7, sizeof(pcm_size));
    const uint8_t part = data[9] & PART_MASK;
    const uint8_t codec = (data[9] & CODEC_MASK) >> 5;
    const uint16_t capacity = wifi ? WIFI_PAYLOAD_CAPACITY : BLE_PAYLOAD_CAPACITY;
    const uint8_t expected_parts = part_count(frame_size, capacity);
    if (frame_size == 0 || frame_size > MAX_FRAME_SIZE || pcm_size == 0 || codec > 2 ||
        (codec == 0 && frame_size != pcm_size) ||
        expected_parts == 0 || expected_parts > 32 || part >= expected_parts ||
        ((data[9] & LEVEL_FLAG) != 0) != (part == 0) ||
        size != packet_size(frame_size, part, capacity))
      return false;
    const uint8_t level_l = part == 0 ? data[HEADER_SIZE] : 0;
    const uint8_t level_r = part == 0 ? data[HEADER_SIZE + 1] : 0;
    if (level_l > 100 || level_r > 100)
      return false;
    fragment = {number, frame_size, pcm_size, capacity, part_size(frame_size, part, capacity),
                part, codec, expected_parts, level_l, level_r, data + HEADER_SIZE + level_size(part)};
    return true;
  }
}
