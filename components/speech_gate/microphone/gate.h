#pragma once
// Silence until somebody near the screen speaks, then everything, including the
// half second before it was noticed.
//
// Home Assistant decides when a request is over, and its speech detector does not
// care how loud a sound is: quiet voices or music in the background started a
// "request", and two seconds after the wake word it stopped listening.
#include <cmath>
#include <cstdint>
#include <cstring>

namespace gate_logic {

static constexpr int BLOCK = 256;      // 16 ms at 16 kHz
static constexpr int KEPT = 32;        // blocks played back when the gate opens (512 ms)
static constexpr int WINDOW = 14;      // loud blocks are counted over this many
static constexpr int SKIP = 19;        // first 0.3 s: end of the wake word, music getting quieter
static constexpr int GIVE_UP = 375;    // opens by itself after 6 s, for somebody speaking softly

class Gate {
 public:
  float level{900.0f};  // RMS of a loud block
  int need{6};          // loud blocks needed (96 ms; a click is shorter)

  void reset() {
    open_ = false;
    blocks_ = head_ = count_ = 0;
    loud_ = 0;
  }
  bool is_open() const { return open_; }

  // emit(int16_t *block) is called with BLOCK samples: once, or twice while the
  // kept sound is catching up.
  template<typename F> void process(const int16_t *in, F &&emit) {
    if (open_ && count_ == 0) {
      std::memcpy(out_, in, sizeof(out_));
      emit(out_);
      return;
    }
    if (count_ == KEPT) pop_();
    std::memcpy(kept_[(head_ + count_++) % KEPT], in, sizeof(out_));
    if (!open_) {
      float sum = 0;
      for (int i = 0; i < BLOCK; i++) sum += (float) in[i] * in[i];
      const bool is_loud = blocks_ >= SKIP && sum >= level * level * BLOCK;
      loud_ = ((loud_ << 1) | (is_loud ? 1u : 0u)) & ((1u << WINDOW) - 1);
      if (__builtin_popcount(loud_) < need && blocks_++ < GIVE_UP) {
        std::memset(out_, 0, sizeof(out_));
        emit(out_);
        return;
      }
      open_ = true;
    }
    for (int i = 0; i < 2 && count_ > 0; i++) {
      pop_();
      emit(out_);
    }
  }

 protected:
  void pop_() {
    std::memcpy(out_, kept_[head_], sizeof(out_));
    head_ = (head_ + 1) % KEPT;
    count_--;
  }
  bool open_{false};
  int blocks_{0}, head_{0}, count_{0};
  uint32_t loud_{0};
  int16_t kept_[KEPT][BLOCK];
  int16_t out_[BLOCK];
};

}  // namespace gate_logic
