#include "frame_stats.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace ng2::nx;

int main() {
  constexpr int64_t second = 1'000'000'000;
  constexpr auto play = Scene::Gameplay;
  FrameStats stats;
  std::optional<FrameReport> r;
  for (int i = 0; i <= 60; ++i) {
    r = stats.Record(i * second / 60, i, play, true, false, 1'000'000, 2'000'000);
    assert(bool(r) == (i == 60));
  }
  assert(r->scene == play && r->fps == 60 && r->logicHz == 60 && r->frames == 60);
  assert(std::abs(r->meanMs - 1000.0 / 60) < 1e-6 && r->p95Ms < 16.67);
  assert(r->maxMs < 16.67 && !r->over25 && !r->over50);
  assert(r->acquireMs == 1 && r->presentMs == 2);

  // The same submission rate, but half the presents re-use the front buffer.
  for (int i = 1; i <= 60; ++i)
    r = stats.Record(second + i * second / 60, 60 + i, play, true, i % 2 != 0, 0, 0);
  assert(r && r->fps == 30 && r->logicHz == 60 && r->repeats == 30);
  assert(r->over25 == 30 && r->over50 == 0 && std::abs(r->maxMs - 1000.0 / 30) < 1e-6);

  // Nineteen 50 ms gaps and one 100 ms hitch. A failed present in the
  // middle of the hitch must not count as a frame or reset its start time.
  for (int i = 1; i <= 19; ++i)
    assert(!stats.Record(2 * second + i * 50'000'000, 120 + i, play, true, false, 0, 0));
  assert(!stats.Record(2'990'000'000, 140, Scene::Menu, false, false, 0, 0));
  r = stats.Record(3'050'000'000, 141, Scene::Menu, true, false, 0, 0);
  assert(r && r->scene == Scene::Mixed && r->failures == 1 && r->frames == 20);
  assert(std::abs(r->fps - 20 / 1.05) < 1e-6 && r->logicHz == 20);
  assert(r->meanMs == 52.5 && r->p95Ms == 50 && r->maxMs == 100 && r->over50 == 20);
  r = stats.Record(4'050'000'000, 141, Scene::Menu, true, true, 0, 0);
  assert(r && r->fps == 0 && r->logicHz == 0 && r->repeats == 1 && !r->frames);
  assert(r->meanMs == 0 && r->p95Ms == 0 && r->maxMs == 0);
  std::puts("OK: 60 Hz, repeats, failed presents, mixed scenes, long frames and idle window");
}
