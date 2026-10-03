// Compile production startup/cleanup/control locking; replace hardware resource APIs only.
#include "module/audio/encoder.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <mutex>

template<class... Args> void startup_log(Args...) {}
#define LOGGER_INFO(...) startup_log(__VA_ARGS__)
#define LOGGER_WARN(...) startup_log(__VA_ARGS__)
constexpr int ESP_OK = 0, ESP_AE_ERR_OK = 0, I2S_CLK_SRC_PLL_160M = 1, I2S_MCLK_MULTIPLE_256 = 256;
constexpr int I2S_DATA_BIT_WIDTH_32BIT = 32, I2S_SLOT_MODE_STEREO = 2, HIGH = 1, LOW = 0;
constexpr int GPIO_NUM_14 = 14, GPIO_NUM_13 = 13;
using esp_err_t = int;
using esp_ae_err_t = int;
using SemaphoreHandle_t = std::mutex *;
constexpr unsigned portMAX_DELAY = UINT32_MAX;
constexpr int pdTRUE = 1;
static std::mutex controlMutex;
static SemaphoreHandle_t encoder_mutex = &controlMutex;
static std::atomic_uint32_t encoder_control_waiters{0};
static bool failLock = false;
static int xSemaphoreTake(SemaphoreHandle_t value, unsigned) { if (failLock) return 0; value->lock(); return pdTRUE; }
static void xSemaphoreGive(SemaphoreHandle_t value) { value->unlock(); }
static std::atomic<bool> powerOn{false};
static const char *esp_err_to_name(int) { return "injected"; }
static void digitalWrite(int, int) {}
namespace audio::power {
  static bool active = false;
  bool isOn() { return active; }
  void on() { assert(!active); active = true; }
  void off() { assert(active); active = false; }
}
struct Resource { unsigned kind; bool enabled = false; };
using i2s_chan_handle_t = Resource *;
static i2s_chan_handle_t i2s_rx_handle = nullptr;
static Resource *ch_cvt_handle = nullptr, *bit_cvt_handle = nullptr;
static void *codec_handle = nullptr;
static unsigned resources = 0, failureStage = 0;
static uint32_t codec_input_size = 0, codec_output_size = 0;
static AudioChannel i2s_channel;
static AudioRate i2s_rate;
static AudioBit i2s_bit;
static AudioCodec i2s_codec;
static AudioMode i2s_mode;
static AudioGain i2s_gain, encoderGain;
static bool i2s_low_latency, i2s_dre;
struct i2s_std_config_t {
  struct { uint32_t sample_rate_hz; int clk_src, ext_clk_freq_hz, mclk_multiple, bclk_div; } clk_cfg;
  int slot_cfg, gpio_cfg;
};
static constexpr int i2s_slot_cfg = 2, i2s_gpio_cfg = 3, i2s_chan_cfg = 4;
struct esp_ae_ch_cvt_cfg_t {
  uint32_t sample_rate; int bits_per_sample, src_ch; uint8_t dest_ch;
  void *weight; unsigned weight_len;
};
struct esp_ae_bit_cvt_cfg_t { uint32_t sample_rate; uint8_t channel; int src_bits; uint8_t dest_bits; };
static Resource *create(unsigned kind) { ++resources; return new Resource{kind}; }
static void release(Resource *value, unsigned kind) { assert(value && value->kind == kind && resources); --resources; delete value; }
static int i2s_new_channel(const int *cfg, void *tx, Resource **rx) {
  assert(cfg == &i2s_chan_cfg && !tx && !*rx);
  if (failureStage == 1) return 1;
  *rx = create(1); return 0;
}
static int i2s_channel_init_std_mode(Resource *value, const i2s_std_config_t *cfg) {
  assert(value && cfg->clk_cfg.sample_rate_hz == static_cast<uint32_t>(i2s_rate));
  return failureStage == 2 ? 2 : 0;
}
static int i2s_channel_enable(Resource *value) {
  assert(value && !value->enabled);
  if (failureStage == 3) return 3;
  value->enabled = true; return 0;
}
static int i2s_channel_disable(Resource *value) { assert(value); value->enabled = false; return 0; }
static int i2s_del_channel(Resource *value) { assert(!value->enabled); release(value, 1); return 0; }
static int esp_ae_ch_cvt_open(const esp_ae_ch_cvt_cfg_t *cfg, Resource **value) {
  assert(cfg->dest_ch == 1 && cfg->src_ch == 2 && !*value);
  if (failureStage == 4) return 4;
  *value = create(2); return 0;
}
static void esp_ae_ch_cvt_close(Resource *value) { release(value, 2); }
static int esp_ae_bit_cvt_open(const esp_ae_bit_cvt_cfg_t *cfg, Resource **value) {
  assert(cfg->src_bits == 32 && cfg->dest_bits != 32 && !*value);
  if (failureStage == 5) return 5;
  *value = create(3); return 0;
}
static void esp_ae_bit_cvt_close(Resource *value) { release(value, 3); }
static void esp_alac_enc_close(void *value) { release(static_cast<Resource *>(value), 4); }
static void esp_opus_enc_close(void *value) { release(static_cast<Resource *>(value), 4); }
static void closeCodecLocked();
static bool openCodecLocked(AudioCodec codec, AudioRate, AudioBit, AudioChannel, OpusSettings) {
  assert(codec == AUDIO_CODEC_ALAC && !codec_handle);
  codec_handle = create(4); // Partial codec initialization must also be cleaned up.
  codec_input_size = 480; codec_output_size = 7680;
  return failureStage != 6;
}
#include "encoder_start_production.h"

static bool start() {
  return audio::encoder::on(AUDIO_CHANNEL_SINGLE, AUDIO_RATE_48000, AUDIO_BIT_16, AUDIO_CODEC_ALAC,
                            AUDIO_MODE_MANUAL, 0, false, false, opus_settings_default());
}
static void assert_clean() {
  assert(!audio::encoder::isOn() && !audio::power::active && !resources);
  assert(!i2s_rx_handle && !ch_cvt_handle && !bit_cvt_handle && !codec_handle);
  assert(!encoder_control_waiters && !codec_input_size && !codec_output_size);
  assert(controlMutex.try_lock()); controlMutex.unlock();
}
int main()
{
  encoder_mutex = nullptr; assert(!start()); encoder_mutex = &controlMutex; assert_clean();
  failLock = true; assert(!start()); failLock = false; assert_clean();
  for (unsigned stage = 1; stage <= 6; ++stage) {
    for (bool already_running : {false, true}) {
      if (already_running) { assert(start()); assert(audio::encoder::isOn() && resources == 4); }
      failureStage = stage; assert(!start()); assert_clean();
      failureStage = 0; assert(start()); assert(audio::encoder::isOn() && resources == 4);
      audio::encoder::off(); assert_clean();
    }
  }
  assert(start()); assert(start()); assert(resources == 4); // Successful restart releases the old driver.
  failLock = true; assert(!start() && audio::encoder::isOn() && resources == 4);
  assert(!encoder_control_waiters); failLock = false; assert(start() && resources == 4);
  audio::encoder::off(); assert_clean();
  std::puts("PASS: production encoder startup retries all six hardware failure stages, partial-resource cleanup and lock release");
}
