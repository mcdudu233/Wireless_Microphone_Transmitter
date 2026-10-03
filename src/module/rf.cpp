#include "logger.h"
#include "config.h"
#include "module/rf.h"
#include "module/led.h"
#include "module/power.h"
#include "module/audio/encoder.h"
#include "module/audio/buffer.h"
#include <atomic>

/*****************************
          WIFI协议
*****************************/
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "lwip/err.h"
#include "lwip/api.h"

// ESP-IDF 5.5的闭源WiFi库通过此内部函数取得任务栈大小，默认3584B；
// 链接器--wrap仅替换该查询结果，不改变驱动实现和任务优先级/绑核。
extern "C" uint32_t __wrap_config_get_wifi_task_stack_size()
{
  return WIFI_DRIVER_TASK_STACK;
}

static bool wifiIsOpen = false;
static bool wifiIsClosing = false;
static bool netifInitialized = false;
static bool eventLoopInitialized = false;
static bool wifiDriverInitialized = false;
static bool wifiDriverStarted = false;
static bool wifiEventHandlerRegistered = false;
static bool wifiIPHandlerRegistered = false;
static uint32_t wifiRetryTime = 0;
static uint32_t wifiIP;
static uint32_t wifiGatewayIP;
static esp_netif_t *wifiNetIF = nullptr;
static esp_event_handler_instance_t wifiHandleInstance1;
static esp_event_handler_instance_t wifiHandleInstance2;
static bool socketIsOpen = false;
static netconn *socketSendInstance = NULL;
static netconn *socketReceiveInstance = NULL;
static ip_addr_t socketDestination;
static volatile bool codecInfoPending = true;

enum class WifiLinkState : uint8_t
{
  OFF,
  STARTING,
  CONNECTING,
  WAITING_RETRY,
  OPENING_SOCKET,
  CONNECTED,
  STOPPING,
};

static portMUX_TYPE wifiStateMux = portMUX_INITIALIZER_UNLOCKED;
static WifiLinkState wifiLinkState = WifiLinkState::OFF;
static bool wifiSocketClosePending = false;
static uint32_t wifiReconnectAt = 0;
static bool rfRecoveryPending = false;
static RFMode rfRecoveryMode = RF_MODE_BLE;
static uint32_t rfRecoveryAt = 0;
static rf::LinkWatch wifiReceiverWatch;
static rf::LinkWatch bleReceiverWatch;
static portMUX_TYPE receiverWatchMux = portMUX_INITIALIZER_UNLOCKED;
static std::atomic<bool> wifiPeerRecoveryRequested{false}; // 电源任务也读取连接状态
static std::atomic<uint16_t> wifiReconnectBaseMs{RF_LINK_RETRY_PERIOD_MS};
static bool wifiInactiveUpdatePending = false; // RF 任务拥有；收包只标记，驱动调用留在服务阶段
static std::atomic<bool> shutdownRequested{false};
static std::atomic<bool> shutdownAcknowledged{false};

static void wifi_apply_inactive_time()
{
  const uint32_t seconds = (uint32_t(config::status.rf.timing.disconnectMs) + 999U) / 1000U;
  const esp_err_t err = esp_wifi_set_inactive_time(WIFI_IF_STA, seconds < 3U ? 3U : seconds);
  if (err != ESP_OK)
    LOGGER_WARN("WiFi STA inactive-time setup failed: %s", esp_err_to_name(err));
  wifiInactiveUpdatePending = false;
}

static void rf_receiver_watch_start(bool wifi)
{
  portENTER_CRITICAL(&receiverWatchMux);
  rf::link_watch_start(wifi ? wifiReceiverWatch : bleReceiverWatch, millis());
  portEXIT_CRITICAL(&receiverWatchMux);
}

static void rf_receiver_watch_stop(bool wifi)
{
  portENTER_CRITICAL(&receiverWatchMux);
  rf::link_watch_stop(wifi ? wifiReceiverWatch : bleReceiverWatch);
  portEXIT_CRITICAL(&receiverWatchMux);
}

static rf::LinkWatch rf_receiver_watch_snapshot(bool wifi)
{
  portENTER_CRITICAL(&receiverWatchMux);
  const rf::LinkWatch watch = wifi ? wifiReceiverWatch : bleReceiverWatch;
  portEXIT_CRITICAL(&receiverWatchMux);
  return watch;
}

static void rf_note_receiver_packet(bool wifi)
{
  portENTER_CRITICAL(&receiverWatchMux);
  rf::link_watch_receive(wifi ? wifiReceiverWatch : bleReceiverWatch, millis());
  portEXIT_CRITICAL(&receiverWatchMux);
  if (wifi && wifiPeerRecoveryRequested)
  {
    wifiPeerRecoveryRequested = false;
    led::setRadioPhase(led::LinkPhase::CONNECTED);
  }
}

#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
struct RfDebugSnapshot
{
  bool ready;
  bool ble_mode;
  AudioTxBufferDebugStats buffer;
  uint32_t sent_parts;
  uint32_t sent_payload;
  uint32_t send_fail;
  uint32_t max_batch_us;
  int32_t rssi;
  uint32_t ble_parts;
  uint32_t ble_payload;
  uint32_t ble_fail;
  bool ble_busy;
  uint32_t ble_busy_ms;
  uint32_t ble_retry_ms;
  uint32_t ble_recoveries;
};

static portMUX_TYPE rf_debug_mux = portMUX_INITIALIZER_UNLOCKED;
static RfDebugSnapshot rf_debug_snapshot = {};

void rf::debug_log_snapshot()
{
  RfDebugSnapshot snapshot = {};
  portENTER_CRITICAL(&rf_debug_mux);
  if (rf_debug_snapshot.ready)
  {
    snapshot = rf_debug_snapshot;
    rf_debug_snapshot.ready = false;
  }
  portEXIT_CRITICAL(&rf_debug_mux);
  if (snapshot.ready)
  {
    if (snapshot.ble_mode)
    {
      LOGGER_INFO("Audio TX BLE parts=%lu payload=%lu send_fail=%lu busy=%d busy_ms=%lu retry_ms=%lu recoveries=%lu",
                  static_cast<unsigned long>(snapshot.ble_parts),
                  static_cast<unsigned long>(snapshot.ble_payload),
                  static_cast<unsigned long>(snapshot.ble_fail), snapshot.ble_busy,
                  static_cast<unsigned long>(snapshot.ble_busy_ms),
                  static_cast<unsigned long>(snapshot.ble_retry_ms),
                  static_cast<unsigned long>(snapshot.ble_recoveries));
    }
    else
    {
      LOGGER_INFO("Audio TX WiFi frames=%lu skipped=%lu backlog_max=%lu parts=%lu payload=%lu sent_parts=%lu sent_payload=%lu send_fail=%lu alloc_fail=%lu max_batch_us=%lu rssi=%ld",
                  static_cast<unsigned long>(snapshot.buffer.frames),
                  static_cast<unsigned long>(snapshot.buffer.skipped_frames),
                  static_cast<unsigned long>(snapshot.buffer.max_backlog),
                  static_cast<unsigned long>(snapshot.buffer.parts),
                  static_cast<unsigned long>(snapshot.buffer.payload_bytes),
                  static_cast<unsigned long>(snapshot.sent_parts),
                  static_cast<unsigned long>(snapshot.sent_payload),
                  static_cast<unsigned long>(snapshot.send_fail),
                  static_cast<unsigned long>(snapshot.buffer.allocation_errors),
                  static_cast<unsigned long>(snapshot.max_batch_us), static_cast<long>(snapshot.rssi));
    }
  }
}
#endif

static bool wifi_is_connected()
{
  bool connected;
  portENTER_CRITICAL(&wifiStateMux);
  connected = wifiIsOpen && !wifiIsClosing && wifiLinkState == WifiLinkState::CONNECTED;
  portEXIT_CRITICAL(&wifiStateMux);
  return connected;
}

static uint32_t wifi_retry_delay(uint32_t retry)
{
  uint32_t delay = wifiReconnectBaseMs.load();
  uint32_t shifts = retry > 0 ? retry - 1 : 0;
  while (shifts-- > 0 && delay < WIFI_RECONNECT_MAX_DELAY)
  {
    delay *= 2;
    if (delay > WIFI_RECONNECT_MAX_DELAY)
    {
      delay = WIFI_RECONNECT_MAX_DELAY;
    }
  }
  return delay;
}

static uint32_t wifi_schedule_reconnect()
{
  uint32_t delay = 0;
  portENTER_CRITICAL(&wifiStateMux);
  if (wifiIsOpen && !wifiIsClosing)
  {
    if (wifiRetryTime < UINT32_MAX)
    {
      wifiRetryTime++;
    }
    delay = wifi_retry_delay(wifiRetryTime);
    wifiSocketClosePending = true;
    wifiReconnectAt = millis() + delay;
    wifiLinkState = WifiLinkState::WAITING_RETRY;
  }
  portEXIT_CRITICAL(&wifiStateMux);
  return delay;
}

// 发送数据 需要 netbuf_new
static bool wifi_send(netbuf *buf)
{
  if (buf == NULL || socketSendInstance == NULL)
  {
    if (buf != NULL) netbuf_delete(buf);
    return false;
  }
  err_t err = netconn_sendto(socketSendInstance, buf, &socketDestination, WIFI_NO_PORT);
  if (err != ERR_OK)
  {
    netbuf_delete(buf);
    return false;
  }
  // 释放
  netbuf_delete(buf);
  return true;
}

// 读取数据 需要 netbuf_delete
static bool wifi_receive(netbuf **buf)
{
  if (buf == NULL || socketReceiveInstance == NULL) return false;
  err_t err = netconn_recv(socketReceiveInstance, buf);
  if (err == ERR_WOULDBLOCK)
  {
    return false;
  }
  else if (err != ERR_OK)
  {
    LOGGER_WARN("WiFi Socket receive failed: %d", err);
    return false;
  }
  // 只有接收器 AP 的网关地址可以确认存活，忽略其他来源的裸 IP 包。
  if ((*buf)->addr.u_addr.ip4.addr != wifiGatewayIP)
  {
    netbuf_delete(*buf);
    *buf = NULL;
    return false;
  }
  return true;
}

static bool wifi_socket_close()
{
  const bool hadSocket = socketIsOpen || socketSendInstance != NULL || socketReceiveInstance != NULL;
  socketIsOpen = false;
  if (socketSendInstance != NULL)
  {
    netconn_delete(socketSendInstance);
    socketSendInstance = NULL;
  }
  if (socketReceiveInstance != NULL)
  {
    netconn_delete(socketReceiveInstance);
    socketReceiveInstance = NULL;
  }
  if (hadSocket)
  {
    LOGGER_INFO("WiFi Socket is shutdown.");
  }
  return true;
}

static bool wifi_socket_open(uint32_t localIP, uint32_t destIP)
{
  if (socketIsOpen || socketSendInstance != NULL || socketReceiveInstance != NULL)
  {
    wifi_socket_close();
  }

  // 创建
  socketSendInstance = netconn_new_with_proto_and_callback(NETCONN_RAW, WIFI_IP_PROTOCOL, NULL);
  if (socketSendInstance == NULL)
  {
    LOGGER_WARN("WiFi Socket unable to create!");
    return false;
  }
  socketReceiveInstance = netconn_new_with_proto_and_callback(NETCONN_RAW, WIFI_IP_PROTOCOL, NULL);
  if (socketReceiveInstance == NULL)
  {
    netconn_delete(socketSendInstance);
    socketSendInstance = NULL;
    LOGGER_WARN("WiFi Socket unable to create!");
    return false;
  }

  // 绑定到指定地址
  ip_addr_t local_ip = {};
  local_ip.u_addr.ip4.addr = localIP;
  err_t err = netconn_bind(socketSendInstance, &local_ip, WIFI_NO_PORT);
  if (err != ERR_OK)
  {
    netconn_delete(socketSendInstance);
    socketSendInstance = NULL;
    netconn_delete(socketReceiveInstance);
    socketReceiveInstance = NULL;
    LOGGER_WARN("WiFi Socket netconn bind failed: %d", err);
    return false;
  }
  err = netconn_bind(socketReceiveInstance, IP_ADDR_ANY, WIFI_NO_PORT);
  if (err != ERR_OK)
  {
    netconn_delete(socketSendInstance);
    socketSendInstance = NULL;
    netconn_delete(socketReceiveInstance);
    socketReceiveInstance = NULL;
    LOGGER_WARN("WiFi Socket netconn bind failed: %d", err);
    return false;
  }
  // 远程地址
  socketDestination.u_addr.ip4.addr = destIP;

  // 设置非阻塞模式
  netconn_set_nonblocking(socketReceiveInstance, true);

  socketIsOpen = true;
  LOGGER_INFO("WiFi Socket is started.");
  return true;
}

// WiFi事件回调只更新状态，socket生命周期和退避重连统一由RF任务处理，
// 避免事件任务与音频发送同时删除netconn导致use-after-free。
static void wifi_service()
{
  bool closeSocket = false;
  bool reconnect = false;
  bool openSocket = false;
  uint32_t localIP = 0;
  uint32_t gatewayIP = 0;
  const uint32_t now = millis();

  portENTER_CRITICAL(&wifiStateMux);
  if (wifiSocketClosePending)
  {
    wifiSocketClosePending = false;
    closeSocket = true;
  }
  if (wifiIsOpen && !wifiIsClosing)
  {
    if (wifiLinkState == WifiLinkState::WAITING_RETRY &&
        static_cast<int32_t>(now - wifiReconnectAt) >= 0)
    {
      wifiLinkState = WifiLinkState::CONNECTING;
      reconnect = true;
    }
    else if (wifiLinkState == WifiLinkState::OPENING_SOCKET &&
             static_cast<int32_t>(now - wifiReconnectAt) >= 0)
    {
      // 预先延后下次尝试，防止socket创建失败时每1ms重试。
      wifiReconnectAt = now + WIFI_SOCKET_RETRY_DELAY;
      localIP = wifiIP;
      gatewayIP = wifiGatewayIP;
      openSocket = true;
    }
  }
  portEXIT_CRITICAL(&wifiStateMux);

  if (closeSocket)
  {
    wifi_socket_close();
  }

  if (reconnect)
  {
    const esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK)
    {
      const uint32_t delay = wifi_schedule_reconnect();
      LOGGER_WARN("WiFi reconnect request failed: %s; retry in %lums.",
                  esp_err_to_name(err), static_cast<unsigned long>(delay));
    }
  }

  if (openSocket)
  {
    const bool opened = wifi_socket_open(localIP, gatewayIP);
    portENTER_CRITICAL(&wifiStateMux);
    if (wifiIsOpen && !wifiIsClosing && wifiLinkState == WifiLinkState::OPENING_SOCKET)
    {
      if (opened)
      {
        wifiRetryTime = 0;
        wifiLinkState = WifiLinkState::CONNECTED;
      }
      else
      {
        wifiReconnectAt = millis() + WIFI_SOCKET_RETRY_DELAY;
      }
    }
    portEXIT_CRITICAL(&wifiStateMux);
    if (opened)
    {
      codecInfoPending = true;
      led::setRadioPhase(wifiPeerRecoveryRequested ? led::LinkPhase::CONNECTING : led::LinkPhase::CONNECTED);
      LOGGER_INFO("WiFi link is ready for local IP %d.%d.%d.%d, gateway IP %d.%d.%d.%d.",
                  ((uint8_t *)&localIP)[0], ((uint8_t *)&localIP)[1],
                  ((uint8_t *)&localIP)[2], ((uint8_t *)&localIP)[3],
                  ((uint8_t *)&gatewayIP)[0], ((uint8_t *)&gatewayIP)[1],
                  ((uint8_t *)&gatewayIP)[2], ((uint8_t *)&gatewayIP)[3]);
    }
  }
}

static void wifi_close();
static bool ble_open();

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
  if (event_base == WIFI_EVENT)
  {
    switch (event_id)
    {
    // STA 启动事件
    case WIFI_EVENT_STA_START:
    {
      portENTER_CRITICAL(&wifiStateMux);
      if (wifiIsOpen && !wifiIsClosing)
      {
        wifiRetryTime = 0;
        wifiReconnectAt = millis();
        wifiLinkState = WifiLinkState::WAITING_RETRY;
      }
      portEXIT_CRITICAL(&wifiStateMux);
      LOGGER_INFO("WiFi is ready to connect.");
      break;
    }

    // STA 连接成功事件
    case WIFI_EVENT_STA_CONNECTED:
    {
      LOGGER_INFO("WiFi is associated with AP, waiting for IP.");
      break;
    }

    // STA 断开连接事件
    case WIFI_EVENT_STA_DISCONNECTED:
    {
      // 关闭流程中忽略事件，其余断链统一进入退避重连。
      bool shouldReconnect = false;
      portENTER_CRITICAL(&wifiStateMux);
      shouldReconnect = wifiIsOpen && !wifiIsClosing;
      portEXIT_CRITICAL(&wifiStateMux);
      if (shouldReconnect)
      {
        const wifi_event_sta_disconnected_t *disconnected =
            static_cast<const wifi_event_sta_disconnected_t *>(event_data);
        const uint32_t delay = wifi_schedule_reconnect();
        led::setRadioPhase(led::LinkPhase::CONNECTING);
        LOGGER_WARN("WiFi disconnected from AP: reason=%u; reconnect in %lums.",
                    disconnected != nullptr ? static_cast<unsigned int>(disconnected->reason) : 0,
                    static_cast<unsigned long>(delay));
      }
      break;
    }

    default:
    {
      break;
    }
    }
  }
  else if (event_base == IP_EVENT)
  {
    switch (event_id)
    {
    // STA 获得 IP 地址事件
    case IP_EVENT_STA_GOT_IP:
    {
      ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
      portENTER_CRITICAL(&wifiStateMux);
      if (wifiIsOpen && !wifiIsClosing)
      {
        wifiIP = event->ip_info.ip.addr;
        wifiGatewayIP = event->ip_info.gw.addr;
        wifiRetryTime = 0;
        wifiSocketClosePending = true;
        wifiReconnectAt = millis();
        wifiLinkState = WifiLinkState::OPENING_SOCKET;
      }
      portEXIT_CRITICAL(&wifiStateMux);
      LOGGER_INFO("WiFi got IP:" IPSTR, IP2STR(&event->ip_info.ip));
      break;
    }

    // STA 丢失 IP 地址事件
    case IP_EVENT_STA_LOST_IP:
    {
      bool active = false;
      portENTER_CRITICAL(&wifiStateMux);
      if (wifiIsOpen && !wifiIsClosing)
      {
        wifiSocketClosePending = true;
        wifiLinkState = WifiLinkState::CONNECTING;
        active = true;
      }
      portEXIT_CRITICAL(&wifiStateMux);
      if (active)
        led::setRadioPhase(led::LinkPhase::CONNECTING);
      LOGGER_INFO("WiFi lost IP.");
      break;
    }

    default:
    {
      break;
    }
    }
  }
}

static void wifi_close()
{
  rf_receiver_watch_stop(true);
  wifiPeerRecoveryRequested = false;
  bool hadResources;
  portENTER_CRITICAL(&wifiStateMux);
  hadResources = wifiIsOpen || wifiDriverInitialized || wifiNetIF != nullptr;
  wifiIsClosing = true;
  wifiIsOpen = false;
  wifiLinkState = WifiLinkState::STOPPING;
  wifiSocketClosePending = false;
  portEXIT_CRITICAL(&wifiStateMux);

  wifi_socket_close();

  // 先注销事件回调再停止WiFi，避免回调在清理期间重建连接状态。
  esp_err_t err;
  if (wifiEventHandlerRegistered)
  {
    err = esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifiHandleInstance1);
    if (err != ESP_OK)
    {
      LOGGER_WARN("WiFi esp_event_handler_instance_unregister failed! Reason=%s", esp_err_to_name(err));
    }
    wifiEventHandlerRegistered = false;
  }
  if (wifiIPHandlerRegistered)
  {
    err = esp_event_handler_instance_unregister(IP_EVENT, ESP_EVENT_ANY_ID, wifiHandleInstance2);
    if (err != ESP_OK)
    {
      LOGGER_WARN("WiFi esp_event_handler_instance_unregister failed! Reason=%s", esp_err_to_name(err));
    }
    wifiIPHandlerRegistered = false;
  }

  // 逐步释放并容忍个别步骤出错，保证局部协议栈能独立恢复。
  if (wifiDriverStarted)
  {
    err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED)
    {
      LOGGER_WARN("WiFi esp_wifi_stop failed! Reason=%s", esp_err_to_name(err));
    }
    wifiDriverStarted = false;
  }
  if (wifiDriverInitialized)
  {
    err = esp_wifi_deinit();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT)
    {
      LOGGER_WARN("WiFi esp_wifi_deinit failed! Reason=%s", esp_err_to_name(err));
    }
    wifiDriverInitialized = false;
  }
  if (wifiNetIF != nullptr)
  {
    // 与 create_default_wifi_sta 配对，清掉默认回调和 WiFi 驱动对象。
    esp_netif_destroy_default_wifi(wifiNetIF);
    wifiNetIF = nullptr;
  }

  portENTER_CRITICAL(&wifiStateMux);
  wifiRetryTime = 0;
  wifiIP = 0;
  wifiGatewayIP = 0;
  wifiReconnectAt = 0;
  wifiLinkState = WifiLinkState::OFF;
  wifiIsClosing = false;
  portEXIT_CRITICAL(&wifiStateMux);
  if (hadResources)
  {
    LOGGER_INFO("WiFi is shutdown.");
  }
}

static bool wifi_open(const char *ssid, const char *password, RFMode mode)
{
  if (wifiIsOpen)
  {
    wifi_close();
  }

  esp_err_t err;
  // 创建网络接口
  if (!netifInitialized)
  {
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
      LOGGER_ERROR("WiFi esp_netif_init failed! Reason=%s", esp_err_to_name(err));
      return false;
    }
    netifInitialized = true;
  }
  if (!eventLoopInitialized)
  {
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
    {
      LOGGER_ERROR("WiFi esp_event_loop_create_default failed! Reason=%s", esp_err_to_name(err));
      return false;
    }
    eventLoopInitialized = true;
  }
  wifiNetIF = esp_netif_create_default_wifi_sta();
  if (wifiNetIF == nullptr)
  {
    LOGGER_ERROR("WiFi network interface creation failed!");
    return false;
  }

  // 初始化 WiFi
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
  LOGGER_INFO("WiFi init memory: internal=%u largest=%u dma=%u dma_largest=%u.",
              static_cast<unsigned int>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
              static_cast<unsigned int>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
              static_cast<unsigned int>(heap_caps_get_free_size(MALLOC_CAP_DMA)),
              static_cast<unsigned int>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA)));
#endif
  static wifi_init_config_t wifi_init_config = WIFI_INIT_CONFIG_DEFAULT();
  err = esp_wifi_init(&wifi_init_config);
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_wifi_init failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  wifiDriverInitialized = true;

  // 注册事件
  err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &wifiHandleInstance1);
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_event_handler_instance_register failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  wifiEventHandlerRegistered = true;
  err = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, &wifiHandleInstance2);
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_event_handler_instance_register failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  wifiIPHandlerRegistered = true;

  // 启动 WiFi STA
  static wifi_config_t wifi_config;
  memset(&wifi_config, 0, sizeof(wifi_config));
  strlcpy((char *)wifi_config.sta.ssid, ssid, sizeof(wifi_config.sta.ssid));
  strlcpy((char *)wifi_config.sta.password, password, sizeof(wifi_config.sta.password));
  wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
  err = esp_wifi_set_mode(WIFI_MODE_STA);
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_wifi_set_mode failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_wifi_set_config failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  const uint8_t protocols = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N |
                            (rf_mode_uses_lr(mode) ? WIFI_PROTOCOL_LR : 0);
  err = esp_wifi_set_protocol(WIFI_IF_STA, protocols);
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_wifi_set_protocol failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  portENTER_CRITICAL(&wifiStateMux);
  wifiIsOpen = true;
  wifiIsClosing = false;
  wifiRetryTime = 0;
  wifiLinkState = WifiLinkState::STARTING;
  portEXIT_CRITICAL(&wifiStateMux);
  err = esp_wifi_start();
  if (err != ESP_OK)
  {
    LOGGER_ERROR("WiFi esp_wifi_start failed! Reason=%s", esp_err_to_name(err));
    wifi_close();
    return false;
  }
  wifiDriverStarted = true;
  wifi_apply_inactive_time();

  // 禁用STA省电模式: 默认的省电模式会让AP缓存数据按DTIM周期突发下发,
  // 接收端40ms的缓冲无法吸收这种抖动, 导致音频"一段一段"断续
  err = esp_wifi_set_ps(WIFI_PS_NONE);
  if (err != ESP_OK)
  {
    LOGGER_WARN("WiFi esp_wifi_set_ps failed! Reason=%s", esp_err_to_name(err));
  }

  LOGGER_INFO("WiFi stack is started; connection will recover in background.");
  rf_receiver_watch_start(true);
  return true;
}
/****************************/

/*****************************
          BLE协议
*****************************/
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "store/config/ble_store_config.h"
// IDF的ble_store_config.h未声明init函数,官方示例同样是手动前置声明(注意保持C链接)
extern "C" void ble_store_config_init(void);

static bool bleIsOpen = false;
static bool bleIsClosing = false;
static bool bleIsAdvertising = false;
static std::atomic<bool> bleSynced{false};
static std::atomic<bool> bleAdvertisingPending{false};
static uint32_t bleAdvertisingRetryAt = 0; // 仅由 RF 任务读写
static uint16_t bleConnectionHandle = BLE_HS_CONN_HANDLE_NONE;
static ble_l2cap_chan *bleChannel = NULL;
static std::atomic<uint16_t> blePeerMtu{0};
// CoC发送状态由RF任务和NimBLE主机任务共同访问，必须同步，避免丢失UNSTALLED唤醒。
static portMUX_TYPE bleTxStateMux = portMUX_INITIALIZER_UNLOCKED;
static bool bleChannelBusy = false; // 通道上暂挂着未发完的SDU,等COC_TX_UNSTALLED
static uint32_t bleChannelBusySince = 0;
static bool bleRecoveryPending = false;
static uint32_t bleRecoveryCount = 0;

struct BleTxStateSnapshot
{
  bool busy;
  bool recovery_pending;
  uint32_t busy_since;
  uint32_t recovery_count;
};

static void ble_tx_begin_send()
{
  const uint32_t now = millis();
  portENTER_CRITICAL(&bleTxStateMux);
  if (!bleChannelBusy)
  {
    bleChannelBusySince = now;
  }
  // 在ble_l2cap_send之前置位。若UNSTALLED在调用期间到达，回调清零后不会被覆盖。
  bleChannelBusy = true;
  portEXIT_CRITICAL(&bleTxStateMux);
}

static void ble_tx_clear_busy()
{
  portENTER_CRITICAL(&bleTxStateMux);
  bleChannelBusy = false;
  bleChannelBusySince = 0;
  portEXIT_CRITICAL(&bleTxStateMux);
}

static void ble_tx_reset_transport_state()
{
  portENTER_CRITICAL(&bleTxStateMux);
  bleChannelBusy = false;
  bleChannelBusySince = 0;
  bleRecoveryPending = false;
  portEXIT_CRITICAL(&bleTxStateMux);
}

static BleTxStateSnapshot ble_tx_get_state()
{
  BleTxStateSnapshot snapshot = {};
  portENTER_CRITICAL(&bleTxStateMux);
  snapshot.busy = bleChannelBusy;
  snapshot.recovery_pending = bleRecoveryPending;
  snapshot.busy_since = bleChannelBusySince;
  snapshot.recovery_count = bleRecoveryCount;
  portEXIT_CRITICAL(&bleTxStateMux);
  return snapshot;
}

static bool ble_tx_begin_recovery(uint32_t &recoveryCount)
{
  bool started = false;
  portENTER_CRITICAL(&bleTxStateMux);
  if (!bleRecoveryPending)
  {
    bleRecoveryPending = true;
    bleRecoveryCount++;
    recoveryCount = bleRecoveryCount;
    started = true;
  }
  portEXIT_CRITICAL(&bleTxStateMux);
  return started;
}

static void ble_tx_cancel_recovery()
{
  portENTER_CRITICAL(&bleTxStateMux);
  bleRecoveryPending = false;
  portEXIT_CRITICAL(&bleTxStateMux);
}
// 蓝牙接收队列，避免在 NimBLE 回调和 RF 任务之间共享 STL 容器。
struct BleReceive
{
  uint16_t handle;
  uint16_t size;
  uint8_t data[BLE_RECEIVE_DATA_MAX];
};
static QueueHandle_t bleReceiveQueue;

static void ble_start_advertising();
static void ble_stop_advertising();

#include "module/rf_ble_receive.h"
static BleReceiveRecovery<CONFIG_BT_NIMBLE_MAX_CONNECTIONS> bleReceiveRecovery;

static int ble_l2cap_handler(struct ble_l2cap_event *event, void *arg)
{
  int rc;
  switch (event->type)
  {
  // 连接事件
  case BLE_L2CAP_EVENT_COC_CONNECTED:
  {
    if (event->connect.status == 0)
    {
      ble_l2cap_chan_info chan_info;
      rc = ble_l2cap_get_chan_info(event->connect.chan, &chan_info);
      if (rc != 0)
      {
        LOGGER_WARN("Failed to get L2CAP channel info: %d", rc);
        break;
      }
      if (chan_info.psm == BLE_L2CAP_PSM)
      {
        bleChannel = event->connect.chan;
        blePeerMtu = chan_info.peer_coc_mtu;
        rf_receiver_watch_start(false);
        ble_tx_reset_transport_state();
        if (!bleIsClosing && bleIsOpen)
          led::setRadioState(RF_MODE_BLE, led::LinkPhase::CONNECTED);
        // 记录协商结果(吞吐诊断:对端COC MTU应为4096,即信用=9)
        LOGGER_INFO("BLE channel connected, our_mtu: %d, peer_mtu: %d, our_mps: %d, peer_mps: %d",
                    chan_info.our_coc_mtu, chan_info.peer_coc_mtu,
                    chan_info.our_l2cap_mtu, chan_info.peer_l2cap_mtu);
      }
    }
    else
    {
      LOGGER_WARN("BLE L2CAP COC error: %d", event->connect.status);
      bleReceiveRecovery.request(event->connect.conn_handle);
    }
    break;
  }

  // 断开连接事件
  case BLE_L2CAP_EVENT_COC_DISCONNECTED:
  {
    // 通道可能已被释放，不再从旧指针读取信息；只清理当前通道。
    if (bleChannel == event->disconnect.chan)
    {
      bleChannel = NULL;
      rf_receiver_watch_stop(false);
      ble_tx_reset_transport_state();
      if (!bleIsClosing && bleIsOpen)
        led::setRadioState(RF_MODE_BLE, bleConnectionHandle == BLE_HS_CONN_HANDLE_NONE
                                           ? led::LinkPhase::WAITING : led::LinkPhase::CONNECTING);
      LOGGER_INFO("BLE channel disconnected.");
      if (!bleIsClosing && bleIsOpen && bleConnectionHandle != BLE_HS_CONN_HANDLE_NONE)
        bleReceiveRecovery.request(bleConnectionHandle);
    }
    break;
  }

  // 暂挂SDU续发完成事件(信用回充后栈自动发完挂起的数据)
  case BLE_L2CAP_EVENT_COC_TX_UNSTALLED:
  {
    ble_tx_clear_busy();
    if (event->tx_unstalled.status != 0)
    {
      LOGGER_WARN("BLE tx unstalled with error: %d", event->tx_unstalled.status);
    }
    break;
  }

  // 接收连接事件
  case BLE_L2CAP_EVENT_COC_ACCEPT:
  {
    const int ready = ble_prepare_receive(event->accept.chan);
    if (ready != 0) LOGGER_WARN("BLE L2CAP accept rejected: rc=%d", ready);
    return ready; // 缺少接收缓冲时拒绝 CoC，不能接受后永久耗尽信用。
  }

  // 接收到数据事件
  case BLE_L2CAP_EVENT_COC_DATA_RECEIVED:
  {
    if (event->receive.sdu_rx != NULL)
    {
      // 放进接收队列
      const uint16_t size = OS_MBUF_PKTLEN(event->receive.sdu_rx);
      BleReceive receive = {.handle = event->receive.conn_handle, .size = size};
      if (size > sizeof(receive.data))
      {
        LOGGER_WARN("BLE packet is too large: %u", size);
      }
      else if (os_mbuf_copydata(event->receive.sdu_rx, 0, size, receive.data) != 0)
      {
        LOGGER_WARN("BLE packet chain is incomplete: %u", size);
      }
      else if (xQueueSend(bleReceiveQueue, &receive, 0) != pdPASS)
      {
        LOGGER_WARN("BLE receive queue is full.");
      }
      os_mbuf_free_chain(event->receive.sdu_rx);
    }

    // 无法重新接收时释放 GAP，由原有配对流程重新建立完整 CoC。
    rc = ble_prepare_receive(event->receive.chan);
    if (rc != 0)
    {
      LOGGER_WARN("BLE L2CAP receive cannot rearm: rc=%d", rc);
      bleReceiveRecovery.request(event->receive.conn_handle);
    }
    break;
  }

  default:
  {
    break;
  }
  }
  return 0;
}

static int ble_gap_handler(struct ble_gap_event *event, void *arg)
{
  int rc;
  switch (event->type)
  {
  // 连接事件
  case BLE_GAP_EVENT_CONNECT:
  {
    // 无论连接成功还是失败，控制器都已结束本轮广播。
    bleIsAdvertising = false;
    if (event->connect.status == 0)
    {
      bleReceiveRecovery.cancel(event->connect.conn_handle);
      // 设置蓝牙控制器包长提升性能
      rc = ble_hs_hci_util_set_data_len(event->connect.conn_handle, BLE_PACKET_LENGTH, BLE_PACKET_TIME);
      if (rc != 0)
      {
        LOGGER_WARN("BLE set packet length failed; rc = %d", rc);
      }

      // 连接成功
      bleConnectionHandle = event->connect.conn_handle;
      if (!bleIsClosing && bleIsOpen)
        led::setRadioState(RF_MODE_BLE, led::LinkPhase::CONNECTING);
      // L2CAP 服务在本次协议栈启动时注册，重连时继续使用。
      ble_stop_advertising();
      // 记录实际连接间隔(吞吐诊断:7.5ms间隔应显示conn_itvl=6)
      ble_gap_conn_desc conn_desc;
      if (ble_gap_conn_find(event->connect.conn_handle, &conn_desc) == 0)
      {
        LOGGER_INFO("BLE connected, conn_handle: %d, conn_itvl: %d x1.25ms, supervision_timeout: %d x10ms",
                    event->connect.conn_handle, conn_desc.conn_itvl, conn_desc.supervision_timeout);
      }
      else
      {
        LOGGER_INFO("BLE connected, conn_handle: %d", event->connect.conn_handle);
      }
    }
    else
    {
      // 连接失败
      bleAdvertisingPending = true;
      LOGGER_WARN("BLE connected failed! status %d", event->connect.status);
    }
    break;
  }

  // 断开连接事件
  case BLE_GAP_EVENT_DISCONNECT:
  {
    bleReceiveRecovery.cancel(event->disconnect.conn.conn_handle);
    if (bleConnectionHandle != event->disconnect.conn.conn_handle)
      break;
    bleConnectionHandle = BLE_HS_CONN_HANDLE_NONE;
    // 清理L2CAP通道
    bleChannel = NULL;
    rf_receiver_watch_stop(false);
    ble_tx_reset_transport_state();
    if (!bleIsClosing && bleIsOpen)
    {
      led::setRadioState(RF_MODE_BLE, led::LinkPhase::CONNECTING);
      bleAdvertisingPending = true;
    }
    LOGGER_INFO("BLE disconnected. reason=%d", event->disconnect.reason);
    break;
  }

  // 连接参数更新事件
  case BLE_GAP_EVENT_CONN_UPDATE:
  {
    ble_gap_conn_desc desc;
    rc = ble_gap_conn_find(event->conn_update.conn_handle, &desc);
    if (rc != 0)
    {
      LOGGER_WARN("BLE connection updated, but ble_gap_conn_find desc failed!");
    }
    LOGGER_INFO("BLE connection updated; status=%d handle=%d conn_itvl=%d conn_latency=%d supervision_timeout=%d encrypted=%d authenticated=%d bonded=%d",
                event->conn_update.status, desc.conn_handle,
                desc.conn_itvl, desc.conn_latency, desc.supervision_timeout,
                desc.sec_state.encrypted, desc.sec_state.authenticated, desc.sec_state.bonded);
    break;
  }

  case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
  {
    LOGGER_INFO("BLE phy updated; status=%d handle=%d tx_phy=%d rx_phy=%d (1=1M 2=2M)",
                event->phy_updated.status, event->phy_updated.conn_handle,
                event->phy_updated.tx_phy, event->phy_updated.rx_phy);
    if (event->phy_updated.status != 0 || event->phy_updated.tx_phy != 2 ||
        event->phy_updated.rx_phy != 2)
    {
      LOGGER_WARN("BLE 2M PHY is not active; lossless PCM bandwidth is insufficient on 1M.");
    }
    break;
  }

  case BLE_GAP_EVENT_DATA_LEN_CHG:
  {
    LOGGER_INFO("BLE data length updated; handle=%d tx_octets=%d tx_time=%dus rx_octets=%d rx_time=%dus",
                event->data_len_chg.conn_handle, event->data_len_chg.max_tx_octets,
                event->data_len_chg.max_tx_time, event->data_len_chg.max_rx_octets,
                event->data_len_chg.max_rx_time);
    break;
  }

  // 蓝牙广告停止事件
  case BLE_GAP_EVENT_ADV_COMPLETE:
  {
    bleIsAdvertising = false;
    // 主动关闭协议栈或已建立 GAP 连接时不能重启广告。
    if (!bleIsClosing && bleIsOpen && bleConnectionHandle == BLE_HS_CONN_HANDLE_NONE)
    {
      bleAdvertisingPending = true;
    }
    break;
  }

  default:
  {
    break;
  }
  }
  return 0;
}

// 重置
static void ble_on_reset(int reason)
{
  LOGGER_WARN("BLE reset, reason: %d", reason);
  bleIsAdvertising = false;
  bleSynced = false;
  bleAdvertisingPending = true;
  bleConnectionHandle = BLE_HS_CONN_HANDLE_NONE;
  bleChannel = NULL;
  rf_receiver_watch_stop(false);
  ble_tx_reset_transport_state();
  if (!bleIsClosing && bleIsOpen)
    led::setRadioState(RF_MODE_BLE, led::LinkPhase::CONNECTING);
  // NimBLE会自行重新同步并调用ble_on_sync，保留打开状态以完成局部恢复。
}

// NimBLE 协议栈加载完成
static void ble_on_sync(void)
{
  int rc;

  // 设置设备名称
  rc = ble_svc_gap_device_name_set(BLE_NAME);
  if (rc != 0)
  {
    LOGGER_WARN("BLE set device name failed! reason=%d", rc);
    return;
  }

  // 默认仅偏好2M PHY，接收端发起更新时不得继续保留1M。
  rc = ble_gap_set_prefered_default_le_phy(BLE_GAP_LE_PHY_2M_MASK,
                                           BLE_GAP_LE_PHY_2M_MASK);
  if (rc != 0)
  {
    LOGGER_WARN("BLE set default phy failed! rc=%d", rc);
  }

  bleSynced = true;
  // 开始广告
  // 由 RF 任务在另一个事件上下文启动，失败时仍能重试。
  bleAdvertisingPending = true;
}

void ble_host_task(void *param)
{
  LOGGER_INFO("BLE Host Task Started.");
  /* This function will return only when nimble_port_stop() is executed */
  nimble_port_run();
  nimble_port_freertos_deinit();
}

static void ble_stop_advertising()
{
  bleAdvertisingPending = false;
  if (bleIsAdvertising)
  {
    ble_gap_adv_stop();
    bleIsAdvertising = false;
  }
}

static void ble_start_advertising()
{
  if (!bleIsOpen || bleIsClosing || !bleSynced)
    return;
  if (!bleIsAdvertising && bleConnectionHandle == BLE_HS_CONN_HANDLE_NONE)
  {
    struct ble_gap_adv_params adv_params;
    struct ble_hs_adv_fields fields;
    const char *name;
    int rc;

    /**
     *  Set the advertisement data included in our advertisements:
     *     o Flags (indicates advertisement type and other general info).
     *     o Advertising tx power.
     *     o Device name.
     *     o 16-bit service UUIDs (alert notifications).
     */
    memset(&fields, 0, sizeof(fields));
    // 配置设备名称
    name = ble_svc_gap_device_name();
    fields.name = (uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;
    // 配置发射功率
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    // 配置标志:
    // o Discoverability in forthcoming advertisement (general)
    // o BLE-only (BR/EDR unsupported).
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0)
    {
      LOGGER_WARN("BLE error setting advertisement data! rc=%d", rc);
      return;
    }

    // 开始广告
    memset(&adv_params, 0, sizeof(adv_params));
    // adv_params.itvl_min = 0x00A0;
    // adv_params.itvl_max = 0x00B0;
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &adv_params, ble_gap_handler, NULL);
    if (rc != 0)
    {
      LOGGER_WARN("BLE error enabling advertisement! rc=%d", rc);
      return;
    }

    bleIsAdvertising = true;
    bleAdvertisingPending = false;
    led::setRadioState(RF_MODE_BLE, led::LinkPhase::WAITING);
  }
}

// 主机同步/断连回调只请求广告；暂时失败不能永久停在蓝色待连接状态。
static void ble_service_advertising()
{
  if (!bleIsOpen || bleIsClosing || !bleSynced ||
      bleConnectionHandle != BLE_HS_CONN_HANDLE_NONE || !bleAdvertisingPending)
    return;
  const uint32_t now = millis();
  if (static_cast<int32_t>(now - bleAdvertisingRetryAt) < 0)
    return;
  bleAdvertisingRetryAt = now + RF_LINK_RETRY_PERIOD_MS;
  ble_start_advertising();
}

static bool ble_close()
{
  bleIsClosing = true;
  if (bleIsOpen)
  {
    int rc;
    // 停止广告
    ble_stop_advertising();

    // 停止NimBLE主机任务
    rc = nimble_port_stop();
    if (rc != 0)
    {
      LOGGER_WARN("NimBLE stop failed: %d", rc);
      bleIsClosing = false;
      return false;
    }
    // 反初始化NimBLE
    bleReceiveRecovery.stop();
    rc = nimble_port_deinit();
    if (rc != 0)
    {
      LOGGER_WARN("NimBLE deinit failed: %d", rc);
      bleIsClosing = false;
      return false;
    }

    // 清理全局状态
    bleIsAdvertising = false;
    bleSynced = false;
    bleAdvertisingPending = false;
    bleConnectionHandle = BLE_HS_CONN_HANDLE_NONE;
    bleChannel = NULL;
    blePeerMtu = 0;
    xQueueReset(bleReceiveQueue);
    rf_receiver_watch_stop(false);
    ble_tx_reset_transport_state();
    bleIsOpen = false;
  }
  bleIsClosing = false;
  LOGGER_INFO("BLE is close.");
  return true;
}

static bool ble_open()
{
  led::setRadioState(RF_MODE_BLE, led::LinkPhase::CONNECTING);
  if (bleIsOpen)
  {
    if (!ble_close())
      return false;
  }

  // 初始化 NimBLE
  esp_err_t ret = nimble_port_init();
  if (ret != ESP_OK)
  {
    LOGGER_WARN("BLE port init failed: %d", ret);
    return false;
  }

  // 初始化键值存储回调:否则协议栈启动时"Failed to persist local IRK"告警
  // (本机不使用加密/绑定,仅注册RAM存储让IRK写入成功)
  ble_store_config_init();
  if (!bleReceiveRecovery.init())
  {
    nimble_port_deinit();
    return false;
  }

  // 初始化配置
  ble_hs_cfg.reset_cb = ble_on_reset;
  ble_hs_cfg.sync_cb = ble_on_sync;

  // 每次初始化只注册一次；GAP 重连不重复占用唯一的 CoC 服务槽位。
  const int rc = ble_l2cap_create_server(BLE_L2CAP_PSM, BLE_L2CAP_MTU, ble_l2cap_handler, NULL);
  if (rc != 0)
  {
    LOGGER_WARN("BLE failed to create config L2CAP server: %d", rc);
    bleReceiveRecovery.stop();
    nimble_port_deinit();
    return false;
  }
  bleSynced = false;
  bleIsAdvertising = false;
  bleAdvertisingPending = false;
  bleAdvertisingRetryAt = millis();
  // 主机任务可能在 init 返回前就调用 sync_cb，先发布完整的打开状态。
  bleIsOpen = true;
  // 启动 NimBLE 主机任务
  nimble_port_freertos_init(ble_host_task);

  LOGGER_INFO("BLE is started.");
  return true;
}

// 发送数据
bool ble_send(const uint8_t *data, uint16_t len)
{
  if (!bleIsOpen || !bleChannel)
  {
    LOGGER_WARN("BLE channel not ready.");
    return false;
  }

  if (len > BLE_L2CAP_MTU || len > blePeerMtu.load())
  {
    LOGGER_WARN("BLE data too large for L2CAP MTU.");
    return false;
  }

  os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
  if (!om)
  {
    LOGGER_WARN("BLE failed to allocate mbuf.");
    return false;
  }

  // 先标记忙再调用NimBLE，防止UNSTALLED恰好在返回ESTALLED之前到达而丢失唤醒。
  ble_tx_begin_send();
  int rc = ble_l2cap_send(bleChannel, om);
  if (rc == 0 || rc == BLE_HS_ESTALLED)
  {
    // 0=已全部发出;ESTALLED=栈已接管SDU(挂在通道上等对端信用,回充后自动续发),
    // 两种情况下mbuf均归栈所有,不得释放,均视为发送成功
    if (rc == 0)
    {
      ble_tx_clear_busy();
    }
    return true;
  }
  if (rc == BLE_HS_EBUSY)
  {
    // EBUSY不保证后续产生UNSTALLED事件，不能永久置忙；释放并在下一调度周期重试。
    ble_tx_clear_busy();
    os_mbuf_free_chain(om);
    return false;
  }
  if (rc == BLE_HS_EBADDATA)
  {
    ble_tx_clear_busy();
    os_mbuf_free_chain(om);
    LOGGER_WARN("BLE rejected invalid L2CAP data: len=%u", len);
    return false;
  }
  // 其余错误(如ENOMEM)路径中栈已自行释放SDU,不得重复释放
  ble_tx_clear_busy();
  LOGGER_WARN("BLE failed to send data: %d", rc);
  return false;
}

static void ble_recover_stalled_audio(const char *reason, uint32_t elapsed)
{
  uint32_t recoveryCount = 0;
  if (!ble_tx_begin_recovery(recoveryCount))
  {
    return;
  }

  const uint16_t handle = bleConnectionHandle;
  LOGGER_WARN("BLE audio transport stalled (%s %lums), reconnecting; recovery=%lu",
              reason, static_cast<unsigned long>(elapsed), static_cast<unsigned long>(recoveryCount));
  if (handle == BLE_HS_CONN_HANDLE_NONE)
  {
    ble_tx_cancel_recovery();
    return;
  }

  const int rc = ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
  if (rc != 0 && rc != BLE_HS_EALREADY)
  {
    LOGGER_WARN("BLE audio recovery disconnect failed: rc=%d", rc);
    ble_tx_cancel_recovery();
  }
}
/****************************/

// 打开指定射频模式(模式切换与切换失败回退共用)
static bool rf_open_mode(RFMode mode)
{
  if (mode == RF_MODE_BLE)
  {
    return ble_open();
  }
  if (rf_mode_uses_wifi(mode))
  {
    return wifi_open(config::status.rf.ssid, config::status.rf.password, mode);
  }
  return false;
}

static void rf_schedule_stack_recovery(RFMode mode)
{
  rfRecoveryMode = mode;
  rfRecoveryAt = millis() + RF_STACK_RECOVERY_DELAY;
  rfRecoveryPending = true;
  LOGGER_WARN("RF mode %u will retry local stack recovery in %ums.",
              static_cast<unsigned int>(mode), RF_STACK_RECOVERY_DELAY);
}

// 建链超时或协议栈启动失败都回到共同的 BLE 配对状态。
static void rf_start_pairing()
{
  audio::encoder::off();
  config::status.audio.start = false;
  audio::buffer::restart();
  led::setRadioState(RF_MODE_BLE, led::LinkPhase::CONNECTING);
  wifi_close();
  xQueueReset(bleReceiveQueue);
  config::status.rf.mode = RF_MODE_BLE;
  config::status.rf.ssid[0] = '\0';
  config::status.rf.password[0] = '\0';
  rf_receiver_watch_stop(true);
  codecInfoPending = true;
  rfRecoveryPending = false;
  if (!ble_open())
  {
    LOGGER_ERROR("BLE pairing restart failed; retrying local stack recovery.");
    rf_schedule_stack_recovery(RF_MODE_BLE);
  }
}

static void rf_return_to_pairing()
{
  const rf::LinkWatch watch = rf_receiver_watch_snapshot(true);
  LOGGER_WARN("Receiver not reachable for %lums; returning to BLE pairing.",
              static_cast<unsigned long>(millis() - watch.lastReceiveMs));
  rf_start_pairing();
}

// 解析数据包
static bool rf_receive_packet(const uint8_t *data, size_t len, bool wifi)
{
  if (data == nullptr || len < sizeof(PacketType))
  {
    return false;
  }
  Packet *packet = (Packet *)data;
  // 关机期间只收确认，避免迟到的配置命令切换无线协议或重启编码器。
  if (shutdownRequested.load() && packet->type != PACKET_TYPE_SERVER_SHUTDOWN_ACK &&
      packet->type != PACKET_TYPE_SERVER_ACK)
    return false;
  switch (packet->type)
  {
  case PACKET_TYPE_SERVER_SHUTDOWN_ACK:
  {
    if (len != sizeof(PacketType) || !shutdownRequested.load())
      return false;
    shutdownAcknowledged.store(true);
    break;
  }
  // 服务器响应ACK
  case PACKET_TYPE_SERVER_ACK:
  {
    if (len != sizeof(PacketType))
    {
      return false;
    }
    if (wifi ? wifi_is_connected() : (bleIsOpen && bleChannel != nullptr))
      rf_note_receiver_packet(wifi);
    break;
  }

  case PACKET_TYPE_SERVER_DEVELOPER:
  {
    DeveloperSettings settings{};
    if (!developer_decode_control(data, len, settings) || !config::apply_developer(settings)) return false;
    DeveloperAckPacket ack{};
    ack.fingerprint = developer_fingerprint(settings);
    if (!wifi) ble_send(reinterpret_cast<const uint8_t *>(&ack), sizeof(ack));
    else
    {
      netbuf *buf = netbuf_new();
      if (buf)
      {
        void *payload = netbuf_alloc(buf, sizeof(ack));
        if (payload) { memcpy(payload, &ack, sizeof(ack)); wifi_send(buf); }
        else netbuf_delete(buf);
      }
    }
    break;
  }

  // 配置设备
  case PACKET_TYPE_SERVER_CONTROL_RF:
  {
    constexpr size_t previous_rf_size = PACKET_SERVER_CONTROL_RF_SIZE - sizeof(RFLinkSettings);
    if ((len != PACKET_SERVER_CONTROL_RF_SIZE && len != previous_rf_size) ||
        (len == PACKET_SERVER_CONTROL_RF_SIZE && !rf_link_settings_valid(packet->packet.serverControlRF.timing)) ||
        memchr(packet->packet.serverControlRF.ssid, '\0', sizeof(RFText)) == nullptr ||
        memchr(packet->packet.serverControlRF.password, '\0', sizeof(RFText)) == nullptr)
    {
      return false;
    }
    LOGGER_INFO("RF get config control.");
    ServerControlRFPacket *src = &packet->packet.serverControlRF;
    const RFMode receivedMode = config::status.rf.mode;
    if (src->mode != RF_MODE_BLE && !rf_mode_uses_wifi(src->mode))
    {
      LOGGER_WARN("RF rejected invalid mode %u.", static_cast<unsigned int>(src->mode));
      return false;
    }
    // 复制 SSID 和 密码
    if (len == PACKET_SERVER_CONTROL_RF_SIZE)
    {
      config::status.rf.timing = src->timing;
      wifiReconnectBaseMs = src->timing.retryMs;
      wifiInactiveUpdatePending = true;
    }
    if (strcmp(config::status.rf.ssid, src->ssid) != 0)
    {
      strcpy(config::status.rf.ssid, src->ssid);
    }
    if (strcmp(config::status.rf.password, src->password) != 0)
    {
      strcpy(config::status.rf.password, src->password);
    }
    // 射频模式改变(BLE与WiFi绝不同时运行:先关旧协议栈再开新协议栈,避免IRAM被同时占满)
    if (config::status.rf.mode != src->mode)
    {
      const RFMode oldMode = config::status.rf.mode;
      led::notifyHandover();
      led::setRadioState(src->mode, led::LinkPhase::CONNECTING);
      // 先关闭原来的射频
      if (oldMode == RF_MODE_BLE)
      {
        if (!ble_close())
        {
          led::setRadioState(oldMode, rf::isConnected() ? led::LinkPhase::CONNECTED
                                                        : led::LinkPhase::WAITING);
          LOGGER_WARN("RF switch aborted, BLE close failed.");
          return false; // 旧协议栈仍在运行,保持原模式
        }
      }
      else if (rf_mode_uses_wifi(oldMode))
      {
        // wifi_close内部保证完整清理(容忍个别步骤出错),这里不再因清理告警中止切换
        wifi_close();
      }
      else
      {
        return false;
      }
      // 再开启新的射频模式
      if (!rf_open_mode(src->mode))
      {
        // WiFi 初始化失败时其链路计时已被清除，不能无限重试同一个 WiFi 栈。
        // 接收器也会恢复 BLE；本端立即回到配对，仅 BLE 初始化失败才定时重建。
        LOGGER_WARN("RF open mode %u failed; returning to BLE pairing.",
                    static_cast<unsigned int>(src->mode));
        rf_start_pairing();
        return false;
      }
      config::status.rf.mode = src->mode;
      rfRecoveryPending = false;
      wifiPeerRecoveryRequested = false;
      codecInfoPending = true;
      // BLE 与 WiFi LR 固定 48000Hz/16bit/单声道，切换后立即更新采集格式，
      // 避免接收器下次音频控制到达前继续推送旧的高码率格式。
      if (rf_mode_locks_audio(src->mode) &&
          (config::status.audio.channel != AUDIO_CHANNEL_SINGLE ||
           config::status.audio.rate != AUDIO_RATE_48000 ||
           config::status.audio.bit != AUDIO_BIT_16))
      {
        LOGGER_INFO("RF mode %u fixes audio format to 48000Hz/16bit/mono.",
                    static_cast<unsigned int>(src->mode));
        config::status.audio.channel = AUDIO_CHANNEL_SINGLE;
        config::status.audio.rate = AUDIO_RATE_48000;
        config::status.audio.bit = AUDIO_BIT_16;
        if (audio::encoder::isOn())
        {
          config::status.audio.start = audio::encoder::on(config::status.audio.channel, config::status.audio.rate,
                             config::status.audio.bit, config::status.audio.codec,
                             config::status.audio.mode,
                             config::status.audio.gain,
                             config::status.audio.lowLatency, config::status.audio.dre,
                             config::status.opus);
          codecInfoPending = config::status.audio.start;
        }
      }
    }
    // 旧链路上的切换命令不能当作新链路的首次回执，保留建链宽限。
    if (config::status.rf.mode == receivedMode)
      rf_note_receiver_packet(wifi);
    break;
  }

  // 配置音频
  case PACKET_TYPE_SERVER_CONTROL_AUDIO:
  {
    if (len != PACKET_SERVER_CONTROL_AUDIO_SIZE)
    {
      return false;
    }
    LOGGER_INFO("RF get audio control.");
    ServerControlAudioPacket *src = &packet->packet.serverControlAudio;
    if (!opus_settings_valid(src->opus))
    {
      LOGGER_WARN("RF rejected invalid Opus settings.");
      return false;
    }
    const AudioCodec requested_codec = src->codec;
    src->codec = audio_codec_fallback(src->codec, src->rate, src->bit, src->channel);
    if (src->codec != requested_codec)
    {
      LOGGER_WARN("RF adjusted unsupported codec=%u to %u for %luHz/%ubit/%uch.",
                  static_cast<unsigned int>(requested_codec), static_cast<unsigned int>(src->codec),
                  static_cast<unsigned long>(src->rate), static_cast<unsigned int>(src->bit),
                  static_cast<unsigned int>(src->channel));
    }
    // BLE与WiFi LR仅支持固定音频格式；自动模式由接收器按链路质量下发有效格式。
    if (rf_mode_locks_audio(config::status.rf.mode) &&
        (src->channel != AUDIO_CHANNEL_SINGLE || src->rate != AUDIO_RATE_48000 || src->bit != AUDIO_BIT_16))
    {
      LOGGER_WARN("RF mode %u only supports 48000Hz/16bit/mono, clamped from %luHz/%ubit/%uch.",
                  static_cast<unsigned int>(config::status.rf.mode),
                  static_cast<unsigned long>(src->rate), static_cast<unsigned int>(src->bit),
                  static_cast<unsigned int>(src->channel));
      src->channel = AUDIO_CHANNEL_SINGLE;
      src->rate = AUDIO_RATE_48000;
      src->bit = AUDIO_BIT_16;
    }
    // PCM1822硬件能力收敛:DRE仅48kHz及以下,低延迟滤波器仅96kHz及以下(双保险,接收端UI已联动置灰)
    if (src->rate > AUDIO_RATE_48000)
      src->dre = false;
    if (src->rate > AUDIO_RATE_96000)
      src->lowLatency = false;
    // 输入增强选项经MD0/MD1引脚生效,必须在编码器重启时应用(芯片要求时钟前设置),视为格式变更
    const bool formatChanged = config::status.audio.channel != src->channel ||
        config::status.audio.rate != src->rate ||
        config::status.audio.bit != src->bit || config::status.audio.codec != src->codec ||
        config::status.audio.lowLatency != src->lowLatency || config::status.audio.dre != src->dre ||
        config::status.opus.bitrate != src->opus.bitrate ||
        config::status.opus.complexity != src->opus.complexity ||
        config::status.opus.application != src->opus.application;
    const bool needsStart = src->start && (formatChanged || !config::status.audio.start || !audio::encoder::isOn());
    config::status.audio.channel = src->channel;
    config::status.audio.rate = src->rate;
    config::status.audio.bit = src->bit;
    config::status.audio.codec = src->codec;
    config::status.audio.lowLatency = src->lowLatency;
    config::status.audio.dre = src->dre;
    config::status.opus = src->opus;
    // 音频模式改变
    if (config::status.audio.mode != src->mode)
    {
      if (!needsStart && src->start && audio::encoder::isOn())
      {
        audio::encoder::setMode(src->mode);
      }
      config::status.audio.mode = src->mode;
    }
    if (config::status.audio.gain != src->gain)
    {
      if (!needsStart && src->start && audio::encoder::isOn())
      {
        audio::encoder::setGain(src->gain);
      }
      config::status.audio.gain = src->gain;
    }
    // 状态反映实际运行结果；启动失败后相同命令仍会重试，格式变更只启动一次。
    if (needsStart)
    {
      config::status.audio.start = audio::encoder::on(config::status.audio.channel, config::status.audio.rate,
                           config::status.audio.bit, config::status.audio.codec,
                           config::status.audio.mode, config::status.audio.gain,
                           config::status.audio.lowLatency, config::status.audio.dre,
                           config::status.opus);
      codecInfoPending = config::status.audio.start;
    }
    else
    {
      if (!src->start && audio::encoder::isOn()) audio::encoder::off();
      config::status.audio.start = src->start && audio::encoder::isOn();
    }
    rf_note_receiver_packet(wifi);
    break;
  }

  default:
  {
    LOGGER_WARN("RF unknow packet type=%d", packet->type);
    return false;
  }
  }
  return true;
}

static void rf_handle(void *arg)
{
  // 缓存
  netbuf *wifiReceiveBuffer = NULL;
  netbuf *wifiSendBuffer[rf::audio_packet::MAX_WIFI_PARTS] = {};
  // BLE发送包缓冲(仅需容纳单个分片,热路径零动态分配)
  static CompactAudioPacket bleAudioPacket;
  // 状态包使用固定小缓冲，避免RF热路径malloc；用真实毫秒计时而非任务轮数。
  static uint8_t bleStatusStorage[PACKET_CLIENT_STATUS_SIZE];
  Packet *bleStatusPacket = reinterpret_cast<Packet *>(bleStatusStorage);
  static uint8_t bleCodecStorage[PACKET_CLIENT_CODEC_INFO_SIZE];
  Packet *bleCodecPacket = reinterpret_cast<Packet *>(bleCodecStorage);
  uint32_t bleStatusTime = millis();
  uint32_t bleCodecTime = 0;
  uint32_t bleRetrySince = 0;
  uint32_t wifiStatusTime = millis();
  uint32_t wifiCodecTime = 0;
  uint32_t shutdownAttemptMs = millis() - rf::SHUTDOWN_RETRY_MS;
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
  uint32_t wifiReportTime = millis();
  uint32_t wifiSendOk = 0;
  uint32_t wifiSendFail = 0;
  uint32_t wifiSentPayload = 0;
  uint32_t wifiMaxBatchUs = 0;
  uint32_t bleSendOk = 0;
  uint32_t bleSendFail = 0;
  uint32_t bleSentPayload = 0;
#endif

  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(TASK_RF_PERIOD);
  while (true)
  {
    xTaskDelayUntil(&xLastWakeTime, xFrequency);

    const bool shuttingDown = shutdownRequested.load();
    // 接收器确认关机后会释放链路；睡眠等待期间不能再按退避计时重新关联。
    if (!shuttingDown)
      wifi_service();
    if (!shuttingDown)
      ble_service_advertising();
    if (!shuttingDown && wifiInactiveUpdatePending && wifiIsOpen && !wifiIsClosing && wifiDriverStarted)
      wifi_apply_inactive_time();

    if (!shuttingDown && rfRecoveryPending && static_cast<int32_t>(millis() - rfRecoveryAt) >= 0)
    {
      if (rf_open_mode(rfRecoveryMode))
      {
        rfRecoveryPending = false;
        codecInfoPending = true;
        LOGGER_INFO("RF mode %u local stack recovery succeeded.",
                    static_cast<unsigned int>(rfRecoveryMode));
      }
      else
      {
        rfRecoveryAt = millis() + RF_STACK_RECOVERY_DELAY;
        LOGGER_WARN("RF mode %u local stack recovery failed; retrying later.",
                    static_cast<unsigned int>(rfRecoveryMode));
      }
    }

    // 判断当前射频模式
    switch (config::status.rf.mode)
    {
    case RF_MODE_BLE:
    {
      /* 处理 BLE 模块 */
      if (bleIsOpen && bleChannel != NULL)
      {
        // 先消费已到达的回执，再判超时，避免在边界时误断开仍在线的接收器。
        BleReceive receive;
        while (xQueueReceive(bleReceiveQueue, &receive, 0) == pdPASS)
        {
          if (receive.handle == bleConnectionHandle)
            rf_receive_packet(receive.data, receive.size, false);
        }
        if (config::status.rf.mode != RF_MODE_BLE || !bleIsOpen || bleChannel == nullptr)
          break;
        const rf::LinkWatch receiverWatch = rf_receiver_watch_snapshot(false);
        const uint32_t now = millis();
        BleTxStateSnapshot bleState = ble_tx_get_state();
        if (!shuttingDown && !bleState.recovery_pending && rf::link_watch_expired(receiverWatch, now, config::status.rf.timing))
        {
          ble_recover_stalled_audio("receiver heartbeat", now - receiverWatch.lastReceiveMs);
          bleState = ble_tx_get_state();
        }
        else if (!shuttingDown && !bleState.recovery_pending && bleState.busy &&
            now - bleState.busy_since >= BLE_TX_STALL_TIMEOUT)
        {
          ble_recover_stalled_audio("credit wait", now - bleState.busy_since);
          bleState = ble_tx_get_state();
        }
        else if (!shuttingDown && !bleState.recovery_pending && bleRetrySince != 0 &&
                 now - bleRetrySince >= BLE_TX_RETRY_TIMEOUT)
        {
          ble_recover_stalled_audio("send retry", now - bleRetrySince);
          bleState = ble_tx_get_state();
        }

        /* 发送(通道暂挂期间跳过,等COC_TX_UNSTALLED通知后再投递,避免EBUSY风暴) */
        if (!bleState.busy && !bleState.recovery_pending)
        {
          if (shuttingDown)
          {
            if (!shutdownAcknowledged.load() && now - shutdownAttemptMs >= rf::SHUTDOWN_RETRY_MS)
            {
              shutdownAttemptMs = now;
              const uint8_t notice = PACKET_TYPE_CLIENT_SHUTDOWN;
              ble_send(&notice, sizeof(notice));
            }
          }
          else if (audio::encoder::isOn() && now - bleStatusTime < RF_CLIENT_STATUS_PERIOD &&
              (codecInfoPending || now - bleCodecTime >= RF_CODEC_INFO_PERIOD_MS))
          {
            uint32_t revision = 0;
            AudioCodecInfo info = {};
            if (audio::encoder::getCodecInfo(info, revision))
            {
              bleCodecPacket->type = PACKET_TYPE_CLIENT_CODEC_INFO;
              bleCodecPacket->packet.clientCodecInfo.info = info;
              if (ble_send(bleCodecStorage, PACKET_CLIENT_CODEC_INFO_SIZE))
              {
                codecInfoPending = false;
                bleCodecTime = now;
                bleRetrySince = 0;
              }
            }
          }
          else if (now - bleStatusTime >= RF_CLIENT_STATUS_PERIOD)
          {
            // 每轮最多向CoC投递一个SDU。状态包优先一轮，下一毫秒继续追赶音频，
            // 避免紧跟音频包再次ble_l2cap_send触发EBUSY(rc=15)。
            bleStatusPacket->type = PACKET_TYPE_CLIENT_STATUS;
            bleStatusPacket->packet.clientStatus.status = PACKET_CLIENT_STATUS_OK;
            const power::BatteryStatus battery = power::getBatteryStatus();
            bleStatusPacket->packet.clientStatus.battery = battery.wirePercent();
            bleStatusPacket->packet.clientStatus.temperature_celsius = power::getCpuTemperatureCelsius();
            bleStatusPacket->packet.clientStatus.charging = battery.charging ? 1 : 0;
            bleStatusPacket->packet.clientStatus.timing = config::status.rf.timing;
            bleStatusPacket->packet.clientStatus.gain = audio::encoder::isOn()
                                                           ? audio::encoder::getGain()
                                                           : config::status.audio.gain;
            if (ble_send(bleStatusStorage, PACKET_CLIENT_STATUS_SIZE))
            {
              bleStatusTime = now;
              bleRetrySince = 0;
            }
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
            else
            {
              bleSendFail++;
              if (bleRetrySince == 0)
              {
                bleRetrySince = now;
              }
            }
#else
            else if (bleRetrySince == 0)
            {
              bleRetrySince = now;
            }
#endif
          }
          else if (config::status.audio.start)
          {
            // 每个调度周期发送一个分片,成功后确认推进;失败下轮重发同一分片
            if (audio::buffer::getBLEPacket(bleAudioPacket))
            {
              const uint8_t part = bleAudioPacket.part_codec & rf::audio_packet::PART_MASK;
              const uint16_t payloadSize = rf::audio_packet::part_size(
                  bleAudioPacket.frame_size, part, rf::audio_packet::BLE_PAYLOAD_CAPACITY);
              const uint16_t packetSize = rf::audio_packet::packet_size(
                  bleAudioPacket.frame_size, part, rf::audio_packet::BLE_PAYLOAD_CAPACITY);
              const bool sent = ble_send(reinterpret_cast<const uint8_t *>(&bleAudioPacket), packetSize);
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
              if (sent)
              {
                bleSendOk++;
                bleSentPayload += payloadSize;
              }
              else
              {
                bleSendFail++;
              }
#endif
              (void)payloadSize;
              if (sent)
              {
                bleRetrySince = 0;
                audio::buffer::confirmBLEPacketSent();
              }
              else if (bleRetrySince == 0)
              {
                bleRetrySince = now;
              }
            }
          }
        }

      }
      else
      {
        bleRetrySince = 0;
      }
      break;
    }
    case RF_MODE_WIFI:
    case RF_MODE_WIFI_LR:
    case RF_MODE_AUTO:
    {
      /* 处理 WIFI 模块 */
      if (wifi_is_connected())
      {
        const uint32_t wifiNow = millis();
        if (shuttingDown && !shutdownAcknowledged.load() &&
            wifiNow - shutdownAttemptMs >= rf::SHUTDOWN_RETRY_MS)
        {
          shutdownAttemptMs = wifiNow;
          netbuf *buf = netbuf_new();
          if (buf != nullptr)
          {
            uint8_t *notice = static_cast<uint8_t *>(netbuf_alloc(buf, sizeof(PacketType)));
            if (notice != nullptr)
            {
              *notice = PACKET_TYPE_CLIENT_SHUTDOWN;
              wifi_send(buf);
            }
            else
              netbuf_delete(buf);
          }
        }
        bool codecInfoSent = false;
        if (!shuttingDown && audio::encoder::isOn() &&
            (codecInfoPending || wifiNow - wifiCodecTime >= RF_CODEC_INFO_PERIOD_MS))
        {
          AudioCodecInfo info = {};
          uint32_t revision = 0;
          if (audio::encoder::getCodecInfo(info, revision))
          {
            netbuf *codecBuf = netbuf_new();
            if (codecBuf != nullptr)
            {
              Packet *codecPacket = static_cast<Packet *>(netbuf_alloc(codecBuf, PACKET_CLIENT_CODEC_INFO_SIZE));
              if (codecPacket != nullptr)
              {
                codecPacket->type = PACKET_TYPE_CLIENT_CODEC_INFO;
                codecPacket->packet.clientCodecInfo.info = info;
                codecInfoSent = wifi_send(codecBuf);
                if (codecInfoSent)
                {
                  codecInfoPending = false;
                  wifiCodecTime = wifiNow;
                }
              }
              else
              {
                netbuf_delete(codecBuf);
              }
            }
          }
        }
        /* 发送 */
        if (!shuttingDown && !codecInfoSent && config::status.audio.start)
        {
          uint8_t size = audio::buffer::getWiFiPacketFront(wifiSendBuffer);
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
          const uint32_t batchStartUs = micros();
#endif
          for (int part = 0; part < size; part++)
          {
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
            void *packetData = nullptr;
            uint16_t packetLength = 0;
            if (wifiSendBuffer[part] != nullptr)
            {
              netbuf_data(wifiSendBuffer[part], &packetData, &packetLength);
            }
            rf::audio_packet::Fragment fragment;
            const uint16_t payloadSize = rf::audio_packet::decode(
                static_cast<const uint8_t *>(packetData), packetLength, true, fragment) ? fragment.size : 0;
#endif
            const bool sent = wifi_send(wifiSendBuffer[part]);
            wifiSendBuffer[part] = nullptr;
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
            if (sent)
            {
              wifiSendOk++;
              wifiSentPayload += payloadSize;
            }
            else
            {
              wifiSendFail++;
            }
#else
            (void)sent;
#endif
          }
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
          if (size > 0)
          {
            const uint32_t batchUs = micros() - batchStartUs;
            if (batchUs > wifiMaxBatchUs)
            {
              wifiMaxBatchUs = batchUs;
            }
          }
#endif
        }
        if (!shuttingDown && wifiNow - wifiStatusTime >= RF_CLIENT_STATUS_PERIOD)
        {
          // 发送状态包
          netbuf *buf = netbuf_new();
          if (buf != NULL)
          {
            Packet *packet = (Packet *)netbuf_alloc(buf, PACKET_CLIENT_STATUS_SIZE);
            if (packet != nullptr)
            {
              packet->type = PACKET_TYPE_CLIENT_STATUS;
              packet->packet.clientStatus.status = PACKET_CLIENT_STATUS_OK;
              const power::BatteryStatus battery = power::getBatteryStatus();
              packet->packet.clientStatus.battery = battery.wirePercent();
              packet->packet.clientStatus.temperature_celsius = power::getCpuTemperatureCelsius();
              packet->packet.clientStatus.charging = battery.charging ? 1 : 0;
              packet->packet.clientStatus.timing = config::status.rf.timing;
              // 编码器未启动(仅配对未推流)时上报命令增益,即接收端配置的初始增益
              packet->packet.clientStatus.gain = audio::encoder::isOn()
                                                     ? audio::encoder::getGain()
                                                     : config::status.audio.gain;
              wifi_send(buf);
            }
            else
              netbuf_delete(buf);
          }
          wifiStatusTime = wifiNow;
        }

        /* 接收 */
        if (wifi_receive(&wifiReceiveBuffer))
        {
          static uint8_t datagram[rf::audio_packet::WIFI_MTU];
          const uint16_t datagramSize = netbuf_len(wifiReceiveBuffer);
          const uint8_t *payload = nullptr;
          size_t payloadSize = 0;
          if (datagramSize <= sizeof(datagram) && netbuf_copy(wifiReceiveBuffer, datagram, datagramSize) == datagramSize &&
              rf::audio_packet::ipv4_payload(datagram, datagramSize, payload, payloadSize))
          {
            rf_receive_packet(payload, payloadSize, true);
          }
          netbuf_delete(wifiReceiveBuffer);
        }
      }
      const rf::LinkWatch receiverWatch = rf_receiver_watch_snapshot(true);
      const uint32_t watchNow = millis();
      const rf::WifiRecoveryAction recovery = shuttingDown ? rf::WifiRecoveryAction::NONE :
          rf::wifi_recovery_action(receiverWatch, watchNow, wifi_is_connected(),
                                   wifiPeerRecoveryRequested, config::status.rf.timing);
      if (recovery == rf::WifiRecoveryAction::RECONNECT ||
          recovery == rf::WifiRecoveryAction::WAIT_FOR_RETRY)
      {
        // WiFi 驱动仍可能认为已连接；应用回执失联先主动重建关联。
        wifiPeerRecoveryRequested = true;
        led::setRadioPhase(led::LinkPhase::CONNECTING);
        LOGGER_WARN("Receiver heartbeat lost for %lums; reconnecting WiFi, stack_min=%uB.",
                    static_cast<unsigned long>(watchNow - receiverWatch.lastReceiveMs),
                    static_cast<unsigned int>(uxTaskGetStackHighWaterMark(nullptr)));
        // 驱动已断开时保留正在进行的重试；新关联等待首个回执，不能立刻再踢掉。
        if (recovery == rf::WifiRecoveryAction::RECONNECT)
        {
          const esp_err_t err = esp_wifi_disconnect();
          if (err != ESP_OK)
          {
            wifi_schedule_reconnect();
            LOGGER_WARN("WiFi heartbeat recovery disconnect failed: %s", esp_err_to_name(err));
          }
        }
      }
      // 重试不重置最后一次有效回执，避免无效关联无限延长配对回退时间。
      if (recovery == rf::WifiRecoveryAction::PAIR)
      {
        rf_return_to_pairing();
      }
      break;
    }
    }

#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
    // 每秒汇总一次发送统计(BLE与WiFi共用,当前未激活的一侧计数为零)
    if (millis() - wifiReportTime >= 1000)
    {
      wifiReportTime = millis();
      AudioTxBufferDebugStats bufferStats = {};
      audio::buffer::getWiFiDebugStats(bufferStats);
      wifi_ap_record_t apInfo = {};
      const int32_t rssi = (rf_mode_uses_wifi(config::status.rf.mode) && wifi_is_connected() &&
                            esp_wifi_sta_get_ap_info(&apInfo) == ESP_OK)
                               ? apInfo.rssi
                               : 0;
      RfDebugSnapshot snapshot = {};
      snapshot.ready = true;
      snapshot.ble_mode = config::status.rf.mode == RF_MODE_BLE;
      snapshot.buffer = bufferStats;
      snapshot.sent_parts = wifiSendOk;
      snapshot.sent_payload = wifiSentPayload;
      snapshot.send_fail = wifiSendFail;
      snapshot.max_batch_us = wifiMaxBatchUs;
      snapshot.rssi = rssi;
      snapshot.ble_parts = bleSendOk;
      snapshot.ble_payload = bleSentPayload;
      snapshot.ble_fail = bleSendFail;
      const BleTxStateSnapshot bleState = ble_tx_get_state();
      const uint32_t reportNow = millis();
      snapshot.ble_busy = bleState.busy;
      snapshot.ble_busy_ms = bleState.busy ? reportNow - bleState.busy_since : 0;
      snapshot.ble_retry_ms = bleRetrySince != 0 ? reportNow - bleRetrySince : 0;
      snapshot.ble_recoveries = bleState.recovery_count;
      portENTER_CRITICAL(&rf_debug_mux);
      rf_debug_snapshot = snapshot;
      portEXIT_CRITICAL(&rf_debug_mux);
      wifiSendOk = 0;
      wifiSendFail = 0;
      wifiSentPayload = 0;
      wifiMaxBatchUs = 0;
      bleSendOk = 0;
      bleSendFail = 0;
      bleSentPayload = 0;
    }
#endif
  }
}

// 是否与接收器保持连接:BLE通道已建立或WiFi socket可用
bool rf::isConnected()
{
  return (bleIsOpen && bleChannel != NULL) || (wifi_is_connected() && !wifiPeerRecoveryRequested);
}

void rf::requestShutdown()
{
  if (isConnected())
    shutdownRequested.store(true);
}

void rf::setup()
{
  LOGGER_INFO("Radio Frequency is starting...");
  bleReceiveQueue = xQueueCreate(16, sizeof(BleReceive));
  if (bleReceiveQueue == nullptr)
  {
    LOGGER_ERROR("BLE receive queue creation failed.");
    return;
  }
  if (!ble_open())
  {
    LOGGER_ERROR("BLE stack startup failed; keeping system alive for local recovery.");
    rf_schedule_stack_recovery(RF_MODE_BLE);
  }
  // 启动发送接收线程
  xTaskCreatePinnedToCore(rf_handle, "rf_handle", TASK_RF_STACK, NULL, TASK_RF_PRIORITY, NULL, TASK_RF_CORE);
  LOGGER_INFO("Radio Frequency is started!");
}
