#include "module/rf.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>

template<class... T> void log_message(T...) {}
#define LOGGER_INFO(...) log_message(__VA_ARGS__)
#define LOGGER_WARN(...) log_message(__VA_ARGS__)
#define LOGGER_ERROR(...) log_message(__VA_ARGS__)
#define portENTER_CRITICAL(...) ((void)0)
#define portEXIT_CRITICAL(...) ((void)0)
constexpr uint16_t BLE_HS_CONN_HANDLE_NONE = UINT16_MAX;
constexpr int BLE_GAP_EVENT_CONNECT = 1, BLE_GAP_EVENT_DISCONNECT = 2, BLE_GAP_EVENT_CONN_UPDATE = 3;
constexpr int BLE_GAP_EVENT_PHY_UPDATE_COMPLETE = 4, BLE_GAP_EVENT_DATA_LEN_CHG = 5, BLE_GAP_EVENT_ADV_COMPLETE = 6;
constexpr int BLE_GAP_LE_PHY_2M_MASK = 2, BLE_OWN_ADDR_PUBLIC = 0, BLE_HS_FOREVER = -1;
constexpr int BLE_HS_ADV_TX_PWR_LVL_AUTO = 127, BLE_HS_ADV_F_DISC_GEN = 2, BLE_HS_ADV_F_BREDR_UNSUP = 4;
constexpr int BLE_GAP_CONN_MODE_UND = 2, BLE_GAP_DISC_MODE_GEN = 2;
struct ble_l2cap_chan {};
struct ble_l2cap_event {};
struct ble_gap_conn_desc {
  uint16_t conn_handle = 1;
  int conn_itvl = 6, conn_latency = 0, supervision_timeout = 30;
  struct { int encrypted = 0, authenticated = 0, bonded = 0; } sec_state;
};
struct ble_gap_event {
  int type = 0;
  struct { int status = 0; uint16_t conn_handle = 1; } connect;
  struct { ble_gap_conn_desc conn; int reason = 0; } disconnect;
  struct { int status = 0, conn_handle = 1; } conn_update;
  struct { int status = 0, conn_handle = 1, tx_phy = 2, rx_phy = 2; } phy_updated;
  struct { int conn_handle = 1, max_tx_octets = 251, max_tx_time = 2120,
               max_rx_octets = 251, max_rx_time = 2120; } data_len_chg;
};
struct ble_gap_adv_params { int conn_mode, disc_mode; };
struct ble_hs_adv_fields {
  uint8_t *name;
  size_t name_len;
  int name_is_complete, tx_pwr_lvl_is_present, tx_pwr_lvl, flags;
};
struct { void (*reset_cb)(int) = nullptr; void (*sync_cb)() = nullptr; } ble_hs_cfg;
namespace led {
  enum class LinkPhase { CONNECTING, WAITING, CONNECTED };
  static LinkPhase phase;
  void setRadioState(RFMode, LinkPhase value) { phase = value; }
  void notifyHandover() {}
}
config::StatusValue config::status;
namespace audio {
  namespace encoder {
    static bool active;
    static unsigned starts, stops;
    static AudioRate captureRate;
    static unsigned failures;
    static bool failedLock;
    void off() { active = false; ++stops; }
    bool isOn() { return active; }
    bool on(AudioChannel, AudioRate rate, AudioBit, AudioCodec, AudioMode, AudioGain, bool, bool, OpusSettings) {
      ++starts;
      if (failedLock) return false;
      active = false;
      if (failures) { --failures; return false; }
      active = true; captureRate = rate; return true;
    }
    void setMode(AudioMode) {}
    void setGain(AudioGain) {}
  }
  namespace buffer {
    static unsigned staleFrames, restarts;
    void restart() { staleFrames = 0; ++restarts; }
  }
}
static struct {
  unsigned cancellations = 0;
  bool init() { return true; }
  void stop() {}
  void cancel(uint16_t) { ++cancellations; }
} bleReceiveRecovery;
static uint32_t clockMs;
static uint32_t millis() { return clockMs; }
static bool bleIsOpen, bleIsClosing, bleIsAdvertising;
static std::atomic<bool> bleSynced{false}, bleAdvertisingPending{false};
static uint32_t bleAdvertisingRetryAt;
static uint16_t bleConnectionHandle = BLE_HS_CONN_HANDLE_NONE;
static ble_l2cap_chan *bleChannel;
static std::atomic<uint16_t> blePeerMtu{0};
static int bleReceiveQueue;
static unsigned queuedCommands, queueResets, initCalls, serverCalls, advCalls;
static int stopError, initError, serverError, advError;
static bool portInitialized, serverRegistered, hostRunning, controllerAdvertising, earlySync = true;
static rf::LinkWatch wifiReceiverWatch, bleReceiverWatch;
static bool codecInfoPending, rfRecoveryPending, wifiInactiveUpdatePending;
static RFMode rfRecoveryMode = RF_MODE_BLE;
static uint32_t rfRecoveryAt;
static std::atomic<uint16_t> wifiReconnectBaseMs{RF_LINK_RETRY_PERIOD_MS};
static std::atomic<bool> shutdownRequested{false};
static void rf_note_receiver_packet(bool) {}
static void ble_tx_reset_transport_state() {}
static void xQueueReset(int) { queuedCommands = 0; ++queueResets; }
static int ble_hs_hci_util_set_data_len(int, int, int) { return 0; }
static int ble_gap_conn_find(int handle, ble_gap_conn_desc *desc) { *desc = {}; desc->conn_handle = static_cast<uint16_t>(handle); return 0; }
static int ble_svc_gap_device_name_set(const char *name) { assert(std::strcmp(name, BLE_NAME) == 0); return 0; }
static const char *ble_svc_gap_device_name() { return BLE_NAME; }
static int ble_gap_set_prefered_default_le_phy(int, int) { return 0; }
static int ble_gap_adv_stop() { controllerAdvertising = false; return 0; }
static int ble_gap_adv_set_fields(const ble_hs_adv_fields *fields) {
  assert(!controllerAdvertising && fields->name_is_complete && fields->name_len == std::strlen(BLE_NAME));
  return 0;
}
static int ble_gap_handler(ble_gap_event *, void *);
static int ble_gap_adv_start(int, void *, int, ble_gap_adv_params *params, int (*)(ble_gap_event *, void *), void *) {
  assert(bleIsOpen && bleSynced && hostRunning && serverRegistered && !bleIsClosing);
  assert(bleConnectionHandle == BLE_HS_CONN_HANDLE_NONE && params->conn_mode == BLE_GAP_CONN_MODE_UND);
  ++advCalls;
  if (advError) { --advError; return 2; }
  controllerAdvertising = true; return 0;
}
using esp_err_t = int;
constexpr int ESP_OK = 0, ESP_ERR_WIFI_NOT_STARTED = 1, ESP_ERR_WIFI_NOT_INIT = 2;
constexpr int WIFI_EVENT = 1, IP_EVENT = 2, ESP_EVENT_ANY_ID = -1;
static const char *esp_err_to_name(int) { return "fake"; }
static int nimble_port_init() { assert(!portInitialized); ++initCalls; if (initError) return initError; portInitialized = true; return 0; }
static int nimble_port_stop() { assert(bleIsClosing); if (stopError) return stopError; hostRunning = false; return 0; }
static int nimble_port_deinit() { assert(portInitialized && !hostRunning); portInitialized = serverRegistered = false; return 0; }
static void ble_store_config_init() { assert(portInitialized); }
static int ble_l2cap_handler(ble_l2cap_event *, void *) { return 0; }
static int ble_l2cap_create_server(int, int, int (*)(ble_l2cap_event *, void *), void *) {
  assert(portInitialized && !serverRegistered); ++serverCalls;
  if (serverError) return serverError;
  serverRegistered = true; return 0;
}
static void ble_host_task(void *) {}
static void nimble_port_freertos_init(void (*)(void *)) {
  assert(bleIsOpen && !bleIsClosing && portInitialized && serverRegistered);
  hostRunning = true;
  if (earlySync) ble_hs_cfg.sync_cb();
}
static void ble_start_advertising();
static void ble_stop_advertising();
static bool wifiIsOpen, wifiIsClosing, wifiDriverInitialized, wifiDriverStarted;
static bool wifiEventHandlerRegistered, wifiIPHandlerRegistered, wifiSocketClosePending;
static uint32_t wifiRetryTime, wifiIP, wifiGatewayIP, wifiReconnectAt;
static int wifiHandleInstance1, wifiHandleInstance2;
static std::atomic<bool> wifiPeerRecoveryRequested{false};
enum class WifiLinkState { OFF, STOPPING };
static WifiLinkState wifiLinkState;
struct Netif { bool alive = true, driver = true, handlers = true; } netif;
static Netif *wifiNetIF;
static unsigned interfaceDestructions;
static bool wifi_socket_close() { return true; }
static int esp_event_handler_instance_unregister(int, int, int) { return ESP_OK; }
static int esp_wifi_stop() { assert(wifiIsClosing); return ESP_OK; }
static int esp_wifi_deinit() { return ESP_OK; }
static void esp_netif_destroy(Netif *iface) { assert(iface == &netif && iface->alive); iface->alive = false; }
static void esp_netif_destroy_default_wifi(Netif *iface) {
  assert(iface == &netif && iface->driver && iface->handlers);
  iface->driver = iface->handlers = false; ++interfaceDestructions; esp_netif_destroy(iface);
}
static unsigned wifiOpenCalls;
static bool failWifiOpen;
static bool wifiOpenAudioActive;
static unsigned wifiOpenBufferedFrames;
static void rf_receiver_watch_start(bool);
static bool wifi_open(const char *ssid, const char *password, RFMode mode) {
  assert(rf_mode_uses_wifi(mode) && !bleIsOpen && !wifiIsOpen);
  wifiOpenAudioActive = audio::encoder::active && config::status.audio.start;
  wifiOpenBufferedFrames = audio::buffer::staleFrames;
  assert(std::strcmp(ssid, "MicRx") == 0 && std::strcmp(password, "test password") == 0);
  ++wifiOpenCalls;
  // Model esp_wifi_init returning ESP_ERR_NO_MEM after its partial allocations are cleaned up.
  if (failWifiOpen) return false;
  netif = {};
  wifiNetIF = &netif;
  wifiIsOpen = wifiDriverInitialized = wifiDriverStarted = true;
  wifiEventHandlerRegistered = wifiIPHandlerRegistered = true;
  rf_receiver_watch_start(true);
  return true;
}
static bool ble_close();
namespace rf {
  bool isConnected() { return wifiIsOpen || bleChannel != nullptr; }
}
#include "rf_production.h"

static bool change_mode(RFMode mode, bool wifi) {
  uint8_t storage[PACKET_SERVER_CONTROL_RF_SIZE]{};
  Packet *command = reinterpret_cast<Packet *>(storage);
  command->type = PACKET_TYPE_SERVER_CONTROL_RF;
  command->packet.serverControlRF.mode = mode;
  std::strcpy(command->packet.serverControlRF.ssid, "MicRx");
  std::strcpy(command->packet.serverControlRF.password, "test password");
  command->packet.serverControlRF.timing = rf_link_settings_default();
  return rf_receive_packet(storage, sizeof(storage), wifi);
}
static bool resume_audio(bool wifi, bool start = true, AudioRate rate = static_cast<AudioRate>(0)) {
  uint8_t storage[PACKET_SERVER_CONTROL_AUDIO_SIZE]{};
  Packet *command = reinterpret_cast<Packet *>(storage);
  command->type = PACKET_TYPE_SERVER_CONTROL_AUDIO;
  auto &control = command->packet.serverControlAudio;
  control.start = start;
  control.rate = rate == 0 ? config::status.audio.rate : rate;
  control.bit = config::status.audio.bit;
  control.channel = config::status.audio.channel;
  control.codec = config::status.audio.codec;
  control.opus = opus_settings_default();
  return rf_receive_packet(storage, sizeof(storage), wifi);
}
static void start_old_audio() {
  config::status.audio.start = audio::encoder::active = true;
  config::status.audio.rate = AUDIO_RATE_192000;
  config::status.audio.bit = AUDIO_BIT_32;
  config::status.audio.channel = AUDIO_CHANNEL_STEREO;
  audio::encoder::captureRate = AUDIO_RATE_192000;
  audio::buffer::staleFrames = 8;
}
static void switching_regression() {
  assert(ble_open());
  for (unsigned n = 0; n < 30; ++n) {
    start_old_audio();
    const unsigned stops = audio::encoder::stops, starts = audio::encoder::starts;
    const unsigned restarts = audio::buffer::restarts;
    assert(change_mode(RF_MODE_AUTO, false));
    assert(config::status.rf.mode == RF_MODE_AUTO && !bleIsOpen && wifiIsOpen);
    assert(wifiOpenAudioActive && wifiOpenBufferedFrames == 8);
    assert(config::status.audio.start && audio::encoder::active && audio::buffer::staleFrames == 8);
    assert(audio::encoder::stops == stops && audio::encoder::starts == starts && audio::buffer::restarts == restarts);
    assert(change_mode(RF_MODE_WIFI_LR, true));
    assert(wifiOpenAudioActive && audio::encoder::active && config::status.audio.start);
    assert(config::status.audio.rate == AUDIO_RATE_48000 && config::status.audio.bit == AUDIO_BIT_16 &&
           config::status.audio.channel == AUDIO_CHANNEL_SINGLE);
    assert(audio::encoder::captureRate == AUDIO_RATE_48000 && audio::encoder::starts == starts + 1);
    assert(audio::encoder::stops == stops);
    assert(change_mode(RF_MODE_BLE, true));
    assert(config::status.rf.mode == RF_MODE_BLE && bleIsOpen && !wifiIsOpen);
    assert(audio::encoder::active && config::status.audio.start && audio::encoder::stops == stops);
    assert(audio::encoder::starts == starts + 1 && audio::buffer::restarts == restarts);
  }
  // Same-mode retries must keep a valid audio stream and avoid rebuilding the driver.
  unsigned starts = audio::encoder::starts, stops = audio::encoder::stops, opens = wifiOpenCalls;
  assert(change_mode(RF_MODE_BLE, false));
  assert(audio::encoder::active && starts == audio::encoder::starts && stops == audio::encoder::stops);
  assert(change_mode(RF_MODE_AUTO, false));
  assert(audio::encoder::active && config::status.audio.start);
  assert(resume_audio(true));
  opens = wifiOpenCalls;
  assert(change_mode(RF_MODE_AUTO, true));
  assert(wifiOpenCalls == opens && audio::encoder::active);

  // Reproduce the log's AUTO -> LR allocation failure: immediately recover BLE, without retrying AUTO forever.
  failWifiOpen = true; start_old_audio(); opens = wifiOpenCalls;
  assert(!change_mode(RF_MODE_WIFI_LR, true));
  assert(wifiOpenCalls == opens + 1 && config::status.rf.mode == RF_MODE_BLE && bleIsOpen && !wifiIsOpen);
  assert(!rfRecoveryPending && !config::status.audio.start && !audio::encoder::active && !audio::buffer::staleFrames);
  assert(config::status.rf.ssid[0] == '\0' && config::status.rf.password[0] == '\0');
  ble_service_advertising(); assert(controllerAdvertising);
  clockMs += RF_STACK_RECOVERY_DELAY * 4; service_recovery(); assert(wifiOpenCalls == opens + 1);

  // BLE -> WiFi allocation failure with a simultaneous transient BLE init error must retry BLE only.
  initError = 8; opens = wifiOpenCalls;
  assert(!change_mode(RF_MODE_WIFI, false));
  assert(wifiOpenCalls == opens + 1 && !bleIsOpen && !wifiIsOpen && rfRecoveryPending);
  assert(rfRecoveryMode == RF_MODE_BLE && config::status.rf.mode == RF_MODE_BLE);
  initError = 0; clockMs += RF_STACK_RECOVERY_DELAY - 1;
  service_recovery(); assert(!bleIsOpen && rfRecoveryPending);
  ++clockMs; service_recovery(true); assert(!bleIsOpen && rfRecoveryPending);
  service_recovery(); assert(bleIsOpen && !rfRecoveryPending && wifiOpenCalls == opens + 1);
  ble_service_advertising(); assert(controllerAdvertising);

  // Recovery from a missing AP still uses the same clean pairing path.
  failWifiOpen = false;
  assert(change_mode(RF_MODE_AUTO, false));
  start_old_audio(); rf_return_to_pairing();
  assert(config::status.rf.mode == RF_MODE_BLE && bleIsOpen && !wifiIsOpen && !audio::encoder::active);
  assert(ble_close());
}

static void failed_start_regression() {
  config::status.rf.mode = RF_MODE_WIFI;
  config::status.audio.rate = AUDIO_RATE_48000;
  config::status.audio.bit = AUDIO_BIT_16;
  config::status.audio.channel = AUDIO_CHANNEL_SINGLE;
  config::status.audio.codec = AUDIO_CODEC_NONE;
  config::status.opus = opus_settings_default();
  config::status.audio.start = false; audio::encoder::active = false;
  audio::encoder::failures = 2;
  const auto before = audio::encoder::starts;
  assert(resume_audio(true) && !config::status.audio.start && !audio::encoder::active);
  assert(resume_audio(true) && !config::status.audio.start && !audio::encoder::active);
  assert(resume_audio(true) && config::status.audio.start && audio::encoder::active);
  assert(audio::encoder::starts == before + 3);
  assert(resume_audio(true) && audio::encoder::starts == before + 3); // Idempotent success.
  // A control-lock failure can leave the previous driver alive; repeat the pending restart.
  audio::encoder::failedLock = true;
  assert(resume_audio(true, true, AUDIO_RATE_96000) && !config::status.audio.start && audio::encoder::active);
  audio::encoder::failedLock = false;
  assert(resume_audio(true, true, AUDIO_RATE_96000) && config::status.audio.start);
  assert(resume_audio(true, true, AUDIO_RATE_48000) && config::status.audio.start);
  const auto after_lock_failure = audio::encoder::starts;
  audio::encoder::failures = 1;
  assert(resume_audio(true, true, AUDIO_RATE_96000) && !config::status.audio.start);
  assert(audio::encoder::starts == after_lock_failure + 1); // Failed format restart must not start twice.
  assert(resume_audio(true, true, AUDIO_RATE_96000) && config::status.audio.start);
  const auto running = audio::encoder::starts;
  assert(resume_audio(true, false, AUDIO_RATE_192000) && !config::status.audio.start && !audio::encoder::active);
  assert(audio::encoder::starts == running); // Stop with a changed format never opens the driver.
  assert(resume_audio(true, false) && audio::encoder::starts == running);
  assert(resume_audio(true) && config::status.audio.start);
  // A failed format clamp during RF switching also publishes the actual stopped state.
  assert(ble_open()); config::status.rf.mode = RF_MODE_BLE; start_old_audio();
  audio::encoder::failures = 1;
  assert(change_mode(RF_MODE_WIFI_LR, false));
  assert(!config::status.audio.start && !audio::encoder::active);
  assert(resume_audio(true) && config::status.audio.start && audio::encoder::active);
  wifi_close(); audio::encoder::off(); config::status.audio.start = false;
}

int main() {
  assert(ble_open());
  assert(bleIsOpen && bleSynced && bleAdvertisingPending && !bleIsAdvertising);
  advError = 1; ble_service_advertising();
  assert(advCalls == 1 && !bleIsAdvertising && bleAdvertisingPending && led::phase == led::LinkPhase::CONNECTING);
  clockMs += RF_LINK_RETRY_PERIOD_MS - 1; ble_service_advertising(); assert(advCalls == 1);
  ++clockMs; ble_service_advertising();
  assert(advCalls == 2 && bleIsAdvertising && !bleAdvertisingPending && controllerAdvertising);
  ble_gap_event failed{}; failed.type = BLE_GAP_EVENT_CONNECT; failed.connect.status = 2;
  const auto cancelled = bleReceiveRecovery.cancellations;
  controllerAdvertising = false; ble_gap_handler(&failed, nullptr);
  assert(bleReceiveRecovery.cancellations == cancelled); // Failed GAP connect has no valid handle.
  assert(!bleIsAdvertising && bleAdvertisingPending);
  clockMs += RF_LINK_RETRY_PERIOD_MS; ble_service_advertising();
  assert(bleIsAdvertising && controllerAdvertising);
  const unsigned registered = serverCalls;
  for (unsigned n = 0; n < 30; ++n) {
    ble_gap_event event{}; event.type = BLE_GAP_EVENT_CONNECT;
    controllerAdvertising = false; ble_gap_handler(&event, nullptr);
    assert(bleConnectionHandle == 1 && !bleIsAdvertising && serverCalls == registered);
    event.type = BLE_GAP_EVENT_DISCONNECT;
    ble_gap_handler(&event, nullptr);
    assert(bleConnectionHandle == BLE_HS_CONN_HANDLE_NONE && bleAdvertisingPending && !controllerAdvertising);
    clockMs += RF_LINK_RETRY_PERIOD_MS; ble_service_advertising();
    assert(bleIsAdvertising && controllerAdvertising);
  }
  queuedCommands = 4; blePeerMtu = 4096;
  assert(ble_close());
  assert(!bleIsOpen && !bleSynced && !bleIsAdvertising && !bleAdvertisingPending && !queuedCommands && !blePeerMtu);
  assert(queueResets == 1);
  earlySync = false; assert(ble_open());
  ble_service_advertising(); assert(!bleIsAdvertising);
  ble_on_sync(); ble_service_advertising(); assert(bleIsAdvertising);
  ble_on_reset(1); controllerAdvertising = false;
  assert(!bleSynced); ble_service_advertising(); assert(!bleIsAdvertising);
  ble_on_sync(); clockMs += RF_LINK_RETRY_PERIOD_MS; ble_service_advertising(); assert(bleIsAdvertising);
  const unsigned before = initCalls; stopError = 2;
  assert(!ble_open() && initCalls == before && bleIsOpen && !bleIsClosing);
  stopError = 0; assert(ble_close());
  serverError = 6; assert(!ble_open() && !bleIsOpen && !portInitialized);
  serverError = 0; initError = 8; assert(!ble_open() && !bleIsOpen);
  initError = 0; earlySync = true;
  for (unsigned n = 0; n < 30; ++n) { assert(ble_open()); ble_service_advertising(); assert(ble_close()); }
  clockMs = UINT32_MAX - 100; assert(ble_open()); advError = 1; ble_service_advertising();
  clockMs += RF_LINK_RETRY_PERIOD_MS; ble_service_advertising(); assert(bleIsAdvertising);
  assert(ble_close());
  wifiIsOpen = wifiDriverInitialized = wifiDriverStarted = wifiEventHandlerRegistered = wifiIPHandlerRegistered = true;
  wifiNetIF = &netif; wifi_close();
  assert(interfaceDestructions == 1 && !netif.driver && !netif.handlers && wifiNetIF == nullptr && !wifiIsOpen);
  wifi_close(); assert(interfaceDestructions == 1);
  switching_regression();
  failed_start_regression();
  std::puts("PASS: repeated BLE connection/stack cycles and WiFi cleanup");
}
