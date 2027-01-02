#include "waveshare_duplex_microphone.h"
#include "echo_canceller.h"
#include <esp_memory_utils.h>

#ifdef USE_ESP32

#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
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

// Internal RAM, which is scarce here. The canceller log line reports how much stays unused.
static const size_t       MIC_TASK_STACK    = 8192;
// Runs at the media pipeline's priority so it cannot starve playback; the capture
// task below keeps the I2S stream lossless, and its 300 ms ring absorbs latency.
static const UBaseType_t  MIC_TASK_PRIORITY = 1;
// I2S capture task: does nothing but drain the RX DMA into a PSRAM ring.
static const uint32_t     CAPTURE_TASK_STACK    = 3072;
// Core placement, from per-task CPU stats during TTS playback: core 0 carries
// WiFi and the announcement decoder (~70%), core 1 only ESPHome's loopTask
// (~4%). The heavy mic task therefore runs on core 1 at the loop's priority (1):
// equal priority means round-robin, so it cannot starve the main loop (at
// priority 5 it did: task-watchdog resets and frozen captions). The light
// capture task stays on core 0.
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
  ESP_LOGCONFIG(MIC_TAG,
                "Waveshare Duplex Microphone:\n"
                "  Sample rate: %" PRIu32 " Hz\n"
                "  Gain: %.1f\n"
                "  Microphone: %s",
                this->parent_->get_sample_rate(), this->aec_gain_.load(),
                this->get_mic_mode() == MIC_MODE_MIC2 ? "mic2" : "mic1");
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
           "Audio path: tdm=%s rx_frames=%" PRIu32 " rx_empty=%" PRIu32
           " rms=[%.0f %.0f %.0f %.0f] in=%.0f out=%.0f listeners=%d",
           this->tdm_state_.load() == 1 ? "on" : (this->tdm_state_.load() < 0 ? "FAILED" : "pending"),
           this->rx_frames_.load(), this->rx_empty_.load(),
           this->ch_rms_[0].load(), this->ch_rms_[1].load(),
           this->ch_rms_[2].load(), this->ch_rms_[3].load(),
           this->aec_in_rms_.load(), this->aec_out_rms_.load(),
           this->active_listeners_.load());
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

void WaveshareDuplexMicrophone::set_mic_mode(int mode) {
  if (mode != MIC_MODE_MIC1 && mode != MIC_MODE_MIC2) {
    ESP_LOGW(MIC_TAG, "Ignoring invalid mic mode: %d", mode);
    return;
  }
  const int prev = this->mic_mode_.exchange(mode);
  if (prev != mode) {
    this->config_gen_.fetch_add(1);
    ESP_LOGI(MIC_TAG, "Microphone mic%d -> mic%d", prev + 1, mode + 1);
  }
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
  // on this board: never let the tap run it out.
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

// I2S capture is decoupled from processing: this task only drains the RX DMA
// (10 ms chunks) into a PSRAM ring, so filter/callback bursts in the mic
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

// Echo canceller (echo_canceller.h), fed by the hardware reference. Returns when the
// microphone is switched or memory is short; mic_task then starts it again.
void WaveshareDuplexMicrophone::process_() {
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
    ESP_LOGE(MIC_TAG, "Echo canceller: out of memory, trying again");
  } else {
    EchoCanceller ec;
    ec.init(fast, state);
    ESP_LOGI(MIC_TAG, "Echo canceller ready (%s, %d ms tail, working set %s, internal free %u)",
             this->mic_mode_.load() == MIC_MODE_MIC2 ? "mic2" : "mic1", PARTS * BLOCK / 16,
             esp_ptr_internal(fast) ? "internal" : "PSRAM",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const uint32_t cfg_gen = this->config_gen_.load();
    uint32_t n_active = 0, n_all = 0, us_max = 0;
    uint64_t us_active = 0, us_pre = 0;
    while (this->config_gen_.load() == cfg_gen) {
      if (this->read_capture_(rx_buf, rx_bytes, pdMS_TO_TICKS(200)) == 0) {
        this->rx_empty_.fetch_add(1);
        continue;
      }
      this->rx_frames_.fetch_add(1);
      const int64_t t0 = esp_timer_get_time();
      decimate_tdm_in_place(rx_buf, read_frames, BLOCK, ratio, this->fir_mask_());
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
      if (this->active_listeners_.load() > 0) this->data_callbacks_.call(chunk);

      if (++n_all % 625 == 0) {  // 10 s
        ESP_LOGI(MIC_TAG, "Echo canceller: avg %.1f ms, max %.1f ms per 16 ms (%" PRIu32 "%% of the time active); decimate avg %.1f ms; stack unused %u",
                 n_active ? us_active / 1000.0f / n_active : 0.0f, us_max / 1000.0f, n_active * 100 / 625, us_pre / 625000.0f,
                 (unsigned) uxTaskGetStackHighWaterMark(nullptr));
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

  ESP_LOGI(MIC_TAG, "mic_task: started");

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
    self->process_();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

}  // namespace waveshare_duplex_audio
}  // namespace esphome

#endif  // USE_ESP32
