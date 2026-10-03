#pragma once
// Compile the production receive helper and extracted callback cases; fake only NimBLE/RTOS.
namespace ble_test {
  constexpr int pdPASS = 1;
  constexpr int BLE_L2CAP_EVENT_COC_DATA_RECEIVED = 1, BLE_L2CAP_EVENT_COC_ACCEPT = 2;
  constexpr int BLE_HS_ENOMEM = 6, BLE_HS_EBUSY = 15, BLE_HS_EINVAL = 3, BLE_HS_ENOENT = 5;
  constexpr int BLE_HS_EALREADY = 2, BLE_HS_ENOTCONN = 7, BLE_ERR_REM_USER_CONN_TERM = 19;
  constexpr uint16_t BLE_HS_CONN_HANDLE_NONE = UINT16_MAX;
  struct Device {};
  struct Channel {};
  using ble_l2cap_chan = Channel;
  struct os_mbuf { std::vector<uint8_t> bytes; os_mbuf *next = nullptr; uint16_t packet_length = 0; bool incoming = true; };
  struct Event {
    int type;
    struct { os_mbuf *sdu_rx; uint16_t conn_handle; Channel *chan; } receive;
    struct { Channel *chan; } accept = {};
  };
  struct Receive { Device *device = nullptr; uint16_t handle = 0, size = 0; uint8_t data[BLE_RECEIVE_DATA_MAX] = {}; };
  using bleReceive = Receive;
  using BleReceive = Receive;
  inline Device peer;
  inline Channel channel;
  inline void *bleReceiveQueue = &channel;
  inline unsigned bleReceiveQueueDrops = 0, bleReceiveQueuePeak = 0, bleReceiveQueueStatsMux = 0;
  inline unsigned freed = 0, rearmed = 0, queued = 0, freed_new = 0, live_new = 0, terminations = 0;
  inline bool full = false, allocation_failure = false;
  inline int ready_error = 0, terminate_error = 0, timer_init_error = 0;
  inline std::vector<os_mbuf *> owned;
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
    while (packet) {
      auto *next = packet->next;
      if (packet->incoming) ++freed;
      else { assert(live_new); --live_new; ++freed_new; }
      delete packet; packet = next;
    }
  }
  inline os_mbuf *os_msys_get_pkthdr(int length, int user_header) {
    assert(length == BLE_RECEIVE_DATA_MAX && user_header == 0);
    if (allocation_failure) return nullptr;
    auto *packet = new os_mbuf; packet->incoming = false; ++live_new; return packet;
  }
  inline int ble_l2cap_recv_ready(Channel *chan, os_mbuf *packet) {
    assert(chan == &channel && packet && !packet->incoming);
    if (ready_error == BLE_HS_EBUSY || ready_error == BLE_HS_EINVAL) return ready_error;
    if (ready_error == BLE_HS_ENOENT) { owned.push_back(packet); return ready_error; }
    assert(ready_error == 0); ++rearmed;
    --live_new; delete packet; return 0; // Host owns a successfully registered buffer.
  }
  inline int ble_gap_terminate(uint16_t handle, int reason) {
    assert(handle < 10 && reason == BLE_ERR_REM_USER_CONN_TERM); ++terminations;
    if (!terminate_error) { for (auto *buffer : owned) os_mbuf_free_chain(buffer); owned.clear(); }
    return terminate_error;
  }
  struct ble_npl_event { void *arg; };
  struct ble_npl_callout { ble_npl_event event{}; void (*callback)(ble_npl_event *) = nullptr; bool initialized = false, active = false; };
  inline ble_npl_callout *timer = nullptr;
  inline void *ble_npl_event_get_arg(ble_npl_event *event) { return event->arg; }
  inline void *nimble_port_get_dflt_eventq() { return &channel; }
  inline int ble_npl_callout_init(ble_npl_callout *value, void *queue, void (*callback)(ble_npl_event *), void *arg) {
    assert(!value->initialized && queue == &channel);
    if (timer_init_error) return timer_init_error;
    *value = {{arg}, callback, true, false}; timer = value; return 0;
  }
  inline unsigned ble_npl_time_ms_to_ticks32(unsigned ms) { return ms; }
  inline int ble_npl_callout_reset(ble_npl_callout *value, unsigned ticks) {
    assert(value->initialized && ticks == RF_LINK_RETRY_PERIOD_MS); value->active = true; return 0;
  }
  inline void ble_npl_callout_stop(ble_npl_callout *value) { assert(value->initialized); value->active = false; }
  inline void ble_npl_callout_deinit(ble_npl_callout *value) { assert(value->initialized && !value->active); value->initialized = false; }
  inline void fire_retry() { assert(timer->active); timer->active = false; timer->callback(&timer->event); }
  inline int xQueueSend(void *queue, const Receive *receive, unsigned wait) {
    assert(queue == bleReceiveQueue && wait == 0 && receive->handle == 7);
    assert(receive->size == expected.size() && std::memcmp(receive->data, expected.data(), expected.size()) == 0);
    if (full) return 0;
    ++queued; return pdPASS;
  }
  inline uint32_t uxQueueMessagesWaiting(void *queue) { assert(queue == bleReceiveQueue); return queued; }
#include "module/rf_ble_receive.h"
  inline BleReceiveRecovery<4> bleReceiveRecovery;
#define OS_MBUF_PKTLEN(packet) ((packet)->packet_length)
#define portENTER_CRITICAL(lock) (++*(lock))
#define portEXIT_CRITICAL(lock) (--*(lock))
  inline int handle(Event *event, Device *device) {
    int rc; (void)device;
    switch (event->type) {
#include "ble_receive_case.h"
    default: assert(false);
    }
    return 0;
  }
  inline void run() {
    timer_init_error = BLE_HS_ENOMEM; assert(!bleReceiveRecovery.init()); bleReceiveRecovery.stop();
    timer_init_error = 0; assert(bleReceiveRecovery.init());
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
      assert(bleReceiveQueueStatsMux == 0 && live_new == 0);
    }
    auto *bad = new os_mbuf; bad->bytes.resize(10); bad->packet_length = 496;
    Event event = {BLE_L2CAP_EVENT_COC_DATA_RECEIVED, {bad, 7, &channel}};
    freed = rearmed = queued = 0; full = false; handle(&event, &peer);
    assert(freed == 1 && rearmed == 1 && queued == 0);
    event.receive.sdu_rx = nullptr; freed = rearmed = queued = 0; handle(&event, &peer);
    assert(freed == 0 && rearmed == 1 && queued == 0);
    // Accept must reject when no receive buffer can be armed.
    Event accept = {BLE_L2CAP_EVENT_COC_ACCEPT, {}, {&channel}};
    allocation_failure = true; assert(handle(&accept, &peer) == BLE_HS_ENOMEM);
    allocation_failure = false;
    ready_error = BLE_HS_EBUSY; freed_new = 0;
    assert(handle(&accept, &peer) == 0 && live_new == 0 && freed_new == 1);
    ready_error = BLE_HS_EINVAL;
    assert(handle(&accept, &peer) == BLE_HS_EINVAL && live_new == 0 && freed_new == 2);
    // Allocation failure during data reception must request GAP recovery.
    ready_error = 0; allocation_failure = true; terminations = 0;
    handle(&event, &peer); assert(terminations == 1 && live_new == 0);
    allocation_failure = false;
    // ENOENT has transferred ownership. Cleanup is performed only by the host on disconnect.
    ready_error = BLE_HS_ENOENT; terminate_error = BLE_HS_ENOMEM;
    handle(&event, &peer); assert(live_new == 1 && timer->active);
    const auto before_retry = terminations;
    fire_retry(); assert(terminations == before_retry + 1 && live_new == 1 && timer->active);
    terminate_error = 0; fire_retry(); assert(live_new == 0 && !timer->active);
    ready_error = 0;
    // Retry three pending peers; cancel before a handle is reused by a fresh connection.
    terminate_error = BLE_HS_ENOMEM;
    bleReceiveRecovery.request(2); bleReceiveRecovery.request(3); bleReceiveRecovery.request(4);
    bleReceiveRecovery.cancel(3);
    const auto before_cancel = terminations;
    terminate_error = 0; fire_retry(); assert(terminations == before_cancel + 2 && !timer->active);
    terminate_error = BLE_HS_EALREADY; bleReceiveRecovery.request(2); assert(!timer->active);
    terminate_error = BLE_HS_ENOTCONN; bleReceiveRecovery.request(2); assert(!timer->active);
    terminate_error = BLE_HS_ENOMEM; bleReceiveRecovery.request(2); assert(timer->active);
    bleReceiveRecovery.stop(); assert(!timer->active && !timer->initialized);
    for (unsigned i = 0; i < 30; ++i) { bleReceiveRecovery.init(); bleReceiveRecovery.stop(); }
    terminate_error = 0;
  }
#undef OS_MBUF_PKTLEN
#undef portENTER_CRITICAL
#undef portEXIT_CRITICAL
}
