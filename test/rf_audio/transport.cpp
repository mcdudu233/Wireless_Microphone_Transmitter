// Compile the production packetizer; replace allocation/network hardware only.
#include "../../src/module/audio/buffer.cpp"
#include "module/audio/meter.h"
#include <algorithm>
#include <fstream>
#include <vector>
#include <atomic>
#include <thread>
#include "ble_receive_test.h"

namespace config { StatusValue status; ConfigValue config; }
using Bytes = std::vector<uint8_t>;
using Packets = std::vector<Bytes>;
#include "gain_test.h"

static Bytes payload(uint16_t size) {
  Bytes bytes(size);
  for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(i * 37 + 11);
  return bytes;
}
static void publish(const Bytes &bytes, uint16_t pcm, AudioCodec codec) {
  auto *write = audio::buffer::getWritePointer(static_cast<uint32_t>(bytes.size()), pcm, codec, 67, 87);
  assert(write);
  std::memcpy(write, bytes.data(), bytes.size());
  audio::buffer::commitWrite();
}
static Packets take(bool wifi) {
  Packets packets;
  if (wifi) {
    netbuf *buffers[rf::audio_packet::MAX_WIFI_PARTS] = {};
    const uint8_t count = audio::buffer::getWiFiPacketFront(buffers);
    for (uint8_t i = 0; i < count; ++i) {
      packets.push_back(buffers[i]->bytes);
      netbuf_delete(buffers[i]);
    }
  } else {
    CompactAudioPacket packet = {};
    while (audio::buffer::getBLEPacket(packet)) {
      const uint8_t part = packet.part_codec & rf::audio_packet::PART_MASK;
      const uint16_t size = rf::audio_packet::packet_size(packet.frame_size, part, rf::audio_packet::BLE_PAYLOAD_CAPACITY);
      const auto *bytes = reinterpret_cast<const uint8_t *>(&packet);
      packets.emplace_back(bytes, bytes + size);
      // Without an acknowledgement the exact same fragment must be returned.
      CompactAudioPacket retry = {};
      assert(audio::buffer::getBLEPacket(retry));
      assert(std::memcmp(&packet, &retry, size) == 0);
      audio::buffer::confirmBLEPacketSent();
    }
  }
  assert(fake::live_buffers == 0);
  return packets;
}
static void verify(const Packets &packets, const Bytes &source, uint16_t pcm, AudioCodec codec,
                   bool wifi, uint32_t number) {
  Bytes joined;
  const size_t limit = wifi ? 1480 : 496;
  for (size_t i = 0; i < packets.size(); ++i) {
    const auto &packet = packets[i];
    rf::audio_packet::Fragment fragment;
    assert(rf::audio_packet::decode(packet.data(), packet.size(), wifi, fragment));
    assert(fragment.number == number && fragment.part == i && fragment.expected_parts == packets.size());
    assert(fragment.frame_size == source.size() && fragment.pcm_size == pcm && fragment.codec == codec);
    assert(fragment.level_l == (i == 0 ? 67 : 0) && fragment.level_r == (i == 0 ? 87 : 0));
    assert(packet.size() <= limit && (i + 1 == packets.size() || packet.size() == limit));
    if (!wifi) assert(packet.size() + 6 <= 2 * 251); // L2CAP + SDU length included.
    joined.insert(joined.end(), fragment.data, fragment.data + fragment.size);
  }
  assert(joined == source);
}
template<class T> static void write(std::ofstream &file, T value) {
  for (size_t i = 0; i < sizeof(T); ++i) file.put(static_cast<char>((value >> (i * 8)) & 255));
}
static Packets one_frame(bool wifi) {
  if (wifi) return take(true);
  Packets packets;
  CompactAudioPacket packet = {};
  while (audio::buffer::getBLEPacket(packet)) {
    const uint8_t part = packet.part_codec & rf::audio_packet::PART_MASK;
    const uint16_t size = rf::audio_packet::packet_size(packet.frame_size, part, rf::audio_packet::BLE_PAYLOAD_CAPACITY);
    const auto *bytes = reinterpret_cast<const uint8_t *>(&packet);
    packets.emplace_back(bytes, bytes + size);
    audio::buffer::confirmBLEPacketSent();
    if (part + 1 == rf::audio_packet::part_count(packet.frame_size, rf::audio_packet::BLE_PAYLOAD_CAPACITY)) break;
  }
  return packets;
}
static void overwrite_during_allocation() {
  fake::allocation_hook = nullptr;
  for (unsigned i = 0; i < 120; ++i) publish(Bytes(7680, 0xab), 7680, AUDIO_CODEC_NONE);
}
static void publication_regressions() {
  // Full ring: producer begins frame 101 while frame 1 is still readable history.
  for (bool wifi : {false, true}) {
    audio::buffer::restart(); publish(Bytes(1920, 0), 1920, AUDIO_CODEC_NONE); one_frame(wifi);
    for (unsigned i = 1; i <= 100; ++i) publish(Bytes(1920, static_cast<uint8_t>(i)), 1920, AUDIO_CODEC_NONE);
    auto *writing = audio::buffer::getWritePointer(1920, 1920, AUDIO_CODEC_NONE, 67, 87);
    assert(writing); std::memset(writing, 0xa5, 16);
    assert(audio::buffer::getNumber() == 100);
    verify(one_frame(wifi), Bytes(1920, 1), 1920, AUDIO_CODEC_NONE, wifi, 1);
    std::memset(writing, 101, 1920); audio::buffer::commitWrite();
    verify(one_frame(wifi), Bytes(1920, 2), 1920, AUDIO_CODEC_NONE, wifi, 2);
  }
  // Overwrite every history slot between WiFi fragment allocations.
  audio::buffer::restart(); publish(Bytes(7680, 33), 7680, AUDIO_CODEC_NONE);
  fake::allocation_hook = overwrite_during_allocation;
  verify(one_frame(true), Bytes(7680, 33), 7680, AUDIO_CODEC_NONE, true, 0);
  verify(one_frame(true), Bytes(7680, 0xab), 7680, AUDIO_CODEC_NONE, true, 120);
  // Failed WiFi allocation must retry the same complete snapshot after ring overwrite.
  audio::buffer::restart(); publish(Bytes(7680, 41), 7680, AUDIO_CODEC_NONE);
  fake::allocation_call = 0; fake::fail_at = 4; assert(one_frame(true).empty());
  fake::fail_at = 0; overwrite_during_allocation();
  verify(one_frame(true), Bytes(7680, 41), 7680, AUDIO_CODEC_NONE, true, 0);
  // Restart invalidates a producer write already in progress, without touching its storage.
  audio::buffer::restart();
  auto *writing = audio::buffer::getWritePointer(480, 480, AUDIO_CODEC_NONE, 67, 87);
  std::memset(writing, 3, 16); audio::buffer::restart();
  std::memset(writing + 16, 4, 464); audio::buffer::commitWrite();
  assert(one_frame(true).empty() && one_frame(false).empty());
  publish(Bytes(480, 5), 480, AUDIO_CODEC_NONE);
  verify(one_frame(true), Bytes(480, 5), 480, AUDIO_CODEC_NONE, true, 0);
  // Real host threads exercise publication/read locks with partially copied maximum frames.
  for (bool wifi : {false, true}) {
    audio::buffer::restart();
    std::atomic<bool> finished{false};
    std::thread producer([&] {
      for (uint32_t n = 0; n < 2000; ++n) {
        auto *destination = audio::buffer::getWritePointer(12288, 7680, AUDIO_CODEC_ALAC, 67, 87);
        std::memset(destination, static_cast<uint8_t>(n), 6144);
        std::this_thread::yield();
        std::memset(destination + 6144, static_cast<uint8_t>(n), 6144);
        audio::buffer::commitWrite();
      }
      finished = true;
    });
    unsigned received = 0;
    while (true) {
      auto frame = one_frame(wifi);
      if (frame.empty()) { if (finished) break; std::this_thread::yield(); continue; }
      rf::audio_packet::Fragment first;
      assert(rf::audio_packet::decode(frame[0].data(), frame[0].size(), wifi, first));
      verify(frame, Bytes(12288, static_cast<uint8_t>(first.number)), 7680, AUDIO_CODEC_ALAC, wifi, first.number);
      ++received;
    }
    producer.join(); assert(received > 0);
  }
}
static void fixture(std::ofstream &file, AudioRate rate, AudioBit bits, AudioChannel channels,
                     AudioCodec codec, uint16_t size, bool wifi) {
  audio::buffer::restart();
  const uint16_t pcm = static_cast<uint16_t>(static_cast<uint32_t>(rate) * bits * channels / 8 / 200);
  const Bytes source = payload(size);
  publish(source, pcm, codec);
  const Packets packets = take(wifi);
  verify(packets, source, pcm, codec, wifi, 0);
  write<uint8_t>(file, wifi ? 1 : 0); write<uint32_t>(file, rate);
  write<uint8_t>(file, bits); write<uint8_t>(file, channels); write<uint8_t>(file, codec);
  write<uint16_t>(file, size); write<uint16_t>(file, pcm); write<uint32_t>(file, 0);
  write<uint8_t>(file, static_cast<uint8_t>(packets.size()));
  for (const Bytes &packet : packets) {
    write<uint16_t>(file, static_cast<uint16_t>(packet.size()));
    file.write(reinterpret_cast<const char *>(packet.data()), static_cast<std::streamsize>(packet.size()));
  }
}
int main(int argc, char **argv) {
  gain_and_meter();
  assert(argc == 2);
  audio::buffer::setup();
  publication_regressions();
  audio::buffer::restart();
  ble_test::run();
  assert(!audio::buffer::getWritePointer(0, 480, AUDIO_CODEC_NONE, 0, 0));
  assert(!audio::buffer::getWritePointer(12289, 480, AUDIO_CODEC_ALAC, 0, 0));
  netbuf *empty[rf::audio_packet::MAX_WIFI_PARTS] = {};
  assert(audio::buffer::getWiFiPacketFront(empty) == 0);
  CompactAudioPacket ble = {};
  assert(!audio::buffer::getBLEPacket(ble));

  // Every supported transport length, independently byte-check both send paths.
  for (uint16_t size = 1; size <= 12288; ++size) for (bool wifi : {false, true}) {
    audio::buffer::restart();
    const Bytes source = payload(size);
    publish(source, 3840, AUDIO_CODEC_ALAC);
    verify(take(wifi), source, 3840, AUDIO_CODEC_ALAC, wifi, 0);
    assert(take(wifi).empty());
  }
  // Fail each network allocation in a six-part frame. Nothing leaks or advances.
  for (unsigned failure = 1; failure <= 12; ++failure) {
    audio::buffer::restart();
    const Bytes source = payload(7680);
    publish(source, 7680, AUDIO_CODEC_NONE);
    fake::allocation_call = 0; fake::fail_at = failure;
    netbuf *buffers[rf::audio_packet::MAX_WIFI_PARTS] = {};
    assert(audio::buffer::getWiFiPacketFront(buffers) == 0 && fake::live_buffers == 0);
    for (auto *buffer : buffers) assert(buffer == nullptr);
    fake::fail_at = 0;
    verify(take(true), source, 7680, AUDIO_CODEC_NONE, true, 0);
  }
  // First sequence 0xffffffff, then 0: both protocols must preserve progression.
  for (bool wifi : {false, true}) {
    audio::buffer::restart(); data_number = UINT32_MAX;
    const Bytes source = payload(960);
    publish(source, 960, AUDIO_CODEC_NONE);
    verify(take(wifi), source, 960, AUDIO_CODEC_NONE, wifi, UINT32_MAX);
    publish(source, 960, AUDIO_CODEC_NONE);
    verify(take(wifi), source, 960, AUDIO_CODEC_NONE, wifi, 0);
    publish(source, 960, AUDIO_CODEC_NONE);
    verify(take(wifi), source, 960, AUDIO_CODEC_NONE, wifi, 1);
  }
  // BLE owns a complete snapshot until every fragment is confirmed, even after overwrite.
  audio::buffer::restart(); publish(payload(1920), 1920, AUDIO_CODEC_NONE);
  assert(audio::buffer::getBLEPacket(ble));
  for (unsigned i = 0; i < 101; ++i) publish(Bytes(1920, 99), 1920, AUDIO_CODEC_NONE);
  CompactAudioPacket retry = {}; assert(audio::buffer::getBLEPacket(retry));
  assert(std::memcmp(&ble, &retry, 496) == 0);
  verify(one_frame(false), payload(1920), 1920, AUDIO_CODEC_NONE, false, 0);
  verify(one_frame(false), Bytes(1920, 99), 1920, AUDIO_CODEC_NONE, false, 101);
  audio::buffer::restart(); publish(payload(480), 480, AUDIO_CODEC_NONE); take(true);
  for (unsigned i = 0; i < 101; ++i) publish(payload(480), 480, AUDIO_CODEC_NONE);
  verify(take(true), payload(480), 480, AUDIO_CODEC_NONE, true, 101);
  assert(audio::meter::peak_to_level(0, 32) == 0);
  assert(audio::meter::peak_to_level(32768, 16) == 100);
  assert(audio::meter::peak_to_level(1UL << 31, 32) == 100);
  assert(audio::meter::peak_to_level(32768 / 10, 16) == 67);

  std::ofstream file(argv[1], std::ios::binary);
  assert(file); file.write("RFA2", 4);
  for (auto rate : {AUDIO_RATE_48000, AUDIO_RATE_96000, AUDIO_RATE_192000})
    for (auto bits : {AUDIO_BIT_16, AUDIO_BIT_24, AUDIO_BIT_32})
      for (auto channels : {AUDIO_CHANNEL_SINGLE, AUDIO_CHANNEL_STEREO})
        for (bool wifi : {false, true}) {
          const uint16_t size = static_cast<uint16_t>(static_cast<uint32_t>(rate) * bits * channels / 8 / 200);
          fixture(file, rate, bits, channels, AUDIO_CODEC_NONE, size, wifi);
        }
  for (uint16_t size : std::initializer_list<uint16_t>{1, 2, 80, 256, 483, 484, 485, 486, 487, 968, 969, 970,
                       1467, 1468, 1469, 1470, 1471, 2938, 2939, 2940, 2941, 4096, 8192, 12288})
    for (bool wifi : {false, true}) fixture(file, AUDIO_RATE_96000, AUDIO_BIT_32, AUDIO_CHANNEL_STEREO, AUDIO_CODEC_ALAC, size, wifi);
  for (uint16_t size : std::initializer_list<uint16_t>{1, 80, 256, 1275}) for (bool wifi : {false, true})
    fixture(file, AUDIO_RATE_48000, AUDIO_BIT_16, AUDIO_CHANNEL_STEREO, AUDIO_CODEC_OPUS, size, wifi);
  assert(file.good());
}
