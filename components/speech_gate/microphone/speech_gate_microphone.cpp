#include "speech_gate_microphone.h"
#ifdef USE_ESP32
#include <algorithm>
#include <new>
#include <esp_heap_caps.h>
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome {
namespace speech_gate {

static const char *const TAG = "speech_gate";

void SpeechGateMicrophone::setup() {
  this->audio_stream_info_ = audio::AudioStreamInfo(16, 1, 16000);
  void *mem = heap_caps_malloc(sizeof(::gate_logic::Gate), MALLOC_CAP_SPIRAM);
  if (mem == nullptr) {
    ESP_LOGE(TAG, "No memory");
    this->mark_failed();
    return;
  }
  this->gate_ = new (mem)::gate_logic::Gate();
  this->gate_->level = this->level_;
  this->source_->add_data_callback([this](const microphone::AudioCapture &capture) { this->on_audio_(capture); });
}

void SpeechGateMicrophone::dump_config() {
  ESP_LOGCONFIG(TAG, "Speech gate: opens at level %.0f", this->level_);
}

void SpeechGateMicrophone::start() {
  if (this->is_failed() || this->state_ != microphone::STATE_STOPPED)
    return;
  this->started_ms_ = millis();
  this->restart_.store(true);
  this->source_->start();
  this->active_.store(true);
  this->state_ = microphone::STATE_RUNNING;
}

void SpeechGateMicrophone::stop() {
  if (this->state_ == microphone::STATE_STOPPED)
    return;
  this->active_.store(false);
  this->source_->stop();
  this->state_ = microphone::STATE_STOPPED;
}

void SpeechGateMicrophone::loop() {
  const uint32_t ms = this->opened_after_ms_.exchange(0);
  if (ms != 0)
    ESP_LOGI(TAG, "Somebody speaks, %u ms after listening started", (unsigned) ms);
}

void SpeechGateMicrophone::on_audio_(const microphone::AudioCapture &capture) {
  if (!this->active_.load())
    return;
  if (this->restart_.exchange(false)) {
    this->gate_->reset();
    this->hold_ = 0;
    this->part_len_ = 0;
  }
  const auto *in = reinterpret_cast<const int16_t *>(capture.data.data());
  size_t left = capture.data.size() / sizeof(int16_t);
  while (left > 0) {
    const size_t n = std::min(left, (size_t) ::gate_logic::BLOCK - this->part_len_);
    std::copy(in, in + n, this->part_ + this->part_len_);
    in += n;
    left -= n;
    this->part_len_ += n;
    if (this->part_len_ < (size_t) ::gate_logic::BLOCK)
      break;
    this->part_len_ = 0;
    const bool was_open = this->gate_->is_open();
    const int hold = this->hold_.exchange(0);
    if (hold > 0)
      this->gate_->hold(hold);
    this->gate_->process(this->part_, [this](int16_t *block) {
      this->publish_audio_({reinterpret_cast<uint8_t *>(block), ::gate_logic::BLOCK * sizeof(int16_t)},
                           this->audio_stream_info_);
    });
    this->early_ = this->gate_->early();
    if (!was_open && this->gate_->is_open())
      this->opened_after_ms_.store(std::max<uint32_t>(1, millis() - this->started_ms_));
  }
}

}  // namespace speech_gate
}  // namespace esphome
#endif
