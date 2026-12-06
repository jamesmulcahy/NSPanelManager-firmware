#if defined(BOARD_CUSTOM)
#include "Speaker.hpp"

#include <BoardAudio.hpp>
#include <BoardI2c.hpp>
#include <ConfigManager.hpp>
#include <cstring>
#include <driver/gpio.h>
#include <es8311_codec.h>
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

static const char *TAG = "Speaker";

// Waveshare's board definition (waveshare/waveshare_boards 0.3.7, esp32_p4_wifi6_touch_lcd_4b) and their
// 09_Audio_Playback example: the amplifier's enable is high = on.
static constexpr gpio_num_t AMP_GPIO = GPIO_NUM_53;
static constexpr uint8_t ES8311_ADDRESS = 0x18; // 7-bit; esp_codec_dev takes it shifted (ES8311_CODEC_DEFAULT_ADDR)
static constexpr int I2C_HZ = 100000;
// The DAC's output settling after the codec powers up, before the amp goes on; the amp's own start after.
static constexpr uint32_t CODEC_SETTLE_MS = 20;
static constexpr uint32_t AMP_SETTLE_MS = 10;
// Written after a sound, before the amp goes off: more than the TX DMA holds (4 x 10 ms), so the sound has
// gone out, plus a margin.
static constexpr uint32_t TAIL_MS = BoardAudio::TX_DMA_DESCRIPTORS * 10 + 20;
static constexpr size_t BLOCK_FRAMES = BoardAudio::TX_DMA_FRAMES; // 10 ms, one DMA buffer
static_assert(Speaker::SAMPLE_RATE == BoardAudio::SAMPLE_RATE, "the speaker plays at the bus's rate");

static portMUX_TYPE request_lock = portMUX_INITIALIZER_UNLOCKED;
Speaker::Request Speaker::_next = {};

// The speaker task's alone.
static const audio_codec_ctrl_if_t *ctrl_if = nullptr;
static const audio_codec_if_t *codec_if = nullptr;
static const audio_codec_data_if_t *data_if = nullptr;
static esp_codec_dev_handle_t codec_dev = nullptr;
static bool codec_open = false;
static bool amp_on = false;

esp_err_t Speaker::play(Earcon earcon) {
  const EarconSynth::Sound sound = EarconSynth::sound(earcon);
  if (sound.notes == nullptr) {
    return ESP_ERR_INVALID_ARG;
  }
  Request request;
  request.kind = Kind::NOTES;
  request.notes = sound.notes;
  request.count = sound.count;
  request.what = EarconSynth::name(earcon);
  return Speaker::_submit(request);
}

esp_err_t Speaker::play_tone(uint16_t hz, uint16_t ms, uint8_t level) {
  if (hz < 20 || hz > 7900 || ms < 10 || ms > 5000 || level < 1 || level > 100) {
    return ESP_ERR_INVALID_ARG;
  }
  Request request;
  request.kind = Kind::NOTES;
  request.tone = {hz, ms, level, 0};
  request.count = 1;
  request.what = "tone";
  return Speaker::_submit(request);
}

esp_err_t Speaker::play_pcm(const int16_t *pcm, size_t frames) {
  if (pcm == nullptr || frames == 0) {
    return ESP_ERR_INVALID_ARG;
  }
  Request request;
  request.kind = Kind::PCM;
  request.pcm = pcm;
  request.frames = frames;
  request.what = "clip";
  return Speaker::_submit(request);
}

void Speaker::stop() {
  Request request;
  request.kind = Kind::STOP;
  request.what = "stop";
  Speaker::_submit(request);
}

void Speaker::set_volume(uint8_t volume) {
  _volume = volume > 100 ? 100 : volume;
  // Applied by the task: the codec is its alone. A request with nothing to play wakes it.
  if (_task_handle != nullptr) {
    xTaskNotifyGive(_task_handle);
  }
}

// Any task: store the newest request, then wake the task (CLAUDE.md, "store the newest state, then notify").
esp_err_t Speaker::_submit(const Request &request) {
  if (Speaker::_ensure_task() != ESP_OK) {
    return ESP_ERR_NO_MEM;
  }
  taskENTER_CRITICAL(&request_lock);
  _next = request;
  _pending = true;
  taskEXIT_CRITICAL(&request_lock);
  xTaskNotifyGive(_task_handle);
  return ESP_OK;
}

bool Speaker::_take(Request &out) {
  taskENTER_CRITICAL(&request_lock);
  const bool any = _pending;
  if (any) {
    out = _next;
    _pending = false;
  }
  taskEXIT_CRITICAL(&request_lock);
  return any;
}

// Created by the first request, once; a guarded static, so two first callers make one task.
esp_err_t Speaker::_ensure_task() {
  static const bool created = []() {
    esp_log_level_set(TAG, ConfigManager::log_level);
    // 4 KB: a 10 ms block (320 bytes), BoardAudio's 4-slot staging (640), esp_codec_dev and the log. The
    // high-water mark is logged each time the codec closes.
    if (xTaskCreatePinnedToCore(Speaker::_task, "speaker", 4096, NULL, 6, &_task_handle, tskNO_AFFINITY) != pdPASS) {
      ESP_LOGE(TAG, "No memory for the speaker task.");
      _task_handle = nullptr;
      return false;
    }
    return true;
  }();
  return created ? ESP_OK : ESP_ERR_NO_MEM;
}

void Speaker::_task(void *) {
  for (;;) {
    // Idle with the codec open: close it once LINGER_MS pass with nothing to play.
    const bool woken = ulTaskNotifyTake(pdTRUE, codec_open ? pdMS_TO_TICKS(LINGER_MS) : portMAX_DELAY) != 0;
    if (codec_open && codec_dev != nullptr) {
      esp_codec_dev_set_out_vol(codec_dev, _volume.load()); // set_volume() wakes the task for this
    }
    Request request;
    if (!Speaker::_take(request)) {
      if (!woken && codec_open) {
        Speaker::_close();
      }
      continue;
    }
    if (request.kind == Kind::STOP || request.kind == Kind::NONE) {
      Speaker::_finish();
      continue;
    }
    if (_volume.load() == 0) {
      ESP_LOGD(TAG, "Volume 0: %s not played.", request.what);
      continue;
    }
    Speaker::_play(request);
    // A newer request cut it short: straight on to it, the amp left on. Otherwise let it play out, then amp off.
    if (!_pending) {
      Speaker::_finish();
    }
  }
}

esp_err_t Speaker::_open() {
  if (codec_open) {
    return ESP_OK;
  }
  if (codec_dev == nullptr) {
    const size_t internal_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    gpio_config_t amp = {};
    amp.pin_bit_mask = 1ULL << AMP_GPIO;
    amp.mode = GPIO_MODE_OUTPUT;
    gpio_set_level(AMP_GPIO, 0);
    gpio_config(&amp);
    gpio_set_level(AMP_GPIO, 0);

    i2c_master_bus_handle_t bus = BoardI2c::bus();
    if (bus == nullptr) {
      return ESP_FAIL;
    }
    if (i2c_master_probe(bus, ES8311_ADDRESS, 50) != ESP_OK) {
      ESP_LOGE(TAG, "No ES8311 on I2C 0x%02X.", ES8311_ADDRESS);
      return ESP_ERR_NOT_FOUND;
    }
    audio_codec_i2c_cfg_t i2c_config = {};
    i2c_config.port = I2C_NUM_1;
    i2c_config.addr = ES8311_CODEC_DEFAULT_ADDR; // 0x18 << 1
    i2c_config.bus_handle = bus;
    i2c_config.clock_speed_hz = I2C_HZ;
    ctrl_if = audio_codec_new_i2c_ctrl(&i2c_config);
    data_if = BoardAudio::new_playback_data_if();
    if (ctrl_if != nullptr && data_if != nullptr) {
      // DAC only, an I2S slave on the P4's MCLK (256 x fs). The amp is switched here (_amp), not by the driver,
      // so that it goes on only once the DAC has settled. hw_gain: a 5 V amp after a 3.3 V DAC, as Espressif's
      // boards with this pair, for esp_codec_dev's volume curve.
      es8311_codec_cfg_t es8311_config = {};
      es8311_config.ctrl_if = ctrl_if;
      es8311_config.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
      es8311_config.pa_pin = -1;
      es8311_config.master_mode = false;
      es8311_config.use_mclk = true;
      es8311_config.mclk_div = BoardAudio::MCLK_MULTIPLE;
      es8311_config.hw_gain.pa_voltage = 5.0f;
      es8311_config.hw_gain.codec_dac_voltage = 3.3f;
      codec_if = es8311_codec_new(&es8311_config);
    }
    if (codec_if != nullptr) {
      esp_codec_dev_cfg_t dev_config = {};
      dev_config.dev_type = ESP_CODEC_DEV_TYPE_OUT;
      dev_config.codec_if = codec_if;
      dev_config.data_if = data_if;
      codec_dev = esp_codec_dev_new(&dev_config);
    }
    if (codec_dev == nullptr) {
      ESP_LOGE(TAG, "The ES8311 did not start (I2C %p, data %p, codec %p).", ctrl_if, data_if, codec_if);
      if (codec_if != nullptr) {
        audio_codec_delete_codec_if(codec_if);
        codec_if = nullptr;
      }
      if (ctrl_if != nullptr) {
        audio_codec_delete_ctrl_if(ctrl_if);
        ctrl_if = nullptr;
      }
      if (data_if != nullptr) {
        audio_codec_delete_data_if(data_if);
        data_if = nullptr;
      }
      return ESP_FAIL;
    }
    ESP_LOGI(TAG, "ES8311 ready on I2C 0x%02X, amp GPIO %d; %d bytes of internal RAM.", ES8311_ADDRESS, (int)AMP_GPIO,
             (int)(internal_before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
  }

  esp_codec_dev_sample_info_t format = {};
  format.bits_per_sample = 16;
  format.channel = 1;
  format.sample_rate = SAMPLE_RATE;
  format.mclk_multiple = BoardAudio::MCLK_MULTIPLE;
  const int64_t start_us = esp_timer_get_time();
  int ret = esp_codec_dev_open(codec_dev, &format);
  if (ret != ESP_CODEC_DEV_OK) {
    ESP_LOGE(TAG, "Codec did not open: %d.", ret);
    esp_codec_dev_close(codec_dev); // Releases the bus if the open got that far
    return ESP_FAIL;
  }
  esp_codec_dev_set_out_vol(codec_dev, _volume.load());
  codec_open = true;
  vTaskDelay(pdMS_TO_TICKS(CODEC_SETTLE_MS));
  ESP_LOGD(TAG, "Codec open in %d ms.", (int)((esp_timer_get_time() - start_us) / 1000));
  return ESP_OK;
}

void Speaker::_close() {
  Speaker::_amp(false);
  if (codec_open) {
    esp_codec_dev_close(codec_dev); // ES8311 to standby, the bus released
    codec_open = false;
    ESP_LOGD(TAG, "Codec closed; task stack unused: %u bytes.", (unsigned)uxTaskGetStackHighWaterMark(NULL));
  }
}

void Speaker::_amp(bool on) {
  if (on == amp_on) {
    return;
  }
  gpio_set_level(AMP_GPIO, on ? 1 : 0);
  amp_on = on;
  if (on) {
    vTaskDelay(pdMS_TO_TICKS(AMP_SETTLE_MS));
  }
}

// Silence long enough for the sound to have left the DMA, then the amp off. The codec stays open (LINGER_MS).
void Speaker::_finish() {
  if (amp_on) {
    Speaker::_write_silence(TAIL_MS);
    Speaker::_amp(false);
  }
}

bool Speaker::_write_silence(uint32_t ms) {
  int16_t block[BLOCK_FRAMES] = {};
  for (uint32_t done = 0; done < ms; done += 10) {
    if (esp_codec_dev_write(codec_dev, block, sizeof(block)) != ESP_CODEC_DEV_OK) {
      return false;
    }
  }
  return true;
}

void Speaker::_play(const Request &request) {
  if (Speaker::_open() != ESP_OK) {
    return;
  }
  Speaker::_amp(true);

  EarconSynth::Renderer renderer;
  if (request.kind == Kind::NOTES) {
    renderer.start(request.notes != nullptr ? request.notes : &request.tone, request.notes != nullptr ? request.count : 1);
  }
  size_t pcm_at = 0, fade_left = 0;
  bool cut = false;
  int16_t block[BLOCK_FRAMES];
  const int64_t start_us = esp_timer_get_time();
  size_t frames_played = 0;
  for (;;) {
    if (_pending && !cut) {
      cut = true; // A newer request: fade this one out over 5 ms
      renderer.fade_out();
      fade_left = EarconSynth::Renderer::FADE_OUT_FRAMES;
    }
    size_t n = 0;
    if (request.kind == Kind::NOTES) {
      n = renderer.render(block, BLOCK_FRAMES);
    } else {
      const size_t left = cut ? (fade_left < request.frames - pcm_at ? fade_left : request.frames - pcm_at) : request.frames - pcm_at;
      n = left < BLOCK_FRAMES ? left : BLOCK_FRAMES;
      for (size_t i = 0; i < n; i++) {
        int32_t sample = request.pcm[pcm_at + i];
        if (cut) {
          sample = sample * (int32_t)(fade_left - 1 - i) / (int32_t)EarconSynth::Renderer::FADE_OUT_FRAMES;
        }
        block[i] = (int16_t)sample;
      }
      pcm_at += n;
      if (cut) {
        fade_left -= n;
      }
    }
    if (n == 0) {
      break;
    }
    if (n < BLOCK_FRAMES) {
      memset(block + n, 0, (BLOCK_FRAMES - n) * sizeof(int16_t));
    }
    if (esp_codec_dev_write(codec_dev, block, sizeof(block)) != ESP_CODEC_DEV_OK) {
      ESP_LOGE(TAG, "I2S write failed after %u frames of %s.", (unsigned)frames_played, request.what);
      break;
    }
    frames_played += n;
  }
  ESP_LOGD(TAG, "Played %s: %u ms%s, written in %d ms.", request.what, (unsigned)(frames_played * 1000 / SAMPLE_RATE),
           cut ? " (cut short)" : "", (int)((esp_timer_get_time() - start_us) / 1000));
}

void Speaker::handle_command(const char *earcon, int hz, int ms, int level, int volume, const char *action) {
  if (volume >= 0) {
    Speaker::set_volume(volume > 100 ? 100 : (uint8_t)volume);
    ESP_LOGI(TAG, "Volume %d.", (int)Speaker::volume());
  }
  esp_err_t err = ESP_OK;
  if (action != nullptr && strcmp(action, "stop") == 0) {
    Speaker::stop();
    ESP_LOGI(TAG, "Stop.");
    return;
  }
  if (earcon != nullptr && earcon[0] != '\0') {
    for (int i = 0; i < (int)Earcon::COUNT; i++) {
      if (strcmp(earcon, EarconSynth::name((Earcon)i)) == 0) {
        err = Speaker::play((Earcon)i);
        ESP_LOGI(TAG, "Earcon %s: %s.", earcon, esp_err_to_name(err));
        return;
      }
    }
    ESP_LOGW(TAG, "Unknown earcon \"%s\" (started, sent, failed).", earcon);
    return;
  }
  if (hz > 0) {
    err = Speaker::play_tone((uint16_t)hz, (uint16_t)(ms > 0 ? ms : 300), (uint8_t)(level > 0 ? level : 50));
    ESP_LOGI(TAG, "Tone %d Hz, %d ms, level %d: %s.", hz, ms > 0 ? ms : 300, level > 0 ? level : 50, esp_err_to_name(err));
  }
}
#endif
