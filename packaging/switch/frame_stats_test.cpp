#include "frame_stats.h"
#include "replay_trace.h"
#include "core_layout.h"
#include <cassert>
#include <cmath>
#include <cstdio>

using namespace ng2::nx;

static void CheckAffinity() {
  // Launchers may permit CPUs 0-3. Keep all application requests
  // including libnx's automatic (-1, 0xf) within their original subset.
  constexpr CoreMask normal{-1, 7}, audio{1, 6};
  static_assert(ApplicationCores({-1, 15}) == normal);
  static_assert(ApplicationCores(audio) == audio);
  static_assert(ApplicationCores({3, 8}).allowed == 0);
  for (uint32_t mask = 0; mask < 256; ++mask) {
    for (int preferred = -3; preferred < 4; ++preferred) {
      const auto policy = ApplicationCores({preferred, mask});
      assert(policy.allowed == (mask & 7) && policy.preferred != 3);
      assert(preferred == 3 || preferred == policy.preferred);
    }
  }

  CoreTimes delta{};
  constexpr CoreTimes start{12, 33, 44, 0};
  constexpr CoreTimes end{12, 33, 1'000'044, 4'000'000};
  assert(CoreDeltas(start, end, 5'001'000, delta) && delta[3] == 4'000'000);
  assert(!CoreDeltas(end, start, 5'001'000, delta));
  assert(!CoreDeltas(start, start, 1'000, delta));
  assert(!CoreDeltas({}, {1'000'000, 1'000'000, 1'000'000, 1'000'000}, 1'000'000, delta));
}

static void CheckCombatEvents() {
  CombatEvents e;
  assert(!e.observe(1,80,600,600,0xa0,0).spend);
  assert(e.observe(2,80,600,400,0,0).spend == 200);
  assert(!e.observe(3,80,400,200,0,0).spend);
  assert(!e.observe(4,81,400,0,0,0).spend);
  assert(!e.observe(10,81,400,400,0,0).spend);
  assert(!e.observe(15,81,400,200,0,0).spend);
  // Replayed Mission 01 button edges and height transition, translated
  // to a second ground height. Reject a partial combo and a stage change.
  for (unsigned test = 0; test < 5; ++test) {
    e = {};
    const float floor = test == 1 ? -25.314f : .01f;
    unsigned hits = 0, falls = 0;
    for (unsigned now = 4503; now <= 4680; ++now) {
      uint32_t key = 0;
      for (auto tick : {4504,4529,4539,4549,4560,4569})
        if (now == unsigned(tick)) key = 0x40;
      if (now == 4517 || now == 4596) key = 0x80;
      if (test == 2 && now == 4549) key = 0;
      float y = now < 4558 || now >= 4676 ? floor : floor + (test == 3 ? 1.f : 3.02f);
      auto r = e.observe(now, test == 4 && now >= 4676 ? 83 : 80, 600,600,key,y);
      if (r.candidate) { ++hits; assert(now == 4676 && r.finish == 4596); }
      falls += r.fall;
    }
    assert(hits == (test < 2) && falls == (test != 3 && test != 4));
  }
}

static void CheckReplaySpans() {
  ReplayTrace trace;
  trace.take(20, 110, 50); // initial sleep does not belong to this replay
  trace.take(21, 130, 0);
  trace.take(29, 170, 150);
  trace.take(53, 220, 190);
  auto s = trace.finish(54, 240);
  assert(s.records == 34 && s.gaps == 2 && s.lastPrefix == 33);
  assert(s.elapsedNs == 130 && s.emptyNs == 50 && s.tailNs == 20);
  trace.take(55, 275, 0);
  s = trace.finish(57, 290);
  assert(s.records == 2 && !s.gaps && !s.lastPrefix && !s.emptyNs);
  assert(s.elapsedNs == 15 && s.tailNs == 15);
  assert(!trace.finish(58, 320).elapsedNs);
}

int main() {
  CheckReplaySpans();
  CheckCombatEvents();
  CheckAffinity();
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
  // Integer timestamps at an exact 60 Hz alternate between 16,666,666
  // and 16,666,667 ns. Preserve all 40 one-nanosecond misses.
  assert(r->sequence == 1 && r->endFrame == 61 && r->intervals == 60 && r->overBudget == 40);

  // The same submission rate, but half the presents re-use the front buffer.
  for (int i = 1; i <= 60; ++i)
    r = stats.Record(second + i * second / 60, 60 + i, play, true, i % 2 != 0, 0, 0);
  assert(r && r->fps == 30 && r->logicHz == 60 && r->repeats == 30);
  assert(r->over25 == 30 && r->over50 == 0 && std::abs(r->maxMs - 1000.0 / 30) < 1e-6);
  assert(r->peakNs == 33'333'334 && r->overBudget == 30 && r->intervals == 30);
  assert(stats.Intervals().size() == 30);
  for (int i = 0; i < 30; ++i)
    assert(stats.Intervals()[i] == (i + 1) * second / 30 - i * second / 30);

  // Nineteen 50 ms gaps and one 100 ms hitch. A failed present in the
  // middle of the hitch must not count as a frame or reset its start time.
  for (int i = 1; i <= 19; ++i)
    assert(!stats.Record(2 * second + i * 50'000'000, 120 + i, play, true, false, 0, 0));
  assert(!stats.Record(2'990'000'000, 140, Scene::Menu, false, false, 0, 0));
  r = stats.Record(3'050'000'000, 141, Scene::Menu, true, false, 0, 0);
  assert(r && r->scene == Scene::Mixed && r->failures == 1 && r->frames == 20);
  assert(std::abs(r->fps - 20 / 1.05) < 1e-6 && r->logicHz == 20);
  assert(r->meanMs == 52.5 && r->p95Ms == 50 && r->maxMs == 100 && r->over50 == 20);
  assert(r->overBudget == 20 && r->peakFrame == 111 && r->endFrame == 111);
  r = stats.Record(4'050'000'000, 141, Scene::Menu, true, true, 0, 0);
  assert(r && r->fps == 0 && r->logicHz == 0 && r->repeats == 1 && !r->frames);
  assert(r->meanMs == 0 && r->p95Ms == 0 && r->maxMs == 0);
  assert(r->sequence == 4 && !r->intervals && !r->peakNs);
  assert(stats.Intervals().empty() && !r->peakTick);
  FrameStats detail;
  FrameDetails heavy{.drawNs = 123, .fenceNs = 456, .draws = 78};
  detail.Record(0, 1, Scene::Menu, true, false, 0, 0);
  detail.Record(100'000'000, 2, play, true, true, 0, 0);
  detail.Record(500'000'000, 3, Scene::Cutscene, true, false, 7, 11, heavy, 3);
  heavy.draws = 90;
  detail.Record(700'000'000, 4, play, false, false, 0, 0, heavy);
  r = detail.Record(second, 5, play, true, false, 17, 19, heavy);
  assert(r && r->peakFrame == 2 && r->intervals == 2 && r->scene == Scene::Mixed);
  assert(r->peakScene == Scene::Cutscene && r->peakEvent == 3 && r->peakTick == 3);
  assert(r->peak.draws == 78 && r->peak.drawNs == 123 && r->peak.fenceNs == 456);
  assert(r->peakAcquireNs == 7 && r->peakPresentNs == 11);
  assert(detail.Intervals()[0] == 500'000'000 && detail.Intervals()[1] == 500'000'000);
  FrameStats spike;
  spike.Record(0, 0, play, true, false, 0, 0);
  for (int i = 1; i <= 49; ++i)
    assert(!spike.Record(i * 20'000'000LL, i, play, true, false, 0, 0));
  r = spike.Record(980'000'000 + 33'333'334LL, 50, play, true, false, 7, 13);
  assert(r && r->fps > 49 && r->p95Ms == 20 && r->overBudget == 50);
  assert(r->peakNs == 33'333'334 && r->peakFrame == 51);
  assert(r->peakAcquireNs == 7 && r->peakPresentNs == 13);
  // A failed present between reports must not reset the gap.
  spike.Record(1'050'000'000, 51, play, false, false, 0, 0);
  r = spike.Record(2'050'000'000, 52, play, true, false, 0, 0);
  assert(r && r->failures == 1 && r->overBudget == 1 && r->peakNs == 1'036'666'666);

  // Force both the sample-array boundary and many wall-clock boundaries.
  // Compare cumulative counts against individual successful, non-repeat
  // submissions, independent of the window to which they were assigned.
  FrameStats stream;
  uint64_t reports = 0, presented = 0, intervals = 0, late = 0, countedLate = 0;
  int64_t clock = 0, previous = -1, worst = 0;
  uint64_t worstFrame = 0;
  for (int i = 0; i < 100'000; ++i) {
    const bool ok = i % 233 != 1;
    const bool repeat = i % 83 == 2;
    clock += i < 256 ? 1'000'000 : (i % 31 ? 16'666'667 : 33'333'333 + (i & 1));
    if (ok && !repeat) {
      ++presented;
      if (previous >= 0) {
        const auto gap = clock - previous;
        late += gap * 60 > second;
        if (gap > worst) {
          worst = gap;
          worstFrame = presented;
        }
      }
      previous = clock;
    }
    auto report = stream.Record(clock, i, i % 307 ? play : Scene::Menu, ok, repeat, 0, 0);
    if (!report) continue;
    intervals += report->intervals;
    countedLate += report->overBudget;
    ++reports;
    assert(report->sequence == reports && report->endFrame == presented);
    assert(intervals + 1 == presented && countedLate == late);
    assert(report->peakNs == worst && report->peakFrame == worstFrame);
    worst = 0;
    worstFrame = 0;
  }
  assert(reports > 1000 && countedLate > 1000);
  std::puts("OK: 60 Hz, repeats, failed presents, mixed scenes, long frames and idle window");
}
