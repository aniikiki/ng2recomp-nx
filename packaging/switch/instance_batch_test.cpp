// Synthetic, content-free TU3 records. The Docker arm64 build exercises
// the same NEON order, physical cursor range and ping-pong pose slots.
#include "instance_stream.h"
#include <cassert>
#if defined(__aarch64__)
#include <sys/mman.h>
#include <limits>
using namespace ng2::nx;
using namespace ng2::nx::instances;

static constexpr unsigned object = 0x20000, stack = 0x40000, table = 0x60000;
static constexpr unsigned first = 0xf1000000, second = 0xf1002000;
static constexpr unsigned positions = 0x80000;
static void identity(uint8_t* p, float x = 0) {
  for (int j = 0; j < 4; ++j) {
    Vec row{};
    row[j] = 1;
    if (j == 3) row[0] = x;
    StoreFloats(p + 16 * j, row);
  }
}
static void test(uint8_t* base) {
  auto* obj = base + object;
  auto* parent = base + stack + 240;
  auto* view = obj + 3104;
  auto* a = obj + 84;
  auto* b = a + 184;
  PutBigWord(obj + 4, 8);
  PutBigWord(obj + 80, 2);
  PutBigWord(obj + 2852, 1);
  PutBigWord(obj + 2848, table);
  PutBigWord(base + table, table + 256);
  identity(base + table + 256);
  identity(base + table + 320, 1);
  for (auto* part : {a, b}) {
    PutBigWord(part, part == a ? first : second);
    PutBigWord(part + 124, 2);
    PutBigWord(part + 180, 8);
  }
  StoreFloats(view, Vec{0, 0, 0, 1});
  StoreFloats(view + 16, Vec{0, 0, 0, 1});
  for (int j = 0; j < 2; ++j)
    StoreFloats(obj + 2864 + 16 * j, Vec{0, 0, 0, 0.5f});
  for (int j = 0; j < 6; ++j) {
    Vec plane{0, 0, 0, -10};
    plane[j / 2] = j % 2 ? -1 : 1;
    StoreFloats(base + stack - 496 + 16 * j, plane);
  }
  {
    alignas(16) uint8_t frame[1152]{}, record[112]{};
    auto* sp = frame + 480;
    auto* distances = sp - 464 + 256;
    std::memcpy(sp + 432, view, 64);
    std::memcpy(sp - 464 + 160, base + stack - 496, 96);
    StoreFloats(sp + 288, Vec{0, 0, 0, .5f});
    PointBatch points;
    using Path = PointBatch::Path;
    uint8_t stream[184]{};
    assert(!points.canAppend(stream));
    PutBigWord(stream + 180, 3);
    for (unsigned ring = 0; ring < 3; ++ring) {
      PutBigWord(stream + 124, ring);
      PutBigWord(stream + 112 + ring * 4, 2);
      assert(points.canAppend(stream));
      PutBigWord(stream + 112 + ring * 4, 3);
      assert(!points.canAppend(stream));
    }
    PutBigWord(stream + 124, 3);
    assert(!points.canAppend(stream));
    PutBigWord(stream + 124, 0);
    PutBigWord(stream + 180, 0xffffffff);
    assert(!points.canAppend(stream));
    StoreFloats(record, Vec{11, 0, 0, 9000});
    assert(points.classify(record) == Path::Original);
    points.observe(sp, .5f);
    assert(points.classify(record) == Path::Outside);
    assert(BigFloats(distances)[0] == 1 && BigWord(distances + 16) == 0);
    StoreFloats(record, Vec{-11, 0, 0, 0});
    assert(points.classify(record) == Path::Outside);
    assert(BigFloats(distances)[3] == -21 && BigFloats(distances + 16)[0] == 1);
    StoreFloats(record, Vec{0, 0, 10.5f, 1});
    assert(points.classify(record) == Path::Original);
    StoreFloats(record, Vec{0, 0, 9.5f, 1});
    assert(points.classify(record) == Path::Original);
    StoreFloats(record, Vec{0, 0, 9.25f, 1});
    assert(points.classify(record) == Path::Inside);
    assert(BigFloats(distances + 64)[1] == -.75f);
    assert(BigFloats(distances + 80)[3] == -19.25f);
    StoreFloats(record, Vec{0, 0, 11, 1});
    assert(points.classify(record) == Path::Outside && BigFloats(distances + 64)[2] == 1);
    StoreFloats(record + 32, Vec{0, std::numeric_limits<float>::quiet_NaN(), 0, 0});
    assert(points.classify(record) == Path::Original);
    StoreFloats(record + 32, Vec{});
    points.observe(sp, std::numeric_limits<float>::infinity());
    assert(points.classify(record) == Path::Original);
    StoreFloats(sp + 288, Vec{.001f, 0, 0, .5f});
    points.observe(sp, .5f);
    assert(points.classify(record) == Path::Original);
  }
  auto reset = [&] {
    PutBigWord(a, first);
    PutBigWord(b, second);
    PutBigWord(a + 120, 0);
    PutBigWord(b + 120, 0);
  };
  {
    Batch batch;
    batch.begin(base, object, stack, 1);
    identity(parent, 2);
    assert(!batch.emit(base, 7, parent));  // final iteration is canonical
    assert(batch.emit(base, 1, parent));
    assert(BigWord(a) == first + 48 && BigWord(b) == second + 48);
    assert(BigWord(a + 120) == 1 && BigWord(b + 120) == 1 && !BigWord(b + 112));
    assert(BigFloats(base + first)[3] == 2 && BigFloats(base + second)[3] == 3);
    identity(parent, 20);
    assert(batch.emit(base, 2, parent));  // outside
    assert(BigWord(a) == first + 48 && BigWord(b) == second + 48);
    identity(parent, 10);
    assert(batch.emit(base, 3, parent));  // center on plane, second child outside
    assert(BigWord(a) == first + 96 && BigWord(b) == second + 48);
    identity(parent, 9.25f);
    assert(!batch.emit(base, 4, parent));  // partial group, no early writes
    assert(BigWord(a) == first + 96 && BigWord(b) == second + 48);
    identity(parent, std::numeric_limits<float>::quiet_NaN());
    assert(!batch.emit(base, 5, parent));
    identity(parent);
    for (auto invalid : {0u, second + 1, 0xfffffff0u}) {
      PutBigWord(b, invalid);
      assert(!batch.emit(base, 6, parent) && BigWord(a) == first + 96);
    }
    reset();
    PutBigWord(b + 120, 8);
    assert(!batch.emit(base, 6, parent) && BigWord(a) == first);
    reset();
    PutBigWord(b + 124, 3);
    assert(!batch.emit(base, 6, parent) && BigWord(a) == first);
    PutBigWord(b + 124, 2);
    view[0] ^= 1;
    assert(!batch.emit(base, 6, parent));
    view[0] ^= 1;
  }
  PutBigWord(base + stack + 524, positions);
  unsigned calls = 0;
  auto run = [&](float x) {
    reset();
    Batch batch;
    batch.begin(base, object, stack, 1);
    bool done = batch.placement(base, 1, stack, [&] {
      ++calls;
      identity(parent, x);
    });
    assert(done && BigFloats(base + first)[3] == x);
  };
  StoreFloats(base + positions + 48, Vec{1, 0, 0, 1});
  run(1);
  run(1);
  assert(calls == 1);
  StoreFloats(base + positions + 48, Vec{2, 0, 0, 1});
  run(2);
  assert(calls == 2);
  base[0x82051340] ^= 1;
  run(2);
  assert(calls == 3);
  {
    Batch holder;
    holder.begin(base, object, stack, 1);
    run(2);  // busy cache must fall through without blocking
    assert(calls == 4);
  }
  for (unsigned slots : {0u, 65u}) {
    Batch fallback;
    fallback.begin(base, object, stack, slots);
    assert(!fallback.emit(base, 1, parent));
  }
}
#endif
int main() {
#if defined(__aarch64__)
  constexpr size_t n = 1ull << 32;
  auto* base = static_cast<uint8_t*>(
      mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  assert(base != MAP_FAILED);
  test(base);
  assert(!munmap(base, n));
#endif
}
