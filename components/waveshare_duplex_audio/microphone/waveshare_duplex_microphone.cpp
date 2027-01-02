#include "waveshare_duplex_microphone.h"
#include "stop_samples.h"
#include "echo_canceller.h"
#include <esp_memory_utils.h>

#ifdef USE_ESP32

#include <driver/i2s_std.h>
#include <esp_aec.h>
#include <esp_aec_nlp.h>
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "model_path.h"
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_timer.h>
#include <freertos/idf_additions.h>
#include <freertos/ringbuf.h>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/components/audio/audio.h"

#include <cstring>
#include <algorithm>
#include <vector>
#include <cmath>


namespace esphome {
namespace waveshare_duplex_audio {

static const char *const MIC_TAG = "waveshare_duplex.mic";

// Optional embedded ESP-SR model blob: scripts/pack-models.sh --emit-blob
// writes srmodels_blob.cpp next to the component, and the Python side defines
// USE_SRMODELS_BLOB when that file exists (the reference must be strong, as a
// weak one would not pull the archive member out of libsrc.a).
#ifdef USE_SRMODELS_BLOB
extern "C" {
extern const uint8_t srmodels_blob[];
extern const uint8_t srmodels_blob_end[];
}
#endif

static const size_t       MIC_TASK_STACK    = 16384;
// Processing tasks run at the media pipeline's priority (1) so NSNet2 cannot
// starve playback; the capture task below keeps the I2S stream lossless, and
// its 300 ms ring absorbs processing latency.
static const UBaseType_t  MIC_TASK_PRIORITY = 1;
// AFE fetch task (output gain, barge-in, consumers), stack in PSRAM.
static const uint32_t     FETCH_TASK_STACK    = 8192;
static const UBaseType_t  FETCH_TASK_PRIORITY = 1;
// I2S capture task: does nothing but drain the RX DMA into a PSRAM ring.
static const uint32_t     CAPTURE_TASK_STACK    = 3072;
// Core placement, from per-task CPU stats during TTS playback: core 0 carries
// WiFi and the announcement decoder (~70%), core 1 only ESPHome's loopTask
// (~4%). The heavy mic task therefore runs on core 1 at the loop's priority (1):
// equal priority means round-robin, so it cannot starve the main loop (at
// priority 5 it did: task-watchdog resets and frozen captions). The light
// capture/fetch tasks stay on core 0.
static const BaseType_t   MIC_CORE              = 1;
static const BaseType_t   AUDIO_CORE            = 0;
static const UBaseType_t  CAPTURE_TASK_PRIORITY = 18;
// One RX frame carries the full ES7210 TDM group: MIC1, MIC3(ref), MIC2, MIC4.
static const uint32_t     RX_CHANNELS       = WaveshareDuplexAudio::RX_CHANNELS;
static const uint32_t     CH_MIC1           = WaveshareDuplexAudio::RX_SLOT_MIC1;
static const uint32_t     CH_REF            = WaveshareDuplexAudio::RX_SLOT_REF;
static const uint32_t     CH_MIC2           = WaveshareDuplexAudio::RX_SLOT_MIC2;

// Decimate one raw TDM frame from the I2S bus rate down to the voice rate, in
// place. `buf` holds in_frames * RX_CHANNELS interleaved int16 samples and the
// result is the first out_frames * RX_CHANNELS entries. ratio == 1 is a no-op
// (16 kHz bus keeps the old code path).
//
// This used to average `ratio` samples (a box filter). At 48 -> 16 kHz that cut
// 8 kHz by 3.5 dB and folded 8-16 kHz back into the speech band only ~6 dB down,
// smearing the fricatives (s/sh/f/t) STT relies on. Now a Kaiser-windowed sinc
// FIR (~60 dB stopband, flat to ~6.5 kHz) is evaluated at the kept samples only,
// with history carried across calls. Mic and reference slots go through the same
// filter, so their relative alignment (what the AEC cares about) is unchanged.
class TdmDecimator {
 public:
  // fir_mask: slots that get the full FIR; the others (diagnostics only) get a
  // cheap box average, which keeps the mic task's CPU cost down.
  void process(int16_t *buf, size_t in_frames, size_t out_frames, uint32_t ratio, uint32_t fir_mask) {
    if (ratio <= 1) return;
    if (ratio != this->ratio_) this->configure_(ratio);
    const size_t n_taps = this->taps_q15_.size();
    const size_t hist = n_taps - 1;
    const size_t half = hist / 2;  // n_taps is odd: symmetric pairs + centre tap

    // Channels outside the mask (diagnostics only) get a cheap box average,
    // in place. Safe: output j is written at j*RX_CHANNELS+c while reads start
    // at (j*ratio)*RX_CHANNELS+c, never behind the write cursor.
    for (uint32_t c = 0; c < RX_CHANNELS; ++c) {
      if (fir_mask & (1u << c)) continue;
      for (size_t j = 0; j < out_frames; ++j) {
        int32_t acc = 0;
        for (uint32_t k = 0; k < ratio; ++k)
          acc += buf[(j * ratio + k) * RX_CHANNELS + c];
        buf[j * RX_CHANNELS + c] = (int16_t) (acc / (int32_t) ratio);
      }
    }

    // FIR channels: de-interleave into an internal-RAM line [history | new],
    // then a symmetric Q15 FIR evaluated only at the kept samples (int32 MACs).
    for (uint32_t c = 0; c < RX_CHANNELS; ++c) {
      if (!(fir_mask & (1u << c))) continue;
      std::vector<int16_t> &line = this->lines_[c];
      if (line.size() != hist + in_frames) {
        std::vector<int16_t> h(line.begin(), line.begin() + std::min(line.size(), hist));
        line.assign(hist + in_frames, 0);
        std::copy(h.begin(), h.end(), line.begin());
      }
      for (size_t i = 0; i < in_frames; ++i)
        line[hist + i] = buf[i * RX_CHANNELS + c];
      const int16_t *h = this->taps_q15_.data();
      for (size_t j = 0; j < out_frames; ++j) {
        const int16_t *x = line.data() + j * ratio + (ratio - 1);  // oldest sample of this window
        int32_t acc = (int32_t) h[half] * x[half];
        for (size_t k = 0; k < half; ++k)
          acc += (int32_t) h[k] * ((int32_t) x[k] + (int32_t) x[hist - k]);
        acc = (acc + (1 << 14)) >> 15;
        buf[j * RX_CHANNELS + c] = (int16_t) std::max<int32_t>(-32768, std::min<int32_t>(32767, acc));
      }
      std::copy(line.end() - hist, line.end(), line.begin());
    }
  }

 protected:
  static double bessel_i0_(double x) {
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 32; ++k) {
      term *= (x / (2.0 * k)) * (x / (2.0 * k));
      sum += term;
    }
    return sum;
  }

  void configure_(uint32_t ratio) {
    // 26 taps per decimation step: 79 taps at 48 -> 16 kHz.
    const size_t n_taps = 26 * ratio + 1;
    const double beta = 5.65;                 // Kaiser, ~60 dB stopband
    const double fc = 0.475 / (double) ratio;  // cutoff / input rate (7.6 kHz of 48 kHz)
    const double mid = (double) (n_taps - 1) / 2.0;
    const double i0_beta = bessel_i0_(beta);
    this->taps_q15_.assign(n_taps, 0);
    double sum = 0.0;
    std::vector<double> h(n_taps);
    for (size_t n = 0; n < n_taps; ++n) {
      const double m = (double) n - mid;
      const double sinc = (m == 0.0) ? 2.0 * fc : sin(2.0 * M_PI * fc * m) / (M_PI * m);
      const double r = m / mid;
      h[n] = sinc * bessel_i0_(beta * sqrt(std::max(0.0, 1.0 - r * r))) / i0_beta;
      sum += h[n];
    }
    for (size_t n = 0; n < n_taps; ++n)
      this->taps_q15_[n] = (int16_t) lrint(h[n] / sum * 32768.0);  // unity DC gain, Q15
    for (auto &line : this->lines_)
      line.clear();
    this->ratio_ = ratio;
    ESP_LOGI(MIC_TAG, "Decimator: %" PRIu32 ":1, %u-tap Kaiser FIR, cutoff %.0f%% of output Nyquist", ratio,
             (unsigned) n_taps, 95.0);
  }

  uint32_t ratio_{0};
  std::vector<int16_t> taps_q15_;
  // Per-slot [history | block] lines, ~3 KB each (PSRAM, being over the 2 KB
  // SPIRAM_MALLOC_ALWAYSINTERNAL threshold; the access is sequential, so the
  // cache keeps it fast).
  std::vector<int16_t> lines_[RX_CHANNELS];
};

// Only the mic task touches this.
static TdmDecimator s_decimator;

static void decimate_tdm_in_place(int16_t *buf, size_t in_frames, size_t out_frames, uint32_t ratio,
                                  uint32_t fir_mask) {
  s_decimator.process(buf, in_frames, out_frames, ratio, fir_mask);
}

// Logs the voice-rate frames the mic task actually got per wall-clock second.
// Anything well below the configured rate means I2S RX data is being lost
// (DMA overflow while the task is starved), which no echo canceller survives.
static void log_mic_rate(size_t frames, uint32_t expected_hz) {
  static uint32_t t0 = 0;
  static uint64_t acc = 0;
  const uint32_t now = millis();
  if (t0 == 0) t0 = now;
  acc += frames;
  if (now - t0 >= 10000) {
    const float hz = (float) acc * 1000.0f / (float) (now - t0);
    ESP_LOGI(MIC_TAG, "Mic rate: %.0f Hz over %.1f s (expected %" PRIu32 ", %.1f%% lost)", hz, (now - t0) / 1000.0f,
             expected_hz, 100.0f * (1.0f - hz / (float) expected_hz));
    t0 = now;
    acc = 0;
  }
}

void WaveshareDuplexMicrophone::setup() {
  // Published to the voice stack at the 16 kHz voice rate even when the I2S bus
  // runs faster for playback quality; the mic task decimates to match.
  this->audio_stream_info_ = audio::AudioStreamInfo(
      16, 1, this->output_sample_rate_);

  BaseType_t ret = xTaskCreatePinnedToCore(
      WaveshareDuplexMicrophone::mic_task,
      "wsdpx_mic",
      MIC_TASK_STACK,
      this,
      MIC_TASK_PRIORITY,
      &this->task_handle_,
      MIC_CORE);

  if (ret != pdPASS || !this->task_handle_) {
    ESP_LOGE(MIC_TAG, "Failed to create mic task (ret=%d)", (int) ret);
    this->mark_failed();
  } else {
    ESP_LOGI(MIC_TAG,
             "Mic task created (aec_gain=%.1f, bus=%" PRIu32 " Hz, voice=%" PRIu32 " Hz, decimate %" PRIu32 ":1)",
             this->aec_gain_.load(), this->parent_->get_sample_rate(), this->output_sample_rate_,
             this->parent_->get_decimation_ratio());
  }
}

void WaveshareDuplexMicrophone::dump_config() {
  const char *nlp_names[] = {"normal", "aggressive", "very_aggressive"};
  int nlp = this->aec_nlp_target_.load();
  
  ESP_LOGCONFIG(MIC_TAG,
                "Waveshare Duplex Microphone:\n"
                "  Sample rate: %" PRIu32 " Hz\n"
                "  AEC gain: %.1f\n"
                "  AEC NLP: %s\n"
                "  AEC mode: %d\n"
                "  AEC filter length: %d\n"
                "  Mic mode: %d (%s)\n"
                "  AEC ref source: %s\n"
                "  Audio frontend: %s (%s)",
                this->parent_->get_sample_rate(), this->aec_gain_.load(),
                (nlp >= 0 && nlp <= 2) ? nlp_names[nlp] : "unknown", this->aec_mode_.load(),
                this->aec_filter_length_.load(), this->get_mic_mode(),
                mic_mode_is_dual(this->get_mic_mode()) ? "dual" : "single",
                ref_source_name(this->get_ref_source()),
                frontend_name(this->get_audio_frontend()),
                this->get_audio_frontend() == FRONTEND_AFE ? afe_kind_name(this->get_afe_kind()) : "n/a");
}

// Periodic status readback at DEBUG (the yaml's global level is INFO, so this
// only appears with the "Log Level" select raised). Boot-time logs happen before
// WiFi/API is up, which is why the state is re-emitted for a while at all.
// Per-task CPU share over the last 10 s (FreeRTOS run-time stats), logged at
// INFO while enabled. Percentages are of one core.
void WaveshareDuplexMicrophone::log_cpu_stats_() {
  static uint32_t last_ms = 0;
  const uint32_t now = millis();
  if (now - last_ms < 10000) return;
  last_ms = now;
  static std::vector<std::pair<UBaseType_t, configRUN_TIME_COUNTER_TYPE>> prev;
  static configRUN_TIME_COUNTER_TYPE prev_total = 0;
  const UBaseType_t n = uxTaskGetNumberOfTasks();
  std::vector<TaskStatus_t> st(n + 4);
  configRUN_TIME_COUNTER_TYPE total = 0;
  const UBaseType_t got = uxTaskGetSystemState(st.data(), st.size(), &total);
  const configRUN_TIME_COUNTER_TYPE dt = total - prev_total;
  std::vector<std::pair<float, const char *>> rows;
  std::vector<std::pair<UBaseType_t, configRUN_TIME_COUNTER_TYPE>> cur;
  for (UBaseType_t i = 0; i < got; ++i) {
    cur.emplace_back(st[i].xTaskNumber, st[i].ulRunTimeCounter);
    for (auto &p : prev) {
      if (p.first == st[i].xTaskNumber && dt > 0) {
        rows.emplace_back(100.0f * (float) (st[i].ulRunTimeCounter - p.second) / (float) dt, st[i].pcTaskName);
        break;
      }
    }
  }
  prev.swap(cur);
  prev_total = total;
  if (rows.empty()) return;
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
  std::string line;
  char buf[40];
  for (size_t i = 0; i < rows.size() && i < 14; ++i) {
    snprintf(buf, sizeof(buf), "%s %.0f%% ", rows[i].second, rows[i].first);
    line += buf;
  }
  ESP_LOGI(MIC_TAG, "CPU (%% of one core, 10 s): %s", line.c_str());
}

void WaveshareDuplexMicrophone::loop() {
  if (this->cpu_stats_.load()) this->log_cpu_stats_();
  static uint32_t last_ms = 0;
  uint32_t now = millis();
  // 5 s cadence for the first 20 s, then every 60 s.
  uint32_t period = (this->status_logs_ < 4) ? 5000 : 60000;
  if (last_ms != 0 && (now - last_ms) < period)
    return;
  last_ms = now;
  this->status_logs_++;

  ESP_LOGD(MIC_TAG,
           "Audio path: frontend=%s/%s ref=%s tdm=%s rx_frames=%" PRIu32 " rx_empty=%" PRIu32
           " rms=[%.0f %.0f %.0f %.0f] in=%.0f out=%.0f afe_feed=%d ch=%d produced=%" PRIu32
           " retries=%d models=%d listeners=%d vad=%s barge=%" PRIu32, 
           frontend_name(this->get_audio_frontend()),
           this->get_audio_frontend() == FRONTEND_AFE ? afe_kind_name(this->get_afe_kind()) : "n/a",
           ref_source_name(this->get_ref_source()),
           this->tdm_state_.load() == 1 ? "on" : (this->tdm_state_.load() < 0 ? "FAILED" : "pending"),
           this->rx_frames_.load(), this->rx_empty_.load(),
           this->ch_rms_[0].load(), this->ch_rms_[1].load(),
           this->ch_rms_[2].load(), this->ch_rms_[3].load(),
           this->aec_in_rms_.load(), this->aec_out_rms_.load(),
           this->afe_feed_n_.load(), this->afe_ch_num_.load(), this->afe_produced_.load(),
           this->afe_retries_.load(), this->afe_have_models_.load(),
           this->active_listeners_.load(),
           this->speech_events_.load());
}

void WaveshareDuplexMicrophone::start() {
  if (this->is_failed()) return;
  int prev = this->active_listeners_.fetch_add(1);
  if (prev == 0) {
    this->state_ = microphone::STATE_RUNNING;
    ESP_LOGD(MIC_TAG, "Microphone started (first listener)");
  }
}

void WaveshareDuplexMicrophone::stop() {
  if (this->is_failed()) return;
  int prev = this->active_listeners_.fetch_sub(1);
  if (prev <= 1) {
    if (this->active_listeners_.load() < 0)
      this->active_listeners_.store(0);
    this->state_ = microphone::STATE_STOPPED;
    ESP_LOGD(MIC_TAG, "Microphone stopped (no listeners)");
  }
}

void WaveshareDuplexMicrophone::set_aec_mode(int mode) {
  switch (mode) {
    case AEC_MODE_SR_LOW_COST:
    case AEC_MODE_SR_HIGH_PERF:
    case AEC_MODE_VOIP_LOW_COST:
    case AEC_MODE_VOIP_HIGH_PERF:
    case AEC_MODE_FD_LOW_COST:
    case AEC_MODE_FD_HIGH_PERF:
      break;
    default:
      ESP_LOGW(MIC_TAG, "Ignoring invalid AEC mode: %d", mode);
      return;
  }
  int prev = this->aec_mode_.exchange(mode);
  if (prev != mode) this->aec_config_gen_.fetch_add(1);
}

void WaveshareDuplexMicrophone::set_aec_filter_length(int length) {
  if (length < 1 || length > 32) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid AEC filter length: %d", length);
    return;
  }
  int prev = this->aec_filter_length_.exchange(length);
  if (prev != length) this->aec_config_gen_.fetch_add(1);
}

void WaveshareDuplexMicrophone::set_aec_ref_offset(int offset) {
  if (offset < 0) return;
  this->aec_ref_offset_.store(offset);
}

void WaveshareDuplexMicrophone::set_aec_ref_gain(float gain) {
  if (gain <= 0.0f) return;
  this->aec_ref_gain_.store(gain);
}

void WaveshareDuplexMicrophone::set_mic_mode(int mode) {
  if (mode < MIC_MODE_MIC1 || mode > MIC_MODE_DUAL_AVG) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid mic mode: %d", mode);
    return;
  }
  int prev = this->mic_mode_.exchange(mode);
  if (prev != mode) {
    // Force the AEC to be recreated with the new channel count.
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "Mic mode %d -> %d (AEC will restart)", prev, mode);
  }
}

void WaveshareDuplexMicrophone::set_audio_frontend(int mode) {
  if (mode != FRONTEND_AEC && mode != FRONTEND_AFE && mode != FRONTEND_EC) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid audio frontend: %d", mode);
    return;
  }
  this->afe_auto_fallback_.store(false);
  int prev = this->audio_frontend_.exchange(mode);
  if (prev != mode) {
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "Audio frontend %s -> %s (restarting)", frontend_name(prev), frontend_name(mode));
  }
}

void WaveshareDuplexMicrophone::set_afe_kind(int kind) {
  if (kind < AFE_KIND_SR || kind > AFE_KIND_VC) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid AFE kind: %d", kind);
    return;
  }
  // AFE_TYPE_VC panics inside esp-sr's own VOIP AEC (dios_ssp_aec_firfilter_reset,
  // NULL deref) with "MR" input plus models - reproduced on esp-sr 2.4.3, 2.4.6
  // and 2.5.3. Refuse it rather than taking the device down; FD already includes
  // nonlinear echo suppression. The yaml no longer offers "vc" either.
  if (kind == AFE_KIND_VC) {
    ESP_LOGE(MIC_TAG, "AFE kind 'vc' crashes esp-sr with MR input - keeping %s",
             afe_kind_name(this->afe_kind_.load()));
    return;
  }
  int prev = this->afe_kind_.exchange(kind);
  if (prev != kind) {
    // AFE type is fixed at create time, so force a recreate.
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "AFE kind %s -> %s (restarting)", afe_kind_name(prev), afe_kind_name(kind));
  }
}

void WaveshareDuplexMicrophone::set_aec_nlp(int nlp) {
  int prev = this->aec_nlp_target_.exchange(nlp);
  if (prev != nlp && this->get_audio_frontend() == FRONTEND_AFE) {
    // The AFE takes the NLP level at create time.
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "AEC NLP %d -> %d (restarting AFE)", prev, nlp);
  }
}

void WaveshareDuplexMicrophone::set_ref_source(int mode) {
  if (mode != REF_SOURCE_HW && mode != REF_SOURCE_SOFTWARE) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid AEC ref source: %d", mode);
    return;
  }
  int prev = this->ref_source_.exchange(mode);
  if (prev != mode) {
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "AEC ref source %s -> %s (restarting)", ref_source_name(prev), ref_source_name(mode));
  }
}

void WaveshareDuplexMicrophone::set_afe_ns_mode(int mode) {
  if (mode < AFE_NS_OFF || mode > AFE_NS_NSNET) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid AFE NS mode: %d", mode);
    return;
  }
  int prev = this->afe_ns_.exchange(mode);
  if (prev != mode) {
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "AFE NS %s -> %s (restarting AFE)", afe_ns_name(prev), afe_ns_name(mode));
  }
}

void WaveshareDuplexMicrophone::set_afe_agc(bool enabled) {
  bool prev = this->afe_agc_.exchange(enabled);
  if (prev != enabled) {
    this->aec_config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "AFE AGC %s (restarting AFE)", enabled ? "on" : "off");
  }
}

void WaveshareDuplexMicrophone::set_barge_in_level(float level) {
  if (level < 20.0f) level = 20.0f;
  if (level > 20000.0f) level = 20000.0f;
  this->barge_in_level_.store(level);
}

void WaveshareDuplexMicrophone::fall_back_to_aec_() {
  ESP_LOGE(MIC_TAG, "AFE unavailable - using esp_aec for now, retrying in 60 s (internal largest block %u)",
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  this->afe_fallback_ms_ = millis();
  this->afe_auto_fallback_.store(true);
  this->audio_frontend_.store(FRONTEND_AEC);
}

void WaveshareDuplexMicrophone::send_tap_(const int16_t *frames, size_t n_frames) {
  const int mode = this->debug_tap_.load();
  if (mode == 0) {
    if (this->tap_active_) {
      this->tap_active_ = false;
      ESP_LOGI(MIC_TAG, "Debug tap off (%" PRIu32 " chunks sent, %" PRIu32 " skipped for low RAM)",
               this->tap_sent_, this->tap_skipped_);
    }
    return;
  }
  // Network buffers still need some internal RAM, which is the scarce resource
  // on this board (the AFE needs it too): never let the tap run it out.
  if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 6144) {
    this->tap_skipped_++;
    return;
  }
  if (!this->tap_active_) {
    this->tap_active_ = true;
    this->tap_sent_ = 0;
    this->tap_skipped_ = 0;
    ESP_LOGI(MIC_TAG, "Debug tap mode %d on (2ch int16 @ voice rate)", mode);
  }
  uint32_t a = CH_MIC1, b = CH_REF;
  if (mode == 2) a = CH_MIC2;
  if (mode == 3) b = CH_MIC2;
  // 128 stereo frames = 512 B per chunk, the same size stream_microphone sends.
  const size_t per_chunk = 128;
  for (size_t off = 0; off < n_frames; off += per_chunk) {
    const size_t n = std::min(per_chunk, n_frames - off);
    std::vector<uint8_t> chunk(n * 2 * sizeof(int16_t));
    int16_t *dst = reinterpret_cast<int16_t *>(chunk.data());
    for (size_t i = 0; i < n; ++i) {
      dst[2 * i] = frames[(off + i) * RX_CHANNELS + a];
      dst[2 * i + 1] = frames[(off + i) * RX_CHANNELS + b];
    }
    this->tap_callbacks_.call(chunk);
    this->tap_sent_++;
  }
}

// Double-talk test: while inject_level_ > 0, mix one of the embedded "Stop."
// utterances into the MIC1 slot every 3 s, scaled to that active-speech RMS
// (raw ADC units). It simulates a near-end talker on top of the real acoustic
// echo, so AEC settings can be scored on what they keep, not only on what they
// remove. Diagnostics only.
void WaveshareDuplexMicrophone::inject_test_speech_(int16_t *frames, size_t n_frames) {
  const float level = this->inject_level_.load();
  if (level <= 0.0f) {
    this->inject_clock_ = 0;
    this->inject_pos_ = -1;
    return;
  }
  const size_t period = 3 * this->output_sample_rate_;
  const float scale = level / 1000.0f;
  for (size_t i = 0; i < n_frames; ++i, ++this->inject_clock_) {
    if (this->inject_pos_ < 0 && this->inject_clock_ % period == period / 2) {
      this->inject_clip_ = (this->inject_clip_ + 1) % 4;
      this->inject_pos_ = 0;
      this->inject_count_++;
      ESP_LOGI(MIC_TAG, "Inject #%" PRIu32 " clip %d level %.0f", this->inject_count_, this->inject_clip_, level);
    }
    if (this->inject_pos_ < 0) continue;
    const auto &clip = STOP_CLIPS[this->inject_clip_];
    const float v = (float) frames[i * RX_CHANNELS + CH_MIC1] +
                    (float) STOP_SAMPLES[clip.offset + (size_t) this->inject_pos_] * scale;
    frames[i * RX_CHANNELS + CH_MIC1] = (int16_t) std::max(-32768.0f, std::min(32767.0f, v));
    if ((size_t) ++this->inject_pos_ >= clip.length) this->inject_pos_ = -1;
  }
}

// I2S capture is decoupled from processing: this task only drains the RX DMA
// (10 ms chunks) into a PSRAM ring, so AFE/filter/callback bursts in the mic
// task can no longer overflow the 30 ms DMA ring. Overflow can now only happen
// if processing is slower than real time on average, and is logged.
void WaveshareDuplexMicrophone::capture_task(void *param) {
  auto *self = (WaveshareDuplexMicrophone *) param;
  const size_t chunk_bytes = (size_t) (self->parent_->get_sample_rate() / 100) * RX_CHANNELS * sizeof(int16_t);
  uint8_t *buf = (uint8_t *) heap_caps_malloc(chunk_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (buf == nullptr) {
    ESP_LOGE(MIC_TAG, "capture: buffer allocation failed");
    vTaskDelete(nullptr);
    return;
  }
  uint32_t t0 = millis();
  uint32_t dropped = 0;
  while (true) {
    size_t n = 0;
    i2s_channel_read(self->parent_->get_rx_handle(), buf, chunk_bytes, &n, pdMS_TO_TICKS(200));
    if (n > 0 && xRingbufferSend(self->cap_ring_, buf, n, 0) != pdTRUE)
      dropped += n;
    if (millis() - t0 >= 10000) {
      if (dropped > 0) {
        const float ms = (float) dropped / (RX_CHANNELS * sizeof(int16_t)) * 1000.0f / self->parent_->get_sample_rate();
        ESP_LOGW(MIC_TAG, "capture: ring full, %.0f ms of audio dropped in the last 10 s (processing too slow)", ms);
      }
      dropped = 0;
      t0 = millis();
    }
  }
}

// Reads exactly `bytes` of raw TDM data from the capture ring (or less on
// timeout); returns the number of bytes delivered.
size_t WaveshareDuplexMicrophone::read_capture_(void *dst, size_t bytes, TickType_t timeout) {
  size_t got = 0;
  const TickType_t start = xTaskGetTickCount();
  while (got < bytes) {
    const TickType_t elapsed = xTaskGetTickCount() - start;
    if (elapsed >= timeout) break;
    size_t len = 0;
    void *item = xRingbufferReceiveUpTo(this->cap_ring_, &len, timeout - elapsed, bytes - got);
    if (item == nullptr) break;
    std::memcpy((uint8_t *) dst + got, item, len);
    vRingbufferReturnItem(this->cap_ring_, item);
    got += len;
  }
  return got;
}

void WaveshareDuplexMicrophone::process_with_nlms_(aec_handle_t *aec, int frame_size) {
  const int mic_mode = this->mic_mode_.load();
  const int channels = mic_mode_is_dual(mic_mode) ? 2 : 1;
  const bool hw_ref = this->ref_source_.load() == REF_SOURCE_HW;
  const uint32_t ratio = this->parent_->get_decimation_ratio();
  const size_t read_frames = (size_t) frame_size * (size_t) ratio;
  const size_t frame_bytes = (size_t) frame_size * sizeof(int16_t);
  const size_t ch_bytes = frame_bytes * (size_t) channels;
  const size_t rx_bytes = read_frames * RX_CHANNELS * sizeof(int16_t);

  int16_t *rx_buf = (int16_t *) heap_caps_aligned_alloc(16, rx_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  int16_t *mic_buf = (int16_t *) heap_caps_aligned_alloc(16, ch_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  int16_t *ref_buf = (int16_t *) heap_caps_aligned_alloc(16, frame_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  int16_t *out_buf = (int16_t *) heap_caps_aligned_alloc(16, ch_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  int16_t *mono_buf = (int16_t *) heap_caps_aligned_alloc(16, frame_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  if (!rx_buf || !mic_buf || !ref_buf || !out_buf || !mono_buf) {
    ESP_LOGE(MIC_TAG, "Failed to allocate aligned AEC buffers (frame=%d, ch=%d)", frame_size, channels);
    if (rx_buf) heap_caps_free(rx_buf);
    if (mic_buf) heap_caps_free(mic_buf);
    if (ref_buf) heap_caps_free(ref_buf);
    if (out_buf) heap_caps_free(out_buf);
    if (mono_buf) heap_caps_free(mono_buf);
    return;
  }
  std::vector<int16_t> aec_out;

  uint32_t read_count = 0;
  int current_nlp = this->aec_nlp_target_.load();
  uint32_t cfg_gen = this->aec_config_gen_.load();

  ESP_LOGI(MIC_TAG, "esp_aec processing (frame=%d, ch=%d, mic_mode=%d, gain=%.1f, nlp=%d, mode=%d, filter=%d, ref_source=%s, offset=%d, ref_gain=%.2f)",
           frame_size, channels, mic_mode, this->aec_gain_.load(), current_nlp, this->aec_mode_.load(),
           this->aec_filter_length_.load(), ref_source_name(hw_ref ? REF_SOURCE_HW : REF_SOURCE_SOFTWARE),
           this->aec_ref_offset_.load(), this->aec_ref_gain_.load());

  while (true) {
    if (this->aec_config_gen_.load() != cfg_gen) {
      ESP_LOGI(MIC_TAG, "esp_aec: config changed, restarting");
      break;
    }
    // The AFE failed (usually internal-RAM fragmentation): esp_aec is only a
    // stop-gap, so try the AFE again periodically instead of staying degraded
    // until the next reboot.
    if (this->afe_auto_fallback_.load() && millis() - this->afe_fallback_ms_ > 60000) {
      ESP_LOGW(MIC_TAG, "esp_aec: retrying the AFE after an automatic fallback");
      this->afe_auto_fallback_.store(false);
      this->afe_retries_.store(0);
      this->audio_frontend_.store(FRONTEND_AFE);
      break;
    }

    // Check for runtime NLP changes
    int target_nlp = this->aec_nlp_target_.load();
    if (target_nlp != current_nlp) {
      aec_set_nlp_level(aec, (aec_nlp_level_t)target_nlp);
      current_nlp = target_nlp;
      ESP_LOGI(MIC_TAG, "NLP changed to %d", target_nlp);
    }

    const size_t bytes_read = this->read_capture_(rx_buf, rx_bytes, pdMS_TO_TICKS(200));
    if (bytes_read == 0) {
      this->rx_empty_.fetch_add(1);
      continue;
    }
    this->rx_frames_.fetch_add(1);

    // Bus rate → voice rate (no-op on a 16 kHz bus).
    decimate_tdm_in_place(rx_buf, read_frames, (size_t) frame_size, ratio, this->fir_mask_());
    this->inject_test_speech_(rx_buf, (size_t) frame_size);
    this->send_tap_(rx_buf, (size_t) frame_size);
    log_mic_rate((size_t) frame_size, this->output_sample_rate_);

    // Per-slot RMS of the raw TDM frame (diagnostics: slot 1 is the hardware
    // echo reference, so during playback it should track the speaker level).
    for (uint32_t c = 0; c < RX_CHANNELS; ++c) {
      float acc = 0.0f;
      for (size_t i = 0; i < (size_t) frame_size; ++i) {
        float v = (float) rx_buf[i * RX_CHANNELS + c];
        acc += v * v;
      }
      this->ch_rms_[c].store(sqrtf(acc / (float) frame_size));
    }

    float in_rms = 0.0f;
    // Build the AEC input. ESP-SR multi-channel layout is planar:
    // [ch0 frame][ch1 frame]; mic 1 = slot 0 (MIC1), mic 2 = slot 2 (MIC2).
    for (size_t i = 0; i < (size_t) frame_size; ++i) {
      int16_t mic1 = rx_buf[i * RX_CHANNELS + CH_MIC1];
      int16_t mic2 = rx_buf[i * RX_CHANNELS + CH_MIC2];
      int16_t selected;
      switch (mic_mode) {
        case MIC_MODE_MIC2:
          selected = mic2;
          break;
        case MIC_MODE_MIX:
          selected = (int16_t) (((int32_t) mic1 + (int32_t) mic2) / 2);
          break;
        case MIC_MODE_MIC1:
        default:
          selected = mic1;  // dual modes: channel 0 = mic1
          break;
      }
      mic_buf[i] = selected;
      if (channels == 2) {
        mic_buf[frame_size + i] = mic2;
      }
      float mv = (float) selected;
      in_rms += mv * mv;
    }
    in_rms = sqrtf(in_rms / frame_size);

    uint32_t fill = 0;
    if (hw_ref) {
      // Analogue reference from the speaker amp (ES7210 MIC3). Already
      // delay-aligned by the hardware, so no offset/gain tweaking needed.
      for (size_t i = 0; i < (size_t) frame_size; ++i) {
        ref_buf[i] = rx_buf[i * RX_CHANNELS + CH_REF];
      }
    } else {
      fill = this->parent_->get_aec_ref_fill();
      uint32_t ref_offset = (uint32_t) this->aec_ref_offset_.load();
      if (fill < this->parent_->AEC_REF_SIZE && fill >= (uint32_t) frame_size) {
        this->parent_->pop_ref_samples(ref_buf, frame_size, ref_offset);
      } else if (fill < this->parent_->AEC_REF_SIZE && fill > 0) {
        this->parent_->pop_ref_samples(ref_buf, fill, ref_offset);
        std::fill(ref_buf + fill, ref_buf + frame_size, 0);
      } else {
        std::fill(ref_buf, ref_buf + frame_size, 0);
      }

      float ref_gain = this->aec_ref_gain_.load();
      if (ref_gain != 1.0f) {
        for (size_t i = 0; i < (size_t) frame_size; ++i) {
          float v = (float) ref_buf[i] * ref_gain;
          ref_buf[i] = (int16_t) std::max(-32768.0f, std::min(32767.0f, v));
        }
      }
    }

    aec_process(aec, mic_buf, ref_buf, out_buf);

    // Collapse the AEC output to mono (planar layout for the dual-mic case).
    for (size_t i = 0; i < (size_t) frame_size; ++i) {
      int32_t v;
      if (channels == 2) {
        int32_t o0 = out_buf[i];
        int32_t o1 = out_buf[frame_size + i];
        switch (mic_mode) {
          case MIC_MODE_DUAL_MIC1:
            v = o0;
            break;
          case MIC_MODE_DUAL_MIC2:
            v = o1;
            break;
          default:  // MIC_MODE_DUAL_AVG
            v = (o0 + o1) / 2;
            break;
        }
      } else {
        v = out_buf[i];
      }
      mono_buf[i] = (int16_t) std::max(-32768, std::min(32767, (int) v));
    }

    float out_rms = 0.0f;
    for (size_t i = 0; i < (size_t) frame_size; ++i) {
      float ov = (float) mono_buf[i];
      out_rms += ov * ov;
    }
    out_rms = sqrtf(out_rms / frame_size);
    float suppress_db = 0.0f;
    if (in_rms > 1e-3f && out_rms > 1e-3f)
      suppress_db = 20.0f * log10f(out_rms / in_rms);
    else if (in_rms > 1e-3f)
      suppress_db = -120.0f;
    this->aec_in_rms_.store(in_rms);
    this->aec_out_rms_.store(out_rms);
    this->aec_ref_fill_.store(fill);
    this->aec_suppress_db_.store(suppress_db);

    float gain = this->aec_gain_.load();
    for (size_t i = 0; i < (size_t) frame_size; ++i) {
      float v = (float) mono_buf[i] * gain;
      mono_buf[i] = (int16_t) std::max(-32768.0f, std::min(32767.0f, v));
    }

    aec_out.insert(aec_out.end(), mono_buf, mono_buf + frame_size);
    while (aec_out.size() >= 256) {
      if (this->active_listeners_.load() > 0) {
        std::vector<uint8_t> chunk(
            reinterpret_cast<const uint8_t *>(aec_out.data()),
            reinterpret_cast<const uint8_t *>(aec_out.data()) + (256 * sizeof(int16_t)));
        this->data_callbacks_.call(chunk);
      }

      aec_out.erase(aec_out.begin(), aec_out.begin() + 256);
    }

    if ((read_count % 50) == 0) {
      ESP_LOGD(MIC_TAG, "esp_aec #%" PRIu32 ": in=%.0f out=%.0f suppress=%.1f dB, ref=%s, ch=[%.0f %.0f %.0f %.0f], fill=%" PRIu32 ", offset=%d, buf=%zu",
               read_count, in_rms, out_rms, suppress_db,
               hw_ref ? "hw" : "sw",
               this->ch_rms_[0].load(), this->ch_rms_[1].load(),
               this->ch_rms_[2].load(), this->ch_rms_[3].load(),
               fill, this->aec_ref_offset_.load(), aec_out.size());
    }

    read_count++;
  }

  heap_caps_free(rx_buf);
  heap_caps_free(mic_buf);
  heap_caps_free(ref_buf);
  heap_caps_free(out_buf);
  heap_caps_free(mono_buf);
}

void WaveshareDuplexMicrophone::process_with_afe_() {
  // Re-assert the ES7210 ADC-clock/TDM setup: the es7210 component's setup()
  // can still run after the mic task's first attempt, and it re-gates ADC3/4.
  if (this->parent_ != nullptr) {
    this->tdm_state_.store(this->parent_->enable_es7210_tdm() ? 1 : -1);
  }

  ESP_LOGI(MIC_TAG, "AFE: starting (input format MR: mic1 slot0, hardware ref slot1)");

  // Models come from, in order of preference:
  //   1. a "model" flash partition (partitions.csv + srmodels.bin)
  //   2. the packed blob embedded in the app (scripts/pack-models.sh --emit-blob)
  //
  // The partition is inspected first: an erased or half-written partition reads
  // back as a model count of 0xFFFFFFFF, which esp-sr would happily turn into a
  // huge malloc, so refuse anything implausible and fall through to the blob.
  srmodel_list_t *models = nullptr;
  const esp_partition_t *model_part =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "model");
  if (model_part != nullptr) {
    uint32_t model_num = 0;
    const esp_err_t rd = esp_partition_read(model_part, 0, &model_num, sizeof(model_num));
    if (rd == ESP_OK && model_num >= 1 && model_num <= 64) {
      models = esp_srmodel_init("model");
      if (models != nullptr)
        ESP_LOGI(MIC_TAG, "AFE: loaded esp-sr models from the 'model' partition (%u models, %lu KiB)",
                 (unsigned) model_num, (unsigned long) (model_part->size / 1024));
    } else {
      ESP_LOGW(MIC_TAG, "AFE: 'model' partition present but empty/invalid (header=0x%08" PRIX32
                        ", err=%d) - ignoring it",
               model_num, (int) rd);
    }
  }
#ifdef USE_SRMODELS_BLOB
  if (models == nullptr) {
    models = srmodel_load((const void *) srmodels_blob);
    if (models != nullptr) {
      ESP_LOGI(MIC_TAG, "AFE: loaded embedded esp-sr models from app flash (%u KiB)",
               (unsigned) ((srmodels_blob_end - srmodels_blob) / 1024));
    }
  }
#endif
  const bool have_models = (models != nullptr);
  this->afe_have_models_.store(have_models ? 1 : 0);
  if (!have_models) {
    ESP_LOGW(MIC_TAG, "AFE: no esp-sr models (no 'model' partition, no embedded blob); "
                      "running model-less AEC (ns/wakenet off)");
  }

  const int requested_kind = this->afe_kind_.load();
  // AFE_TYPE_VC is unusable without an esp-sr "model" partition: NS is an
  // integral part of the VC pipeline, and without the NSNet model the VC
  // instance never yields a single fetch frame (verified on hardware).
  // FD is model-free and is the default the vendor firmware falls back to.
  const int kind = (requested_kind == AFE_KIND_VC) ? AFE_KIND_FD : requested_kind;
  if (kind != requested_kind) {
    ESP_LOGW(MIC_TAG, "AFE: 'vc' is unusable on esp-sr with MR input - using 'fd'");
  }
  this->afe_kind_eff_.store(kind);
  const bool hw_ref = this->ref_source_.load() == REF_SOURCE_HW;
  const afe_type_t afe_type = (kind == AFE_KIND_SR)   ? AFE_TYPE_SR
                              : (kind == AFE_KIND_VC) ? AFE_TYPE_VC
                                                      : AFE_TYPE_FD;
  // Input format "MR": one mic + one reference. With the on-board reference
  // (ES7210 MIC3 → TDM slot 1) this is exactly what the vendor firmware feeds.
  // The "AEC Mode" select also picks the AFE cost profile: any *Low Cost mode
  // runs the AFE in AFE_MODE_LOW_COST (what xiaozhi uses on this board).
  const int sel_mode = this->aec_mode_.load();
  const bool low_cost = sel_mode == AEC_MODE_SR_LOW_COST || sel_mode == AEC_MODE_VOIP_LOW_COST ||
                        sel_mode == AEC_MODE_FD_LOW_COST;
  afe_config_t *cfg = afe_config_init("MR", models, afe_type, low_cost ? AFE_MODE_LOW_COST : AFE_MODE_HIGH_PERF);
  if (cfg == nullptr) {
    ESP_LOGE(MIC_TAG, "AFE: afe_config_init failed - falling back to esp_aec");
    if (models != nullptr) esp_srmodel_deinit(models);
    this->fall_back_to_aec_();
    return;
  }
  // What esp-sr chose by itself for this input format/type (log before we
  // touch anything: the per-type defaults are not documented).
  ESP_LOGI(MIC_TAG, "AFE defaults (esp-sr): aec=%d se=%d ns=%d vad=%d wakenet=%d agc=%d ns_mode=%d",
           (int) cfg->aec_init, (int) cfg->se_init, (int) cfg->ns_init, (int) cfg->vad_init,
           (int) cfg->wakenet_init, (int) cfg->agc_init, (int) cfg->afe_ns_mode);
  const bool sr_defaults_se = cfg->se_init;

  cfg->aec_init = true;
  // SR mode has no nonlinear echo suppression; FD is the full-duplex scenario
  // (playback + mic at the same time); VC is what the vendor firmware uses.
  cfg->aec_mode = (kind == AFE_KIND_SR)   ? (low_cost ? AEC_MODE_SR_LOW_COST : AEC_MODE_SR_HIGH_PERF)
                  : (kind == AFE_KIND_VC) ? (low_cost ? AEC_MODE_VOIP_LOW_COST : AEC_MODE_VOIP_HIGH_PERF)
                                          : (low_cost ? AEC_MODE_FD_LOW_COST : AEC_MODE_FD_HIGH_PERF);
  cfg->aec_nlp_level = (aec_nlp_level_t) this->aec_nlp_target_.load();
  // Single mic + hardware reference: there is no mic array to beam-form, so SE
  // stays off — except for VC, where turning it off made esp-sr crash with a
  // NULL store during create_from_config (observed on device), so keep
  // whatever default esp-sr picked for VC.
  cfg->se_init = (kind == AFE_KIND_VC) ? sr_defaults_se : false;
  // NS: NSNet2 needs the model partition (~17 ms of feed() per 32 ms block);
  // WebRTC is model-free but measured more expensive here (~22 ms). Without
  // models an NSNet2 request falls back to WebRTC.
  const int ns_mode = this->afe_ns_.load();
  if (ns_mode == AFE_NS_NSNET && have_models) {
    cfg->ns_init = true;
    cfg->afe_ns_mode = AFE_NS_MODE_NET;
  } else if (ns_mode == AFE_NS_WEBRTC || ns_mode == AFE_NS_NSNET) {
    cfg->ns_init = true;
    cfg->afe_ns_mode = AFE_NS_MODE_WEBRTC;
    cfg->ns_model_name = nullptr;
  } else {
    cfg->ns_init = false;
  }
  // The AFE's own VAD stays off: with vadnet1_medium it starves the main loop
  // so badly the API stops answering (verified on 2.4.3 and 2.5.3). Barge-in
  // uses the free energy detector on the AEC output instead.
  cfg->vad_init = false;
  cfg->wakenet_init = false;    // micro_wake_word does its own wake/stop word
  // Vendor firmware runs AEC-only (no AGC); AGC is a wake-word-level crutch
  // because micro_wake_word consumes the AFE output here (xiaozhi feeds its
  // wake word the raw mic instead).
  cfg->agc_init = this->afe_agc_.load();
  cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

  ESP_LOGI(MIC_TAG, "AFE: creating (internal free %u, largest block %u; PSRAM largest %u)",
           (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
  const esp_afe_sr_iface_t *iface = esp_afe_handle_from_config(cfg);
  esp_afe_sr_data_t *afe = (iface != nullptr) ? iface->create_from_config(cfg) : nullptr;
  if (afe == nullptr) {
    ESP_LOGE(MIC_TAG, "AFE: create_from_config failed - falling back to esp_aec");
    afe_config_free(cfg);
    if (models != nullptr) esp_srmodel_deinit(models);
    this->fall_back_to_aec_();
    return;
  }

  const int feed_n = iface->get_feed_chunksize(afe);
  const int ch_num = iface->get_channel_num(afe);
  const int fetch_n = iface->get_fetch_chunksize(afe);
  this->afe_feed_n_.store(feed_n);
  this->afe_fetch_n_.store(fetch_n);
  this->afe_ch_num_.store(ch_num);
  ESP_LOGI(MIC_TAG, "AFE ready: kind=%s, feed=%d/ch, ch_num=%d, fetch=%d, aec_mode=%d, nlp=%d, ref=%s, "
                    "agc=%s, ns=%s(mode %d), se=%s, models=%s",
           afe_kind_name(kind), feed_n, ch_num, fetch_n, (int) cfg->aec_mode,
           (int) cfg->aec_nlp_level, hw_ref ? "hw" : "sw",
           cfg->agc_init ? "on" : "off", cfg->ns_init ? "on" : "off", (int) cfg->afe_ns_mode,
           cfg->se_init ? "on" : "off", have_models ? "yes" : "no");
  iface->print_pipeline(afe);

  const uint32_t ratio = this->parent_->get_decimation_ratio();
  const size_t read_frames = (size_t) feed_n * (size_t) ratio;
  const size_t rx_bytes = read_frames * RX_CHANNELS * sizeof(int16_t);
  int16_t *rx_buf = (int16_t *) heap_caps_aligned_alloc(16, rx_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  int16_t *feed_buf = (int16_t *) heap_caps_aligned_alloc(
      16, (size_t) feed_n * (size_t) ch_num * sizeof(int16_t), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  int16_t *ref_buf = (int16_t *) heap_caps_aligned_alloc(16, (size_t) feed_n * sizeof(int16_t),
                                                         MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  if (rx_buf == nullptr || feed_buf == nullptr || ref_buf == nullptr) {
    ESP_LOGE(MIC_TAG, "AFE: buffer allocation failed - falling back to esp_aec");
    if (rx_buf) heap_caps_free(rx_buf);
    if (feed_buf) heap_caps_free(feed_buf);
    if (ref_buf) heap_caps_free(ref_buf);
    iface->destroy(afe);
    afe_config_free(cfg);
    if (models != nullptr) esp_srmodel_deinit(models);
    this->fall_back_to_aec_();
    return;
  }

  // Espressif's documented layout: feed and fetch run in separate tasks. The
  // heavy per-frame work (NSNet2 in particular) happens inside fetch(), so doing
  // it in this I2S loop starved the reads and overflowed the 30 ms DMA ring
  // (8.6% of the mic audio lost). The fetch task runs below this task's
  // priority: reading I2S always wins and any backlog lands in the AFE's own
  // ring buffer instead of being dropped by the DMA.
  this->fetch_iface_ = iface;
  this->fetch_afe_ = afe;
  this->fetch_hw_ref_ = hw_ref;
  this->fetch_run_.store(true);
  this->fetch_done_ = xSemaphoreCreateBinary();
  BaseType_t fetch_ok = xTaskCreatePinnedToCoreWithCaps(WaveshareDuplexMicrophone::afe_fetch_task, "wsdpx_fetch",
                                                       FETCH_TASK_STACK, this, FETCH_TASK_PRIORITY,
                                                       &this->fetch_task_, AUDIO_CORE,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (fetch_ok != pdPASS) {
    ESP_LOGE(MIC_TAG, "AFE: fetch task creation failed - falling back to esp_aec");
    vSemaphoreDelete(this->fetch_done_);
    this->fetch_done_ = nullptr;
    heap_caps_free(rx_buf);
    heap_caps_free(feed_buf);
    heap_caps_free(ref_buf);
    iface->destroy(afe);
    afe_config_free(cfg);
    if (models != nullptr) esp_srmodel_deinit(models);
    this->fall_back_to_aec_();
    return;
  }

  const uint32_t cfg_gen = this->aec_config_gen_.load();
  uint32_t feeds_done = 0;
  uint64_t feed_us_acc = 0;
  uint64_t pre_us_acc = 0;
  uint32_t feed_us_max = 0;
  uint32_t produced_mark = 0;
  uint32_t feeds_at_mark = 0;

  while (this->audio_frontend_.load() == FRONTEND_AFE && this->aec_config_gen_.load() == cfg_gen) {
    const size_t bytes_read = this->read_capture_(rx_buf, rx_bytes, pdMS_TO_TICKS(200));
    if (bytes_read == 0) {
      this->rx_empty_.fetch_add(1);
      continue;
    }
    this->rx_frames_.fetch_add(1);

    // Bus rate → voice rate (no-op on a 16 kHz bus).
    const int64_t t_pre = esp_timer_get_time();
    decimate_tdm_in_place(rx_buf, read_frames, (size_t) feed_n, ratio, this->fir_mask_());
    this->inject_test_speech_(rx_buf, (size_t) feed_n);
    this->send_tap_(rx_buf, (size_t) feed_n);
    pre_us_acc += (uint32_t) (esp_timer_get_time() - t_pre);
    log_mic_rate((size_t) feed_n, this->output_sample_rate_);

    // Raw software reference: the AFE estimates the delay itself.
    if (hw_ref) {
      for (int i = 0; i < feed_n; ++i)
        ref_buf[i] = rx_buf[(size_t) i * RX_CHANNELS + CH_REF];
    } else {
      uint32_t fill = this->parent_->get_aec_ref_fill();
      if (fill >= (uint32_t) feed_n) {
        this->parent_->pop_ref_samples(ref_buf, feed_n, 0);
      } else if (fill > 0) {
        this->parent_->pop_ref_samples(ref_buf, fill, 0);
        std::fill(ref_buf + fill, ref_buf + feed_n, 0);
      } else {
        std::fill(ref_buf, ref_buf + feed_n, 0);
      }
    }

    float in_rms = 0.0f;
    float ch_acc[RX_CHANNELS] = {0.0f, 0.0f, 0.0f, 0.0f};
    // "AEC Mic Mode" = mic2 feeds the AFE from MIC2, which hears less of the
    // speaker distortion on this board; every other mode uses MIC1.
    const uint32_t afe_mic = this->mic_mode_.load() == MIC_MODE_MIC2 ? CH_MIC2 : CH_MIC1;
    for (int i = 0; i < feed_n; ++i) {
      for (uint32_t c = 0; c < RX_CHANNELS; ++c) {
        float cv = (float) rx_buf[(size_t) i * RX_CHANNELS + c];
        ch_acc[c] += cv * cv;
      }
      int16_t mic1 = rx_buf[(size_t) i * RX_CHANNELS + afe_mic];
      int16_t *dst = feed_buf + (size_t) i * (size_t) ch_num;
      dst[0] = mic1;
      if (ch_num > 1) dst[1] = ref_buf[i];
      for (int c = 2; c < ch_num; ++c) dst[c] = 0;
      float mv = (float) mic1;
      in_rms += mv * mv;
    }
    this->aec_in_rms_.store(sqrtf(in_rms / feed_n));
    for (uint32_t c = 0; c < RX_CHANNELS; ++c)
      this->ch_rms_[c].store(sqrtf(ch_acc[c] / feed_n));

    const int64_t t_feed = esp_timer_get_time();
    iface->feed(afe, feed_buf);
    const uint32_t feed_us = (uint32_t) (esp_timer_get_time() - t_feed);
    feed_us_acc += feed_us;
    feed_us_max = std::max(feed_us_max, feed_us);
    feeds_done++;
    if (feeds_done % 300 == 0) {
      ESP_LOGI(MIC_TAG, "AFE feed(): avg %.1f ms, max %.1f ms; decimate/tap avg %.1f ms per %d-sample block (%.0f ms of audio)",
               feed_us_acc / 300.0f / 1000.0f, feed_us_max / 1000.0f, pre_us_acc / 300.0f / 1000.0f, feed_n,
               feed_n * 1000.0f / 16000.0f);
      feed_us_acc = 0;
      pre_us_acc = 0;
      feed_us_max = 0;
    }

    // No new output for ~300 feeds (≈10 s) after start-up means this AFE
    // instance is broken: recreate it, then give up and use the plain esp_aec
    // front-end rather than staying deaf.
    const uint32_t produced_now = this->afe_produced_.load();
    if (produced_now != produced_mark) {
      produced_mark = produced_now;
      feeds_at_mark = feeds_done;
    } else if (feeds_done - feeds_at_mark > 300) {
      if (this->afe_retries_.load() < 3) {
        this->afe_retries_.fetch_add(1);
        ESP_LOGE(MIC_TAG, "AFE: no output for %" PRIu32 " feeds (retry %d/3) - recreating",
                 feeds_done - feeds_at_mark, this->afe_retries_.load());
      } else {
        ESP_LOGE(MIC_TAG, "AFE: still no output after %d retries (models=%d) - falling back to esp_aec",
                 this->afe_retries_.load(), this->afe_have_models_.load());
        this->fall_back_to_aec_();
      }
      break;  // destroy + return; mic_task recreates or uses the aec path
    }
    this->aec_ref_fill_.store(hw_ref ? 0 : this->parent_->get_aec_ref_fill());
  }

  // Stop the fetch task before tearing the AFE down (it polls with a short
  // timeout, so this returns within ~100 ms).
  this->fetch_run_.store(false);
  if (xSemaphoreTake(this->fetch_done_, pdMS_TO_TICKS(2000)) != pdTRUE)
    ESP_LOGE(MIC_TAG, "AFE: fetch task did not stop in time");
  vSemaphoreDelete(this->fetch_done_);
  this->fetch_done_ = nullptr;
  this->fetch_task_ = nullptr;

  heap_caps_free(rx_buf);
  heap_caps_free(feed_buf);
  heap_caps_free(ref_buf);
  iface->destroy(afe);
  afe_config_free(cfg);
  if (models != nullptr) esp_srmodel_deinit(models);
  ESP_LOGI(MIC_TAG, "AFE: stopped");
}

void WaveshareDuplexMicrophone::afe_fetch_task(void *param) {
  auto *self = (WaveshareDuplexMicrophone *) param;
  const esp_afe_sr_iface_t *iface = self->fetch_iface_;
  esp_afe_sr_data_t *afe = self->fetch_afe_;
  std::vector<int16_t> out_ring;
  float min_free_pct = 1.0f;
  uint32_t stat_t0 = millis();

  while (self->fetch_run_.load()) {
    afe_fetch_result_t *res = iface->fetch_with_delay(afe, pdMS_TO_TICKS(100));
    if (res == nullptr || res->ret_value == ESP_FAIL || res->data == nullptr || res->data_size <= 0) {
      self->afe_fetch_empty_.fetch_add(1);
      continue;
    }
    min_free_pct = std::min(min_free_pct, res->ringbuff_free_pct);
    const int n = res->data_size / (int) sizeof(int16_t);
    const float gain = self->aec_gain_.load();
    const size_t out_start = out_ring.size();
    for (int i = 0; i < n; ++i) {
      float v = (float) res->data[i] * gain;
      out_ring.push_back((int16_t) std::max(-32768.0f, std::min(32767.0f, v)));
    }
    self->afe_produced_.fetch_add(n);

    float out_rms = 0.0f;
    for (size_t i = out_start; i < out_ring.size(); ++i) {
      float ov = (float) out_ring[i];
      out_rms += ov * ov;
    }
    out_rms = sqrtf(out_rms / (float) n);
    const float in_rms = self->aec_in_rms_.load();
    float suppress_db = 0.0f;
    if (in_rms > 1e-3f && out_rms > 1e-3f)
      suppress_db = 20.0f * log10f(out_rms / in_rms);
    else if (in_rms > 1e-3f)
      suppress_db = -120.0f;
    self->aec_out_rms_.store(out_rms);
    self->aec_suppress_db_.store(suppress_db);

    // Energy-based barge-in on the echo-cancelled output (rising edges only).
    if (out_rms >= self->barge_in_level_.load()) {
      if (!self->barge_active_) {
        self->barge_active_ = true;
        const uint32_t ev = self->speech_events_.fetch_add(1) + 1;
        ESP_LOGD(MIC_TAG, "barge-in onset #%" PRIu32 " (out=%.0f)", ev, out_rms);
      }
    } else if (self->barge_active_ && out_rms < self->barge_in_level_.load() * 0.6f) {
      self->barge_active_ = false;  // hysteresis so one utterance counts once
    }

    while (out_ring.size() >= 256) {
      if (self->active_listeners_.load() > 0) {
        std::vector<uint8_t> chunk(
            reinterpret_cast<const uint8_t *>(out_ring.data()),
            reinterpret_cast<const uint8_t *>(out_ring.data()) + (256 * sizeof(int16_t)));
        self->data_callbacks_.call(chunk);
      }
      out_ring.erase(out_ring.begin(), out_ring.begin() + 256);
    }

    // The AFE's own backlog: esp-sr documents ringbuff_free_pct, and a low
    // value means fetch (NS/VAD) is not keeping up with feed.
    if (millis() - stat_t0 >= 10000) {
      ESP_LOGI(MIC_TAG, "AFE fetch: ring buffer min free %.0f%% over the last %.0f s", min_free_pct * 100.0f,
               (millis() - stat_t0) / 1000.0f);
      min_free_pct = 1.0f;
      stat_t0 = millis();
    }
  }
  xSemaphoreGive(self->fetch_done_);
  vTaskDeleteWithCaps(nullptr);
}



// Our own canceller (echo_canceller.h): no esp-sr, hardware reference only.
void WaveshareDuplexMicrophone::process_with_ec_() {
  using namespace echo_canceller;
  struct Buffers { float mic[BLOCK], ref[BLOCK], out[BLOCK]; };
  auto alloc = [](size_t n) -> void * {
    void *p = heap_caps_aligned_alloc(16, n, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    return p != nullptr ? p : heap_caps_aligned_alloc(16, n, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
  };
  const uint32_t ratio = this->parent_->get_decimation_ratio();
  const size_t read_frames = (size_t) BLOCK * ratio, rx_bytes = read_frames * RX_CHANNELS * sizeof(int16_t);
  auto *fast = (Fast *) alloc(sizeof(Fast));
  auto *rx_buf = (int16_t *) alloc(rx_bytes);
  auto *buf = (Buffers *) alloc(sizeof(Buffers));
  auto *state = (State *) heap_caps_aligned_alloc(16, sizeof(State), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
  if (fast == nullptr || rx_buf == nullptr || buf == nullptr || state == nullptr) {
    ESP_LOGE(MIC_TAG, "Echo canceller: out of memory - using the AFE instead");
    this->audio_frontend_.store(FRONTEND_AFE);
  } else {
    EchoCanceller ec;
    ec.init(fast, state);
    ESP_LOGI(MIC_TAG, "Echo canceller ready (%s, %d ms tail, working set %s, internal free %u)",
             this->mic_mode_.load() == MIC_MODE_MIC2 ? "mic2" : "mic1", PARTS * BLOCK / 16,
             esp_ptr_internal(fast) ? "internal" : "PSRAM",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const uint32_t cfg_gen = this->aec_config_gen_.load();
    uint32_t n_active = 0, n_all = 0, us_max = 0;
    uint64_t us_active = 0, us_pre = 0;
    while (this->audio_frontend_.load() == FRONTEND_EC && this->aec_config_gen_.load() == cfg_gen) {
      if (this->read_capture_(rx_buf, rx_bytes, pdMS_TO_TICKS(200)) == 0) {
        this->rx_empty_.fetch_add(1);
        continue;
      }
      this->rx_frames_.fetch_add(1);
      const int64_t t0 = esp_timer_get_time();
      decimate_tdm_in_place(rx_buf, read_frames, BLOCK, ratio, this->fir_mask_());
      this->inject_test_speech_(rx_buf, BLOCK);
      this->send_tap_(rx_buf, BLOCK);
      log_mic_rate(BLOCK, this->output_sample_rate_);
      const uint32_t mic = this->mic_mode_.load() == MIC_MODE_MIC2 ? CH_MIC2 : CH_MIC1;
      float acc[RX_CHANNELS] = {};
      for (int i = 0; i < BLOCK; ++i) {
        const int16_t *f = rx_buf + (size_t) i * RX_CHANNELS;
        for (uint32_t c = 0; c < RX_CHANNELS; ++c) acc[c] += (float) f[c] * (float) f[c];
        buf->mic[i] = f[mic];
        buf->ref[i] = f[CH_REF];
      }
      for (uint32_t c = 0; c < RX_CHANNELS; ++c) this->ch_rms_[c].store(sqrtf(acc[c] / BLOCK));
      const float in_rms = sqrtf(acc[mic] / BLOCK);
      this->aec_in_rms_.store(in_rms);

      const int64_t t1 = esp_timer_get_time();
      ec.process(buf->mic, buf->ref, buf->out);
      const uint32_t us = (uint32_t) (esp_timer_get_time() - t1);
      us_pre += (uint64_t) (t1 - t0);
      if (ec.active()) {
        n_active++;
        us_active += us;
        us_max = std::max(us_max, us);
      }

      const float gain = this->aec_gain_.load();
      std::vector<uint8_t> chunk(BLOCK * sizeof(int16_t));
      auto *dst = reinterpret_cast<int16_t *>(chunk.data());
      float o = 0.0f;
      for (int i = 0; i < BLOCK; ++i) {
        const float v = std::max(-32768.0f, std::min(32767.0f, buf->out[i] * gain));
        dst[i] = (int16_t) v;
        o += v * v;
      }
      const float out_rms = sqrtf(o / BLOCK);
      this->aec_out_rms_.store(out_rms);
      this->aec_suppress_db_.store(in_rms > 1e-3f ? 20.0f * log10f(std::max(out_rms, 1e-3f) / in_rms) : 0.0f);
      if (out_rms >= this->barge_in_level_.load()) {
        if (!this->barge_active_) this->speech_events_.fetch_add(1);
        this->barge_active_ = true;
      } else if (out_rms < this->barge_in_level_.load() * 0.6f) {
        this->barge_active_ = false;
      }
      if (this->active_listeners_.load() > 0) this->data_callbacks_.call(chunk);

      if (++n_all % 625 == 0) {  // 10 s
        ESP_LOGI(MIC_TAG, "Echo canceller: avg %.1f ms, max %.1f ms per 16 ms (%" PRIu32 "%% of the time active); decimate avg %.1f ms",
                 n_active ? us_active / 1000.0f / n_active : 0.0f, us_max / 1000.0f, n_active * 100 / 625, us_pre / 625000.0f);
        n_active = us_max = 0;
        us_active = us_pre = 0;
      }
    }
  }
  heap_caps_free(fast);
  heap_caps_free(rx_buf);
  heap_caps_free(buf);
  heap_caps_free(state);
}

[[noreturn]] void WaveshareDuplexMicrophone::mic_task(void *param) {
  auto *self = (WaveshareDuplexMicrophone *) param;

  ESP_LOGI(MIC_TAG, "mic_task: started (frontend=%s)", frontend_name(self->get_audio_frontend()));

  // ESPHome's es7210 component always configures I2S (2-slot) mode in setup().
  // Re-enable TDM 4-slot here — after every component's setup() has run — so
  // the RX stream matches the TDM layout the parent initialised. Without this
  // the ADC only sends MIC1/MIC2 and the hardware echo reference is missing.
  if (self->parent_ != nullptr) {
    self->tdm_state_.store(self->parent_->enable_es7210_tdm() ? 1 : -1);
    if (self->tdm_state_.load() < 0)
      ESP_LOGE(MIC_TAG, "mic_task: ES7210 TDM enable failed — mic audio will be wrong");
  }

  // 300 ms of raw TDM audio at the bus rate, in PSRAM.
  const size_t ring_bytes = (size_t) self->parent_->get_sample_rate() * RX_CHANNELS * sizeof(int16_t) * 3 / 10;
  self->cap_ring_ = xRingbufferCreateWithCaps(ring_bytes, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (self->cap_ring_ == nullptr ||
      xTaskCreatePinnedToCore(WaveshareDuplexMicrophone::capture_task, "wsdpx_cap", CAPTURE_TASK_STACK, self,
                              CAPTURE_TASK_PRIORITY, nullptr, AUDIO_CORE) != pdPASS) {
    ESP_LOGE(MIC_TAG, "mic_task: capture ring/task creation failed — microphone disabled");
    while (true) vTaskDelay(pdMS_TO_TICKS(1000));
  }

  while (true) {
    if (self->get_audio_frontend() == FRONTEND_EC) {
      self->process_with_ec_();
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (self->get_audio_frontend() == FRONTEND_AFE) {
      self->process_with_afe_();
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    // Plain esp_aec front-end: used when "Audio Frontend" is aec, or as the
    // automatic fallback if the AFE fails to initialise.
    const int mic_mode = self->get_mic_mode();
    const bool dual = mic_mode_is_dual(mic_mode);
    aec_config_t config = {
        .mic_num       = dual ? 2 : 1,
        .ref_num       = 1,
        .out_num       = dual ? 2 : 1,
        .filter_length = self->aec_filter_length_.load(),
        .sample_rate   = 16000,
        .caps          = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
        .mode          = (aec_mode_t) self->aec_mode_.load(),
        .nlp_level     = (aec_nlp_level_t) self->aec_nlp_target_.load(),
    };
    aec_handle_t *aec = aec_create_from_config(&config);
    if (!aec) {
      ESP_LOGE(MIC_TAG, "Failed to create esp_aec handle (mode=%d, filter=%d)",
               (int) config.mode, config.filter_length);
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;  // Retry
    }

    int frame_size = aec_get_chunksize(aec);
    ESP_LOGI(MIC_TAG, "esp_aec initialized (frame=%d, mode=%d, filter=%d, gain=%.1f, nlp=%d)",
             frame_size, (int) config.mode, config.filter_length, self->aec_gain_.load(),
             self->aec_nlp_target_.load());

    self->process_with_nlms_(aec, frame_size);

    aec_destroy(aec);
    ESP_LOGI(MIC_TAG, "esp_aec: processing ended (config change)");
    // The processing loop ended (config change) - wait a moment and re-enter.
    vTaskDelay(pdMS_TO_TICKS(100));
  }

  vTaskDelete(NULL);
}

}  // namespace waveshare_duplex_audio
}  // namespace esphome

#endif  // USE_ESP32
