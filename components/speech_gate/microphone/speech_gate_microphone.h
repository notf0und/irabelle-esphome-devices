#pragma once
#ifdef USE_ESP32
#include <atomic>
#include <span>
#include "gate.h"
#include "esphome/components/microphone/microphone.h"
#include "esphome/core/component.h"

namespace esphome {
namespace speech_gate {

class SpeechGateMicrophone : public microphone::Microphone, public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }
  void start() override;
  void stop() override;
  void set_source(microphone::Microphone *source) { this->source_ = source; }
  void set_level(float level) { this->level_ = level; }
  // For the wake sound: forget_early() before listening starts, then early() tells after
  // 0.3 s whether the user pauses, and hold() keeps that sound from passing for speech.
  void forget_early() { this->early_ = ::gate_logic::UNDECIDED; }
  ::gate_logic::Early early() const { return this->early_; }
  void hold(uint32_t ms) { this->hold_ = ms / 16; }

 protected:
  void on_audio_(const microphone::AudioCapture &capture);  // microphone task

  microphone::Microphone *source_{nullptr};
  ::gate_logic::Gate *gate_{nullptr};  // PSRAM
  float level_{900.0f};
  std::atomic<::gate_logic::Early> early_{::gate_logic::UNDECIDED};
  std::atomic<int> hold_{0};
  std::atomic<bool> active_{false};
  std::atomic<bool> restart_{false};
  std::atomic<uint32_t> opened_after_ms_{0};
  uint32_t started_ms_{0};
  int16_t part_[::gate_logic::BLOCK];
  size_t part_len_{0};
};

}  // namespace speech_gate
}  // namespace esphome
#endif
