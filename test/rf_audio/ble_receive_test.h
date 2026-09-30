#pragma once
// The receive case is extracted verbatim from production rf.cpp by run.py.
// Reject wrong buffer lengths/offsets, partial-chain reads and missing rearming.
namespace ble_test {
  constexpr int pdPASS = 1;
  constexpr int BLE_L2CAP_EVENT_COC_DATA_RECEIVED = 1;
  struct Device {};
  struct Channel {};
  struct os_mbuf { std::vector<uint8_t> bytes; os_mbuf *next = nullptr; uint16_t packet_length = 0; bool incoming = true; };
  struct Event { int type; struct { os_mbuf *sdu_rx; uint16_t conn_handle; Channel *chan; } receive; };
  struct Receive { Device *device = nullptr; uint16_t handle = 0, size = 0; uint8_t data[BLE_RECEIVE_DATA_MAX] = {}; };
  using bleReceive = Receive;
  using BleReceive = Receive;
  inline Device peer;
  inline Channel channel;
  inline void *bleReceiveQueue = &channel;
  inline unsigned bleReceiveQueueDrops = 0, bleReceiveQueuePeak = 0, bleReceiveQueueStatsMux = 0;
  inline unsigned freed = 0, rearmed = 0, queued = 0;
  inline bool full = false;
  inline std::vector<uint8_t> expected;
  inline int os_mbuf_copydata(os_mbuf *packet, int offset, int length, void *destination) {
    assert(offset == 0 && length == packet->packet_length && length <= BLE_RECEIVE_DATA_MAX);
    auto *bytes = static_cast<uint8_t *>(destination); int copied = 0;
    for (auto *part = packet; part; part = part->next) {
      assert(copied + part->bytes.size() <= static_cast<size_t>(length));
      std::memcpy(bytes + copied, part->bytes.data(), part->bytes.size());
      copied += static_cast<int>(part->bytes.size());
    }
    return copied == length ? 0 : 1;
  }
  inline void os_mbuf_free_chain(os_mbuf *packet) {
    while (packet) { auto *next = packet->next; assert(packet->incoming); ++freed; delete packet; packet = next; }
  }
  inline os_mbuf *os_msys_get_pkthdr(int length, int user_header) {
    assert(length == BLE_RECEIVE_DATA_MAX && user_header == 0);
    auto *packet = new os_mbuf; packet->incoming = false; return packet;
  }
  inline int ble_l2cap_recv_ready(Channel *chan, os_mbuf *packet) {
    assert(chan == &channel && packet && !packet->incoming); ++rearmed; delete packet; return 0;
  }
  inline int xQueueSend(void *queue, const Receive *receive, unsigned wait) {
    assert(queue == bleReceiveQueue && wait == 0 && receive->handle == 7);
    assert(receive->size == expected.size() && std::memcmp(receive->data, expected.data(), expected.size()) == 0);
    if (full) return 0;
    ++queued; return pdPASS;
  }
  inline uint32_t uxQueueMessagesWaiting(void *queue) { assert(queue == bleReceiveQueue); return queued; }
#define OS_MBUF_PKTLEN(packet) ((packet)->packet_length)
#define portENTER_CRITICAL(lock) (++*(lock))
#define portEXIT_CRITICAL(lock) (--*(lock))
  inline void handle(Event *event, Device *device) {
    int rc; (void)device;
    switch (event->type) {
#include "ble_receive_case.h"
    default: assert(false);
    }
  }
  inline void run() {
    for (uint16_t size : std::initializer_list<uint16_t>{75, 496, 512, 513}) for (bool queue_full : {false, true}) {
      expected.resize(size);
      for (size_t i = 0; i < size; ++i) expected[i] = static_cast<uint8_t>(i * 17 + 9);
      auto *first = new os_mbuf; auto *second = new os_mbuf;
      first->bytes.assign(expected.begin(), expected.begin() + 13);
      second->bytes.assign(expected.begin() + 13, expected.end());
      first->next = second; first->packet_length = size;
      Event event = {BLE_L2CAP_EVENT_COC_DATA_RECEIVED, {first, 7, &channel}};
      freed = rearmed = queued = bleReceiveQueueDrops = bleReceiveQueuePeak = 0; full = queue_full;
      handle(&event, &peer);
      assert(freed == 2 && rearmed == 1 && queued == (size <= 512 && !queue_full ? 1U : 0U));
      assert(bleReceiveQueueStatsMux == 0);
    }
    // Truncated chain: free every link, skip the queue and keep CoC receiving.
    auto *bad = new os_mbuf; bad->bytes.resize(10); bad->packet_length = 496;
    Event event = {BLE_L2CAP_EVENT_COC_DATA_RECEIVED, {bad, 7, &channel}};
    freed = rearmed = queued = 0; full = false; handle(&event, &peer);
    assert(freed == 1 && rearmed == 1 && queued == 0);
    event.receive.sdu_rx = nullptr; freed = rearmed = queued = 0; handle(&event, &peer);
    assert(freed == 0 && rearmed == 1 && queued == 0);
  }
#undef OS_MBUF_PKTLEN
#undef portENTER_CRITICAL
#undef portEXIT_CRITICAL
}
