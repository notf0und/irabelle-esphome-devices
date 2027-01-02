#pragma once
// On-screen text for the voice assistant. Plain C++ (no ESPHome/LVGL includes) so
// it can be unit-tested on a PC: see tests/live_captions_test.cpp.
//
//  LiveRequest  what the user is saying: "<speaker>: <words so far>", revealed one
//               word at a time as voicebm publishes partial transcripts.
//  ReplyCaption what the assistant is saying: the phrase being played, with the
//               current word coloured. The TTS server publishes each phrase with
//               its exact start in the audio, then the start time of every word.
//               Replies without that data (cached audio, other TTS engines) fall
//               back to sentences paced by an average speaking rate.
#include <functional>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#endif

namespace live_captions {

// Storage for what is kept during a whole reply. A long story is 30+ phrases, 10 KB or
// more in small pieces, and small pieces go to internal RAM by default - where only about
// 14 KB is free while a reply plays, and Wi-Fi needs it. So these go to PSRAM.
template<typename T> struct Psram {
  using value_type = T;
  Psram() = default;
  template<typename U> Psram(const Psram<U> &) {}
  T *allocate(size_t n) {
#ifdef ESP_PLATFORM
    void *p = heap_caps_malloc_prefer(n * sizeof(T), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
    if (p == nullptr) abort();
#else
    void *p = malloc(n * sizeof(T));
#endif
    return static_cast<T *>(p);
  }
  void deallocate(T *p, size_t) { free(p); }
  template<typename U> bool operator==(const Psram<U> &) const { return true; }
  template<typename U> bool operator!=(const Psram<U> &) const { return false; }
};
template<typename T> using PVector = std::vector<T, Psram<T>>;

using Span = std::pair<int, int>;  // [start, end) byte offsets

inline bool is_space(char c) { return c == ' ' || c == '\n' || c == '\t' || c == '\r'; }

inline std::vector<Span> split_words(const std::string &s) {
  std::vector<Span> out;
  const int n = (int) s.size();
  for (int i = 0; i < n;) {
    while (i < n && is_space(s[i])) i++;
    int j = i;
    while (j < n && !is_space(s[j])) j++;
    if (j > i) out.emplace_back(i, j);
    i = j;
  }
  return out;
}

// Never more than this many rows: more would cover the clock and the weather.
static constexpr int MAX_ROWS = 2;

// The label a text goes in: usable width and how wide a string is drawn, in pixels.
struct Layout {
  int width{440};
  std::function<int(const std::string &)> measure{[](const std::string &s) { return (int) s.size() * 14; }};
};

// Splits words into blocks of at most MAX_ROWS rows, wrapping like LVGL does.
// Returns the first word of each block. first_px: taken on every block's first row.
inline std::vector<int> split_blocks(const std::string &s, const std::vector<Span> &words, const Layout &l,
                                     int first_px = 0) {
  std::vector<int> starts;
  const int space = l.measure(" ");
  const int width = std::max(l.width - 6, 1);   // margin for kerning and rounding
  int row = 0, x = 0;
  for (int i = 0; i < (int) words.size(); i++) {
    const int w = l.measure(s.substr(words[i].first, words[i].second - words[i].first));
    if (starts.empty()) {
      starts.push_back(i);
      x = first_px;
    }
    if (x > 0 && x + space + w > width) {
      row++;
      x = 0;
    }
    const int extra = (std::max(w, 1) - 1) / width;   // a word wider than the row is broken up
    if (row + extra >= MAX_ROWS && starts.back() != i) {
      starts.push_back(i);
      row = 0;
      x = first_px;
      if (x > 0 && x + space + w > width) {
        row++;
        x = 0;
      }
    }
    row += extra;
    x += (x > 0 ? space : 0) + w - extra * width;
  }
  return starts;
}

// The block holding word w, as [first, last) word indexes.
template<typename V> Span block_of(const V &starts, int w, int total) {
  int i = 0;
  while (i + 1 < (int) starts.size() && starts[i + 1] <= w) i++;
  return {starts[i], i + 1 < (int) starts.size() ? starts[i + 1] : total};
}

// A character the text font (text_26 in the device file) has: GF_Latin_Core and the Russian
// alphabet. Anything else would be drawn as a square.
inline bool in_font(uint32_t c) {
  static constexpr uint16_t HAS[][2] = {
      {0x20, 0x7E},     {0xA0, 0xA3},     {0xA5, 0xA5},     {0xA7, 0xAB},     {0xAE, 0xB0},     {0xB4, 0xB4},
      {0xB6, 0xB8},     {0xBA, 0xBB},     {0xBF, 0x107},    {0x10A, 0x113},   {0x116, 0x11B},   {0x11E, 0x123},
      {0x12A, 0x12B},   {0x12E, 0x131},   {0x139, 0x13E},   {0x141, 0x148},   {0x150, 0x155},   {0x158, 0x15B},
      {0x15E, 0x161},   {0x164, 0x165},   {0x16A, 0x16B},   {0x16E, 0x17E},   {0x218, 0x21B},   {0x401, 0x401},
      {0x410, 0x44F},   {0x451, 0x451},   {0x2013, 0x2014}, {0x2018, 0x201A}, {0x201C, 0x201E}, {0x2022, 0x2022},
      {0x2026, 0x2026}, {0x20AC, 0x20AC}, {0x2122, 0x2122}, {0x2212, 0x2212}};
  for (const auto &r : HAS)
    if (c >= r[0] && c <= r[1]) return true;
  return false;
}

// The text with look-alikes for what the font lacks, and without emoji. The number of words
// stays the same, because the captions count them: a word of only emoji becomes a dot.
inline std::string showable(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  bool dropped = false;
  size_t word = 0;   // where the current word starts in out
  auto end_word = [&] {
    if (dropped && out.size() == word) out += "\u00B7";
    dropped = false;
  };
  for (size_t i = 0; i < s.size();) {
    const uint8_t b = s[i];
    size_t n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
    if (n == 0 || i + n > s.size()) {   // broken, or cut off in the middle
      i++;
      continue;
    }
    uint32_t c = n == 1 ? b : b & (0xFF >> (n + 1));
    for (size_t k = 1; k < n; k++) c = (c << 6) | (s[i + k] & 0x3F);
    const std::string raw = s.substr(i, n);
    i += n;
    if (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == 0xA0 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F) {
      end_word();
      out += n == 1 ? raw : " ";
      word = out.size();
    } else if (c == 0x2010 || c == 0x2011) out += "-";
    else if (c == 0x2012) out += "\u2013";
    else if (c == 0x2015) out += "\u2014";
    else if (c == 0x2032) out += "'";
    else if (c == 0x2033) out += "\"";
    else if (c == 0x2192) out += "->";
    else if (c == 0x2248) out += "~";
    else if (c == 0x2264) out += "<=";
    else if (c == 0x2265) out += ">=";
    else if (c == 0xB2 || c == 0xB3) out += (char) ('0' + c - 0xB0);
    else if (c == 0xBC) out += "1/4";
    else if (c == 0xBD) out += "1/2";
    else if (c == 0xBE) out += "3/4";
    else if (in_font(c)) out += raw;
    else dropped = true;
  }
  end_word();
  return out;
}

// LVGL recolor markup uses '#'; a literal one is written twice.
inline std::string escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (char c : s) {
    out += c;
    if (c == '#') out += c;
  }
  return out;
}

inline std::string colored(const std::string &s, uint32_t rgb) {
  char head[10];
  snprintf(head, sizeof(head), "#%06X ", (unsigned) (rgb & 0xFFFFFF));
  return head + escape(s) + "#";
}

// Theme colours are picked for fills; lighten them to read as text on black.
inline uint32_t on_black(uint32_t rgb) {
  uint32_t out = 0;
  for (int shift = 0; shift <= 16; shift += 8) {
    const uint32_t c = (rgb >> shift) & 0xFF;
    out |= (c + (255 - c) * 35 / 100) << shift;
  }
  return out;
}

// What to show when a request failed. Empty: nothing went wrong that the user should know
// (nobody spoke, another satellite answered). Codes: Home Assistant's assist_pipeline and
// ESPHome's voice_assistant.
inline std::string error_text(const std::string &code) {
  auto is = [&code](const char *prefix) { return code.rfind(prefix, 0) == 0; };
  if (code.empty() || code == "stt-no-text-recognized" || is("duplicate") || is("wake")) return "";
  if (code == "not-connected" || code == "failed-to-start") return "No connection to Home Assistant";
  if (code == "intent-busy") return "The assistant is busy, please try again";
  if (code == "timeout") return "That took too long, please try again";
  if (is("stt-") || is("cloud-")) return "Speech recognition is not working";
  if (is("intent-")) return "The assistant could not answer";
  if (is("tts-")) return "The answer could not be spoken";
  if (is("mic-")) return "Microphone problem, please try again";
  return "Something went wrong: " + code;
}

class LiveRequest {
 public:
  // A new interaction. The finished request's id is remembered so a late
  // message about it cannot show up in the new one.
  void begin() {
    if (!id_.empty()) last_id_ = id_;
    id_.clear();
    speaker_.clear();
    text_.clear();
    shown_ = 0;
    final_ = false;
    open_ = true;
    dirty_ = true;
  }
  void close() { open_ = false; }

  void on_live(const std::string &id, const std::string &speaker_in, const std::string &text_in, bool is_final) {
    const std::string speaker = showable(speaker_in), text = showable(text_in);
    if (!open_ || id.empty() || id == last_id_) return;
    if (id_.empty()) id_ = id;      // first request heard after the wake word is ours
    if (id != id_) return;          // another satellite talking at the same time
    if (speaker != speaker_) {
      speaker_ = speaker;
      dirty_ = true;
    }
    if (is_final) {
      set_final(text);
    } else if (!final_ && !text.empty() && text != text_) {
      text_ = text;
      dirty_ = true;
    }
  }

  // The transcript Home Assistant acted on. Always wins over partials.
  void set_final(const std::string &text_in) {
    const std::string text = showable(text_in);
    if (text.empty()) return;
    text_ = text;
    final_ = true;
    dirty_ = true;
  }

  // Reveal the next word. Returns true when the label must be redrawn.
  bool tick() {
    const int n = (int) split_words(text_).size();
    if (shown_ > n) shown_ = n;
    if (shown_ < n) {
      shown_++;
      dirty_ = true;
    }
    const bool d = dirty_;
    dirty_ = false;
    return d;
  }

  void set_layout(const Layout &l) { layout_ = l; }

  std::string render(uint32_t speaker_rgb) const {
    const auto words = split_words(text_);
    if (shown_ == 0 || words.empty()) return "";
    std::string body = text_.substr(0, words[std::min(shown_, (int) words.size()) - 1].second);
    std::string name = speaker_;
    if (!name.empty() && body.compare(0, name.size() + 1, name + ":") == 0) {
      size_t i = name.size() + 1;   // voicebm is already injecting the name
      while (i < body.size() && is_space(body[i])) i++;
      body = body.substr(i);
    }
    // Too long for the rows: only the block with the newest words.
    const auto shown = split_words(body);
    if (!shown.empty()) {
      const int prefix = name.empty() ? 0 : layout_.measure(name + ":");
      const auto starts = split_blocks(body, shown, layout_, prefix);
      body = body.substr(shown[starts.back()].first);
    }
    return name.empty() ? escape(body) : colored(name + ":", speaker_rgb) + " " + escape(body);
  }

 private:
  Layout layout_;
  std::string id_, last_id_, speaker_, text_;
  int shown_{0};
  bool final_{false}, open_{false}, dirty_{false};
};

class ReplyCaption {
 public:
  void set_layout(const Layout &l) { layout_ = l; }
  void begin() {
    close();
    open_ = true;
  }
  void close() {
    open_ = false;
    remember_(sid_);
    sid_.clear();
    PVector<Phrase>().swap(phrases_);   // gives the memory back, clear() would not
    fallback_.clear();
    full_.clear();
    last_phrase_ = last_word_ = -2;
  }
  bool timed() const { return !phrases_.empty(); }
  const std::string &full_text() const { return full_; }
  const std::string &session() const { return sid_; }   // empty: no timings came (a saved reply)

  void set_full_text(const std::string &text) {
    const std::string t = showable(text);
    full_ = t;
    fallback_.clear();
    for (const Span &piece : split_pieces_(t)) {
      const std::string s = t.substr(piece.first, piece.second - piece.first);
      const auto words = split_words(s);
      const auto starts = split_blocks(s, words, layout_);
      for (int at : starts) {
        const Span b = block_of(starts, at, words.size());
        fallback_.emplace_back(piece.first + words[b.first].first, piece.first + words[b.second - 1].second);
      }
    }
    if (!timed()) last_phrase_ = last_word_ = -2;
  }

  // words_csv: start of each word in ms from the phrase start; may cover only the
  // first words (the rest is still being generated) or be empty.
  void on_caption(const std::string &sid, int index, int start_ms, const std::string &text_in,
                  const std::string &words_csv) {
    if (sid.empty() || index < 0) return;
    // After "Stop" the server goes on with the old reply, sometimes for minutes. A new
    // reply must not take those captions for its own: it starts at phrase 0, with a
    // session that was not seen before.
    if (!open_ || (sid_.empty() && (index != 0 || seen_(sid)))) {
      remember_(sid);
      return;
    }
    if (sid_.empty()) sid_ = sid;
    if (sid != sid_ || index > 200) return;
    const std::string text = showable(text_in);
    Phrase *p = nullptr;
    for (auto &q : phrases_)
      if (q.index == index) p = &q;
    if (p == nullptr) {
      size_t at = phrases_.size();
      while (at > 0 && phrases_[at - 1].index > index) at--;
      p = &*phrases_.insert(phrases_.begin() + at, Phrase{});
      last_phrase_ = last_word_ = -2;
    }
    p->index = index;
    p->start_ms = start_ms;
    const auto words = split_words(text);
    const auto blocks = split_blocks(text, words, layout_);
    p->text.assign(text.begin(), text.end());
    p->words.assign(words.begin(), words.end());
    p->blocks.assign(blocks.begin(), blocks.end());
    p->times.clear();
    for (const char *c = words_csv.c_str(); *c && p->times.size() < p->words.size();) {
      char *end;
      long v = strtol(c, &end, 10);
      if (end == c) break;
      p->times.push_back((int) v);
      c = *end == ',' ? end + 1 : end;
    }
  }

  // Returns true (and fills out) only when the phrase or the word changed.
  bool update(int64_t played_ms, int rate_mcps, uint32_t word_rgb, std::string &out) {
    if (played_ms < 0) played_ms = 0;
    if (rate_mcps < 1000) rate_mcps = 1000;
    if (timed()) {
      int pi = 0;
      while (pi + 1 < (int) phrases_.size() && phrases_[pi + 1].start_ms <= played_ms) pi++;
      const Phrase &p = phrases_[pi];
      const int w = word_at_(p, (int) (played_ms - p.start_ms), rate_mcps);
      if (pi == last_phrase_ && w == last_word_) return false;
      last_phrase_ = pi;
      last_word_ = w;
      out = markup_(p, w, word_rgb);
      return true;
    }
    if (fallback_.empty()) return false;
    const int64_t target = played_ms * rate_mcps / 1000000;
    int i = 0;
    while (i + 1 < (int) fallback_.size() && fallback_[i + 1].first <= target) i++;
    if (i == last_phrase_) return false;
    last_phrase_ = i;
    out = escape(full_.substr(fallback_[i].first, fallback_[i].second - fallback_[i].first));
    return true;
  }

 private:
  struct Phrase {
    int index{0};
    int start_ms{0};
    PVector<char> text;
    PVector<Span> words;
    PVector<int> times;
    PVector<int> blocks;   // first word of each on-screen block
  };
  static constexpr int LEAD_IN_MS = 400;     // typical silence before the first word

  static int word_at_(const Phrase &p, int ms, int rate_mcps) {
    int w = -1;
    for (int i = 0; i < (int) p.words.size(); i++) {
      int t;
      if (i < (int) p.times.size()) {
        t = p.times[i];
      } else {  // not measured yet: continue from the last known word at the average rate
        const int k = (int) p.times.size() - 1;
        const int from = k >= 0 ? p.words[k].first : 0;
        const int base = k >= 0 ? p.times[k] : LEAD_IN_MS;
        t = base + (int) ((int64_t) (p.words[i].first - from) * 1000000 / rate_mcps);
      }
      if (t > ms) break;
      w = i;
    }
    return w;
  }

  static std::string markup_(const Phrase &p, int w, uint32_t rgb) {
    if (p.words.empty()) return "";
    const std::string text(p.text.begin(), p.text.end());
    const Span b = block_of(p.blocks, std::max(w, 0), p.words.size());
    const int from = p.words[b.first].first, to = p.words[b.second - 1].second;
    if (w < 0) return escape(text.substr(from, to - from));
    const Span s = p.words[w];
    return escape(text.substr(from, s.first - from)) + colored(text.substr(s.first, s.second - s.first), rgb) +
           escape(text.substr(s.second, to - s.second));
  }

  // Sentences; long ones also break at a comma (70+ chars) or any space (140+).
  static std::vector<Span> split_pieces_(const std::string &t) {
    std::vector<Span> out;
    const int n = (int) t.size();
    for (int i = 0; i < n;) {
      while (i < n && is_space(t[i])) i++;
      if (i >= n) break;
      int j = i;
      for (; j < n; j++) {
        const char c = t[j];
        const int len = j - i;
        if (c == '!' || c == '?' || c == '\n') break;
        if (c == '.' && (j + 1 >= n || is_space(t[j + 1]) || t[j + 1] == '"' || t[j + 1] == ')')) break;
        if ((c == ',' || c == ';' || c == ':') && len >= 70) break;
        if (c == ' ' && len >= 140) break;
      }
      if (j < n) j++;
      int e = j;
      while (e > i && is_space(t[e - 1])) e--;
      out.emplace_back(i, e);
      i = j;
    }
    return out;
  }

  bool seen_(const std::string &sid) const {
    return std::find(std::begin(old_), std::end(old_), sid) != std::end(old_);
  }
  void remember_(const std::string &sid) {
    if (sid.empty() || seen_(sid)) return;
    old_[old_at_] = sid;
    old_at_ = (old_at_ + 1) % 4;
  }

  Layout layout_;
  std::string sid_, full_;
  std::string old_[4];   // sessions of earlier replies
  int old_at_{0};
  PVector<Phrase> phrases_;
  std::vector<Span> fallback_;
  int last_phrase_{-2}, last_word_{-2};
  bool open_{false};
};

}  // namespace live_captions
