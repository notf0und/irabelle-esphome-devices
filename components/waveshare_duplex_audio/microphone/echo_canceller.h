#pragma once
// Echo canceller for the "Stop" word: removes the device's own voice from one
// microphone using the hardware speaker reference.
//
//  1. Linear stage: partitioned-block frequency-domain Kalman filter. It only
//     subtracts a prediction of the echo, so it cannot remove a nearby voice.
//  2. Residual stage: per-band gain, driven by how much echo the linear stage
//     has recently been leaving behind in that band.
//
// It starts afresh for every reply and keeps learning through its pauses. While the speaker is silent the
// microphone passes through untouched (only delayed), so wake word and speech
// recognition get clean audio. Plain C++ so it can be tested on a computer.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#pragma GCC push_options
#pragma GCC optimize("O3")
namespace echo_canceller {

static constexpr int BLOCK = 256;       // 16 ms at 16 kHz
static constexpr int FFT_N = 2 * BLOCK;
static constexpr int BINS = BLOCK + 1;
#ifndef EC_PARTS
#define EC_PARTS 10
#endif
#ifndef EC_HOP
#define EC_HOP 256
#endif
static constexpr int PARTS = EC_PARTS;  // echo tail: PARTS * 16 ms
static constexpr int HOP = EC_HOP;
static constexpr float NORM = HOP == BLOCK ? 1.0f : 1.0f / 1.5f;    // overlap-add gain of the window pair
static constexpr float SMOOTH = HOP == BLOCK ? .5f : .3f;

static constexpr int NEW_REPLY = 3000 / 16;  // silent blocks (3 s) after which playback counts as a new reply

struct Cpx { float re, im; };

// Real FFT of FFT_N samples through a complex FFT of half the size.
class RealFft {
 public:
  void init() {
    for (int i = 0; i < BLOCK / 2; i++) tw_[i] = {cosf(2 * (float) M_PI * i / BLOCK), -sinf(2 * (float) M_PI * i / BLOCK)};
    for (int i = 0; i <= BLOCK / 2; i++) rt_[i] = {cosf((float) M_PI * i / BLOCK), -sinf((float) M_PI * i / BLOCK)};
    for (int i = 0, j = 0; i < BLOCK; i++) {
      rev_[i] = (uint16_t) j;
      int m = BLOCK >> 1;
      while (m >= 1 && (j & m)) { j ^= m; m >>= 1; }
      j |= m;
    }
  }
  void forward(const float *x, Cpx *out) {
    for (int i = 0; i < BLOCK; i++) z_[rev_[i]] = {x[2 * i], x[2 * i + 1]};
    run_();
    for (int k = 0; k <= BLOCK / 2; k++) {
      const Cpx a = z_[k], b = z_[(BLOCK - k) & (BLOCK - 1)];
      const float er = .5f * (a.re + b.re), ei = .5f * (a.im - b.im), or_ = .5f * (a.im + b.im), oi = -.5f * (a.re - b.re);
      const float tr = or_ * rt_[k].re - oi * rt_[k].im, ti = or_ * rt_[k].im + oi * rt_[k].re;
      out[k] = {er + tr, ei + ti};
      out[BLOCK - k] = {er - tr, -(ei - ti)};
    }
  }
  void inverse(const Cpx *in, float *x) {
    // conj trick: inverse = conj(forward(conj))
    for (int k = 0; k < BLOCK; k++) {
      const Cpx a = in[k], b = in[BLOCK - k];
      const float er = .5f * (a.re + b.re), ei = .5f * (a.im - b.im), dr = .5f * (a.re - b.re), di = .5f * (a.im + b.im);
      const Cpx t = k <= BLOCK / 2 ? rt_[k] : Cpx{-rt_[BLOCK - k].re, rt_[BLOCK - k].im};
      const float or_ = dr * t.re + di * t.im, oi = di * t.re - dr * t.im;  // * conj(t)
      z_[rev_[k]] = {er - oi, -(ei + or_)};
    }
    run_();
    const float s = 1.0f / BLOCK;
    for (int i = 0; i < BLOCK; i++) { x[2 * i] = z_[i].re * s; x[2 * i + 1] = -z_[i].im * s; }
  }

 protected:
  void run_() {
    for (int i = 0; i < BLOCK; i += 2) {
      const Cpx a = z_[i], b = z_[i + 1];
      z_[i] = {a.re + b.re, a.im + b.im}; z_[i + 1] = {a.re - b.re, a.im - b.im};
    }
    for (int len = 4; len <= BLOCK; len <<= 1) {
      const int h = len / 2, st = BLOCK / len;
      for (int i = 0; i < BLOCK; i += len)
        for (int j = 0; j < h; j++) {
          const Cpx w = tw_[j * st]; Cpx &p = z_[i + j], &q = z_[i + j + h];
          const float r = q.re * w.re - q.im * w.im, m = q.re * w.im + q.im * w.re;
          q = {p.re - r, p.im - m}; p = {p.re + r, p.im + m};
        }
    }
  }
  Cpx z_[BLOCK], tw_[BLOCK / 2], rt_[BLOCK / 2 + 1];
  uint16_t rev_[BLOCK];
};

// Small, often-used working data: put this in internal RAM when it fits.
struct Fast {
  RealFft fft;
  float t[FFT_N], win[FFT_N];
  Cpx a[BINS], b[BINS];
  float s[BINS];
};
// Large state (about 75 KB): PSRAM is fine.
struct State {
  Cpx X[PARTS][BINS], W[PARTS][BINS];
  float P[PARTS][BINS], Xp[PARTS][BINS];
  float Re[BINS], Pe[BINS], Py[BINS], leak[BINS], peak[BINS];
  float ref_hist[FFT_N], e_hist[FFT_N + BLOCK], y_hist[FFT_N + BLOCK], ola[FFT_N];
};

class EchoCanceller {
 public:
  float mute_strength{5.0f};
  int constrain_per_block{2};   // gradient constraint, a few partitions in turn
  int restart_mode{2};          // at a new reply: 0 keep all, 1 re-adapt, 2 forget
  float silence_rms{6.0f};      // reference level below which nothing is playing

  void init(Fast *f, State *s) {
    f_ = f; s_ = s;
    memset(s, 0, sizeof(*s));
    f->fft.init();
    for (int i = 0; i < FFT_N; i++) f->win[i] = HOP == BLOCK ? sinf((float) M_PI * i / FFT_N) : .5f - .5f * cosf(2 * (float) M_PI * i / FFT_N);
    for (auto &p : s->P) for (float &v : p) v = 1.0f;
    for (int k = 0; k < BINS; k++) { s->Re[k] = 1e3f; s->leak[k] = .1f; s->peak[k] = 1e3f; }
    head_ = 0; quiet_ = NEW_REPLY; turn_ = 0;
  }
  bool active() const { return quiet_ < PARTS + 4; }

  // BLOCK samples each.
  void process(const float *mic, const float *ref, float *out) {
    float p = 0;
    for (int i = 0; i < BLOCK; i++) p += ref[i] * ref[i];
    const bool playing = p > silence_rms * silence_rms * BLOCK, new_reply = playing && quiet_ >= NEW_REPLY;
    quiet_ = playing ? 0 : std::min(quiet_ + 1, NEW_REPLY);
    State &s = *s_;
    if (new_reply) start_();
    memmove(s.ref_hist, s.ref_hist + BLOCK, BLOCK * sizeof(float));
    memcpy(s.ref_hist + BLOCK, ref, BLOCK * sizeof(float));
    memmove(s.e_hist, s.e_hist + BLOCK, FFT_N * sizeof(float));
    memmove(s.y_hist, s.y_hist + BLOCK, FFT_N * sizeof(float));
    float *e = s.e_hist + FFT_N, *y = s.y_hist + FFT_N;
    if (active()) linear_(mic, e, y);
    else { memcpy(e, mic, BLOCK * sizeof(float)); memset(y, 0, BLOCK * sizeof(float)); }
    residual_(out);
  }

 protected:
  // A new reply starts. Forgetting the last one worked best on recordings from
  // the device; restart_mode keeps the alternatives testable.
  void start_() {
    State &s = *s_;
    memset(s.X, 0, sizeof(s.X)); memset(s.Xp, 0, sizeof(s.Xp));
    if (restart_mode >= 1) for (auto &p : s.P) for (float &v : p) v = 1.0f;
    if (restart_mode >= 2) memset(s.W, 0, sizeof(s.W));
    if (restart_mode >= 1) for (int k = 0; k < BINS; k++) { s.Re[k] = 1e3f; s.Pe[k] = s.Py[k] = 0; s.leak[k] = .1f; s.peak[k] = 1e3f; }
  }

  void linear_(const float *mic, float *e, float *y) {
    State &s = *s_; Fast &f = *f_;
    head_ = (head_ + PARTS - 1) % PARTS;
    f.fft.forward(s.ref_hist, s.X[head_]);
    for (int k = 0; k < BINS; k++) s.Xp[head_][k] = s.X[head_][k].re * s.X[head_][k].re + s.X[head_][k].im * s.X[head_][k].im;
    memset(f.a, 0, sizeof(f.a)); memset(f.s, 0, sizeof(f.s));
    for (int p = 0; p < PARTS; p++) {
      const int i = (head_ + p) % PARTS; const Cpx *X = s.X[i], *W = s.W[p]; const float *P = s.P[p], *Xp = s.Xp[i];
      for (int k = 0; k < BINS; k++) {
        f.a[k].re += W[k].re * X[k].re - W[k].im * X[k].im;
        f.a[k].im += W[k].re * X[k].im + W[k].im * X[k].re;
        f.s[k] += P[k] * Xp[k];
      }
    }
    f.fft.inverse(f.a, f.t);
    for (int i = 0; i < BLOCK; i++) { y[i] = f.t[BLOCK + i]; e[i] = mic[i] - y[i]; }
    memset(f.t, 0, BLOCK * sizeof(float)); memcpy(f.t + BLOCK, e, BLOCK * sizeof(float));
    f.fft.forward(f.t, f.b);
    for (int k = 0; k < BINS; k++) {
      s.Re[k] = .9f * s.Re[k] + .1f * (f.b[k].re * f.b[k].re + f.b[k].im * f.b[k].im);
      f.s[k] = 1.0f / (.5f * f.s[k] + s.Re[k] + 1e-3f);
    }
    constexpr float A = .9998f;
    for (int p = 0; p < PARTS; p++) {
      const int i = (head_ + p) % PARTS; const Cpx *X = s.X[i]; Cpx *W = s.W[p]; float *P = s.P[p]; const float *Xp = s.Xp[i];
      for (int k = 0; k < BINS; k++) {
        const float g = P[k] * f.s[k];
        W[k].re = A * (W[k].re + g * (X[k].re * f.b[k].re + X[k].im * f.b[k].im));
        W[k].im = A * (W[k].im + g * (X[k].re * f.b[k].im - X[k].im * f.b[k].re));
        const float w2 = W[k].re * W[k].re + W[k].im * W[k].im;
        P[k] = std::max(A * A * (1 - .5f * g * Xp[k]) * P[k] + (1 - A * A) * w2, 1e-12f);
      }
    }
    for (int c = 0; c < constrain_per_block; c++) {
      turn_ = (turn_ + 1) % PARTS;
      f.fft.inverse(s.W[turn_], f.t);
      memset(f.t + BLOCK, 0, BLOCK * sizeof(float));
      f.fft.forward(f.t, s.W[turn_]);
    }
  }

  void residual_(float *out) {
    State &s = *s_; Fast &f = *f_;
    for (int h = 0; h < BLOCK; h += HOP) {
      const float *e = s.e_hist + h + HOP, *y = s.y_hist + h + HOP;  // the FFT_N samples ending at this hop
      for (int i = 0; i < FFT_N; i++) f.t[i] = e[i] * f.win[i];
      if (active()) {
        f.fft.forward(f.t, f.a);
        for (int i = 0; i < FFT_N; i++) f.t[i] = y[i] * f.win[i];
        f.fft.forward(f.t, f.b);
        for (int k = 0; k < BINS; k++) {
          const float pe = f.a[k].re * f.a[k].re + f.a[k].im * f.a[k].im, py = f.b[k].re * f.b[k].re + f.b[k].im * f.b[k].im;
          s.Pe[k] += SMOOTH * (pe - s.Pe[k]); s.Py[k] += SMOOTH * (py - s.Py[k]);
          s.peak[k] = std::max(s.peak[k] * .999f, s.Py[k]);
          // Running median of residual/echo: a nearby voice is rare, echo is not.
          if (s.Py[k] > s.peak[k] * .003f) s.leak[k] *= s.Pe[k] > s.leak[k] * s.Py[k] ? 1.01f : .99f;
          const float g = sqrtf(std::max(1 - mute_strength * s.leak[k] * s.Py[k] / (s.Pe[k] + 1e-9f), .03f));
          f.a[k].re *= g; f.a[k].im *= g;
        }
        f.fft.inverse(f.a, f.t);
      }
      for (int i = 0; i < FFT_N; i++) s.ola[i] += f.t[i] * f.win[i] * NORM;
      memcpy(out + h, s.ola, HOP * sizeof(float));
      memmove(s.ola, s.ola + HOP, (FFT_N - HOP) * sizeof(float));
      memset(s.ola + FFT_N - HOP, 0, HOP * sizeof(float));
    }
  }
  Fast *f_{nullptr}; State *s_{nullptr};
  int head_{0}, quiet_{0}, turn_{0};
};
}  // namespace echo_canceller
#pragma GCC pop_options
