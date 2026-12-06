#pragma once
#if defined(BOARD_CUSTOM)
#include <audio_codec_data_if.h>
#include <cstdint>
#include <driver/i2s_types.h>
#include <esp_err.h>

/**
 * The custom PCB's (Waveshare ESP32-P4-WIFI6-Touch-LCD-4B) audio bus: I2S 0, shared by the ES7210 microphone
 * ADC (RX, VoiceCapture) and the ES8311 speaker codec (TX, Speaker). Both chips hang off the same clocks:
 *
 *   MCLK GPIO 13, BCLK GPIO 12, WS GPIO 10; P4 -> ES8311 on GPIO 9 (TX), ES7210 -> P4 on GPIO 11 (RX)
 *
 * One frame format for both directions, fixed: 16 kHz, 4 TDM slots of 16 bits (64 BCLK per frame), Philips,
 * WS high for half the frame, MCLK 256 x fs (4.096 MHz). The ES7210 needs the 4 slots (MIC1, MIC3, MIC2,
 * MIC4); the ES8311, a plain I2S slave, reads the first 16 bits of each half frame, so it hears slot 0 as its
 * left channel and slot 2 as its right. The playback interface writes the same sample into both.
 *
 * The two channels are a full-duplex pair: TX is the clock master and RX takes BCLK and WS looped back from
 * it, so **RX only gets clocks while TX runs**. That is why one owner starts and stops them: TX runs while
 * anyone has acquire()d the bus, RX while CAPTURE has; TX stops only after RX. Neither user ever enables,
 * disables or reconfigures a channel itself, so starting or stopping playback never touches the microphones'
 * clocks mid-recording. TX sends silence when nothing is written (auto_clear).
 *
 * The channels are created on the first acquire() and kept (MCLK then runs until reboot, as it already did
 * once the microphones had been used).
 *
 * esp_codec_dev's own I2S data interface is not used: when one direction opens it disables and reconfigures
 * the other's channel (the TX master included), which would stop the microphones' clocks whenever a sound
 * starts. new_capture_data_if() and new_playback_data_if() are minimal data interfaces over this bus instead:
 * set_fmt() only checks the format, enable() is acquire()/release(), read()/write() go straight to the channel.
 */
class BoardAudio {
public:
  static constexpr uint32_t SAMPLE_RATE = 16000;
  static constexpr int SLOTS = 4;
  static constexpr int MCLK_MULTIPLE = 256;
  // The playback frame: 10 ms. TX buffers DMA_DESCRIPTORS of these, so a write reaches the speaker 10 to 40 ms later.
  static constexpr uint32_t TX_DMA_FRAMES = SAMPLE_RATE / 100;
  static constexpr uint32_t TX_DMA_DESCRIPTORS = 4;
  // The capture side's DMA, as VoiceCapture had it: 8 x 20 ms, the most the capture task may be held up.
  static constexpr uint32_t RX_DMA_FRAMES = SAMPLE_RATE / 50;
  static constexpr uint32_t RX_DMA_DESCRIPTORS = 8;

  enum User : uint8_t { CAPTURE = 1 << 0, PLAYBACK = 1 << 1 };

  /**
   * Any task. Mark `user` as using the bus; the first user creates the channels (once) and starts the clocks.
   * Idempotent per user. Bounded: waits at most 1 s for another acquire()/release().
   */
  static esp_err_t acquire(User user);
  /** Any task. The last user to release stops the clocks. Idempotent per user. */
  static void release(User user);

  /**
   * Data interfaces for esp_codec_dev (one per codec device; esp_codec_dev_delete() does not free it,
   * audio_codec_delete_data_if() does). Capture: 16 kHz, 4 channels, 16 bits, as read from the ES7210's slots.
   * Playback: 16 kHz, 1 channel, 16 bits; each sample goes out in slots 0 and 2. Any other format fails
   * set_fmt(), and then every read or write fails.
   */
  static const audio_codec_data_if_t *new_capture_data_if();
  static const audio_codec_data_if_t *new_playback_data_if();

private:
  static esp_err_t _create_channels();
};
#endif
