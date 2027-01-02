#pragma once

#ifdef USE_ESP32

#include "../waveshare_duplex_audio.h"

#include "esphome/components/microphone/microphone.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/ringbuf.h>

#include <atomic>
#include <cstring>
#include <cmath>
#include <string>

namespace esphome {
namespace waveshare_duplex_audio {

/**
 * Duplex microphone with its own echo canceller (echo_canceller.h), fed by the
 * board's hardware echo reference. Gain and microphone can be changed at runtime.
 */
class WaveshareDuplexMicrophone : public microphone::Microphone, public Component {
 public:
  float get_setup_priority() const override { return setup_priority::DATA; }

  void setup() override;
  void dump_config() override;
  void loop() override;

  void start() override;
  void stop() override;

  void set_parent(WaveshareDuplexAudio *parent) { this->parent_ = parent; }
  // Rate this microphone publishes to the voice stack. Must stay at
  // WaveshareDuplexAudio::VOICE_SAMPLE_RATE (16 kHz) for
  // micro_wake_word; the I2S bus may run faster and is decimated to match.
  void set_output_sample_rate(uint32_t rate) { this->output_sample_rate_ = rate; }
  void set_aec_gain(float gain) { this->aec_gain_.store(gain); }

  float get_aec_gain() const { return this->aec_gain_.load(); }

  float get_aec_in_rms() const { return this->aec_in_rms_.load(); }
  float get_aec_out_rms() const { return this->aec_out_rms_.load(); }
  float get_aec_suppress_db() const { return this->aec_suppress_db_.load(); }

  // Per-RX-slot RMS of the raw ES7210 TDM frame (diagnostics). Slot order is
  // MIC1, MIC3(ref), MIC2, MIC4 — see WaveshareDuplexAudio::RX_SLOT_*.
  // How many consumers (micro_wake_word, voice assistant, stream_microphone)
  // are currently subscribed to the processed stream.
  int get_active_listeners() const { return this->active_listeners_.load(); }

  float get_ch_rms(int slot) const {
    return (slot >= 0 && slot < WaveshareDuplexAudio::RX_CHANNELS) ? this->ch_rms_[slot].load() : 0.0f;
  }

  // RX plumbing diagnostics. Frames counts successful I2S reads, empty counts
  // reads that returned no data (the loop uses a bounded timeout so a dead RX
  // cannot wedge the mic task). tdm is -1 when the ES7210 TDM switch failed,
  // 0 before the first attempt, 1 when the ADC is in TDM 4-slot mode.
  uint32_t get_rx_frames() const { return this->rx_frames_.load(); }
  uint32_t get_rx_empty() const { return this->rx_empty_.load(); }
  int get_tdm_state() const { return this->tdm_state_.load(); }
  static const char *ch_slot_name(int slot) {
    switch (slot) {
      case WaveshareDuplexAudio::RX_SLOT_MIC1: return "mic1(MIC1)";
      case WaveshareDuplexAudio::RX_SLOT_REF:  return "ref(MIC3)";
      case WaveshareDuplexAudio::RX_SLOT_MIC2: return "mic2(MIC2)";
      default: return "aux(MIC4)";
    }
  }

  // Debug tap: while enabled the mic task hands two raw (decimated) TDM slots
  // as interleaved int16 stereo @ voice rate to the tap callbacks (the yaml
  // forwards them to a second stream_microphone). 0 = off, 1 = MIC1+REF,
  // 2 = MIC2+REF, 3 = MIC1+MIC2. Diagnostics only — the voice path is untouched,
  // and chunks are skipped while internal RAM is low.
  void set_debug_tap(int mode) { this->debug_tap_.store(mode); }
  void add_tap_callback(std::function<void(const std::vector<uint8_t> &)> &&cb) {
    this->tap_callbacks_.add(std::move(cb));
  }

  // Per-task CPU usage log (every 10 s while enabled).
  void set_cpu_stats(bool enabled) { this->cpu_stats_.store(enabled); }


  // Which board microphone is used. RX slots: see WaveshareDuplexAudio::RX_SLOT_*.
  enum MicMode {
    MIC_MODE_MIC1 = 0,
    MIC_MODE_MIC2 = 1,
  };
  void set_mic_mode(int mode);
  int get_mic_mode() const { return this->mic_mode_.load(); }

 protected:
    [[noreturn]] static void mic_task(void *params);

    void process_();
    // I2S capture task + PSRAM ring (decouples DMA draining from processing).
    static void capture_task(void *param);
    size_t read_capture_(void *dst, size_t bytes, TickType_t timeout);
    RingbufHandle_t cap_ring_{nullptr};

    // Slots that need the full anti-alias FIR: the reference, the microphone in use
    // and whatever the debug tap sends. The others are only measured.
    uint32_t fir_mask_() const {
      constexpr uint32_t mic1 = 1u << WaveshareDuplexAudio::RX_SLOT_MIC1, mic2 = 1u << WaveshareDuplexAudio::RX_SLOT_MIC2;
      const int tap = this->debug_tap_.load();
      uint32_t m = (1u << WaveshareDuplexAudio::RX_SLOT_REF) | (this->mic_mode_.load() == MIC_MODE_MIC2 ? mic2 : mic1);
      if (tap == 1 || tap == 3) m |= mic1;
      if (tap == 2 || tap == 3) m |= mic2;
      return m;
    }

    void log_cpu_stats_();
    std::atomic<bool> cpu_stats_{false};


    // Debug tap sender (mic task only).
    void send_tap_(const int16_t *frames, size_t n_frames);
    std::atomic<int> debug_tap_{0};
    CallbackManager<void(const std::vector<uint8_t> &)> tap_callbacks_;
    bool tap_active_{false};
    uint32_t tap_skipped_{0};
    uint32_t tap_sent_{0};

    WaveshareDuplexAudio *parent_{nullptr};
    uint32_t output_sample_rate_{WaveshareDuplexAudio::VOICE_SAMPLE_RATE};
    TaskHandle_t task_handle_{nullptr};

    std::atomic<int> active_listeners_{0};
    std::atomic<float> aec_gain_{14.0f};
    std::atomic<int> mic_mode_{MIC_MODE_MIC2};
    std::atomic<uint32_t> config_gen_{0};

    std::atomic<float> aec_in_rms_{0.0f};
    std::atomic<float> aec_out_rms_{0.0f};
    std::atomic<float> aec_suppress_db_{0.0f};
    std::atomic<float> ch_rms_[WaveshareDuplexAudio::RX_CHANNELS]{};
    std::atomic<uint32_t> rx_frames_{0};
    std::atomic<uint32_t> rx_empty_{0};
    std::atomic<int> tdm_state_{0};
    uint32_t status_logs_{0};

};

}  // namespace waveshare_duplex_audio
}  // namespace esphome

#endif  // USE_ESP32
