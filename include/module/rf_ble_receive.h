#pragma once

// 在 NimBLE 头文件之后包含；所有方法（init/stop 除外）只在主机事件队列调用。
// init 在主机启动前执行，stop 在 nimble_port_stop 成功后、deinit 前执行。
template<unsigned Capacity>
class BleReceiveRecovery
{
  ble_npl_callout retry = {};
  uint16_t handles[Capacity] = {};
  bool initialized = false;

  static void retryEvent(ble_npl_event *event)
  {
    auto *self = static_cast<BleReceiveRecovery *>(ble_npl_event_get_arg(event));
    self->service();
  }
  void service()
  {
    bool pending = false;
    for (auto &handle : handles)
    {
      if (handle == BLE_HS_CONN_HANDLE_NONE) continue;
      const int rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
      if (rc == 0 || rc == BLE_HS_EALREADY || rc == BLE_HS_ENOTCONN)
        handle = BLE_HS_CONN_HANDLE_NONE;
      else
      {
        pending = true;
        LOGGER_WARN("BLE receive recovery disconnect failed: handle=%u rc=%d", handle, rc);
      }
    }
    if (pending)
      ble_npl_callout_reset(&retry, ble_npl_time_ms_to_ticks32(RF_LINK_RETRY_PERIOD_MS));
  }

public:
  bool init()
  {
    for (auto &handle : handles) handle = BLE_HS_CONN_HANDLE_NONE;
    const int rc = ble_npl_callout_init(&retry, nimble_port_get_dflt_eventq(), retryEvent, this);
    if (rc != 0)
    {
      LOGGER_WARN("BLE receive recovery timer init failed: rc=%d", rc);
      return false;
    }
    initialized = true;
    return true;
  }
  void stop()
  {
    if (initialized)
    {
      ble_npl_callout_stop(&retry);
      ble_npl_callout_deinit(&retry);
    }
    for (auto &handle : handles) handle = BLE_HS_CONN_HANDLE_NONE;
    initialized = false;
  }
  // GAP 建立/断开都取消旧请求，防止连接句柄复用后终止新连接。
  void cancel(uint16_t value)
  {
    for (auto &handle : handles)
      if (handle == value) handle = BLE_HS_CONN_HANDLE_NONE;
  }
  void request(uint16_t value)
  {
    if (!initialized || value == BLE_HS_CONN_HANDLE_NONE) return;
    for (auto &handle : handles)
      if (handle == value) { service(); return; }
    for (auto &handle : handles)
      if (handle == BLE_HS_CONN_HANDLE_NONE)
      {
        handle = value;
        service();
        return;
      }
  }
};

static int ble_prepare_receive(ble_l2cap_chan *chan)
{
  os_mbuf *buffer = os_msys_get_pkthdr(BLE_RECEIVE_DATA_MAX, 0);
  if (buffer == nullptr) return BLE_HS_ENOMEM;
  const int rc = ble_l2cap_recv_ready(chan, buffer);
  // 固定的 IDF 5.5 NimBLE：EBUSY/EINVAL 尚未接管；ENOENT 已登记到通道。
  // 已登记缓冲由通道关闭释放，不能在此重复释放。
  if (rc == BLE_HS_EBUSY || rc == BLE_HS_EINVAL) os_mbuf_free_chain(buffer);
  // EBUSY 表示通道已有接收缓冲，可继续接收，不必关闭正常连接。
  return rc == BLE_HS_EBUSY ? 0 : rc;
}
