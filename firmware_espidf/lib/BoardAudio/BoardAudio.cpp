#if defined(BOARD_CUSTOM)
#include "BoardAudio.hpp"

#include <cstdlib>
#include <driver/i2s_tdm.h>
#include <esp_codec_dev_types.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static const char *TAG = "BoardAudio";

// Waveshare's board definition (waveshare/waveshare_boards 0.3.7, esp32_p4_wifi6_touch_lcd_4b).
static constexpr int I2S_PORT = 0;
static constexpr gpio_num_t MCLK_GPIO = GPIO_NUM_13;
static constexpr gpio_num_t BCLK_GPIO = GPIO_NUM_12;
static constexpr gpio_num_t WS_GPIO = GPIO_NUM_10;
static constexpr gpio_num_t DOUT_GPIO = GPIO_NUM_9; // P4 -> ES8311 SDIN
static constexpr gpio_num_t DIN_GPIO = GPIO_NUM_11; // ES7210 SDOUT -> P4
static constexpr TickType_t LOCK_TIMEOUT = pdMS_TO_TICKS(1000);
static constexpr uint32_t READ_TIMEOUT_MS = 1000;
static constexpr uint32_t WRITE_TIMEOUT_MS = 500;

// Under the lock.
static i2s_chan_handle_t tx_channel = nullptr;
static i2s_chan_handle_t rx_channel = nullptr;
static uint8_t users = 0;

static SemaphoreHandle_t lock() {
  static const SemaphoreHandle_t mutex = xSemaphoreCreateMutex(); // A guarded static: created once
  return mutex;
}

static i2s_tdm_config_t tdm_config(gpio_num_t mclk, gpio_num_t dout, gpio_num_t din) {
  i2s_tdm_config_t config = {};
  config.clk_cfg = I2S_TDM_CLK_DEFAULT_CONFIG(BoardAudio::SAMPLE_RATE);
  config.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
  config.slot_cfg = I2S_TDM_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO,
                                                        static_cast<i2s_tdm_slot_mask_t>(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3));
  config.gpio_cfg.mclk = mclk;
  config.gpio_cfg.bclk = BCLK_GPIO;
  config.gpio_cfg.ws = WS_GPIO;
  config.gpio_cfg.dout = dout;
  config.gpio_cfg.din = din;
  return config;
}

// Under the lock. TX first: it is the master. RX, initialised second with the same frame timing (rate, 64
// bits a frame, BCLK and WS pins), joins it as the full-duplex slave (the I2S driver logs that it switched
// RX from master to slave: expected). The two get their own DMA sizes, hence two i2s_new_channel() calls.
esp_err_t BoardAudio::_create_channels() {
  i2s_chan_config_t tx_config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
  tx_config.dma_desc_num = TX_DMA_DESCRIPTORS;
  tx_config.dma_frame_num = TX_DMA_FRAMES;
  tx_config.auto_clear_after_cb = true; // Silence, not the last buffer again, when nothing is written
  esp_err_t err = i2s_new_channel(&tx_config, &tx_channel, NULL);
  if (err == ESP_OK) {
    const i2s_tdm_config_t config = tdm_config(MCLK_GPIO, DOUT_GPIO, I2S_GPIO_UNUSED);
    err = i2s_channel_init_tdm_mode(tx_channel, &config);
  }
  if (err == ESP_OK) {
    i2s_chan_config_t rx_config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
    rx_config.dma_desc_num = RX_DMA_DESCRIPTORS;
    rx_config.dma_frame_num = RX_DMA_FRAMES;
    err = i2s_new_channel(&rx_config, NULL, &rx_channel);
  }
  if (err == ESP_OK) {
    const i2s_tdm_config_t config = tdm_config(I2S_GPIO_UNUSED, I2S_GPIO_UNUSED, DIN_GPIO);
    err = i2s_channel_init_tdm_mode(rx_channel, &config);
  }
  i2s_chan_info_t info = {};
  if (err == ESP_OK && (i2s_channel_get_info(rx_channel, &info) != ESP_OK || info.pair_chan != tx_channel)) {
    ESP_LOGE(TAG, "I2S %d TX and RX did not pair as full duplex.", (int)I2S_PORT);
    err = ESP_ERR_INVALID_STATE;
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "I2S %d did not start: %s", (int)I2S_PORT, esp_err_to_name(err));
    if (rx_channel != nullptr) {
      i2s_del_channel(rx_channel);
      rx_channel = nullptr;
    }
    if (tx_channel != nullptr) {
      i2s_del_channel(tx_channel);
      tx_channel = nullptr;
    }
    return err;
  }
  ESP_LOGI(TAG, "I2S %d full duplex: %lu Hz, %d TDM slots of 16 bits, MCLK %lu Hz; TX %lu x %lu frames, RX %lu x %lu.", (int)I2S_PORT,
           (unsigned long)SAMPLE_RATE, SLOTS, (unsigned long)(SAMPLE_RATE * MCLK_MULTIPLE), (unsigned long)TX_DMA_DESCRIPTORS,
           (unsigned long)TX_DMA_FRAMES, (unsigned long)RX_DMA_DESCRIPTORS, (unsigned long)RX_DMA_FRAMES);
  return ESP_OK;
}

// TX (the clocks) runs while anyone uses the bus; RX only while CAPTURE does. Turning RX on or off leaves TX
// running; TX is only stopped once RX is.
esp_err_t BoardAudio::acquire(User user) {
  if (xSemaphoreTake(lock(), LOCK_TIMEOUT) != pdTRUE) {
    ESP_LOGE(TAG, "acquire: lock timed out.");
    return ESP_ERR_TIMEOUT;
  }
  esp_err_t err = ESP_OK;
  if ((users & user) == 0) {
    if (tx_channel == nullptr) {
      err = BoardAudio::_create_channels();
    }
    if (err == ESP_OK && users == 0) {
      err = i2s_channel_enable(tx_channel);
    }
    if (err == ESP_OK && user == CAPTURE) {
      err = i2s_channel_enable(rx_channel);
      if (err != ESP_OK && users == 0) {
        i2s_channel_disable(tx_channel);
      }
    }
    if (err == ESP_OK) {
      users |= user;
    } else {
      ESP_LOGE(TAG, "acquire %s: %s", user == CAPTURE ? "capture" : "playback", esp_err_to_name(err));
    }
  }
  xSemaphoreGive(lock());
  return err;
}

void BoardAudio::release(User user) {
  if (xSemaphoreTake(lock(), LOCK_TIMEOUT) != pdTRUE) {
    ESP_LOGE(TAG, "release: lock timed out.");
    return;
  }
  if ((users & user) != 0) {
    users &= ~user;
    if (user == CAPTURE) {
      i2s_channel_disable(rx_channel);
    }
    if (users == 0) {
      i2s_channel_disable(tx_channel);
    }
  }
  xSemaphoreGive(lock());
}

namespace {

// One codec device's view of the bus. `base` first: esp_codec_dev hands back a pointer to it.
struct BusDataIf {
  audio_codec_data_if_t base;
  BoardAudio::User user;
  bool open;
  bool format_ok;
  bool enabled;
};

BusDataIf *self(const audio_codec_data_if_t *h) {
  return reinterpret_cast<BusDataIf *>(const_cast<audio_codec_data_if_t *>(h));
}

int bus_open(const audio_codec_data_if_t *h, void *, int) {
  self(h)->open = true;
  return ESP_CODEC_DEV_OK;
}

bool bus_is_open(const audio_codec_data_if_t *h) {
  return self(h)->open;
}

int bus_set_fmt(const audio_codec_data_if_t *h, esp_codec_dev_type_t, esp_codec_dev_sample_info_t *fs) {
  BusDataIf *bus = self(h);
  const int channels = bus->user == BoardAudio::CAPTURE ? BoardAudio::SLOTS : 1;
  bus->format_ok = fs != nullptr && fs->sample_rate == BoardAudio::SAMPLE_RATE && fs->bits_per_sample == 16 && fs->channel == channels;
  if (!bus->format_ok) {
    ESP_LOGE(TAG, "%s format not supported: %lu Hz, %d channels, %d bits (only %lu Hz, %d, 16).",
             bus->user == BoardAudio::CAPTURE ? "Capture" : "Playback", fs ? (unsigned long)fs->sample_rate : 0UL, fs ? (int)fs->channel : 0,
             fs ? (int)fs->bits_per_sample : 0, (unsigned long)BoardAudio::SAMPLE_RATE, channels);
    return ESP_CODEC_DEV_NOT_SUPPORT;
  }
  return ESP_CODEC_DEV_OK;
}

// esp_codec_dev_open() ignores what this returns, so a failure also leaves `enabled` false, and every read
// or write then fails.
int bus_enable(const audio_codec_data_if_t *h, esp_codec_dev_type_t, bool enable) {
  BusDataIf *bus = self(h);
  if (enable) {
    if (!bus->format_ok) {
      return ESP_CODEC_DEV_WRONG_STATE;
    }
    bus->enabled = BoardAudio::acquire(bus->user) == ESP_OK;
    return bus->enabled ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_DRV_ERR;
  }
  if (bus->enabled) {
    BoardAudio::release(bus->user);
    bus->enabled = false;
  }
  return ESP_CODEC_DEV_OK;
}

int bus_read(const audio_codec_data_if_t *h, uint8_t *data, int size) {
  if (!self(h)->enabled) {
    return ESP_CODEC_DEV_WRONG_STATE;
  }
  size_t read = 0;
  esp_err_t err = i2s_channel_read(rx_channel, data, size, &read, READ_TIMEOUT_MS);
  return err == ESP_OK && read == (size_t)size ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_DRV_ERR;
}

// Mono in, the 4-slot frame out: the sample in slots 0 and 2 (the ES8311's left and right), 0 in 1 and 3.
int bus_write(const audio_codec_data_if_t *h, uint8_t *data, int size) {
  if (!self(h)->enabled) {
    return ESP_CODEC_DEV_WRONG_STATE;
  }
  static constexpr size_t BLOCK = 80;
  int16_t frames[BLOCK * BoardAudio::SLOTS];
  const int16_t *mono = reinterpret_cast<const int16_t *>(data);
  const size_t count = size / sizeof(int16_t);
  for (size_t at = 0; at < count; at += BLOCK) {
    const size_t n = count - at < BLOCK ? count - at : BLOCK;
    for (size_t i = 0; i < n; i++) {
      frames[i * 4 + 0] = mono[at + i];
      frames[i * 4 + 1] = 0;
      frames[i * 4 + 2] = mono[at + i];
      frames[i * 4 + 3] = 0;
    }
    size_t written = 0;
    const size_t bytes = n * BoardAudio::SLOTS * sizeof(int16_t);
    if (i2s_channel_write(tx_channel, frames, bytes, &written, WRITE_TIMEOUT_MS) != ESP_OK || written != bytes) {
      return ESP_CODEC_DEV_DRV_ERR;
    }
  }
  return ESP_CODEC_DEV_OK;
}

int bus_close(const audio_codec_data_if_t *h) {
  bus_enable(h, ESP_CODEC_DEV_TYPE_NONE, false);
  self(h)->open = false;
  return ESP_CODEC_DEV_OK;
}

const audio_codec_data_if_t *new_data_if(BoardAudio::User user) {
  BusDataIf *bus = static_cast<BusDataIf *>(calloc(1, sizeof(BusDataIf))); // audio_codec_delete_data_if() free()s it
  if (bus == nullptr) {
    return nullptr;
  }
  bus->base.open = bus_open;
  bus->base.is_open = bus_is_open;
  bus->base.enable = bus_enable;
  bus->base.set_fmt = bus_set_fmt;
  bus->base.read = user == BoardAudio::CAPTURE ? bus_read : nullptr;
  bus->base.write = user == BoardAudio::PLAYBACK ? bus_write : nullptr;
  bus->base.close = bus_close;
  bus->user = user;
  bus->open = true;
  return &bus->base;
}

} // namespace

const audio_codec_data_if_t *BoardAudio::new_capture_data_if() {
  return new_data_if(CAPTURE);
}

const audio_codec_data_if_t *BoardAudio::new_playback_data_if() {
  return new_data_if(PLAYBACK);
}
#endif
