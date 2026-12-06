#pragma once
// The speaker's sounds, rendered at run time: no audio assets. Plain C++ (no ESP-IDF):
// test/host/speaker/build.sh tests it.
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace EarconSynth {

constexpr uint32_t SAMPLE_RATE = 16000; // The audio bus's (BoardAudio::SAMPLE_RATE): 8 kHz is the highest tone

/**
 * One note: a sine at `hz` (0 is a rest) for `ms`, at `level` percent of full scale, plus `overtone` percent
 * of its third harmonic (a small speaker barely plays a pure tone under about 500 Hz; the harmonic makes a low
 * note audible). Each note fades in over up to 4 ms and out over up to 10 ms (raised cosine), so it starts
 * and ends at zero: no click between notes, nor at the start or end.
 */
struct Note {
  uint16_t hz;
  uint16_t ms;
  uint8_t level;
  uint8_t overtone;
};

// The mic button's sounds. The codec's volume scales all of them.
enum class Earcon : uint8_t {
  RECORDING_STARTED, // Start talking now: two quick rising notes, 100 ms
  SENT,              // The message went: a rising fifth, 200 ms
  FAILED,            // It did not: two low falling notes, 360 ms
  COUNT,
};

struct Sound {
  const Note *notes;
  size_t count;
};

inline constexpr Note STARTED_NOTES[] = {{880, 45, 45, 0}, {1319, 55, 45, 0}};
inline constexpr Note SENT_NOTES[] = {{1047, 70, 40, 0}, {0, 20, 0, 0}, {1568, 110, 40, 0}};
inline constexpr Note FAILED_NOTES[] = {{494, 130, 50, 30}, {0, 30, 0, 0}, {370, 200, 50, 30}};

inline Sound sound(Earcon earcon) {
  switch (earcon) {
  case Earcon::RECORDING_STARTED:
    return {STARTED_NOTES, sizeof(STARTED_NOTES) / sizeof(Note)};
  case Earcon::SENT:
    return {SENT_NOTES, sizeof(SENT_NOTES) / sizeof(Note)};
  case Earcon::FAILED:
    return {FAILED_NOTES, sizeof(FAILED_NOTES) / sizeof(Note)};
  default:
    return {nullptr, 0};
  }
}

inline const char *name(Earcon earcon) {
  switch (earcon) {
  case Earcon::RECORDING_STARTED:
    return "started";
  case Earcon::SENT:
    return "sent";
  case Earcon::FAILED:
    return "failed";
  default:
    return "?";
  }
}

constexpr size_t frames_for_ms(uint32_t ms) {
  return (size_t)ms * SAMPLE_RATE / 1000;
}

inline size_t total_frames(const Note *notes, size_t count) {
  size_t frames = 0;
  for (size_t i = 0; i < count; i++) {
    frames += frames_for_ms(notes[i].ms);
  }
  return frames;
}

/**
 * Renders a sequence of notes (which must outlive it) into 16-bit mono, a block at a time. fade_out() ends it
 * early without a click: the rest of the current note is replaced by a short release from where it is.
 */
class Renderer {
public:
  static constexpr size_t ATTACK_FRAMES = frames_for_ms(4);
  static constexpr size_t RELEASE_FRAMES = frames_for_ms(10);
  static constexpr size_t FADE_OUT_FRAMES = frames_for_ms(5);

  void start(const Note *notes, size_t count) {
    _notes = notes;
    _count = count;
    _note = 0;
    _at = 0;
    _phase = 0.0f;
    _fade_left = 0;
    _fading = false;
  }

  bool done() const { return _note >= _count; }

  // Ends the sound within FADE_OUT_FRAMES, ramping down from the current level.
  void fade_out() {
    if (!done() && !_fading) {
      _fading = true;
      _fade_left = FADE_OUT_FRAMES;
    }
  }

  // Up to `frames` samples into `out`; returns how many were written (fewer only at the end, 0 once done).
  size_t render(int16_t *out, size_t frames) {
    size_t written = 0;
    while (written < frames && !done()) {
      const Note &note = _notes[_note];
      const size_t length = frames_for_ms(note.ms);
      if (_at >= length) {
        _next();
        continue;
      }
      float envelope = _envelope(length);
      if (_fading) {
        if (_fade_left == 0) {
          _note = _count; // Faded out: the end
          break;
        }
        envelope *= (float)(_fade_left - 1) / FADE_OUT_FRAMES;
        _fade_left--;
      }
      float sample = 0.0f;
      if (note.hz != 0 && note.level != 0) {
        const float overtone = note.overtone / 100.0f;
        // Minus: sin x - a sin 3x peaks at exactly 1 + a (at x = pi/2), so the note reaches its level.
        sample = (sinf(_phase) - overtone * sinf(3.0f * _phase)) / (1.0f + overtone);
        sample *= envelope * note.level / 100.0f * 32767.0f;
        _phase += 2.0f * (float)M_PI * note.hz / SAMPLE_RATE;
        if (_phase > 2.0f * (float)M_PI) {
          _phase -= 2.0f * (float)M_PI;
        }
      }
      out[written++] = (int16_t)lrintf(sample);
      _at++;
    }
    return written;
  }

private:
  void _next() {
    _note++;
    _at = 0;
    _phase = 0.0f;
  }

  // Raised-cosine attack and release: 0 at the first and last sample of the note.
  float _envelope(size_t length) const {
    const size_t attack = length / 4 < ATTACK_FRAMES ? length / 4 : ATTACK_FRAMES;
    const size_t release = length / 3 < RELEASE_FRAMES ? length / 3 : RELEASE_FRAMES;
    const size_t last = length - 1;
    if (attack > 0 && _at < attack) {
      return 0.5f - 0.5f * cosf((float)M_PI * _at / attack);
    }
    if (release > 0 && last - _at < release) {
      return 0.5f - 0.5f * cosf((float)M_PI * (last - _at) / release);
    }
    return 1.0f;
  }

  const Note *_notes = nullptr;
  size_t _count = 0;
  size_t _note = 0;
  size_t _at = 0;
  float _phase = 0.0f;
  size_t _fade_left = 0;
  bool _fading = false;
};

} // namespace EarconSynth
