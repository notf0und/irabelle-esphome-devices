#pragma once
// LOCAL ADDITION (not part of ESPHome). Remembers how loud the last few seconds were, to tell a
// "Stop" said on its own from a word that only sounds like it ("tell me a story", "turn off ...").
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace esphome::micro_wake_word {

class RecentLoudness {
 public:
  static constexpr uint32_t BLOCK = 800;       // 50 ms at 16 kHz
  static constexpr uint32_t KEPT = 64;         // 3.2 s
  static constexpr uint32_t WORD = 12;         // the word itself: up to 0.6 s before the detection
  static constexpr uint32_t SKIP = 4;          // its tail: 0.2 s after
  static constexpr uint32_t WAIT = 18;         // quiet is needed until 0.9 s after
  static constexpr float QUIET = 0.15f;        // of the word's own level
  static constexpr float FLOOR = 80.0f;        // never call the room's own noise speech

  // Detection task
  void add(const int16_t *samples, size_t n) {
    for (size_t i = 0; i < n; i++) {
      this->sum_ += (float) samples[i] * samples[i];
      if (++this->filled_ == BLOCK) {
        const uint32_t c = this->count_.load(std::memory_order_relaxed);
        this->level_[c % KEPT] = std::sqrt(this->sum_ / BLOCK);
        this->count_.store(c + 1, std::memory_order_release);
        this->sum_ = 0;
        this->filled_ = 0;
      }
    }
  }
  void mark() { this->mark_.store(this->count_.load(std::memory_order_relaxed), std::memory_order_release); }

  // Main loop, about a second after mark()
  bool quiet_since_mark() const {
    const uint32_t end = this->count_.load(std::memory_order_acquire), m = this->mark_.load(std::memory_order_acquire);
    if (end - m < WAIT || end - m + WORD >= KEPT)
      return false;  // asked too early or too late to know
    float word = 0;
    for (uint32_t i = m > WORD ? m - WORD : 0; i < m; i++)
      word = std::max(word, this->level_[i % KEPT]);
    const float limit = std::max(QUIET * word, FLOOR);
    int loud = 0;
    for (uint32_t i = m + SKIP; i < m + WAIT; i++)
      loud += this->level_[i % KEPT] > limit;
    return loud <= 1;
  }

 protected:
  float level_[KEPT]{};
  float sum_{0};
  uint32_t filled_{0};
  std::atomic<uint32_t> count_{0}, mark_{0};
};

}  // namespace esphome::micro_wake_word
