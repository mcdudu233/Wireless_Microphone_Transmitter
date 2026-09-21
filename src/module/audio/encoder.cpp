#include "config.h"
#include "logger.h"
#include "module/audio/power.h"
#include "module/audio/encoder.h"
#include "module/audio/buffer.h"

#include <atomic>
#include "cctype"
#include "driver/i2s_std.h"
#include "esp_ae_bit_cvt.h"
#include "esp_ae_ch_cvt.h"
#include "esp_alac_enc.h"
#include "esp_opus_enc.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"

static_assert(TASK_AUDIO_ENCODER_SECONDARY_PRIORITY < TASK_RF_PRIORITY,
              "Secondary audio encoder must not block the RF task");

// I2S 参数
static const i2s_chan_config_t i2s_chan_cfg = {
    .id = I2S_NUM_AUTO,
    .role = I2S_ROLE_MASTER,
    .dma_desc_num = AUDIO_ENCODER_POLLING_CYCLE, // 多少个DMA
    .dma_frame_num = 384,                        // 每个DMA大小 可以保存2ms数据
    .auto_clear_after_cb = false,
    .auto_clear_before_cb = false,
    .allow_pd = false,
    .intr_priority = 0,
};
static const i2s_std_gpio_config_t i2s_gpio_cfg = {
    .mclk = I2S_GPIO_UNUSED,
    .bclk = AUDIO_ENCODER_CLK,
    .ws = AUDIO_ENCODER_WS,
    .dout = I2S_GPIO_UNUSED,
    .din = AUDIO_ENCODER_SD,
    .invert_flags = {
        .mclk_inv = false,
        .bclk_inv = false,
        .ws_inv = false,
    },
};
static const i2s_std_slot_config_t i2s_slot_cfg = {
    .data_bit_width = I2S_DATA_BIT_WIDTH_32BIT,
    .slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT,
    .slot_mode = I2S_SLOT_MODE_STEREO,
    .slot_mask = I2S_STD_SLOT_BOTH,
    .ws_width = I2S_SLOT_BIT_WIDTH_32BIT,
    .ws_pol = false,
    .bit_shift = true,
    .left_align = true,
    .big_endian = false,
    .bit_order_lsb = false,
};

// 原始数据
static uint32_t *i2s_data1;
static uint32_t *i2s_data2;
// 临时数据
static AudioChannel i2s_channel;
static AudioRate i2s_rate;
static AudioBit i2s_bit;
static AudioCodec i2s_codec;
static AudioMode i2s_mode;
static AudioGain i2s_gain;
// PCM1822输入增强(已按芯片能力收敛):MD0低延迟滤波器≤96kHz,MD1动态范围增强≤48kHz
static bool i2s_low_latency;
static bool i2s_dre;

// 音频处理
static i2s_chan_handle_t i2s_rx_handle;
static esp_ae_bit_cvt_handle_t bit_cvt_handle = NULL;
static esp_ae_ch_cvt_handle_t ch_cvt_handle = NULL;
static void *codec_handle = nullptr;
static void *secondary_codec_handle = nullptr;
static uint8_t *codec_output_data = nullptr;
static uint32_t codec_input_size = 0;
static uint32_t codec_output_size = 0;
static AudioCodecInfo codec_info = {};
static uint32_t codec_info_revision = 0;

// 高带宽ALAC采用两个独立编码实例交错处理连续帧。主任务在CPU1编码一帧，
// 下一帧复制到内部RAM交给CPU0；随后按捕获顺序统一发布，线上协议与接收端均无需改变。
struct DualCodecJob
{
  uint8_t *pcm;
  uint8_t *encoded;
  uint32_t pcm_size;
  uint32_t encoded_size;
  uint32_t peak_l;
  uint32_t peak_r;
  uint32_t process_us;
  uint32_t stack_min_free;
  bool success;
};

struct DualCodecResult
{
  uint32_t encoded_size;
  uint32_t process_us;
  uint32_t stack_min_free;
  bool success;
};

static DualCodecJob dual_codec_job = {};
static QueueHandle_t dual_codec_queue = nullptr;
static QueueHandle_t dual_codec_done_queue = nullptr;
static bool dual_worker_ready = false;
static bool dual_codec_enabled = false;
static bool dual_job_pending = false;
static bool dual_offload_next = false;
static constexpr uint32_t DUAL_CODEC_FRAME_BUDGET_US = AUDIO_ENCODER_POLLING_CYCLE * 2U * 1000U;
// 音频任务会持续使用I2S和效果器句柄，控制任务重配时必须等待当前帧处理完成，
// 否则关闭句柄会与esp_ae_*_process并发并触发use-after-free。
static SemaphoreHandle_t encoder_mutex = NULL;
// 音频任务持续按DMA节拍运行且会立即重获互斥锁。记录等待中的控制调用，
// 使音频任务在帧边界主动让出CPU，避免跨核RF任务永久饥饿。
static std::atomic_uint32_t encoder_control_waiters{0};

static volatile bool powerOn = false;

static bool finishDualCodecJobLocked(bool publish, DualCodecResult *result);

static bool shouldUseDualCodec(AudioCodec codec, AudioRate rate, AudioBit bit, AudioChannel channel)
{
  if (codec != AUDIO_CODEC_ALAC)
    return false;
  const uint32_t frame_size = static_cast<uint32_t>(rate) * static_cast<uint32_t>(bit) *
                              static_cast<uint32_t>(channel) * AUDIO_ENCODER_POLLING_CYCLE / 8000U;
  // 96kHz/32bit/双声道(3840B/帧)实测单核稳定；更高带宽自动启用双实例。
  return frame_size > 3840U;
}

static void closeCodecLocked()
{
  finishDualCodecJobLocked(false, nullptr);
  dual_codec_enabled = false;
  dual_offload_next = false;
  if (secondary_codec_handle != nullptr)
  {
    esp_alac_enc_close(secondary_codec_handle);
    secondary_codec_handle = nullptr;
  }
  if (codec_handle != nullptr)
  {
    if (i2s_codec == AUDIO_CODEC_ALAC)
      esp_alac_enc_close(codec_handle);
    else if (i2s_codec == AUDIO_CODEC_OPUS)
      esp_opus_enc_close(codec_handle);
    codec_handle = nullptr;
  }
  codec_input_size = 0;
  codec_output_size = 0;
}

static bool openCodecLocked(AudioCodec codec, AudioRate rate, AudioBit bit, AudioChannel channel)
{
  closeCodecLocked();
  memset(&codec_info, 0, sizeof(codec_info));
  codec_info.codec = codec;
  codec_info.rate = rate;
  codec_info.bit = bit;
  codec_info.channel = channel;
  i2s_codec = codec;
  dual_codec_enabled = false;
  dual_offload_next = false;

  if (!audio_codec_supported(codec, rate, bit, channel))
    return false;
  if (codec == AUDIO_CODEC_NONE)
  {
    ++codec_info_revision;
    return true;
  }

  esp_audio_err_t result = ESP_AUDIO_ERR_FAIL;
  int input_size = 0;
  int output_size = 0;
  if (codec == AUDIO_CODEC_ALAC)
  {
    esp_alac_enc_config_t cfg = ESP_ALAC_ENC_CONFIG_DEFAULT();
    cfg.sample_rate = static_cast<int>(rate);
    cfg.channel = static_cast<uint8_t>(channel);
    cfg.bits_per_sample = static_cast<uint8_t>(bit);
    cfg.fast_mode = true;
    cfg.frame_samples = static_cast<int>(rate) * AUDIO_ENCODER_POLLING_CYCLE / 1000;
    result = esp_alac_enc_open(&cfg, sizeof(cfg), &codec_handle);
    if (result == ESP_AUDIO_ERR_OK)
      result = esp_alac_enc_get_frame_size(codec_handle, &input_size, &output_size);
  }
  else
  {
    esp_opus_enc_config_t cfg = ESP_OPUS_ENC_CONFIG_DEFAULT();
    cfg.sample_rate = static_cast<int>(rate);
    cfg.channel = static_cast<int>(channel);
    cfg.bits_per_sample = static_cast<int>(bit);
    cfg.bitrate = ESP_OPUS_BITRATE_AUTO;
    cfg.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_5_MS;
    cfg.application_mode = ESP_OPUS_ENC_APPLICATION_LOWDELAY;
    cfg.complexity = 0;
    cfg.enable_fec = false;
    cfg.enable_dtx = false;
    cfg.enable_vbr = true;
    result = esp_opus_enc_open(&cfg, sizeof(cfg), &codec_handle);
    if (result == ESP_AUDIO_ERR_OK)
      result = esp_opus_enc_get_frame_size(codec_handle, &input_size, &output_size);
  }
  const uint32_t expected_input = static_cast<uint32_t>(rate) * static_cast<uint32_t>(bit) *
                                  static_cast<uint32_t>(channel) * AUDIO_ENCODER_POLLING_CYCLE / 8000U;
  if (result != ESP_AUDIO_ERR_OK || input_size != static_cast<int>(expected_input) || output_size <= 0 ||
      output_size > AUDIO_TRANSPORT_MAX_DATA_SIZE)
  {
    LOGGER_WARN("Audio codec open failed: codec=%u err=%d in=%d expected=%lu out=%d.",
                static_cast<unsigned int>(codec), static_cast<int>(result), input_size,
                static_cast<unsigned long>(expected_input), output_size);
    closeCodecLocked();
    return false;
  }
  codec_input_size = static_cast<uint32_t>(input_size);
  codec_output_size = static_cast<uint32_t>(output_size);

  if (codec == AUDIO_CODEC_ALAC)
  {
    esp_audio_enc_info_t info = {};
    const esp_audio_err_t info_result = esp_alac_enc_get_info(codec_handle, &info);
    if (info_result != ESP_AUDIO_ERR_OK || info.codec_spec_info == nullptr || info.spec_info_len == 0 ||
        info.spec_info_len > AUDIO_CODEC_SPEC_INFO_MAX_SIZE)
    {
      LOGGER_WARN("Audio codec info invalid: codec=%u err=%d spec=%lu max=%u.",
                  static_cast<unsigned int>(codec), static_cast<int>(info_result),
                  static_cast<unsigned long>(info.spec_info_len),
                  static_cast<unsigned int>(AUDIO_CODEC_SPEC_INFO_MAX_SIZE));
      closeCodecLocked();
      return false;
    }
    codec_info.spec_info_size = static_cast<uint8_t>(info.spec_info_len);
    if (info.spec_info_len > 0)
      memcpy(codec_info.spec_info, info.codec_spec_info, info.spec_info_len);

    if (shouldUseDualCodec(codec, rate, bit, channel))
    {
      if (!dual_worker_ready)
      {
        LOGGER_WARN("Audio dual-core codec worker is unavailable.");
        closeCodecLocked();
        return false;
      }
      esp_alac_enc_config_t secondary_cfg = ESP_ALAC_ENC_CONFIG_DEFAULT();
      secondary_cfg.sample_rate = static_cast<int>(rate);
      secondary_cfg.channel = static_cast<uint8_t>(channel);
      secondary_cfg.bits_per_sample = static_cast<uint8_t>(bit);
      secondary_cfg.fast_mode = true;
      secondary_cfg.frame_samples = static_cast<int>(rate) * AUDIO_ENCODER_POLLING_CYCLE / 1000;
      int secondary_input_size = 0;
      int secondary_output_size = 0;
      esp_audio_enc_info_t secondary_info = {};
      esp_audio_err_t secondary_result = esp_alac_enc_open(
          &secondary_cfg, sizeof(secondary_cfg), &secondary_codec_handle);
      if (secondary_result == ESP_AUDIO_ERR_OK)
        secondary_result = esp_alac_enc_get_frame_size(
            secondary_codec_handle, &secondary_input_size, &secondary_output_size);
      if (secondary_result == ESP_AUDIO_ERR_OK)
        secondary_result = esp_alac_enc_get_info(secondary_codec_handle, &secondary_info);
      const bool matching_instance = secondary_result == ESP_AUDIO_ERR_OK &&
                                     secondary_input_size == input_size &&
                                     secondary_output_size == output_size &&
                                     secondary_info.codec_spec_info != nullptr &&
                                     secondary_info.spec_info_len == info.spec_info_len &&
                                     memcmp(secondary_info.codec_spec_info, info.codec_spec_info,
                                            info.spec_info_len) == 0;
      if (!matching_instance)
      {
        LOGGER_WARN("Audio secondary ALAC codec mismatch: err=%d in=%d/%d out=%d/%d spec=%lu/%lu.",
                    static_cast<int>(secondary_result), secondary_input_size, input_size,
                    secondary_output_size, output_size,
                    static_cast<unsigned long>(secondary_info.spec_info_len),
                    static_cast<unsigned long>(info.spec_info_len));
        closeCodecLocked();
        return false;
      }
      xQueueReset(dual_codec_queue);
      xQueueReset(dual_codec_done_queue);
      dual_codec_enabled = true;
    }
  }
  ++codec_info_revision;
  LOGGER_INFO("Audio codec opened: codec=%u pcm=%lu encoded_max=%lu spec=%u cores=%u.",
              static_cast<unsigned int>(codec), static_cast<unsigned long>(codec_input_size),
              static_cast<unsigned long>(codec_output_size), codec_info.spec_info_size,
              dual_codec_enabled ? 2U : 1U);
  return true;
}

static bool encodeFrame(const uint8_t *pcm, uint32_t pcm_size, const uint8_t *&encoded,
                        uint32_t &encoded_size)
{
  if (i2s_codec == AUDIO_CODEC_NONE)
  {
    encoded = pcm;
    encoded_size = pcm_size;
    return true;
  }
  if (codec_handle == nullptr || pcm_size != codec_input_size || codec_output_data == nullptr)
    return false;
  esp_audio_enc_in_frame_t input = {const_cast<uint8_t *>(pcm), pcm_size};
  esp_audio_enc_out_frame_t output = {codec_output_data, codec_output_size, 0, 0};
  const esp_audio_err_t result = i2s_codec == AUDIO_CODEC_ALAC
                                     ? esp_alac_enc_process(codec_handle, &input, &output)
                                     : esp_opus_enc_process(codec_handle, &input, &output);
  if (result != ESP_AUDIO_ERR_OK || output.encoded_bytes == 0 ||
      output.encoded_bytes > AUDIO_TRANSPORT_MAX_DATA_SIZE)
    return false;
  encoded = codec_output_data;
  encoded_size = output.encoded_bytes;
  return true;
}

static void publishEncodedFrame(const uint8_t *encoded, uint32_t encoded_size, uint16_t pcm_size,
                                uint32_t peak_l, uint32_t peak_r)
{
  uint8_t *data = audio::buffer::getWritePointer(encoded_size, pcm_size, i2s_codec, peak_l, peak_r);
  if (data != nullptr)
  {
    memcpy(data, encoded, encoded_size);
    audio::buffer::commitWrite();
  }
  else
  {
    LOGGER_WARN("Audio transport frame too large: %lu.", static_cast<unsigned long>(encoded_size));
  }
}

static void dualCodecHandle(void *arg)
{
  (void)arg;
  uint8_t token = 0;
  while (true)
  {
    if (xQueueReceive(dual_codec_queue, &token, portMAX_DELAY) != pdTRUE)
      continue;
    const uint32_t started = micros();
    esp_audio_enc_in_frame_t input = {dual_codec_job.pcm, dual_codec_job.pcm_size};
    esp_audio_enc_out_frame_t output = {
        dual_codec_job.encoded, AUDIO_TRANSPORT_MAX_DATA_SIZE, 0, 0};
    const esp_audio_err_t result = secondary_codec_handle != nullptr
                                       ? esp_alac_enc_process(secondary_codec_handle, &input, &output)
                                       : ESP_AUDIO_ERR_INVALID_PARAMETER;
    dual_codec_job.process_us = micros() - started;
    dual_codec_job.stack_min_free = uxTaskGetStackHighWaterMark(nullptr);
    dual_codec_job.encoded_size = output.encoded_bytes;
    dual_codec_job.success = result == ESP_AUDIO_ERR_OK && output.encoded_bytes > 0 &&
                             output.encoded_bytes <= AUDIO_TRANSPORT_MAX_DATA_SIZE;
    xQueueSend(dual_codec_done_queue, &token, portMAX_DELAY);
  }
}

static bool submitDualCodecJob(const uint8_t *pcm, uint32_t pcm_size,
                               uint32_t peak_l, uint32_t peak_r)
{
  if (!dual_codec_enabled || dual_job_pending || pcm == nullptr || pcm_size != codec_input_size)
    return false;
  memcpy(dual_codec_job.pcm, pcm, pcm_size);
  dual_codec_job.pcm_size = pcm_size;
  dual_codec_job.encoded_size = 0;
  dual_codec_job.peak_l = peak_l;
  dual_codec_job.peak_r = peak_r;
  dual_codec_job.process_us = 0;
  dual_codec_job.stack_min_free = 0;
  dual_codec_job.success = false;
  const uint8_t token = 1;
  if (xQueueSend(dual_codec_queue, &token, 0) != pdTRUE)
    return false;
  dual_job_pending = true;
  return true;
}

static bool finishDualCodecJobLocked(bool publish, DualCodecResult *result)
{
  if (result != nullptr)
    *result = {};
  if (!dual_job_pending)
    return true;
  uint8_t token = 0;
  if (xQueueReceive(dual_codec_done_queue, &token, portMAX_DELAY) != pdTRUE)
    return false;
  dual_job_pending = false;
  if (result != nullptr)
  {
    result->encoded_size = dual_codec_job.encoded_size;
    result->process_us = dual_codec_job.process_us;
    result->stack_min_free = dual_codec_job.stack_min_free;
    result->success = dual_codec_job.success;
  }
  if (publish && dual_codec_job.success)
  {
    publishEncodedFrame(dual_codec_job.encoded, dual_codec_job.encoded_size,
                        static_cast<uint16_t>(dual_codec_job.pcm_size),
                        dual_codec_job.peak_l, dual_codec_job.peak_r);
  }
  return dual_codec_job.success;
}

// 当前实际生效增益(dB):命令值由i2s_gain保存,自动/峰值减少算法动态下调时同步更新,
// 供状态包上报给接收端(rf任务读,int8_t原子读取)
static volatile AudioGain encoderGain = 0;

static bool encoderControlTake()
{
  encoder_control_waiters.fetch_add(1, std::memory_order_release);
  if (xSemaphoreTake(encoder_mutex, portMAX_DELAY) == pdTRUE)
  {
    return true;
  }
  encoder_control_waiters.fetch_sub(1, std::memory_order_release);
  return false;
}

static void encoderControlGive()
{
  xSemaphoreGive(encoder_mutex);
  encoder_control_waiters.fetch_sub(1, std::memory_order_release);
}

static void encoderTaskGive()
{
  xSemaphoreGive(encoder_mutex);
  if (encoder_control_waiters.load(std::memory_order_acquire) != 0)
  {
    // 等待方运行在另一个核心；短暂阻塞可保证其在本任务再次取锁前获得锁。
    vTaskDelay(1);
  }
}

#ifdef BUILD_DEBUG
static void logI2SClock(i2s_chan_handle_t handle, uint32_t requested_rate, uint32_t mclk_multiple)
{
  i2s_chan_info_t info = {};
  i2s_tuning_info_t tuning = {};
  const esp_err_t info_result = i2s_channel_get_info(handle, &info);
  const esp_err_t tuning_result = i2s_channel_tune_rate(handle, nullptr, &tuning);
  if (info_result != ESP_OK || tuning_result != ESP_OK || mclk_multiple == 0)
  {
    LOGGER_INFO("Audio Encoder I2S clock query failed: info=%s tuning=%s",
                esp_err_to_name(info_result), esp_err_to_name(tuning_result));
    return;
  }

  const uint64_t effective_millihz = static_cast<uint64_t>(tuning.curr_mclk_hz) * 1000ULL / mclk_multiple;
  LOGGER_INFO("Audio Encoder I2S clock requested=%luHz source=%u sclk=%lu mclk=%ld bclk=%lu effective=%lu.%03luHz dma=%lu water=%lu%%",
              static_cast<unsigned long>(requested_rate), static_cast<unsigned int>(info.clk_src),
              static_cast<unsigned long>(info.sclk_hz), static_cast<long>(tuning.curr_mclk_hz),
              static_cast<unsigned long>(info.bclk_hz),
              static_cast<unsigned long>(effective_millihz / 1000ULL),
              static_cast<unsigned long>(effective_millihz % 1000ULL),
              static_cast<unsigned long>(info.total_dma_buf_size),
              static_cast<unsigned long>(tuning.water_mark));
}
#endif

#ifdef BUILD_DEBUG
struct RawPcmStats
{
  uint32_t left_peak;
  uint32_t right_peak;
  int64_t left_sum;
  int64_t right_sum;
  uint32_t sample_pairs;
  uint32_t zero_samples;
  uint32_t clipped_samples;
};

struct EncoderDebugSnapshot
{
  bool ready;
  bool on;
  uint8_t codec;
  uint8_t cores;
  uint8_t mode;
  int8_t gain;
  int32_t auto_gain_tenths;
  uint32_t left_peak;
  uint32_t right_peak;
  int32_t left_dc;
  int32_t right_dc;
  uint32_t zero_permille;
  uint32_t clipped_samples;
  uint32_t output_peak;
  uint32_t frames_read;
  uint32_t primary_frames;
  uint32_t primary_average_us;
  uint32_t primary_max_us;
  uint32_t secondary_frames;
  uint32_t secondary_average_us;
  uint32_t secondary_max_us;
  uint32_t secondary_overruns;
  uint32_t secondary_stack_min_free;
  uint32_t pcm_bytes;
  uint32_t bytes_sent;
  uint32_t read_errors;
  uint32_t read_wait_average_us;
  uint32_t read_wait_max_us;
  uint32_t process_errors;
  uint32_t process_max_us;
};

static portMUX_TYPE encoder_debug_mux = portMUX_INITIALIZER_UNLOCKED;
static EncoderDebugSnapshot encoder_debug_snapshot = {};

void audio::encoder::debug_log_snapshot()
{
  EncoderDebugSnapshot snapshot = {};
  portENTER_CRITICAL(&encoder_debug_mux);
  if (encoder_debug_snapshot.ready)
  {
    snapshot = encoder_debug_snapshot;
    encoder_debug_snapshot.ready = false;
  }
  portEXIT_CRITICAL(&encoder_debug_mux);
  if (!snapshot.ready)
    return;
  const uint32_t encoded_ratio_permille = snapshot.pcm_bytes > 0
                                              ? static_cast<uint32_t>(static_cast<uint64_t>(snapshot.bytes_sent) * 1000U /
                                                                      snapshot.pcm_bytes)
                                              : 0;
  const uint32_t saving_permille = encoded_ratio_permille < 1000U ? 1000U - encoded_ratio_permille : 0;
  LOGGER_INFO("Audio capture on=%u codec=%u cores=%u mode=%u gain=%d agc_gain=%ld.%01lddB raw_l_peak=%lu raw_r_peak=%lu raw_l_dc=%ld raw_r_dc=%ld zero=%lu.%lu%% clip=%lu output_peak=%lu frames=%lu primary_frames=%lu primary_avg_us=%lu primary_max_us=%lu secondary_frames=%lu secondary_avg_us=%lu secondary_max_us=%lu secondary_overruns=%lu secondary_stack_min=%luB pcm_bytes=%lu encoded_bytes=%lu encoded_ratio=%lu.%lu%% saving=%lu.%lu%% read_errors=%lu read_avg_us=%lu read_max_us=%lu process_errors=%lu process_max_us=%lu",
              snapshot.on ? 1U : 0U, static_cast<unsigned int>(snapshot.codec),
              static_cast<unsigned int>(snapshot.cores), static_cast<unsigned int>(snapshot.mode),
              static_cast<int>(snapshot.gain),
              static_cast<long>(snapshot.auto_gain_tenths / 10),
              static_cast<long>(labs(snapshot.auto_gain_tenths % 10)),
              static_cast<unsigned long>(snapshot.left_peak), static_cast<unsigned long>(snapshot.right_peak),
              static_cast<long>(snapshot.left_dc), static_cast<long>(snapshot.right_dc),
              static_cast<unsigned long>(snapshot.zero_permille / 10U),
              static_cast<unsigned long>(snapshot.zero_permille % 10U),
              static_cast<unsigned long>(snapshot.clipped_samples),
              static_cast<unsigned long>(snapshot.output_peak),
              static_cast<unsigned long>(snapshot.frames_read),
              static_cast<unsigned long>(snapshot.primary_frames),
              static_cast<unsigned long>(snapshot.primary_average_us),
              static_cast<unsigned long>(snapshot.primary_max_us),
              static_cast<unsigned long>(snapshot.secondary_frames),
              static_cast<unsigned long>(snapshot.secondary_average_us),
              static_cast<unsigned long>(snapshot.secondary_max_us),
              static_cast<unsigned long>(snapshot.secondary_overruns),
              static_cast<unsigned long>(snapshot.secondary_stack_min_free),
              static_cast<unsigned long>(snapshot.pcm_bytes),
              static_cast<unsigned long>(snapshot.bytes_sent),
              static_cast<unsigned long>(encoded_ratio_permille / 10U),
              static_cast<unsigned long>(encoded_ratio_permille % 10U),
              static_cast<unsigned long>(saving_permille / 10U),
              static_cast<unsigned long>(saving_permille % 10U),
              static_cast<unsigned long>(snapshot.read_errors),
              static_cast<unsigned long>(snapshot.read_wait_average_us),
              static_cast<unsigned long>(snapshot.read_wait_max_us),
              static_cast<unsigned long>(snapshot.process_errors),
              static_cast<unsigned long>(snapshot.process_max_us));
}

static void updateRawPcmStats(const uint32_t *pcm, size_t size, RawPcmStats &stats)
{
  const size_t sample_pairs = size / (sizeof(uint32_t) * AUDIO_ENCODER_CHANNEL);
  for (size_t i = 0; i < sample_pairs; i++)
  {
    const int32_t left = static_cast<int32_t>(pcm[i * AUDIO_ENCODER_CHANNEL]);
    const int32_t right = static_cast<int32_t>(pcm[i * AUDIO_ENCODER_CHANNEL + 1]);
    const uint32_t left_magnitude = static_cast<uint32_t>(left < 0 ? -static_cast<int64_t>(left) : left);
    const uint32_t right_magnitude = static_cast<uint32_t>(right < 0 ? -static_cast<int64_t>(right) : right);

    if (left_magnitude > stats.left_peak)
    {
      stats.left_peak = left_magnitude;
    }
    if (right_magnitude > stats.right_peak)
    {
      stats.right_peak = right_magnitude;
    }
    stats.left_sum += left;
    stats.right_sum += right;
    stats.zero_samples += (left == 0) + (right == 0);
    stats.clipped_samples += (left_magnitude >= 0x7F000000U) + (right_magnitude >= 0x7F000000U);
  }
  stats.sample_pairs += sample_pairs;
}

static uint32_t getPcmPeak(const uint8_t *pcm, size_t size, AudioBit bit)
{
  uint32_t peak = 0;
  const size_t bytes_per_sample = static_cast<size_t>(bit) / 8;
  for (size_t offset = 0; bytes_per_sample > 0 && offset + bytes_per_sample <= size; offset += bytes_per_sample)
  {
    int64_t sample = 0;
    if (bit == AUDIO_BIT_16)
    {
      sample = static_cast<int16_t>(static_cast<uint16_t>(pcm[offset]) |
                                    (static_cast<uint16_t>(pcm[offset + 1]) << 8));
    }
    else if (bit == AUDIO_BIT_24)
    {
      int32_t value = static_cast<int32_t>(pcm[offset]) |
                      (static_cast<int32_t>(pcm[offset + 1]) << 8) |
                      (static_cast<int32_t>(pcm[offset + 2]) << 16);
      if ((value & 0x00800000) != 0)
      {
        value |= 0xFF000000;
      }
      sample = value;
    }
    else
    {
      sample = static_cast<int32_t>(static_cast<uint32_t>(pcm[offset]) |
                                    (static_cast<uint32_t>(pcm[offset + 1]) << 8) |
                                    (static_cast<uint32_t>(pcm[offset + 2]) << 16) |
                                    (static_cast<uint32_t>(pcm[offset + 3]) << 24));
    }

    const uint32_t magnitude = static_cast<uint32_t>(sample < 0 ? -sample : sample);
    if (magnitude > peak)
    {
      peak = magnitude;
    }
  }
  return peak;
}
#endif

static int32_t readPcmSample(const uint8_t *pcm, AudioBit bit)
{
  if (bit == AUDIO_BIT_16)
    return static_cast<int16_t>(static_cast<uint16_t>(pcm[0]) |
                                (static_cast<uint16_t>(pcm[1]) << 8));
  if (bit == AUDIO_BIT_24)
  {
    int32_t value = static_cast<int32_t>(pcm[0]) | (static_cast<int32_t>(pcm[1]) << 8) |
                    (static_cast<int32_t>(pcm[2]) << 16);
    return (value & 0x00800000) != 0 ? value | static_cast<int32_t>(0xFF000000) : value;
  }
  return static_cast<int32_t>(static_cast<uint32_t>(pcm[0]) |
                              (static_cast<uint32_t>(pcm[1]) << 8) |
                              (static_cast<uint32_t>(pcm[2]) << 16) |
                              (static_cast<uint32_t>(pcm[3]) << 24));
}

static void getPcmPeaks(const uint8_t *pcm, size_t size, AudioBit bit, AudioChannel channel,
                        uint32_t &peak_l, uint32_t &peak_r)
{
  peak_l = 0;
  peak_r = 0;
  const size_t bytes_per_sample = static_cast<size_t>(bit) / 8;
  const size_t channels = static_cast<size_t>(channel);
  const size_t frame_bytes = bytes_per_sample * channels;
  for (size_t offset = 0; frame_bytes > 0 && offset + frame_bytes <= size; offset += frame_bytes)
  {
    const int64_t left = readPcmSample(pcm + offset, bit);
    const uint32_t left_magnitude = static_cast<uint32_t>(left < 0 ? -left : left);
    if (left_magnitude > peak_l)
      peak_l = left_magnitude;
    if (channel == AUDIO_CHANNEL_STEREO)
    {
      const int64_t right = readPcmSample(pcm + offset + bytes_per_sample, bit);
      const uint32_t right_magnitude = static_cast<uint32_t>(right < 0 ? -right : right);
      if (right_magnitude > peak_r)
        peak_r = right_magnitude;
    }
  }
  if (channel == AUDIO_CHANNEL_SINGLE)
    peak_r = peak_l;
}

static float dBFromV(float v)
{
  return 20.0f * log10f(v);
}

// 线性增益(正增益=放大,负增益=衰减,0dB直接旁路)。
// 取代esp_ae_alc:该库对正增益执行峰值跟踪AGC,且输入低于约-70dBFS时
// 无论增益设多少都会被内置噪声门压成静音(麦克风原始电平约-72dBFS恰在门限之下),
// 故自实现纯增益,门限语义由上方AGC_NOISE_GATE显式控制。
// PCM1822以32位PCM采集；使用double执行增益，避免float的24位尾数截断低位。
// 饱和限幅防止大增益下int32溢出回绕。
static void applyGain(const uint32_t *input, uint32_t *output, size_t sample_num, float gain_db)
{
  const size_t total = sample_num * AUDIO_ENCODER_CHANNEL;
  const double gain_linear = pow(10.0, static_cast<double>(gain_db) / 20.0);
  if (gain_linear >= 0.999f && gain_linear <= 1.001f)
  {
    if (input != output)
    {
      memcpy(output, input, total * sizeof(uint32_t));
    }
    return;
  }
  for (size_t i = 0; i < total; i++)
  {
    const double scaled = static_cast<double>(static_cast<int32_t>(input[i])) * gain_linear;
    if (scaled >= 2147483648.0f)
    {
      output[i] = static_cast<uint32_t>(INT32_MAX);
    }
    else if (scaled <= -2147483648.0f)
    {
      output[i] = static_cast<uint32_t>(INT32_MIN);
    }
    else
    {
      output[i] = static_cast<uint32_t>(static_cast<int32_t>(scaled));
    }
  }
}

// 实时处理音频数据
// static int64_t read_len = 0;
// static int64_t read_loss = 0;
// static unsigned long last_time = millis();
static void audioHandle(void *arg)
{
  // 错误
  esp_err_t ret;
  // 音频包数据
  size_t size;
  size_t bytes_read;
  size_t sample_num;
  // 自动增益
  int32_t *auto_data;
  float auto_gain = 0;
  const float auto_gain_target = pow10f(AGC_GAIN_TARGET / 20.0f);
  const float auto_gain_peak = pow10f(AGC_GAIN_PEAK / 20.0f);
  int32_t auto_peak = 0;
  uint32_t auto_avg = 0;
  int8_t last_auto_gain = INT8_MIN;
#ifdef BUILD_DEBUG
  uint32_t level_log_time = millis();
  RawPcmStats raw_stats = {};
  uint32_t output_peak = 0;
  uint32_t frames_read = 0;
  uint32_t primary_frames = 0;
  uint32_t primary_total_us = 0;
  uint32_t primary_max_us = 0;
  uint32_t secondary_frames = 0;
  uint32_t secondary_total_us = 0;
  uint32_t secondary_max_us = 0;
  uint32_t secondary_overruns = 0;
  uint32_t secondary_stack_min_free = UINT32_MAX;
  uint32_t pcm_bytes = 0;
  uint32_t bytes_sent = 0;
  uint32_t read_errors = 0;
  uint32_t process_errors = 0;
  uint32_t process_max_us = 0;
  uint32_t read_wait_total_us = 0;
  uint32_t read_wait_max_us = 0;
  uint32_t read_calls = 0;
#endif

  while (true)
  {
    if (xSemaphoreTake(encoder_mutex, portMAX_DELAY) != pdTRUE)
    {
      continue;
    }

    if (!powerOn)
    {
      // 下次启动自动增益时从确定状态重新开始，避免沿用上一次ALC实例的缓存值。
      auto_gain = 0;
      last_auto_gain = INT8_MIN;
      encoderTaskGive();
      vTaskDelay(pdMS_TO_TICKS(TASK_AUDIO_ENCODER_PERIOD));
      continue;
    }

    // 开启后由I2S DMA的阻塞读取定节拍，并在任务短暂延迟后连续取走已积压的DMA数据。
    // 互斥锁覆盖整帧处理，确保控制任务不会在处理中释放I2S或效果器句柄。
    {
      size = (uint32_t)i2s_rate / 1000 * AUDIO_ENCODER_POLLING_CYCLE * AUDIO_ENCODER_BIT / 8 * AUDIO_ENCODER_CHANNEL;
      bytes_read = 0;
#ifdef BUILD_DEBUG
      const uint32_t read_start_us = micros();
#endif
      ret = i2s_channel_read(i2s_rx_handle, i2s_data1, size, &bytes_read, pdMS_TO_TICKS(AUDIO_ENCODER_POLLING_CYCLE * 2));
#ifdef BUILD_DEBUG
      const uint32_t read_wait_us = micros() - read_start_us;
      read_wait_total_us += read_wait_us;
      read_calls++;
      if (read_wait_us > read_wait_max_us)
      {
        read_wait_max_us = read_wait_us;
      }
#endif
      if (ret == ESP_OK && bytes_read > 0)
      {
        size = bytes_read;
#ifdef BUILD_DEBUG
        frames_read++;
        updateRawPcmStats(i2s_data1, size, raw_stats);
        const uint32_t process_start_us = micros();
#endif
        // read_len++;
        // if (millis() - last_time >= 1000)
        // {
        //   last_time = millis();
        //   logger::debugln("%d packets/s", read_len);
        //   logger::debugln("lost%d packets/s", read_loss);
        //   read_len = 0;
        //   read_loss = 0;
        // }

        sample_num = size * 8 / AUDIO_ENCODER_BIT / AUDIO_ENCODER_CHANNEL;
        bool in_data1 = true;
        bool frame_valid = true;
        // 增益:先应用当前增益(自动模式用平滑中的auto_gain,其余用i2s_gain),
        // 再按输入电平更新下一帧增益。自实现线性增益,详见applyGain()注释。
        {
          applyGain(i2s_data1, i2s_data2, sample_num,
                    i2s_mode == AUDIO_MODE_AUTO ? auto_gain : static_cast<float>(i2s_gain));
          in_data1 = false;
          switch (i2s_mode)
            {
            // 自动增益
            case AUDIO_MODE_AUTO:
            {
              auto_data = (int32_t *)i2s_data1;
              // 计算峰值和平均幅度 (64位累加防溢出, int64取绝对值避免INT32_MIN取负溢出)
              int64_t peak = 0;
              uint64_t magnitude_sum = 0;
              for (uint16_t i = 0; i < sample_num; i++)
              {
                int64_t left = auto_data[i * 2];
                int64_t right = auto_data[i * 2 + 1];
                left = (left < 0) ? -left : left;
                right = (right < 0) ? -right : right;
                if (left > peak)
                  peak = left;
                if (right > peak)
                  peak = right;
                magnitude_sum += (uint64_t)left + (uint64_t)right;
              }
              auto_peak = (peak > INT32_MAX) ? INT32_MAX : (int32_t)peak;
              auto_avg = (uint32_t)(magnitude_sum / ((uint64_t)sample_num * 2));

              // 噪声门限: 电平过低时保持当前增益, 避免把底噪放大数十dB形成持续电流声
              const int32_t gate_level = (int32_t)(INT32_MAX * pow10f(AGC_NOISE_GATE / 20.0f));
              if (auto_peak > gate_level && auto_avg > 0)
              {
                // 根据平均电平计算目标增益
                float target_gain = dBFromV(auto_gain_target / (auto_avg * 1.0f / INT32_MAX));
                float peak_gain = dBFromV(auto_gain_peak / (auto_peak * 1.0f / INT32_MAX));
                // 取两者中较小的增益
                float new_gain = (target_gain < peak_gain) ? target_gain : peak_gain;

                // 限制增益范围
                if (new_gain > AGC_GAIN_MAX)
                {
                  new_gain = AGC_GAIN_MAX;
                }
                if (new_gain < AGC_GAIN_MIN)
                {
                  new_gain = AGC_GAIN_MIN;
                }

                // 平滑调整增益
                float gain_diff = new_gain - auto_gain;
                float adjustment_rate = (gain_diff > 0) ? AGC_SPEED_ATTACK : AGC_SPEED_RELEASE;
                auto_gain = auto_gain + adjustment_rate * gain_diff;

                const int8_t requested_auto_gain = static_cast<int8_t>(auto_gain);
                if (requested_auto_gain != last_auto_gain)
                {
                  // 增益已由上方applyGain按auto_gain直接应用
                  last_auto_gain = requested_auto_gain;
                  encoderGain = requested_auto_gain;
                }
              }
              break;
            }
            // 峰值减少增益:输入峰值叠加当前增益将超过输出上限时下调增益(只降不升),
            // 初始增益为接收端下发的配置值,下调量经状态包回报给接收端
            case AUDIO_MODE_PEEK:
            {
              auto_data = (int32_t *)i2s_data1;
              int64_t peak = 0;
              for (uint16_t i = 0; i < sample_num; i++)
              {
                int64_t left = auto_data[i * 2];
                int64_t right = auto_data[i * 2 + 1];
                left = (left < 0) ? -left : left;
                right = (right < 0) ? -right : right;
                if (left > peak)
                  peak = left;
                if (right > peak)
                  peak = right;
              }
              if (peak > 0)
              {
                const int32_t peak_i32 = (peak > INT32_MAX) ? INT32_MAX : (int32_t)peak;
                // 输出峰值 = 输入峰值 + 当前增益,超过上限时按需下调
                const float allowed = AGC_PEEK_CEILING - dBFromV(peak_i32 * 1.0f / INT32_MAX);
                if (allowed < i2s_gain)
                {
                  AudioGain new_gain = (AudioGain)allowed;
                  if (new_gain < AGC_GAIN_MIN)
                  {
                    new_gain = AGC_GAIN_MIN;
                  }
                  if (new_gain != i2s_gain)
                  {
                    // 增益已由上方applyGain按i2s_gain直接应用
                    i2s_gain = new_gain;
                    encoderGain = new_gain;
                  }
                }
              }
              break;
            }
            // 手动增益
            case AUDIO_MODE_MANUAL:
            {
              // 固定增益已由上方applyGain按i2s_gain应用。
              break;
            }
            }
        }
        // 声道转换
        if (frame_valid && ch_cvt_handle != NULL)
        {
          if ((in_data1 ? esp_ae_ch_cvt_process(ch_cvt_handle, sample_num, i2s_data1, i2s_data2)
                        : esp_ae_ch_cvt_process(ch_cvt_handle, sample_num, i2s_data2, i2s_data1)) == ESP_OK)
          {

            in_data1 = in_data1 ? false : true;
            size *= (size_t)i2s_channel;
            size /= AUDIO_ENCODER_CHANNEL;
          }
          else
          {
            LOGGER_WARN("Audio Encoder's channel process failed!");
            frame_valid = false;
#ifdef BUILD_DEBUG
            process_errors++;
#endif
          }
        }
        // 比特转换
        if (frame_valid && bit_cvt_handle != NULL)
        {
          if ((in_data1 ? esp_ae_bit_cvt_process(bit_cvt_handle, sample_num, i2s_data1, i2s_data2)
                        : esp_ae_bit_cvt_process(bit_cvt_handle, sample_num, i2s_data2, i2s_data1)) == ESP_OK)
          {
            in_data1 = in_data1 ? false : true;
            size *= (size_t)i2s_bit;
            size /= AUDIO_ENCODER_BIT;
          }
          else
          {
            LOGGER_WARN("Audio Encoder's bit process failed!");
            frame_valid = false;
#ifdef BUILD_DEBUG
            process_errors++;
#endif
          }
        }
        if (!frame_valid)
        {
          encoderTaskGive();
          continue;
        }
        // 送到缓冲里面 (写完后再发布, 避免发送任务读到写了一半的数据)
        const uint8_t *output_data = reinterpret_cast<const uint8_t *>(in_data1 ? i2s_data1 : i2s_data2);
        uint32_t peak_l = 0;
        uint32_t peak_r = 0;
        getPcmPeaks(output_data, size, i2s_bit, i2s_channel, peak_l, peak_r);
#ifdef BUILD_DEBUG
        // 输出峰值是诊断量，每约16帧抽样一次即可。
        if ((frames_read & 0x0FU) == 1U)
        {
          const uint32_t frame_output_peak = getPcmPeak(output_data, size, i2s_bit);
          if (frame_output_peak > output_peak)
          {
            output_peak = frame_output_peak;
          }
        }
#endif

        const bool offloaded = dual_codec_enabled && dual_offload_next &&
                               submitDualCodecJob(output_data, static_cast<uint32_t>(size), peak_l, peak_r);
        if (offloaded)
        {
          dual_offload_next = false;
#ifdef BUILD_DEBUG
          pcm_bytes += static_cast<uint32_t>(size);
#endif
        }
        else
        {
          const uint8_t *transport_data = nullptr;
          uint32_t transport_size = 0;
#ifdef BUILD_DEBUG
          const uint32_t primary_started_us = micros();
#endif
          if (!encodeFrame(output_data, static_cast<uint32_t>(size), transport_data, transport_size))
          {
            LOGGER_WARN("Audio codec encode failed: codec=%u pcm=%u.",
                        static_cast<unsigned int>(i2s_codec), static_cast<unsigned int>(size));
#ifdef BUILD_DEBUG
            process_errors++;
#endif
            encoderTaskGive();
            continue;
          }
#ifdef BUILD_DEBUG
          const uint32_t primary_us = micros() - primary_started_us;
          primary_frames++;
          primary_total_us += primary_us;
          if (primary_us > primary_max_us)
            primary_max_us = primary_us;
#endif

          // 上一帧可能由CPU0完成；必须先发布它，再发布当前CPU1帧，保证帧序严格递增。
          DualCodecResult dual_result = {};
          if (dual_codec_enabled && dual_job_pending)
          {
            if (!finishDualCodecJobLocked(true, &dual_result))
            {
              LOGGER_WARN("Audio secondary ALAC encode failed: pcm=%lu process=%luus.",
                          static_cast<unsigned long>(dual_codec_job.pcm_size),
                          static_cast<unsigned long>(dual_result.process_us));
#ifdef BUILD_DEBUG
              process_errors++;
#endif
            }
#ifdef BUILD_DEBUG
            else
            {
              bytes_sent += dual_result.encoded_size;
              secondary_frames++;
              secondary_total_us += dual_result.process_us;
            }
            if (dual_result.process_us > secondary_max_us)
              secondary_max_us = dual_result.process_us;
            if (dual_result.process_us > DUAL_CODEC_FRAME_BUDGET_US)
              secondary_overruns++;
            if (dual_result.stack_min_free < secondary_stack_min_free)
              secondary_stack_min_free = dual_result.stack_min_free;
            if (dual_result.process_us > process_max_us)
              process_max_us = dual_result.process_us;
#endif
          }
          publishEncodedFrame(transport_data, transport_size, static_cast<uint16_t>(size), peak_l, peak_r);
          dual_offload_next = dual_codec_enabled;
#ifdef BUILD_DEBUG
          pcm_bytes += static_cast<uint32_t>(size);
          bytes_sent += transport_size;
#endif
        }
#ifdef BUILD_DEBUG
        const uint32_t process_us = micros() - process_start_us;
        if (process_us > process_max_us)
        {
          process_max_us = process_us;
        }
#endif
      }
      else if (ret == ESP_ERR_TIMEOUT)
      {
        // read_loss++;
        LOGGER_WARN("Audio Encoder's I2S read fail! Time out!");
#ifdef BUILD_DEBUG
        read_errors++;
#endif
      }
      else
      {
        // read_loss++;
        LOGGER_WARN("Audio Encoder's I2S read fail! ");
#ifdef BUILD_DEBUG
        read_errors++;
#endif
      }
    }
#ifdef BUILD_DEBUG
    if (millis() - level_log_time >= 1000)
    {
      level_log_time = millis();
      const int32_t left_dc = raw_stats.sample_pairs > 0 ? raw_stats.left_sum / raw_stats.sample_pairs : 0;
      const int32_t right_dc = raw_stats.sample_pairs > 0 ? raw_stats.right_sum / raw_stats.sample_pairs : 0;
      const uint32_t raw_samples = raw_stats.sample_pairs * AUDIO_ENCODER_CHANNEL;
      const uint32_t zero_permille = raw_samples > 0 ? raw_stats.zero_samples * 1000U / raw_samples : 0;
      const int32_t auto_gain_tenths = static_cast<int32_t>(auto_gain * 10.0f);
      EncoderDebugSnapshot snapshot = {};
      snapshot.ready = true;
      snapshot.on = powerOn;
      snapshot.codec = static_cast<uint8_t>(i2s_codec);
      snapshot.cores = dual_codec_enabled ? 2U : 1U;
      snapshot.mode = static_cast<uint8_t>(i2s_mode);
      snapshot.gain = static_cast<int8_t>(i2s_gain);
      snapshot.auto_gain_tenths = auto_gain_tenths;
      snapshot.left_peak = raw_stats.left_peak;
      snapshot.right_peak = raw_stats.right_peak;
      snapshot.left_dc = left_dc;
      snapshot.right_dc = right_dc;
      snapshot.zero_permille = zero_permille;
      snapshot.clipped_samples = raw_stats.clipped_samples;
      snapshot.output_peak = output_peak;
      snapshot.frames_read = frames_read;
      snapshot.primary_frames = primary_frames;
      snapshot.primary_average_us = primary_frames > 0 ? primary_total_us / primary_frames : 0;
      snapshot.primary_max_us = primary_max_us;
      snapshot.secondary_frames = secondary_frames;
      snapshot.secondary_average_us = secondary_frames > 0 ? secondary_total_us / secondary_frames : 0;
      snapshot.secondary_max_us = secondary_max_us;
      snapshot.secondary_overruns = secondary_overruns;
      snapshot.secondary_stack_min_free = secondary_stack_min_free == UINT32_MAX
                                              ? 0
                                              : secondary_stack_min_free;
      snapshot.pcm_bytes = pcm_bytes;
      snapshot.bytes_sent = bytes_sent;
      snapshot.read_errors = read_errors;
      snapshot.read_wait_average_us = read_calls > 0 ? read_wait_total_us / read_calls : 0;
      snapshot.read_wait_max_us = read_wait_max_us;
      snapshot.process_errors = process_errors;
      snapshot.process_max_us = process_max_us;
      portENTER_CRITICAL(&encoder_debug_mux);
      encoder_debug_snapshot = snapshot;
      portEXIT_CRITICAL(&encoder_debug_mux);
      raw_stats = {};
      output_peak = 0;
      frames_read = 0;
      primary_frames = 0;
      primary_total_us = 0;
      primary_max_us = 0;
      secondary_frames = 0;
      secondary_total_us = 0;
      secondary_max_us = 0;
      secondary_overruns = 0;
      secondary_stack_min_free = UINT32_MAX;
      pcm_bytes = 0;
      bytes_sent = 0;
      read_errors = 0;
      process_errors = 0;
      process_max_us = 0;
      read_wait_total_us = 0;
      read_wait_max_us = 0;
      read_calls = 0;
    }
#endif
    encoderTaskGive();
  }
}

// 调用方必须持有encoder_mutex。即使初始化中途失败也清理所有已创建资源。
static void encoderOffLocked(bool log_stopped)
{
  powerOn = false;
  closeCodecLocked();
  if (ch_cvt_handle != NULL)
  {
    esp_ae_ch_cvt_close(ch_cvt_handle);
    ch_cvt_handle = NULL;
  }
  if (bit_cvt_handle != NULL)
  {
    esp_ae_bit_cvt_close(bit_cvt_handle);
    bit_cvt_handle = NULL;
  }
  if (i2s_rx_handle != NULL)
  {
    i2s_channel_disable(i2s_rx_handle);
    i2s_del_channel(i2s_rx_handle);
    i2s_rx_handle = NULL;
  }
  if (audio::power::isOn())
  {
    audio::power::off();
  }
  if (log_stopped)
  {
    LOGGER_INFO("Audio Encoder is off.");
  }
}

void audio::encoder::setup()
{
  LOGGER_INFO("Audio Encoder is starting...");
  encoder_mutex = xSemaphoreCreateMutex();
  if (encoder_mutex == NULL)
  {
    LOGGER_ERROR("Audio Encoder cannot create mutex.");
    return;
  }
  i2s_data1 = (uint32_t *)heap_caps_malloc(AUDIO_ENCODER_RATE / 1000 * AUDIO_ENCODER_POLLING_CYCLE * AUDIO_ENCODER_BIT / 8 * AUDIO_ENCODER_CHANNEL, MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT);
  i2s_data2 = (uint32_t *)heap_caps_malloc(AUDIO_ENCODER_RATE / 1000 * AUDIO_ENCODER_POLLING_CYCLE * AUDIO_ENCODER_BIT / 8 * AUDIO_ENCODER_CHANNEL, MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT);
  codec_output_data = static_cast<uint8_t *>(
      heap_caps_malloc(AUDIO_TRANSPORT_MAX_DATA_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  dual_codec_job.pcm = static_cast<uint8_t *>(
      heap_caps_malloc(AUDIO_BUFFER_MAX_DATA_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  dual_codec_job.encoded = static_cast<uint8_t *>(
      heap_caps_malloc(AUDIO_TRANSPORT_MAX_DATA_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  dual_codec_queue = xQueueCreate(1, sizeof(uint8_t));
  dual_codec_done_queue = xQueueCreate(1, sizeof(uint8_t));
  if (i2s_data1 == nullptr || i2s_data2 == nullptr || codec_output_data == nullptr ||
      dual_codec_job.pcm == nullptr || dual_codec_job.encoded == nullptr ||
      dual_codec_queue == nullptr || dual_codec_done_queue == nullptr)
  {
    LOGGER_ERROR("Audio Encoder buffer allocation failed.");
    return;
  }
  pinMode(AUDIO_ENCODER_MD0, OUTPUT);
  pinMode(AUDIO_ENCODER_MD1, OUTPUT);
  // 默认关闭低延迟模式 保证音质
  digitalWrite(AUDIO_ENCODER_MD0, LOW);
  digitalWrite(AUDIO_ENCODER_MD1, LOW);
  i2s_low_latency = false;
  i2s_dre = false;
  if (xTaskCreatePinnedToCore(dualCodecHandle, "audio_encoder_secondary",
                              TASK_AUDIO_ENCODER_SECONDARY_STACK, nullptr,
                              TASK_AUDIO_ENCODER_SECONDARY_PRIORITY, nullptr,
                              TASK_AUDIO_ENCODER_SECONDARY_CORE) == pdPASS)
  {
    dual_worker_ready = true;
  }
  else
  {
    LOGGER_WARN("Audio Encoder cannot create secondary codec task.");
  }
  xTaskCreatePinnedToCore(audioHandle, "audio_encoder_handle", TASK_AUDIO_ENCODER_STACK, NULL, TASK_AUDIO_ENCODER_PRIORITY, NULL, TASK_AUDIO_ENCODER_CORE);
  LOGGER_INFO("Audio Encoder is started!");
}

void audio::encoder::on(AudioChannel channel, AudioRate rate, AudioBit bit, AudioCodec codec,
                        AudioMode mode, AudioGain gain, bool lowLatency, bool dre)
{
  if (encoder_mutex == NULL || !encoderControlTake())
  {
    return;
  }

  if (powerOn)
  {
    encoderOffLocked(true);
  }

  // 启动电源
  if (!audio::power::isOn())
  {
    audio::power::on();
  }

  // PCM1822要求MD0/MD1在上电后、ASI时钟输出前达到目标电平(手册第10节上电时序);
  // 先按芯片能力收敛:低延迟滤波器仅≤96kHz,DRE仅≤48kHz,超限自动按关闭应用
  i2s_low_latency = lowLatency && rate <= AUDIO_RATE_96000;
  i2s_dre = dre && rate <= AUDIO_RATE_48000;
  digitalWrite(AUDIO_ENCODER_MD0, i2s_low_latency ? HIGH : LOW);
  digitalWrite(AUDIO_ENCODER_MD1, i2s_dre ? HIGH : LOW);

  i2s_channel = channel;
  i2s_rate = rate;
  i2s_bit = bit;
  i2s_codec = codec;
  i2s_mode = mode;
  i2s_gain = gain;
  encoderGain = gain;

  i2s_std_config_t std_cfg = {
      .clk_cfg = {
          .sample_rate_hz = (uint32_t)rate,
          .clk_src = I2S_CLK_SRC_PLL_160M,
          .ext_clk_freq_hz = 0,
          .mclk_multiple = I2S_MCLK_MULTIPLE_256,
          .bclk_div = 0,
      },
      .slot_cfg = i2s_slot_cfg,
      .gpio_cfg = i2s_gpio_cfg,
  };

  esp_err_t i2s_result = i2s_new_channel(&i2s_chan_cfg, NULL, &i2s_rx_handle);
  if (i2s_result != ESP_OK)
  {
    i2s_rx_handle = NULL;
    LOGGER_WARN("Audio Encoder cannot create I2S channel: %s", esp_err_to_name(i2s_result));
    encoderOffLocked(false);
    encoderControlGive();
    return;
  }

  i2s_result = i2s_channel_init_std_mode(i2s_rx_handle, &std_cfg);
  if (i2s_result != ESP_OK)
  {
    LOGGER_WARN("Audio Encoder cannot configure I2S: %s", esp_err_to_name(i2s_result));
    encoderOffLocked(false);
    encoderControlGive();
    return;
  }

  i2s_result = i2s_channel_enable(i2s_rx_handle);
  if (i2s_result != ESP_OK)
  {
    LOGGER_WARN("Audio Encoder cannot enable I2S: %s", esp_err_to_name(i2s_result));
    encoderOffLocked(false);
    encoderControlGive();
    return;
  }
#ifdef BUILD_DEBUG
  logI2SClock(i2s_rx_handle, static_cast<uint32_t>(i2s_rate),
              static_cast<uint32_t>(I2S_MCLK_MULTIPLE_256));
#endif
  // 增益由audioHandle内的applyGain直接应用,不再依赖esp_ae_alc
  // (该库对正增益执行峰值跟踪AGC且内置约-70dBFS噪声门,
  //  麦克风原始电平恰在门限之下,小信号无论增益设多少都会被压成静音)
  // 启动通道转换
  if (channel == AUDIO_CHANNEL_SINGLE)
  {
    esp_ae_ch_cvt_cfg_t ch_cvt_cfg = {
        .sample_rate = (uint32_t)rate,
        .bits_per_sample = I2S_DATA_BIT_WIDTH_32BIT,
        .src_ch = I2S_SLOT_MODE_STEREO,
        .dest_ch = (uint8_t)channel,
        .weight = NULL,
        .weight_len = 0,
    };
    const esp_ae_err_t ae_result = esp_ae_ch_cvt_open(&ch_cvt_cfg, &ch_cvt_handle);
    if (ae_result != ESP_AE_ERR_OK)
    {
      LOGGER_WARN("Audio Encoder cannot create channel converter: %d", static_cast<int>(ae_result));
      encoderOffLocked(false);
      encoderControlGive();
      return;
    }
  }
  // 启动比特转换
  if (bit != AUDIO_BIT_32)
  {
    esp_ae_bit_cvt_cfg_t bit_cvt_cfg = {
        .sample_rate = (uint32_t)rate,
        .channel = (uint8_t)channel,
        .src_bits = I2S_DATA_BIT_WIDTH_32BIT,
        .dest_bits = (uint8_t)bit,
    };
    const esp_ae_err_t ae_result = esp_ae_bit_cvt_open(&bit_cvt_cfg, &bit_cvt_handle);
    if (ae_result != ESP_AE_ERR_OK)
    {
      LOGGER_WARN("Audio Encoder cannot create bit converter: %d", static_cast<int>(ae_result));
      encoderOffLocked(false);
      encoderControlGive();
      return;
    }
  }
  if (!openCodecLocked(codec, rate, bit, channel))
  {
    LOGGER_WARN("Audio Encoder cannot configure codec %u.", static_cast<unsigned int>(codec));
    encoderOffLocked(false);
    encoderControlGive();
    return;
  }
  powerOn = true;
  LOGGER_INFO("Audio Encoder is on: %luHz/%ubit/%uch codec=%u mode=%u gain=%d lowLatency=%u dre=%u.", static_cast<unsigned long>(i2s_rate),
              static_cast<unsigned int>(i2s_bit), static_cast<unsigned int>(i2s_channel),
              static_cast<unsigned int>(i2s_codec), static_cast<unsigned int>(i2s_mode),
              static_cast<int>(i2s_gain), i2s_low_latency ? 1u : 0u, i2s_dre ? 1u : 0u);
  encoderControlGive();
}

void audio::encoder::off()
{
  if (encoder_mutex == NULL || !encoderControlTake())
  {
    return;
  }
  if (powerOn)
  {
    encoderOffLocked(true);
  }
  encoderControlGive();
}

bool audio::encoder::isOn()
{
  // 单字节状态读取不等待音频热路径，避免RF状态包发送被互斥锁阻塞。
  return powerOn;
}

// 设置增益模式
void audio::encoder::setMode(AudioMode mode)
{
  if (encoder_mutex == NULL || !encoderControlTake())
  {
    return;
  }
  i2s_mode = mode;
  encoderControlGive();
}

// 设置增益(dB)
void audio::encoder::setGain(AudioGain gain)
{
  if (encoder_mutex == NULL || !encoderControlTake())
  {
    return;
  }
  // 增益由音频任务下一帧经applyGain直接应用
  i2s_gain = gain;
  encoderGain = gain;
  encoderControlGive();
}

// 获取当前实际生效增益(dB)
AudioGain audio::encoder::getGain()
{
  // 单字节状态读取不等待音频热路径，避免RF状态包发送被互斥锁阻塞。
  return encoderGain;
}

bool audio::encoder::getCodecInfo(AudioCodecInfo &info, uint32_t &revision)
{
  if (encoder_mutex == nullptr || !encoderControlTake())
    return false;
  info = codec_info;
  revision = codec_info_revision;
  encoderControlGive();
  return revision != 0;
}
