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
static constexpr int KEPT = 72;        // blocks played back when the gate opens (1.15 s)
static constexpr int SKIP = 19;        // first 0.3 s not counted: end of the wake word, music getting quieter
static constexpr int WINDOW = 14;      // loud blocks are counted over this many
static constexpr int GIVE_UP = 375;    // opens by itself after 6 s, for somebody speaking softly

// After 0.3 s: did the user go on talking right after the wake word, or pause?
enum Early { UNDECIDED, PAUSE, TALKING };

class Gate {
 public:
  float level{900.0f};  // RMS of a loud block
  int need{6};          // loud blocks needed (96 ms; a click is shorter)

  // Loud sound is not taken for speech during the next blocks: the screen plays a sound.
  void hold(int blocks) { hold_until_ = blocks_ + blocks; }
  Early early() const { return early_; }

  void reset() {
    hold_until_ = SKIP;
    early_loud_ = 0;
    early_ = UNDECIDED;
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
    // The wake sound itself is louder than any voice: 29000 against 6000. It is left out.
    const bool holding = blocks_ < hold_until_ && hold_until_ > SKIP;
    if (count_ == KEPT) pop_();
    std::memcpy(kept_[(head_ + count_++) % KEPT], in, sizeof(out_));
    if (!open_) {
      float sum = 0;
      for (int i = 0; i < BLOCK; i++) sum += (float) in[i] * in[i];
      if (holding && sum > 6000.0f * 6000.0f * BLOCK)
        std::memset(kept_[(head_ + count_ - 1) % KEPT], 0, sizeof(out_));
      const bool loud_now = sum >= level * level * BLOCK;
      if (early_ == UNDECIDED) {
        if (blocks_ >= 6) early_loud_ += loud_now;   // before 0.1 s it can be the wake word
        if (blocks_ >= SKIP - 1) early_ = early_loud_ >= 4 ? TALKING : PAUSE;
      }
      const bool is_loud = blocks_ >= hold_until_ && loud_now;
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
  int hold_until_{SKIP}, early_loud_{0};
  Early early_{UNDECIDED};
  uint32_t loud_{0};
  int16_t kept_[KEPT][BLOCK];
  int16_t out_[BLOCK];
};

}  // namespace gate_logic
