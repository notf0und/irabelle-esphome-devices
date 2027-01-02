// From this folder: g++ -std=c++17 -Wall -Wextra live_captions_test.cpp -o /tmp/t && /tmp/t
#include "../live_captions.h"
#include <iostream>
using namespace live_captions;
static int fails = 0;
#define EQ(a, b) do { auto x = (a); decltype(x) y = (b); if (!(x == y)) { fails++; std::cout << __LINE__ << ": got [" << x << "] want [" << y << "]\n"; } } while (0)
int main() {
  LiveRequest r;
  r.on_live("a", "", "ignored", false); EQ(r.render(0), "");       // not listening
  r.begin(); r.tick();
  r.on_live("a", "", "turn on", false);
  EQ(r.tick(), true); EQ(r.render(0), "turn");
  EQ(r.tick(), true); EQ(r.render(0), "turn on"); EQ(r.tick(), false);
  r.on_live("b", "X", "other room", false); EQ(r.tick(), false);   // second satellite
  r.on_live("a", "Charlie", "turn on the", false); r.tick();
  EQ(r.render(0x00FF00), "#00FF00 Charlie:# turn on the");
  r.on_live("a", "Charlie", "Turn on the #1 light.", true);
  r.on_live("a", "Charlie", "turn on the", false);                 // late partial
  for (int i = 0; i < 9; i++) r.tick();
  EQ(r.render(0), "#000000 Charlie:# Turn on the ##1 light.");
  r.set_final("Charlie: Turn on."); for (int i = 0; i < 9; i++) r.tick();
  EQ(r.render(0), "#000000 Charlie:# Turn on.");                   // name not doubled
  r.begin(); r.on_live("a", "G", "stale", true); r.tick(); EQ(r.render(0), "");
  std::string lng; for (int i = 0; i < 40; i++) lng += "word" + std::to_string(i) + " ";
  r.on_live("c", "", lng, false); for (int i = 0; i < 60; i++) r.tick();
  EQ(r.render(0).find("word39") != std::string::npos, true);

  ReplyCaption c; std::string o;
  c.begin(); EQ(c.update(0, 14000, 0, o), false);
  c.on_caption("s", 0, 0, "It is 21.5 degrees,", "");
  EQ(c.update(0, 14000, 0xFF, o), true); EQ(o, "It is 21.5 degrees,");
  c.on_caption("s", 0, 0, "It is 21.5 degrees,", "400,560,700");
  EQ(c.update(570, 14000, 0xFF, o), true); EQ(o, "It #0000FF is# 21.5 degrees,");
  EQ(c.update(600, 14000, 0xFF, o), false);
  EQ(c.update(1100, 14000, 0xFF, o), true); EQ(o, "It is 21.5 #0000FF degrees,#");  // estimated
  c.on_caption("s", 2, 4000, "Third.", ""); c.on_caption("s", 1, 2000, "Second.", "100");
  c.on_caption("zz", 3, 0, "Other room.", "0");
  c.update(2100, 14000, 0, o); EQ(o, "#000000 Second.#");
  c.update(4000, 14000, 0, o); EQ(o, "Third."); c.update(99999, 14000, 0, o); EQ(o, "#000000 Third.#");
  c.begin(); c.set_full_text("It is 3.5 now. Next one! Last");
  c.update(0, 10000, 0, o); EQ(o, "It is 3.5 now."); c.update(1600, 10000, 0, o); EQ(o, "Next one!");
  c.update(60000, 10000, 0, o); EQ(o, "Last");
  c.on_caption("n", 0, 0, lng, ""); c.update(0, 14000, 0, o); EQ(o.find("word39") == std::string::npos, true);
  c.update(60000, 14000, 0, o); EQ(o.find("word39") != std::string::npos && o.size() < 160, true);
  c.on_caption("n", 1, 1, "", "junk"); c.update(50, 14000, 0, o);
  c.close(); EQ(c.update(0, 14000, 0, o), false); c.begin(); EQ(c.update(0, 14000, 0, o), false);
  // "Stop", then a new reply while the server still sends captions of the old one.
  c.on_caption("old", 0, 0, "Old story.", "0,300"); c.close();
  c.on_caption("old", 7, 30000, "Old part.", "0"); c.begin();
  c.on_caption("old", 8, 33000, "Old part two.", "0"); EQ(c.timed(), false);
  c.on_caption("old", 0, 0, "Old story.", "0,300"); EQ(c.timed(), false);
  c.on_caption("older", 40, 99000, "Never seen before.", "0"); EQ(c.timed(), false);
  c.on_caption("new", 0, 0, "New story.", "0,300"); EQ(c.timed(), true);
  c.on_caption("old", 9, 1000, "Old part three.", "0");
  c.on_caption("new", 1, 2000, "Second part.", "0,300");
  c.update(2100, 14000, 0, o); EQ(o.find("Second") != std::string::npos, true);
  c.update(1500, 14000, 0, o); EQ(o.find("New") != std::string::npos || o.find("story") != std::string::npos, true);
  c.close();
  EQ(on_black(0x000000), (uint32_t) 0x595959); EQ(on_black(0xFFFFFF), (uint32_t) 0xFFFFFF);

  // Rows: wrap the result the way LVGL does and count.
  auto rows = [](const std::string &markup, int width) {
    std::string t;                                   // drop "#RRGGBB " / "#", undo "##"
    for (size_t i = 0; i < markup.size(); i++) {
      if (markup[i] != '#') t += markup[i];
      else if (markup[i + 1] == '#') { t += '#'; i++; }
      else if (i + 7 < markup.size() && markup[i + 7] == ' ' && markup.find_first_not_of("0123456789ABCDEF", i + 1) == i + 7) i += 7;
    }
    int n = 1, x = 0;
    for (auto &w : split_words(t)) {
      int len = (w.second - w.first) * 10;
      if (x && x + 10 + len > width) { n++; x = 0; }
      x += (x ? 10 : 0) + len;
      while (x > width) { n++; x -= width; }
    }
    return n;
  };
  unsigned seed = 7; auto rnd = [&](int n) { seed = seed * 1103515245 + 12345; return (int) ((seed >> 16) % n); };
  for (int round = 0; round < 3000; round++) {
    Layout l; l.width = 200 + rnd(300); l.measure = [](const std::string &s) { return (int) s.size() * 10; };
    std::string t; const int n = 1 + rnd(90);
    for (int i = 0; i < n; i++) t += std::string(1 + rnd(rnd(20) ? 11 : 30), 'a' + i % 26) + (rnd(9) ? " " : ". ");
    const auto all = split_words(t);
    ReplyCaption q; q.set_layout(l); q.begin(); std::string csv;
    for (int i = 0; i < (int) all.size(); i++) csv += std::to_string(i * 100) + ",";
    if (round % 2) q.on_caption("s", 0, 0, t, csv); else q.set_full_text(t);
    int changes = 0;
    for (int ms = 0; ms < (int) all.size() * 100 + 50; ms += 50)
      if (q.update(ms, 10000, 0xABCDEF, o)) {
        changes++;
        if (rows(o, l.width) > 2) { EQ(o, "max 2 rows"); return 1; }
        if (round % 2) {                             // the spoken word is on screen, highlighted
          const Span s = all[ms / 100];
          if (o.find("#ABCDEF " + t.substr(s.first, s.second - s.first) + "#") == std::string::npos) { EQ(o, "word missing"); return 1; }
        }
      }
    if (round % 2) EQ(changes, (int) all.size());
    LiveRequest v; v.set_layout(l); v.begin(); v.on_live("i", round % 3 ? "Charlie" : "", t, round % 5 == 0);
    for (int i = 0; i < (int) all.size(); i++) {
      v.tick(); o = v.render(0xABCDEF);
      // Allowed a third row: a name followed by one word wider than the screen.
      const bool monster = (all[i].second - all[i].first) * 10 > l.width - 6;
      if (rows(o, l.width) > (monster ? 3 : 2)) { EQ(o, "max 2 rows"); return 1; }
      const std::string last = t.substr(all[i].first, all[i].second - all[i].first);
      if (o.size() < last.size() || o.compare(o.size() - last.size(), last.size(), last)) { EQ(o, last); return 1; }
    }
  }
  // Nothing that the font would draw as a square; as many words as before.
  EQ(showable("The fox \u2014 old \u201Cand\u201D wise\u2026 caf\u00E9"), "The fox \u2014 old \u201Cand\u201D wise\u2026 caf\u00E9");
  EQ(showable("Hi\U0001F389 there \U0001F44D\U0001F3FD ok"), "Hi there \u00B7 ok");
  EQ(showable("well\u2011known 20\u00A0m\u00B2 \u2264 5"), "well-known 20 m2 <= 5");
  EQ(showable("\u041F\u0440\u0438\u0432\u0435\u0442 \u65E5\u672C"), "\u041F\u0440\u0438\u0432\u0435\u0442 \u00B7");
  EQ(showable("cut \xE2\x80"), "cut ");
  // Request errors: silent when nobody spoke, otherwise one short line of at most two rows.
  for (const char *c : {"", "stt-no-text-recognized", "duplicate_wake_up_detected", "wake-stream-failed"}) EQ(error_text(c), "");
  EQ(error_text("stt-stream-failed"), "Speech recognition is not working");
  EQ(error_text("intent-failed"), "The assistant could not answer");
  EQ(error_text("intent-busy"), "The assistant is busy, please try again");
  EQ(error_text("tts-no-sound"), "The answer could not be spoken");
  EQ(error_text("not-connected"), "No connection to Home Assistant");
  EQ(error_text("new-code"), "Something went wrong: new-code");
  std::cout << (fails ? "FAILED\n" : "all passed\n"); return fails;
}
