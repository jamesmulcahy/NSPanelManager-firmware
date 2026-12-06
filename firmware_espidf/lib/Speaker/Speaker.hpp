#pragma once
#if defined(BOARD_CUSTOM)
#include "EarconSynth.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <esp_err.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

/**
 * The custom PCB's (Waveshare ESP32-P4-WIFI6-Touch-LCD-4B) speaker: the ES8311 codec (I2C 0x18 on BoardI2c's
 * bus, DAC only, an I2S slave on BoardAudio's bus) and its amplifier (enable GPIO 53, high = on). Short sounds
 * only, for now: generated tones, the earcons, and PCM clips held in memory; no streaming.
 *
 * Everything returns at once and is safe from any task (not an ISR). The sound plays on the `speaker` task
 * (priority 6, above the UI's work and below the MQTT client, like voice_capture: it must keep the DMA fed).
 * The newest request wins: a sound asked for while one plays cuts it short (a 5 ms fade) and plays instead.
 *
 * Pops. The amplifier is on only around a sound: the codec is powered up first and given 20 ms, the amp then
 * switched on with silence going out, the sound written with its own fades, then silence for longer than the
 * DMA holds (so the sound has left before the amp goes off). The codec stays powered for LINGER_MS after the
 * last sound, so earcons in quick succession don't power-cycle the DAC; then it goes to standby and the bus is
 * released.
 *
 * It runs alongside the microphones: the bus is shared without either side stopping the other's clocks (see
 * BoardAudio.hpp). What the microphones hear of it is on MIC3, the echo reference.
 */
class Speaker {
public:
  using Earcon = EarconSynth::Earcon;
  static constexpr uint32_t SAMPLE_RATE = EarconSynth::SAMPLE_RATE;
  // The codec's volume, 0-100 (esp_codec_dev's curve). 0 plays nothing (the amp stays off).
  static constexpr uint8_t DEFAULT_VOLUME = 70;
  static constexpr uint32_t LINGER_MS = 3000;

  /** Play an earcon. ESP_OK queued; ESP_ERR_NO_MEM the task could not be made. */
  static esp_err_t play(Earcon earcon);
  /** Play a tone: 20-7900 Hz, 10-5000 ms, level 1-100 % of full scale. ESP_ERR_INVALID_ARG outside those. */
  static esp_err_t play_tone(uint16_t hz, uint16_t ms, uint8_t level = 50);
  /**
   * Play 16 kHz mono 16-bit PCM. The samples are not copied: they must stay valid until the sound has ended
   * or been replaced (a const array in flash is the intended use). It is played as it is: give it its own
   * fade-in and fade-out.
   */
  static esp_err_t play_pcm(const int16_t *pcm, size_t frames);
  /** End the current sound (a 5 ms fade). */
  static void stop();

  /** 0-100; applied at once if the codec is open, otherwise at the next sound. Not saved across reboots. */
  static void set_volume(uint8_t volume);
  static uint8_t volume() { return _volume.load(); }

  /**
   * The MQTT test trigger, from UpdateManager's nspanel/<mac>/command handler (mqtt_dispatch task), for
   * {"command": "speaker", "earcon": "started"|"sent"|"failed"} or {"command": "speaker", "hz": 1000, "ms": 300,
   * "level": 50}, each with an optional "volume" (0-100, set first), or {"command": "speaker", "action": "stop"}.
   * Logs what it did. For hardware checks; the UI plays the earcons itself.
   */
  static void handle_command(const char *earcon, int hz, int ms, int level, int volume, const char *action);

private:
  enum class Kind : uint8_t { NONE, NOTES, PCM, STOP };
  struct Request {
    Kind kind = Kind::NONE;
    EarconSynth::Note tone = {};             // play_tone()'s note, used when `notes` is nullptr
    const EarconSynth::Note *notes = nullptr; // An earcon's (static) notes
    size_t count = 0;
    const int16_t *pcm = nullptr;
    size_t frames = 0;
    const char *what = "";
  };

  static esp_err_t _submit(const Request &request);
  static bool _take(Request &out);
  static esp_err_t _ensure_task();
  static void _task(void *param);
  static esp_err_t _open();
  static void _close();
  static void _amp(bool on);
  static void _play(const Request &request);
  static void _finish();
  static bool _write_silence(uint32_t ms);

  static inline std::atomic<uint8_t> _volume = DEFAULT_VOLUME;
  // The newest request, not yet taken by the task, and whether there is one: under the .cpp's spinlock.
  static Request _next; // Defined in the .cpp: Request is not complete for an initialiser here
  static inline std::atomic<bool> _pending = false;
  static inline TaskHandle_t _task_handle = nullptr;
};
#endif
