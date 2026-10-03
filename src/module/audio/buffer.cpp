#include "logger.h"
#include "module/audio/buffer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <cstddef>

// 循环缓冲区
static AudioData *data;
static uint8_t data_pointer;
static uint32_t data_number;
static bool data_present = false; // 已有已提交帧(区分空缓冲与序号自然回绕到0)
static uint8_t data_count = 0;
static AudioData *write_frame, *wifi_frame, *ble_frame;
static bool write_pending = false;
static bool wifi_frame_pending = false;
static SemaphoreHandle_t publication_mutex, sender_mutex;

// 顺序固定为发送状态锁 -> 发布锁；生产者只使用发布锁。
class BufferLock
{
  SemaphoreHandle_t mutex;
public:
  BufferLock(const BufferLock &) = delete;
  BufferLock &operator=(const BufferLock &) = delete;
  explicit BufferLock(SemaphoreHandle_t value) : mutex(value)
  {
    if (mutex == nullptr || xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE)
      mutex = nullptr;
  }
  ~BufferLock() { if (mutex != nullptr) xSemaphoreGive(mutex); }
  explicit operator bool() const { return mutex != nullptr; }
};

#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
static AudioTxBufferDebugStats wifi_debug_stats = {};
#endif

uint8_t *audio::buffer::getWritePointer(uint32_t packet_size, uint16_t pcm_size, AudioCodec codec,
                                        uint8_t level_l, uint8_t level_r)
{
  BufferLock lock(publication_mutex);
  if (!lock || data == nullptr || packet_size == 0 || packet_size > AUDIO_TRANSPORT_MAX_DATA_SIZE)
  {
    return nullptr;
  }
  AudioData *buffer = write_frame;
  buffer->num = data_number;
  buffer->size = packet_size;
  buffer->pcm_size = pcm_size;
  buffer->codec = codec;
  buffer->level_l = level_l;
  buffer->level_r = level_r;
  write_pending = true;
  return buffer->data;
}

void audio::buffer::commitWrite()
{
  BufferLock lock(publication_mutex);
  if (!lock || !write_pending)
    return;
  memcpy(&data[data_pointer], write_frame, offsetof(AudioData, data) + write_frame->size);
  write_pending = false;
  data_pointer = (data_pointer + 1) % AUDIO_BUFFER_MAX_BUFFER_SIZE;
  data_number++;
  if (data_count < AUDIO_BUFFER_MAX_BUFFER_SIZE) data_count++;
  data_present = true;
}

// 获取过去的第N个数据
static AudioData *getAudioData(uint8_t last)
{
  return &data[(data_pointer + AUDIO_BUFFER_MAX_BUFFER_SIZE - 1 - last) % AUDIO_BUFFER_MAX_BUFFER_SIZE];
}

static AudioData *getAudioDataFront()
{
  return getAudioData(0);
}

static AudioData *getAudioDataFromNumber(uint32_t number)
{
  const uint32_t now = getAudioDataFront()->num;
  if ((int32_t)(number - now) > 0) // 目标序号在最新帧之后(回绕安全)
  {
    return nullptr;
  }
  const uint32_t age = now - number;
  if (age >= data_count)
  {
    return nullptr;
  }
  AudioData *frame = getAudioData(static_cast<uint8_t>(age));
  return frame->num == number ? frame : nullptr;
}

uint8_t audio::buffer::getPointer()
{
  BufferLock lock(publication_mutex);
  return lock ? data_pointer : 0;
}

uint32_t audio::buffer::getNumber()
{
  BufferLock lock(publication_mutex);
  return lock && data_present ? getAudioDataFront()->num : 0;
}

// 发布锁内只复制已提交帧；分片、网络分配与重试使用发送端独立快照。
static bool snapshotFrame(AudioData &snapshot, bool started, uint32_t last,
                          uint32_t &backlog, uint32_t &skipped)
{
  BufferLock lock(publication_mutex);
  if (!lock || !data_present) return false;
  AudioData *newest = getAudioDataFront();
  const int32_t pending = started ? static_cast<int32_t>(newest->num - last) : 1;
  backlog = pending > 0 ? static_cast<uint32_t>(pending) : 0;
  if (pending <= 0) return false;
  AudioData *frame = started ? getAudioDataFromNumber(last + 1) : newest;
  if (frame == nullptr)
  {
    skipped = backlog - 1;
    frame = newest;
  }
  memcpy(&snapshot, frame, offsetof(AudioData, data) + frame->size);
  return true;
}

static uint32_t wifiLastNumber = 0;
static bool wifiStarted = false;
// 音量表仅在首分片携带；后续分片的全部数据区用于音频。
static void fillPacket(CompactAudioPacket &packet, const AudioData &audio, uint8_t part, bool wifi)
{
  const uint16_t capacity = wifi ? rf::audio_packet::WIFI_PAYLOAD_CAPACITY
                                 : rf::audio_packet::BLE_PAYLOAD_CAPACITY;
  const uint16_t frame_size = static_cast<uint16_t>(audio.size);
  const uint16_t size = rf::audio_packet::part_size(frame_size, part, capacity);
  packet.type = wifi ? PACKET_TYPE_WIFI_COMPACT_AUDIO : PACKET_TYPE_BLE_COMPACT_AUDIO;
  packet.number = audio.num;
  packet.frame_size = frame_size;
  packet.pcm_size = audio.pcm_size;
  packet.part_codec = rf::audio_packet::flags(part, audio.codec);
  if (part == 0)
  {
    packet.data[0] = audio.level_l;
    packet.data[1] = audio.level_r;
  }
  memcpy(packet.data + rf::audio_packet::level_size(part),
         audio.data + rf::audio_packet::part_offset(part, capacity), size);
}

uint8_t audio::buffer::getWiFiPacketFront(netbuf **buffers)
{
  BufferLock sender_lock(sender_mutex);
  if (!sender_lock || data == nullptr || buffers == nullptr)
  {
    return 0;
  }

  uint32_t backlog = 0, skipped = 0;
  if (!wifi_frame_pending)
  {
    if (!snapshotFrame(*wifi_frame, wifiStarted, wifiLastNumber, backlog, skipped))
      return 0;
    wifi_frame_pending = true;
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
    if (backlog > wifi_debug_stats.max_backlog) wifi_debug_stats.max_backlog = backlog;
    wifi_debug_stats.skipped_frames += skipped;
#endif
  }
  AudioData *audio = wifi_frame;

  if (!wifiStarted || (int32_t)(audio->num - wifiLastNumber) > 0) // 回绕安全的序号比较
  {
    const uint8_t part_max = rf::audio_packet::part_count(
        static_cast<uint16_t>(audio->size), rf::audio_packet::WIFI_PAYLOAD_CAPACITY);
    if (part_max == 0)
    {
      return 0;
    }
    // 创建每个包
    for (uint8_t part = 0; part < part_max; part++)
    {
      // 初始化结构体
      netbuf *buffer = NULL;
      buffer = netbuf_new();
      if (buffer == NULL)
      {
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
        wifi_debug_stats.allocation_errors++;
#endif
        // 释放之前已分配的资源
        for (uint8_t i = 0; i < part; i++)
        {
          netbuf_delete(buffers[i]);
          buffers[i] = nullptr;
        }
        LOGGER_WARN("Socket netbuf_new() malloc failed!");
        return 0;
      }
      buffers[part] = buffer;

      // 复制数据
      const uint16_t packet_size = rf::audio_packet::packet_size(
          static_cast<uint16_t>(audio->size), part, rf::audio_packet::WIFI_PAYLOAD_CAPACITY);
      CompactAudioPacket *packet = static_cast<CompactAudioPacket *>(netbuf_alloc(buffer, packet_size));
      if (packet == NULL)
      {
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
        wifi_debug_stats.allocation_errors++;
#endif
        // 释放当前buffer
        netbuf_delete(buffers[part]);
        buffers[part] = nullptr;
        // 释放之前已分配的buffers
        for (uint8_t i = 0; i < part; i++)
        {
          netbuf_delete(buffers[i]);
          buffers[i] = nullptr;
        }
        LOGGER_WARN("Socket netbuf_alloc() malloc failed!");
        return 0;
      }
      fillPacket(*packet, *audio, part, true);
    }
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
    wifi_debug_stats.frames++;
    wifi_debug_stats.parts += part_max;
    wifi_debug_stats.payload_bytes += audio->size;
#endif
    wifiLastNumber = audio->num; // 完整分包成功后才标记，分配失败可在下一轮重试。
    wifiStarted = true;
    wifi_frame_pending = false;
    return part_max;
  }
  else
  {
    return 0;
  }
}

#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
void audio::buffer::getWiFiDebugStats(AudioTxBufferDebugStats &stats)
{
  BufferLock lock(sender_mutex);
  if (!lock) { stats = {}; return; }
  stats = wifi_debug_stats;
  wifi_debug_stats = {};
}
#endif

static uint32_t bleLastNumber = 0;  // 最近已确认完成的帧号
static bool bleStarted = false;     // 是否已开始过发送(区分首帧选择逻辑)
static uint32_t bleSendNumber = 0;  // 正在发送的帧号
static uint8_t bleSendPart = 0;     // 下一个待发送的分片序号
static uint8_t bleSendPartMax = 0;  // 正在发送帧的总分片数

bool audio::buffer::getBLEPacket(CompactAudioPacket &packet)
{
  BufferLock sender_lock(sender_mutex);
  if (!sender_lock || data == nullptr)
  {
    return false;
  }

  // 当前帧已发完:选择下一帧(按序优先,积压超出历史窗口时跳到最新帧)
  if (bleSendPart >= bleSendPartMax)
  {
    uint32_t backlog = 0, skipped = 0;
    if (!snapshotFrame(*ble_frame, bleStarted, bleLastNumber, backlog, skipped)) return false;
    AudioData *audio = ble_frame;
    bleSendNumber = audio->num;
    bleSendPartMax = rf::audio_packet::part_count(
        static_cast<uint16_t>(audio->size), rf::audio_packet::BLE_PAYLOAD_CAPACITY);
    if (bleSendPartMax == 0)
    {
      bleSendPartMax = 1;
    }
    bleSendPart = 0;
  }

  // 填充分片(热路径零动态分配,缓冲由调用方提供)
  fillPacket(packet, *ble_frame, bleSendPart, false);
  return true;
}

void audio::buffer::confirmBLEPacketSent()
{
  BufferLock lock(sender_mutex);
  if (!lock || bleSendPart >= bleSendPartMax) return;
  bleSendPart++;
  if (bleSendPart >= bleSendPartMax)
  {
    // 整帧全部分片发送完成
    bleLastNumber = bleSendNumber;
    bleStarted = true;
  }
}

void audio::buffer::restart()
{
  BufferLock sender_lock(sender_mutex);
  BufferLock publication_lock(publication_mutex);
  if (!sender_lock || !publication_lock || data == nullptr) return;
  for (int i = 0; i < AUDIO_BUFFER_MAX_BUFFER_SIZE; i++)
  {
    data[i].num = 0;
    data[i].size = 0;
  }
  data_pointer = 0;
  data_number = 0;
  data_present = false;
  data_count = 0;
  write_pending = false;
  wifi_frame_pending = false;
  wifiLastNumber = 0;
  wifiStarted = false;
  bleLastNumber = 0;
  bleStarted = false;
  bleSendNumber = 0;
  bleSendPart = 0;
  bleSendPartMax = 0;
#if defined(BUILD_DEBUG) || defined(ENABLE_RUNTIME_DIAGNOSTICS)
  wifi_debug_stats = {};
#endif
}

void audio::buffer::setup()
{
  LOGGER_INFO("Audio Buffer is starting...");
  publication_mutex = xSemaphoreCreateMutex();
  sender_mutex = xSemaphoreCreateMutex();
  data = (AudioData *)heap_caps_malloc(sizeof(AudioData) * (AUDIO_BUFFER_MAX_BUFFER_SIZE + 3), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (data == nullptr || publication_mutex == nullptr || sender_mutex == nullptr)
  {
    if (publication_mutex != nullptr) vSemaphoreDelete(publication_mutex);
    if (sender_mutex != nullptr) vSemaphoreDelete(sender_mutex);
    publication_mutex = sender_mutex = nullptr;
    heap_caps_free(data);
    data = nullptr;
    LOGGER_ERROR("Audio Buffer allocation failed!");
    return;
  }
  write_frame = &data[AUDIO_BUFFER_MAX_BUFFER_SIZE];
  wifi_frame = write_frame + 1;
  ble_frame = write_frame + 2;
  restart();
  LOGGER_INFO("Audio Buffer is started!");
}
