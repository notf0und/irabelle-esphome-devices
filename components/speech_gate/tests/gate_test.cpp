// g++ -std=c++17 -fsanitize=address,undefined -I../microphone gate_test.cpp -o /tmp/gate_test && /tmp/gate_test
// With arguments: gate_test <in.raw> <out.raw> runs a recording through the gate.
#include "gate.h"
#include <cstdio>
#include <vector>
using gate_logic::BLOCK;
static int bad = 0;
#define CHECK(x) do { if (!(x)) { bad++; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
static std::vector<int16_t> run(gate_logic::Gate &g, const std::vector<int16_t> &in) {
  std::vector<int16_t> out;
  for (size_t i = 0; i + BLOCK <= in.size(); i += BLOCK)
    g.process(&in[i], [&](int16_t *b) { out.insert(out.end(), b, b + BLOCK); });
  return out;
}
static std::vector<int16_t> tone(int blocks, int level) { std::vector<int16_t> v(blocks * BLOCK); for (size_t i = 0; i < v.size(); i++) v[i] = (i & 1) ? level : -level; return v; }
static std::vector<int16_t> operator+(std::vector<int16_t> a, const std::vector<int16_t> &b) { a.insert(a.end(), b.begin(), b.end()); return a; }
int main(int c, char **v) {
  static gate_logic::Gate g;
  if (c == 3) {
    std::vector<int16_t> in; int16_t b[BLOCK]; FILE *f = fopen(v[1], "rb");
    while (fread(b, 2, BLOCK, f) == (size_t) BLOCK) in.insert(in.end(), b, b + BLOCK);
    fclose(f); auto o = run(g, in); f = fopen(v[2], "wb"); fwrite(o.data(), 2, o.size(), f); fclose(f); return 0;
  }
  auto o = run(g, tone(100, 300));                       // background only
  CHECK(!g.is_open()); CHECK(o.size() == 100u * BLOCK); for (auto s : o) if (s) { CHECK(!"silence"); break; }
  g.reset(); o = run(g, tone(50, 300) + tone(4, 5000) + tone(50, 300)); CHECK(!g.is_open());   // a click
  g.reset(); auto in = tone(50, 300) + tone(100, 2000); o = run(g, in);                        // speech
  CHECK(g.is_open()); CHECK(o.back() == in.back());
  size_t first = 0; while (!o[first]) first++;
  CHECK(first / BLOCK == 55); CHECK(std::vector<int16_t>(o.end() - 120 * BLOCK, o.end()) == std::vector<int16_t>(in.end() - 120 * BLOCK, in.end()));  // nothing lost or repeated
  g.reset(); o = run(g, tone(10, 5000) + tone(60, 200)); CHECK(!g.is_open());                  // end of the wake word
  g.reset(); run(g, tone(19, 300)); CHECK(g.early() == gate_logic::PAUSE);                     // wake sound, then speech
  g.hold(35); run(g, tone(5, 300) + tone(25, 20000)); CHECK(!g.is_open());
  in = tone(65, 2000); o = run(g, in); CHECK(g.is_open()); CHECK(o.back() == in.back());
  for (auto s : o) if (s > 15000) { CHECK(!"wake sound left out"); break; }
  g.reset(); run(g, tone(18, 300)); CHECK(g.early() == gate_logic::UNDECIDED);
  g.reset(); run(g, tone(5, 5000) + tone(14, 300)); CHECK(g.early() == gate_logic::PAUSE);     // end of the wake word
  g.reset(); run(g, tone(30, 2000)); CHECK(g.early() == gate_logic::TALKING); CHECK(g.is_open()); // in one go
  g.reset(); o = run(g, tone(400, 300)); CHECK(g.is_open());                                   // soft voice: opens after 6 s
  g.reset(); CHECK(!g.is_open()); o = run(g, tone(30, 300)); CHECK(o[0] == 0 && o.back() == 0); // next request starts closed
  printf(bad ? "%d checks failed\n" : "all passed\n", bad); return bad != 0;
}
