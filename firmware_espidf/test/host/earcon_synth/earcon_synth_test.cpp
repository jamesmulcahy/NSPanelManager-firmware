// The speaker's tone renderer (lib/Speaker/EarconSynth.hpp). Plain C++: test/host/earcon_synth/build.sh
// compiles and runs it.

#include "EarconSynth.hpp"

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

using namespace EarconSynth;

static int failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                          \
    }                                                                      \
  } while (0)

// The whole sound, rendered `block` frames at a time.
static std::vector<int16_t> render_all(const Note *notes, size_t count, size_t block) {
  Renderer renderer;
  renderer.start(notes, count);
  std::vector<int16_t> out;
  std::vector<int16_t> buffer(block);
  for (;;) {
    const size_t n = renderer.render(buffer.data(), block);
    out.insert(out.end(), buffer.begin(), buffer.begin() + n);
    if (n < block) {
      CHECK(renderer.done());
      break;
    }
  }
  CHECK(renderer.render(buffer.data(), block) == 0);
  return out;
}

// The largest step between two samples: a click shows as a step far above what the tone itself makes.
static int max_step(const std::vector<int16_t> &samples, size_t from, size_t to) {
  int step = 0;
  for (size_t i = from + 1; i < to; i++) {
    step = std::max(step, std::abs(samples[i] - samples[i - 1]));
  }
  return step;
}

// A sine at `hz` and `level` % changes by at most 2 pi hz / fs of its amplitude per sample.
static int sine_step(const Note &note) {
  const float amplitude = note.level / 100.0f * 32767.0f;
  const float overtone = note.overtone / 100.0f;
  return (int)(amplitude * 2.0f * (float)M_PI * note.hz * (1.0f + 3.0f * overtone) / (1.0f + overtone) / SAMPLE_RATE) + 2;
}

static void every_earcon() {
  for (int e = 0; e < (int)Earcon::COUNT; e++) {
    const Sound sound = EarconSynth::sound((Earcon)e);
    CHECK(sound.notes != nullptr && sound.count > 0);
    const std::vector<int16_t> samples = render_all(sound.notes, sound.count, 160);
    CHECK(samples.size() == total_frames(sound.notes, sound.count));
    // Short: none longer than 400 ms.
    CHECK(samples.size() <= frames_for_ms(400));
    size_t at = 0;
    for (size_t i = 0; i < sound.count; i++) {
      const Note &note = sound.notes[i];
      const size_t length = frames_for_ms(note.ms);
      // Each note starts and ends at zero, and never jumps (no click between notes).
      CHECK(samples[at] == 0);
      CHECK(samples[at + length - 1] == 0);
      CHECK(max_step(samples, at, at + length) <= sine_step(note));
      // Within its level.
      int peak = 0;
      for (size_t j = at; j < at + length; j++) {
        peak = std::max(peak, std::abs((int)samples[j]));
      }
      CHECK(peak <= note.level * 32767 / 100 + 1);
      if (note.hz != 0) {
        CHECK(peak > note.level * 32767 / 100 * 8 / 10); // It does reach (most of) its level
      } else {
        CHECK(peak == 0);
      }
      at += length;
    }
    CHECK(std::string(EarconSynth::name((Earcon)e)) != "?");
  }
  CHECK(EarconSynth::sound(Earcon::COUNT).notes == nullptr);
}

// Rendering in blocks of any size gives the same samples.
static void blocks_do_not_matter() {
  const Sound sound = EarconSynth::sound(Earcon::SENT);
  const std::vector<int16_t> whole = render_all(sound.notes, sound.count, 100000);
  CHECK(render_all(sound.notes, sound.count, 160) == whole);
  CHECK(render_all(sound.notes, sound.count, 1) == whole);
  CHECK(render_all(sound.notes, sound.count, 77) == whole);
}

// fade_out() ends the sound within 5 ms, ramping down from where it was: no step, ends at zero.
static void fade_out() {
  const Note tone[] = {{1000, 500, 80, 0}};
  Renderer renderer;
  renderer.start(tone, 1);
  std::vector<int16_t> out(frames_for_ms(100));
  CHECK(renderer.render(out.data(), out.size()) == out.size()); // Mid-note, at full level
  renderer.fade_out();
  renderer.fade_out(); // A second call does not restart the fade
  std::vector<int16_t> tail(1000);
  const size_t n = renderer.render(tail.data(), tail.size());
  CHECK(n == Renderer::FADE_OUT_FRAMES);
  CHECK(renderer.done());
  CHECK(tail[n - 1] == 0);
  std::vector<int16_t> joined(out.end() - 1, out.end());
  joined.insert(joined.end(), tail.begin(), tail.begin() + n);
  CHECK(max_step(joined, 0, joined.size()) <= sine_step(tone[0]));
  // Fading a finished sound does nothing.
  renderer.fade_out();
  CHECK(renderer.render(tail.data(), tail.size()) == 0);
}

// A tone too short for a whole attack and release still starts and ends at zero.
static void short_tone() {
  const Note tone[] = {{2000, 10, 50, 0}};
  const std::vector<int16_t> samples = render_all(tone, 1, 160);
  CHECK(samples.size() == frames_for_ms(10));
  CHECK(samples.front() == 0 && samples.back() == 0);
  CHECK(max_step(samples, 0, samples.size()) <= sine_step(tone[0]));
}

int main() {
  every_earcon();
  blocks_do_not_matter();
  fade_out();
  short_tone();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("earcon_synth: all passed\n");
  return 0;
}
