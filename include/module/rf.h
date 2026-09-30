#pragma once

#include "config.h"
#include "module/rf_link_watch.h"
#include "module/rf_shutdown.h"

// 客户端状态发送频率
#define RF_CLIENT_STATUS_PERIOD RF_LINK_HEARTBEAT_PERIOD_MS

// 蓝牙
#define BLE_NAME "MicTx"
#define BLE_PACKET_LENGTH 251
#define BLE_PACKET_TIME 2120
#define BLE_L2CAP_PSM 0x1001
// CoC正常信用等待仅持续若干连接事件；超过此值视为通道丢失唤醒并重连。
#define BLE_TX_STALL_TIMEOUT 750 // ms
// 连续投递失败但未进入ESTALLED时同样可能是NimBLE通道状态卡死。
#define BLE_TX_RETRY_TIMEOUT 1000 // ms
// COC MTU决定信用窗口(初始信用=ceil(MTU/MPS),MPS=504):吞吐上限约为
// MTU/(信用往返时延2~3个连接事件),需远大于96KB/s音频码率,故取4096(信用=9)
#define BLE_L2CAP_MTU 4096
// 接收侧实际缓冲容量：紧凑音频 SDU 最大 496B，与 CoC MTU 的信用窗口解耦。
#define BLE_RECEIVE_DATA_MAX 512
// WiFi
#define WIFI_DRIVER_TASK_STACK 5120 // 实测默认3584B仅余约352B，增加内部RAM余量防止深调用溢出
#define WIFI_RECONNECT_INITIAL_DELAY RF_LINK_RETRY_PERIOD_MS // 可由接收器调整
#define WIFI_RECONNECT_MAX_DELAY 5000    // ms，保持后台重连而不重启整机
#define WIFI_SOCKET_RETRY_DELAY 1000     // ms，获取IP后创建本地socket失败的重试间隔
#define RF_STACK_RECOVERY_DELAY 5000     // ms，协议栈初始化失败后局部重建间隔
#define RF_RECEIVER_LOST_TIMEOUT_MS (RF_LINK_TIMEOUT_MS + RF_LINK_RECONNECT_GRACE_MS)
#define WIFI_STA_INACTIVE_SECONDS 3 // 驱动允许的最小值，应用层在 1s 内启动恢复
#define WIFI_IP_PROTOCOL 0xE9
#define WIFI_NO_PORT 0
#define WIFI_IP_HEAD_LEN 20

// 客户端状态
#define PACKET_CLIENT_STATUS_SIZE (sizeof(uint8_t) + sizeof(ClientStatusPacket))
enum PacketClientStatus : uint8_t
{
  PACKET_CLIENT_STATUS_OK = 0,
  PACKET_CLIENT_STATUS_ERROR_UNKNOW = 255,
};

// esp_audio_codec 2.6.2 的 ALAC magic cookie 为48字节（含24字节封装头）。
#define AUDIO_CODEC_SPEC_INFO_MAX_SIZE 48
struct __attribute__((packed)) AudioCodecInfo
{
  AudioCodec codec;
  AudioChannel channel;
  AudioRate rate;
  AudioBit bit;
  uint8_t spec_info_size;
  uint8_t spec_info[AUDIO_CODEC_SPEC_INFO_MAX_SIZE];
};
#define PACKET_CLIENT_CODEC_INFO_SIZE (sizeof(uint8_t) + sizeof(ClientCodecInfoPacket))
struct __attribute__((packed)) ClientCodecInfoPacket
{
  AudioCodecInfo info;
};
struct __attribute__((packed)) ClientStatusPacket
{
  PacketClientStatus status;
  uint8_t battery;             // 0..100=电量，254=USB 供电无确认电池，255=未知
  AudioGain gain; // 发射端当前实际增益(dB):自动增益/峰值减少模式下动态变化,供接收端跟踪
  int8_t temperature_celsius; // ESP32-S3 片上温度，INT8_MIN 表示读数不可用
  uint8_t charging;            // 1=外部供电且充电引脚有效，0=未充电
  RFLinkSettings timing;       // 回报实际采用的时间参数
};

// 服务端控制设备
#define PACKET_SERVER_CONTROL_RF_SIZE (sizeof(uint8_t) + sizeof(ServerControlRFPacket))
struct __attribute__((packed)) ServerControlRFPacket
{
  RFMode mode;
  RFText ssid;
  RFText password;
  RFLinkSettings timing;
};

// 服务端控制音频
#define PACKET_SERVER_CONTROL_AUDIO_SIZE (sizeof(uint8_t) + sizeof(ServerControlAudioPacket))
struct __attribute__((packed)) ServerControlAudioPacket
{
  bool start;
  AudioChannel channel;
  AudioRate rate;
  AudioBit bit;
  AudioCodec codec;
  AudioMode mode;
  AudioGain gain;
  bool lowLatency; // PCM1822 MD0:低延迟滤波器(仅96kHz及以下生效)
  bool dre;        // PCM1822 MD1:动态范围增强DRE(仅48kHz及以下生效)
  OpusSettings opus;
};
static_assert(sizeof(OpusSettings) == 6, "Opus settings wire format changed");
static_assert(sizeof(ClientStatusPacket) == 15, "Client status wire format changed");
static_assert(sizeof(ServerControlRFPacket) == 75, "RF control wire format changed");

// WIFI传输包
#define PACKET_WIFI_AUDIO_HEAD_SIZE (sizeof(uint8_t) + sizeof(WiFiAudioPacket) - PACKET_WIFI_AUDIO_DATA_MAX_SIZE)
#define PACKET_WIFI_AUDIO_DATA_MAX_SIZE 1420
struct __attribute__((packed)) WiFiAudioPacket
{
  uint16_t size;
  uint16_t frame_size;
  uint16_t pcm_size;
  uint32_t number;
  uint8_t part;
  AudioCodec codec;
  uint32_t peak_l;
  uint32_t peak_r;
  uint8_t data[PACKET_WIFI_AUDIO_DATA_MAX_SIZE];
};

// BLE传输包
#define PACKET_BLE_AUDIO_HEAD_SIZE (sizeof(uint8_t) + sizeof(BLEAudioPacket) - PACKET_BLE_AUDIO_DATA_MAX_SIZE)
#define PACKET_BLE_AUDIO_DATA_MAX_SIZE 384
struct __attribute__((packed)) BLEAudioPacket
{
  uint16_t size;
  uint16_t frame_size;
  uint16_t pcm_size;
  uint32_t number;
  uint8_t part;
  AudioCodec codec;
  uint32_t peak_l;
  uint32_t peak_r;
  uint8_t data[PACKET_BLE_AUDIO_DATA_MAX_SIZE];
};

// 统一协议
enum PacketType : uint8_t
{
  PACKET_TYPE_WIFI_AUDIO = 0,
  PACKET_TYPE_BLE_AUDIO = 1,
  PACKET_TYPE_CLIENT_ACK = 2,
  PACKET_TYPE_SERVER_ACK = 3,
  PACKET_TYPE_CLIENT_STATUS = 4,
  PACKET_TYPE_SERVER_CONTROL_RF = 5,
  PACKET_TYPE_SERVER_CONTROL_AUDIO = 6,
  PACKET_TYPE_CLIENT_CODEC_INFO = 7,
  PACKET_TYPE_WIFI_COMPACT_AUDIO = 8,
  PACKET_TYPE_BLE_COMPACT_AUDIO = 9,
  PACKET_TYPE_SERVER_DEVELOPER = 10,
  PACKET_TYPE_CLIENT_DEVELOPER_ACK = 11,
  PACKET_TYPE_CLIENT_SHUTDOWN = 12,
  PACKET_TYPE_SERVER_SHUTDOWN_ACK = 13,
};
struct __attribute__((packed)) Packet
{
  PacketType type; // 标识是哪个包
  union
  {
    // 音频包
    WiFiAudioPacket audioDataWiFi;
    BLEAudioPacket audioDataBLE;
    // 状态配置包
    ClientStatusPacket clientStatus;
    ClientCodecInfoPacket clientCodecInfo;
    ServerControlRFPacket serverControlRF;
    ServerControlAudioPacket serverControlAudio;
  } packet;
};

namespace rf
{
  void setup();
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
  void debug_log_snapshot();
#endif
  // 是否与接收器保持连接(BLE通道已建立或WiFi socket可用)
  bool isConnected();
  // 电源任务只发布请求；通知重发和确认收取由 RF 任务拥有。
  void requestShutdown();
}
