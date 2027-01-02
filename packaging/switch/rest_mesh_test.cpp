#define NG2_NX_SMOKE
#include "rest_mesh.h"
#include "rest_actors.h"
#include "effect_quad.h"
#include "cut_strip.h"
#include "strip_blocks.h"
#include <cassert>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

using namespace ng2::nx;

static float product(float x, float y) {
  return ((std::bit_cast<uint32_t>(x) & 0x7fffffff) < 0x800000 ||
          (std::bit_cast<uint32_t>(y) & 0x7fffffff) < 0x800000) ? 0.f : x*y;
}

static void reference() {
  std::mt19937 random(5723);
  auto coefficient = [&] { return float(int(random() % 1025) - 512) / 128.f; };
  constexpr unsigned weights[] = {0, 0x8000, 1, 0x3c00, 0x3800, 0xb400, 0x3901};
  for (unsigned stride : {28u, 32u, 36u, 44u, 48u}) {
    for (unsigned trial = 0; trial < 8192; ++trial) {
      float m[2][3][4];
      for (auto& joint : m) for (auto& row : joint) for (float& x : row) x = coefficient();
      if (trial & 1) m[0][1][0] = 0x1p-130f;
      uint32_t v[12]{};
      for (auto& x : v) x = random();
      v[3] = 1u << 16;
      float vectors[3][4]{{coefficient(),coefficient(),coefficient(),1}};
      std::memcpy(v, vectors[0], 12);
      const auto h = weights[trial % std::size(weights)];
      v[stride/4 - 2] = 0x7e000000 | h;
      const unsigned exponent = (h & 0x7fff) >> 10;
      float weight = std::ldexp(float((h & 1023) + (exponent ? 1024 : 0)),
                                int(std::max(1u, exponent)) - 25);
      if (h & 32768) weight = -weight;
      const unsigned count = stride == 28 ? 1 : stride < 44 ? 2 : 3;
      for (unsigned i = 1; i < count; ++i) {
        unsigned n = v[i == 1 ? 4 : stride / 4 - 3];
        for (unsigned c = 0; c < 3; ++c) {
          const int half = c == 2 ? 512 : 1024;
          const int x = int((n & (2 * half - 1)) ^ half) - half;
          vectors[i][c] = std::max(-1.f, x / float(half - 1));
          n >>= 11;
        }
      }
      RestMesh::Bounds bounds;
      float result[9];
      assert(RestMesh::bake(reinterpret_cast<uint8_t*>(v), stride, reinterpret_cast<uint8_t*>(m),
                            2, reinterpret_cast<uint8_t*>(result), bounds));
      for (unsigned k = 0; k < count; ++k) for (unsigned c = 0; c < 3; ++c) {
        float dot[2]{};
        for (unsigned j = 0; j < 2; ++j) {
          for (unsigned lane : {3,2,0,1}) dot[j] += product(vectors[k][lane], m[j][c][lane]);
        }
        float expected = product(dot[1] - dot[0], weight) + dot[0];
        assert(std::bit_cast<uint32_t>(expected) == std::bit_cast<uint32_t>(result[3*k+c]));
      }
      v[stride/4-2] = 0x7c00;
      assert(!RestMesh::bake(reinterpret_cast<uint8_t*>(v), stride, reinterpret_cast<uint8_t*>(m),
                             2, reinterpret_cast<uint8_t*>(result), bounds));
    }
  }
}

static void lifetime() {
  auto cache = std::make_unique<RestMesh>();
  auto& pose = cache->history(100);
  uint8_t raw[48]{}, upload[GeometryVertex::paletteUploadBytes]{};
  raw[0] = raw[20] = raw[40] = 0x3f;
  raw[1] = raw[21] = raw[41] = 0x80;
  constexpr RestMesh::Mesh key{0, 1, 513, 32};
  std::vector<uint8_t> stream(key.count * key.stride), output(RestMesh::bytes);
  for (unsigned frame = 0; frame <= 9; frame += 3) {
    assert(pose.update(frame, 100, raw, 1, upload) == (frame != 0));
    assert(pose.warm(frame) == (frame == 9));
    for (unsigned i = 0; i < 48; ++i) assert(upload[i] == raw[i^3]);
  }
  assert(!cache->prepare(9, 0, key, pose, stream.data(), output.data()));
  assert(!cache->prepare(9, 0, key, pose, stream.data(), output.data()));
  auto* ready = cache->prepare(10, 1, key, pose, stream.data(), output.data());
  assert(ready && ready->pins == 2 && ready->completed == 513);
  const auto revision = pose.revision;
  assert(revision && ready->verified == &pose && ready->revision == revision);
  assert(pose.update(10, 100, raw, 1, nullptr) && pose.revision == revision);
  auto key2 = key;
  ++key2.generation;
  assert(!cache->find(key2, pose));
  assert(cache->prepare(11, 2, key, pose, stream.data(), output.data()) == ready && ready->pins == 6);
  cache->retire(2);
  assert(ready->pins == 2);
  raw[15] ^= 1;
  assert(!pose.update(12, 100, raw, 1, upload) && !pose.warm(12) && !cache->find(key, pose));
  assert(pose.revision != revision && ready->revision == revision);
  assert(!cache->prepare(12, 0, key, pose, stream.data(), output.data()));
  for (unsigned i = 12; i < 20; ++i) pose.update(12, 100, raw, 1, upload);
  assert(!pose.warm(12));
  cache->retire(1);
  assert(ready->pins == 0);
}

// Mission 01, frame 4410. A single final pose supplies 15,15,14,15,14
// bones. Other rotating addresses collided at two old direct-map slots.
static void multipart() {
  constexpr uint32_t ring[][3] = {
    {0x1c870000,0x1c930000,0x1c9f0000}, {0x1c8702d0,0x1c9302d0,0x1c9f02d0},
    {0x1c8705a0,0x1c9305a0,0x1c9f05a0}, {0x1c870870,0x1c930870,0x1c9f0870}};
  constexpr RestMesh::Mesh pieces[] = {{0,0,14209,28,15}, {0,0,1930,32,15},
      {0,0,3041,48,14}, {0,0,2027,44,15}, {0,0,11,32,14}};
  auto cache = std::make_unique<RestMesh>();
  std::vector<uint8_t> stream(14209 * 28), output(RestMesh::bytes);
  uint8_t raw[15*48]{}, upload[GeometryVertex::paletteUploadBytes]{};
  unsigned hits = 0;
  for (unsigned f = 0; f < 124; ++f) {
    const unsigned slot = f % 3;
    cache->retire(slot);
    for (unsigned model = 0; model < 4; ++model) {
      const auto address = ring[model][slot];
      raw[3] = model + 1;
      auto& pose = cache->history(address);
      assert(pose.update(f, address, raw, 15, upload) == (f >= 3));
      assert(pose.warm(f) == (f >= 9));
      if (f >= 70) for (auto part : pieces) {
        if (part.priority() == 2) continue;
        auto* e = cache->find(part, pose);
        assert(e && e->ready() && e->joints == part.required);
        ++hits;
      }
    }
    for (unsigned priority = 0; priority < 3; ++priority) {
      for (unsigned model = 0; model < 4; ++model) {
        auto* pose = cache->lookup(ring[model][slot]);
        assert(pose);
        for (auto part : pieces) if (part.priority() == priority)
          cache->prepare(f, slot, part, *pose, stream.data(), output.data());
      }
    }
    if (f == 9) {
      auto& pose = cache->history(ring[0][slot]);
      assert(!cache->find(pieces[0], pose));
      assert(cache->find(pieces[1], pose)->completed == RestMesh::perFrame);
    }
    assert(cache->left <= RestMesh::perFrame);
  }
  assert(hits == 54 * 4 * 4);
  auto& pose = cache->history(ring[3][0]);
  raw[14*48+5] ^= 1;
  assert(!pose.update(126, ring[3][0], raw, 15, upload) && !pose.warm(126));
  assert(!cache->find(pieces[1], pose) && cache->find(pieces[2], pose));
  assert(pose.update(129, ring[3][0], raw, 14, upload));
  assert(!pose.update(132, ring[3][0], raw, 15, upload));
  // A ninth address in a full set must miss, never alias an old pose.
  for (uint32_t key = 1, n = 0; n < RestMesh::ways + 1; ++key) {
    if (cache->bucket(key) != 0) continue;
    auto& entry = cache->history(key);
    assert(!entry.update(136 + n++, key, raw, 15, upload));
    assert(cache->lookup(key) == &entry && entry.address == key);
  }
  assert(!cache->lookup(1));
}

static void clipping() {
  std::mt19937 random(14);
  StaticBounds::Projection projection;
  auto real = [&] { return float(int(random() % 2001) - 1000) / 100.f; };
  unsigned hits = 0;
  for (unsigned n = 0; n < 20000; ++n) {
    RestMesh::Bounds b;
    float matrix[16], vertices[12][3];
    for (auto& x : matrix) x = real();
    const float ndc[] = {n&1 ? 1.f : -1.f, n&2 ? 1.f : -1.f, .002f, -.002f};
    const float base[] = {real(), real(), real()};
    for (auto& v : vertices) {
      for (unsigned k = 0; k < 3; ++k) v[k] = base[k] + real() / 20.f;
      b.extend(v);
    }
    const auto* columns = reinterpret_cast<const uint32_t*>(matrix);
    const bool outside = b.outside(columns, ndc);
    assert(outside == b.scalarOutside(columns, ndc));
    assert(outside == projection.outside(b, columns, ndc));
    assert(outside == projection.outside(b, columns, ndc));
    if (outside) {
      assert(b.check(reinterpret_cast<uint8_t*>(vertices), 12, 12, false,
                     reinterpret_cast<uint8_t*>(matrix), ndc));
      ++hits;
    }
  }
  assert(hits > 1000);
  // The two signs share the same margin. Sweep both sides of the
  // threshold and compare the original four independent plane tests.
  for (unsigned axis = 0; axis < 2; ++axis) {
    for (float sign : {-1.f, 1.f}) {
      for (int delta = -2048; delta <= 2048; ++delta) {
        RestMesh::Bounds point;
        const float x = sign * (1.010046f + delta * 0x1p-23f);
        const float p[] = {axis ? 0.f : x, axis ? x : 0.f, 0.f};
        point.extend(p);
        float matrix[16]{}, ndc[4]{1, 1};
        matrix[0] = matrix[5] = matrix[10] = matrix[15] = 1.f;
        const auto same = [&] {
          const auto* m = reinterpret_cast<const uint32_t*>(matrix);
          assert(point.outside(m, ndc) == point.scalarOutside(m, ndc));
          assert(projection.outside(point, m, ndc) == point.scalarOutside(m, ndc));
        };
        same();
        // A disabled axis is skipped. An invalid enabled column stops
        // testing only if the earlier axis did not already reject.
        matrix[1 - axis] = std::numeric_limits<float>::quiet_NaN();
        same();
        ndc[1 - axis] = 0.f;
        same();
        matrix[3] = std::numeric_limits<float>::infinity();
        same();
      }
    }
  }
  StaticBounds cache;
  uint32_t v[5] = {0x4040, 0, 0};
  auto valid = [](uint32_t, uint32_t, uint64_t stamp) { return stamp != 1; };
  auto read = [&](uint32_t, uint32_t) { return reinterpret_cast<uint8_t*>(v); };
  auto* b = cache.lookup(1, 4096, 20, 20, 1, valid, read);
  float identity[16]{}, ndc[4]{1, 1};
  identity[0] = identity[5] = identity[10] = identity[15] = 1.f;
  assert(b && b->bounds.outside(reinterpret_cast<uint32_t*>(identity), ndc));
  v[0] = 0x803f;
  b = cache.lookup(2, 4096, 20, 20, 2, valid, read);
  assert(b && !b->bounds.outside(reinterpret_cast<uint32_t*>(identity), ndc));
}

static void displacedBounds() {
  using S = StaticBounds;
  auto cache = std::make_unique<S>();
  const uint32_t a = 0x10000, c = 0x1000000, filler = 0x2000000;
  uint32_t b = 0x20000;
  while (S::index(b) != S::index(a)) b += 4;
  assert(S::index(a) != S::index(c) && S::index(a) != S::index(filler));
  constexpr unsigned stride = 28;
  std::vector<uint8_t> raw(4096 * stride);
  for (unsigned i = 0; i < 4096; ++i) {
    raw[i*stride] = 0x40;
    raw[i*stride+1] = 0x40;
    raw[i*stride+15] = 1;
  }
  unsigned reads = 0;
  uint64_t changed = 0;
  auto valid = [&](uint32_t address, uint32_t, uint64_t stamp) { return address != c || stamp >= changed; };
  auto read = [&](uint32_t, uint32_t bytes) { assert(bytes <= raw.size()); ++reads; return raw.data(); };
  auto get = [&](unsigned frame, unsigned address, unsigned count) {
    return cache->lookup(frame, address, count * stride, stride, frame, valid, read);
  };
  for (bool edit : {false, true}) {
    cache->clear();
    reads = changed = 0;
    raw[0] = 0x40;
    raw[24] = 0;
    assert(get(1, a, 2048) && get(1, b, 2048));
    assert(!get(1, c, 3884) && reads == 2);
    assert(get(2, a, 2048));
    assert(!get(2, c, 3884) && cache->pending.count == 2048 && reads == 3);
    assert(!get(2, c, 3884) && reads == 3);
    if (edit) {
      raw[0] = 0xc0;
      raw[24] = 1;
      changed = 3;
    }
    assert(get(3, b, 2048));
    auto* mesh = get(3, c, 3884);
    if (edit) {
      assert(!mesh && cache->pending.count == 2048);
      assert(get(4, a, 2048));
      mesh = get(4, c, 3884);
    }
    assert(mesh && mesh->bounds.lo[0] == (edit ? -3.f : 3.f));
    assert(mesh->sameUV == !edit && mesh->regularNormals && !cache->pending.count);
    const auto version = mesh->version;
    assert(get(5, filler, 4096));
    const auto before = reads;
    mesh = get(5, c, 3884);
    assert(mesh && mesh->version == version && reads == before);
    changed = 6;
    assert(get(6, filler + 0x40000, 4096));
    assert(!get(6, c, 3884) && reads == before + 1);
    mesh = get(7, c, 3884);
    assert(mesh && mesh->version != version && reads == before + 2);
  }
}

static void staticBoundsScan() {
  using S = ng2::nx::StaticBounds;
  using V = ng2::nx::BoundedView;
  std::mt19937 rng(0x171);
  constexpr uint32_t edge[] = {0, 0x80000000u, 1, V::minMagnitude-1, V::minMagnitude,
      V::maxMagnitude, V::maxMagnitude+1, 0x7f800000u, 0x7f800001u, 0x7fc00000u};
  for (unsigned stride : {12u, 13u, 14u, 15u, 16u, 20u, 24u, 28u, 32u}) {
    for (unsigned n = 0; n < 4096; ++n) {
      const auto count = n % 32;
      std::vector<uint8_t> data(stride * count + (n % 4));
      S::Scan scan;
      ng2::nx::RestMesh::Bounds ref, actual;
      bool valid = true, regular = true, normals = stride == 28;
      for (unsigned i = 0; i < count; ++i) {
        auto* p = data.data() + n % 4 + stride*i;
        float point[3];
        for (unsigned j = 0; j < 3; ++j) {
          uint32_t bits = n < 64 ? ((i ^ j ^ n) << 31) : rng() % (V::maxMagnitude+1);
          if (n >= 64 && i+1 == count && j == n%3) bits = edge[(n/3)%std::size(edge)];
          bits ^= (rng() & 1u) << 31;
          const uint32_t be = __builtin_bswap32(bits);
          std::memcpy(p+j*4, &be, 4);
          point[j] = std::bit_cast<float>(bits);
          valid &= (bits & 0x7fffffffu) <= V::maxMagnitude;
        }
        ref.extend(point);
        regular &= V::regularPosition(point);
        if (stride == 28) {
          const uint32_t word = n & 1 ? rng() : 0;
          std::memcpy(p+12, &word, 4);
          normals &= S::regularNormal(p);
        }
        scan.add(p, stride);
      }
      bool pos = true, packed = stride == 28;
      assert(scan.finish(actual, pos, packed) == valid);
      if (valid) {
        assert(!std::memcmp(actual.lo, ref.lo, sizeof(ref.lo)));
        assert(!std::memcmp(actual.hi, ref.hi, sizeof(ref.hi)));
        assert(pos == regular && packed == normals);
      }
    }
  }
}

static void sharedUVs() {
  using S = StaticBounds;
  using C = StripBlocks;
  constexpr unsigned stride = 28, count = 1026;
  std::vector<uint8_t> raw(count*stride), indices(2*count);
  auto* vertex = raw.data();
  for (unsigned i = 0; i < 65536; ++i) {
    for (unsigned pos : {16u,18u}) {
      vertex[pos] = vertex[pos+8] = i >> 8;
      vertex[pos+1] = vertex[pos+9] = i;
      assert(S::sharedUV(vertex) == ((i & 0x7fffu) < 0x7c00 && i != 0x8000));
      vertex[pos+9] ^= 1;
      assert(!S::sharedUV(vertex));
      vertex[pos] = vertex[pos+8] = vertex[pos+1] = vertex[pos+9] = 0;
    }
  }
  for (unsigned i = 0; i < count; ++i) {
    indices[2*i] = i >> 8;
    indices[2*i+1] = i;
  }
  S stream;
  bool same = false, regular = false, normals = true;
  unsigned stamp = 1;
  auto valid = [&](unsigned, unsigned, uint64_t old){ return old == stamp; };
  auto read = [&](unsigned, unsigned){ return raw.data(); };
  auto lookup = [&] {
    const auto* e = stream.lookup(stamp, 128, raw.size(), stride, stamp, valid, read);
    same = e && e->sameUV;
    regular = e && e->regularPositions;
    normals = e && e->regularNormals;
    return e;
  };
  assert(lookup() && same && regular);
  assert(!normals);
  same = regular = false;
  assert(lookup() && same && regular);
  raw.back() = 1;
  ++stamp;
  assert(lookup() && !same);
  auto blocks = std::make_unique<C>();
  C::Key key{1, 0, 128, uint32_t(raw.size()), stride, 0, count};
  uint32_t matrix[16]{};
  matrix[0] = matrix[5] = matrix[10] = matrix[15] = 0x3f800000;
  float ndc[4]{1,-1,0,0};
  auto select = [&](unsigned frame) {
    C::LightSource info;
    const C::Box* complete = nullptr;
    blocks->select(frame, key, indices.data(), stamp, valid, read, matrix, ndc, &complete, &info);
    assert(bool(complete) == bool(info.blocks));
    return info.blocks;
  };
  assert(!select(1) && !select(2)->sameUV);
  raw.back() = 0;
  ++stamp;
  assert(!select(3) && select(4)->sameUV);
  // Reuse a complete bound under a new projection, even if no tests
  // remain. Reusing an old visibility result would reject this draw.
  auto exhausted = [&](unsigned frame, unsigned budget) {
    blocks->frame = frame;
    blocks->testLeft = 0;
    blocks->buildLeft = budget;
    return select(frame);
  };
  matrix[12] = 0x40a00000u;
  assert(exhausted(4, 0)->sameUV && !blocks->testLeft);
  matrix[12] = 0;
  ++stamp;
  assert(!exhausted(4, 0));
  // Only a complete, clean generation can feed the next draw.
  assert(!exhausted(5, 1) && !blocks->buildLeft);
  assert(!exhausted(6, C::buildBudget));
  assert(exhausted(6, 0)->regularPositions && !blocks->testLeft);
  // A mismatching UV in the last valid triangle must invalidate the
  // previous answer even if no other attribute or index has changed.
  ++stamp;
  raw[128 * stride + 16] = 1;
  assert(!select(7) && !select(8)->sameUV);
  raw[128 * stride + 16] = 0;
  unsigned frame = 8;
  auto normal = [&](unsigned i, uint32_t n) {
    const auto word = __builtin_bswap32(n);
    std::memcpy(raw.data() + i * stride + 12, &word, 4);
  };
  // Sweep all codes in each signed lane, with and without a
  // separate nonzero component. Use an independent signed oracle.
  for (unsigned j = 0; j < 3; ++j) {
    const int range = j == 2 ? 512 : 1024;
    for (int k = -range; k < range; ++k)
      for (uint32_t other : {0u, 1u << (j ? 0 : 11)}) {
        const auto word = (uint32_t(k) & (2u*range - 1)) << (j*11);
        normal(0, word | other);
        assert(S::regularNormal(vertex) == (k != -range && (k || other)));
      }
  }
  for (unsigned i = 0; i < count; ++i) normal(i, 0x3ffu);
  for (uint32_t code : {1u, 0u, 7u, 0x400u, 0x7ffu, 0x200000u, 0x3ff800u, 0x80000000u, 0xffffffffu}) {
    normal(count-1, code);
    ++stamp;
    const bool expected = code && code != 0x400u && code != 0x200000u && code != 0x80000000u;
    assert(lookup() && same && regular && normals == expected);
    assert(!select(++frame));
    const auto* result = select(++frame);
    assert(result && result->sameUV && result->regularNormals == expected);
  }
  for (auto bits : {1u, 0x277fffffu, 0x27800000u, 0x80000000u, 0xa77fffffu, 0xa7800000u, 0u}) {
    const auto x = __builtin_bswap32(bits);
    std::memcpy(raw.data() + (count-1)*stride + 8, &x, 4);
    ++stamp;
    const auto a = bits & 0x7fffffffu;
    const bool expected = !a || a >= 0x27800000u;
    assert(lookup() && same && regular == expected);
    assert(!select(++frame));
    assert(select(++frame)->regularPositions == expected);
  }
  raw[0] = 0x7f;
  raw[1] = 0x80;
  ++stamp;
  assert(!lookup() && !same && !regular);
  assert(!select(++frame) && !select(++frame));
}

static void rigidStream() {
  SkinStream cache;
  constexpr unsigned bytes = 1024 * 32;
  std::vector<uint8_t> raw(bytes), packed(SkinStream::capacity);
  std::mt19937 rng(422);
  for (auto& v : raw) v = uint8_t(rng());
  uint64_t stamp = 1;
  unsigned reads = 0;
  auto valid = [&](uint32_t, uint32_t, uint64_t version) { return version == stamp; };
  auto read = [&](uint32_t, uint32_t) { ++reads; return raw.data(); };
  auto get = [&](unsigned slot, bool rigid, bool match) {
    bool reused;
    unsigned joints;
    auto off = cache.lookup(slot, 4096, bytes, 32, stamp, valid, read, packed.data(), reused, joints, rigid);
    assert(off != SkinStream::miss && reused == match && (joints == 0) == rigid);
    for (unsigned i = 0; i < bytes; ++i) {
      const auto word = (i % 32) / 4;
      const auto flip = rigid ? (word < 4 || word == 7 ? 3 : 1) : SkinStream::flip(word,32);
      assert(packed[off+i] == raw[i^flip]);
    }
    return off;
  };
  const auto a = get(0,false,false), b = get(0,true,false);
  assert(a != b);
  assert(get(1,false,true) == a && get(1,true,true) == b);
  const auto previous = packed[b+3];
  raw[0] ^= 0x80;
  ++stamp;
  auto c = get(2,true,false);
  assert(c != b && packed[b+3] == previous);
  assert(get(2,false,false) != a && reads == 4);
  assert(cache.pool[b / SkinStream::pageSize].slots == 7);

  // One address with four distinct extents fills the whole bucket. The
  // fifth must leave the most recent stream pinned and discoverable.
  SkinStream mixed;
  auto bind = [&](unsigned slot, unsigned extent, bool expected) {
    bool reused;
    unsigned joints;
    const auto offset = mixed.lookup(slot, 4096, extent, 32, stamp, valid, read,
                                     packed.data(), reused, joints);
    assert(offset != SkinStream::miss && reused == expected);
    return offset;
  };
  const auto first = bind(0,32,false);
  for (unsigned size = 64; size <= 128; size += 32) bind(0,size,false);
  assert(bind(1,32,true) == first);
  bind(1,160,false);
  assert(bind(2,32,true) == first);
  const auto page = first / SkinStream::pageSize;
  assert(mixed.pool[page].slots == 7);
  for (unsigned slot = 0; slot < 3; ++slot) mixed.retire(slot);
  ++mixed.pool[page].generation;
  assert(bind(1,32,false) != first);
  ++stamp;
  bind(2,32,false);
}

static void rigidPiece() {
  constexpr uint64_t vs = 0xd7a4920fb48702d3ull, ps = 0x5e3a666b748e4ab2ull;
  static_assert(StaticBounds::rigid(vs, ps, 0x1ea));
  static_assert(StaticBounds::depth(0xff6d3e3af64eac74ull,1,20));
  static_assert(StaticBounds::depth(0xc3a4716784f3be88ull,1,32));
  static_assert(!StaticBounds::depth(0xff6d3e3af64eac74ull,1,32));
  static_assert(!StaticBounds::depth(0xc3a4716784f3be88ull,ps,32));
  constexpr auto slice = StaticBounds::region(0x1000, 160000, 32, 904, 4095);
  static_assert(slice.address == 0x1000 + 904 * 32 && slice.size == 4096*32);
  static_assert(!StaticBounds::region(0x1000, 160000, 32, 905, 4095).size);
  static_assert(!StaticBounds::region(0x1000, 160000, 32, 0, 4096).size);
  static_assert(!StaticBounds::region(0x1000, 20, 20, 0xffffffff, 0).size);
  constexpr auto tail = StaticBounds::region(0x1000,160000,32,3,4996,4900);
  static_assert(tail.address == 0x1000 + 4903*32 && tail.size == 97*32);
  static_assert(!StaticBounds::region(0x1000,160000,32,3,4997,4900).size);
  static_assert(!StaticBounds::region(0x1000,160000,32,3,4900,4901).size);
  static_assert(!StaticBounds::region(0x1ffffff0, 32, 32, 0, 0).size);
  static_assert(!StaticBounds::rigid(vs, ps, 0xea));
  static_assert(!StaticBounds::rigid(vs, ps ^ 1, 0x1ea));
  auto cache = std::make_unique<StaticBounds>();
  uint32_t vertex[8] = {0x4040};  // guest X = 3
  uint32_t regs[25*4]{};
  for (unsigned i : {0,5,10,15}) regs[i] = regs[84+i] = 0x3f800000u;
  float ndc[4]{1, -1};
  unsigned reads = 0;
  uint64_t changed = 1;
  auto valid = [&](uint32_t, uint32_t, uint64_t stamp) { return stamp >= changed; };
  auto read = [&](uint32_t, uint32_t) { ++reads; return reinterpret_cast<uint8_t*>(vertex); };
  auto check = [&](unsigned frame, bool clipped, bool same) {
    const auto* mesh = cache->lookup(frame, 4096, 32, 32, frame, valid, read);
    assert(mesh);
    bool still = false;
    assert(cache->rigidOutside(*mesh, regs, ndc, frame, still) == clipped && still == same);
  };
  check(1, true, false);
  check(2, true, true);
  // Camera moves without a change to the mesh or its world matrix.
  regs[84+12] = std::bit_cast<uint32_t>(-2.f);
  check(3, false, true);
  ndc[2] = .125f;
  check(4, true, true);
  regs[12] = 0x3f800000u;
  check(5, true, false);
  // Two pieces may share a stream, but not their placements.
  regs[12] = 0x40000000u;
  check(6, true, false);
  regs[12] = 0x3f800000u;
  check(7, true, true);
  check(11, true, true);
  check(18, true, false);
  assert(reads == 1);
  changed = 19;
  vertex[0] = 0x0040;  // same address, guest X now 2
  check(19, false, false);
  assert(reads == 2);
}

static void parts() {
  std::mt19937 rand(540);
  unsigned reduced = 0;
  for (unsigned stride : {28u,32u,36u,44u,48u}) {
    std::vector<uint8_t> mesh(256*stride);
    for (unsigned i = 0; i < 256; ++i) {
      auto* v = mesh.data() + i*stride;
      v[15] = i/32;
      v[stride-6] = (i%3 == 0 ? 0x3b : i%3 == 1 ? 0x35 : 0);
      v[stride-5] = (i%3 == 0 ? 0xff : 0);
      if ((i & 31) == 0) {  // X=1, never discard
        v[stride-6] = 0x3c;
        v[stride-5] = 0;
      }
    }
    std::vector<uint8_t> packed(mesh.size());
    SkinStream::pack(packed.data(), mesh.data(), mesh.size(), stride);
    for (unsigned trial = 0; trial < 2048; ++trial) {
      CutStrip::Key k{0,0,0,0,0,stride,3+unsigned(rand()%509),{}};
      const auto joint = rand()%8;
      k.ids[0] = std::bit_cast<uint32_t>(float(joint) + .1f);
      k.ids[1] = k.ids[2] = k.ids[3] = 0x477fff1a;
      uint8_t raw[1024]{};
      uint16_t out[512]{};
      for (unsigned i = 0; i < k.count; ++i) {
        auto index = rand()%256;
        if (i % 19 < trial % 18) index = joint*32 + (rand()%31) + 1;
        if (rand()%37 == 0) index = 65535;
        raw[2*i] = index >> 8;
        raw[2*i+1] = index;
      }
      const auto n = CutStrip::filter(k, raw, mesh.data(), out);
      CutStrip::Entry range{k,0,n};
      auto at = [&](unsigned i) { return n == k.count ? CutStrip::load(raw,i) : unsigned(out[i]); };
      range.describe(mesh.data(), at);
      unsigned run = 0;
      for (unsigned i = 0; i < n; ++i) {
        if (at(i) == CutStrip::restart) { run = 0; continue; }
        assert(range.first <= at(i) && at(i) <= range.last);
        if (++run < 3 || !range.unaffected) continue;
        if (at(i) == at(i-1) || at(i) == at(i-2) || at(i-1) == at(i-2)) continue;
        // Independent check using the uploaded source of TEXCOORD6.y.
        int side = 0;
        for (unsigned p = i - 2; p <= i; ++p) {
          const int id = packed[at(p)*stride+15];
          const int distance = id - int(joint);
          assert(std::abs(distance) >= 1 && side * distance >= 0);
          side = distance;
        }
      }
      if (n != k.count) {
        ++reduced;
        assert(CutStrip::verify(k, raw, packed.data(), reinterpret_cast<uint8_t*>(out), n));
      }
    }
  }
  assert(reduced > 4096);
  // The source and a derived strip share the page fence.
  IndexCache cache;
  auto offset = cache.reserve(0, IndexCache::maxBytes);
  for (unsigned i = 1; i < 4; ++i) assert(cache.reserve(0, IndexCache::maxBytes) != IndexCache::miss);
  assert(!offset && cache.pin(1, offset, 0));
  cache.retire(0);
  while (cache.reserve(2, IndexCache::maxBytes) != IndexCache::miss) {}
  assert(cache.pin(1, offset, 0));
  cache.retire(1);
  assert(cache.reserve(2, IndexCache::maxBytes) == 0 && !cache.pin(0, offset, 0));
}

static void cutRanges() {
  uint8_t mesh[16*32]{};
  for (unsigned i = 0; i < 16; ++i) mesh[32*i+15] = i;
  auto check = [&](std::initializer_list<unsigned> indices, float cut, bool ok) {
    CutStrip::Entry e{};
    e.key.stride = 32;
    e.count = indices.size();
    std::fill_n(e.key.ids,4,0x477fff1a);
    e.key.ids[2] = std::bit_cast<uint32_t>(cut);
    e.describe(mesh,[&](unsigned i){return indices.begin()[i];});
    assert(e.unaffected == ok);
    assert(e.first == 2 && e.last == 12);
  };
  check({2,3,4,65535,10,11,12},7.1f,true);
  check({2,3,4,10,11,12},7.1f,false);
  check({2,3,4,65535,10,11,12},5.1f,true);
  check({2,3,4,4,10,10,11,12},7.1f,true);
  check({2,3,4,4,10,11,12},7.1f,false);
  check({2,3,4,4,10,10,11,12},4.1f,false);
  check({2,3,4,65535,10,11,12},10.1f,false);
  check({2,3,4,65535,10,11,12},NAN,false);
  check({2,3,4,65535,10,11,12},7.9f,false);
}

static void cutCache() {
  auto pool = std::make_unique<IndexCache>();
  auto cache = std::make_unique<CutStrip>();
  std::vector<uint8_t> shadow(IndexCache::capacity), upload(IndexCache::capacity);
  constexpr unsigned count = 32, stride = 32;
  uint8_t mesh[(count+1)*stride]{}, raw[count*2]{};
  for (unsigned i = 0; i < count; ++i) {
    raw[i*2+1] = i;
    mesh[i*stride+15] = i < 16 ? 3 : 4;
  }
  auto store = [&] {
    return pool->store(0, 4096, raw, sizeof(raw), shadow.data(), upload.data(), true);
  };
  const auto src = store();
  assert(src.offset == 0 && !src.reused && store().reused);
  CutStrip::Key key{pool->generation(src.offset), src.offset, 0, 1, 0, stride, count,
                    {std::bit_cast<uint32_t>(3.1f)}};
  unsigned scans = 0;
  auto lookup = [&](bool expectedHit, unsigned length) {
    bool hit;
    const auto before = scans;
    auto* e = cache->lookup(1, 0, key, *pool, shadow.data(), upload.data(),
                            [&] { ++scans; return mesh; }, hit);
    assert(e && hit == expectedHit && e->count == length);
    assert(scans == before + !expectedHit);
    if (length < count) assert(e->offset != key.index);
  };
  // The mixed edge includes the last two vertices of the removed part.
  lookup(false, 18);
  lookup(true, 18);
  key.ids[0] = std::bit_cast<uint32_t>(7.1f);
  lookup(false, count);
  lookup(true, count);
  key.ids[0] = std::bit_cast<uint32_t>(3.1f);
  lookup(true, 18);
  ++key.skinGeneration;
  mesh[15] = 4;
  lookup(false, 22);
  key.base = 1;
  lookup(false, 20);
  raw[1] = 4;
  assert(store().offset == IndexCache::miss);
  key.index = store().offset;
  assert(key.index != src.offset && key.index != IndexCache::miss);
  key.indexGeneration = pool->generation(key.index);
  lookup(false, 20);
}

static void quads() {
  EffectQuad cache;
  const uint32_t v[]{0x003800b8,0,0x00b800b8,0,0x00b80038,0,0x00380038,0};
  assert(EffectQuad::unit(reinterpret_cast<const uint8_t*>(v)));
  uint32_t quad[]{v[0],0,v[2],0x003c0000,v[4],0x003c003c,v[6],0x3c};
  assert(AlphaRim::mapped(reinterpret_cast<const uint8_t*>(quad)));
  for (unsigned i : {1,3,5,7}) {
    for (unsigned bit = 0; bit < 32; ++bit) {
      quad[i] ^= 1u << bit;
      assert(!AlphaRim::mapped(reinterpret_cast<const uint8_t*>(quad)));
      quad[i] ^= 1u << bit;
    }
  }
  for (unsigned u : {0,1,253,255}) for (unsigned v : {0,1,254,255})
    for (unsigned k = 0; k < 8; ++k) {
      const auto w = (0x249249249249ULL*k << 16) | (v << 8) | u;
      if (AlphaRim::transparent(w, true))
        assert((k == 0 && !u) || (k == 1 && !v) || (u <= v && k == 6) || (!u && !v && k < 7));
    }
  for (unsigned width : {32,64,128}) {
    unsigned n = width/4;
    uint8_t blocks[128*128]{};
    assert(AlphaRim::scan(blocks,width,width,true,2) == AlphaRim::base);
    for (unsigned i = 0; i < n*n; ++i) {
      blocks[i*16] = 255;
      const bool interior = i%n >= n/8 && i%n < n-n/8 && i/n >= n/8 && i/n < n-n/8;
      for (bool bc : {false,true})
        assert(AlphaRim::scan(blocks,width,width,bc,1) == (interior ? AlphaRim::single : AlphaRim::none));
      blocks[i*16] = 0;
    }
  }
  ParticleRows data{};
  std::mt19937 gen(9806);
  {
    const float sndc[] = {1,1,0,0};
    float rows[3][4] = {{1,0,0,0},{0,1,0,0},{1.48f,0,0,1}};
    bool rim;
    auto test = [&] { return EffectQuad::outside(reinterpret_cast<const uint32_t*>(rows),sndc,2,&rim); };
    assert(!test() && rim);
    rows[2][0] = 1.43f;
    assert(!test() && !rim);
    rows[2][0] = 1.55f;
    assert(test());
  }
  float ndc[]{1,-1,1.f/960,1.f/540};
  unsigned hits = 0;
  for (unsigned trial = 0; trial < 20000; ++trial) {
    float m[4][4]{};
    for (unsigned i : {0,1,3})
      for (auto& lane : m[i]) lane = (int(gen()%4096)-2048) / 256.f;
    std::memcpy(data.rows + 12, m, 32);
    std::memcpy(data.rows + 20, m[3], 16);
    bool rim;
    const bool full = EffectQuad::outside(data.rows + 12, ndc, 2, &rim);
    if (rim && !full) {
      const float p[][3] = {{-.4375f,-.4375f,0},{-.4375f,.4375f,0},{.4375f,.4375f,0},{.4375f,-.4375f,0}};
      assert(RestMesh::Bounds::check(reinterpret_cast<const uint8_t*>(p),12,4,false,
                                    reinterpret_cast<const uint8_t*>(m),ndc));
    }
    const bool clipped = EffectQuad::outside(data.rows + 12, ndc);
    assert(clipped == full);
    assert(cache.repeat(data) == (trial != 0));
    if (clipped) {
      const float p[][3] = {{-.5f,-.5f,0},{-.5f,.5f,0},{.5f,.5f,0},{.5f,-.5f,0}};
      assert(RestMesh::Bounds::check(reinterpret_cast<const uint8_t*>(p),12,4,false,
                                    reinterpret_cast<const uint8_t*>(m),ndc));
      ++hits;
    }
    data.rows[27] = 0x3e800000u;
    assert(cache.repeat(data));
    uint8_t upload[4096]{};
    data.store(upload, 1, true);
    assert(upload[(ParticleRows::base + 7 + 6)*16 + 15] == 0xbe && data.rows[27] == 0x3e800000u);
  }
  assert(hits > 1000);
}

static void actorLifetimes() {
  RestActors a;
  RestActors::History history;
  constexpr unsigned slot = 3;
  constexpr uint32_t actor = 0x8565B4F0u + slot * 0x5B10u;
  unsigned hp = 20, part = 0;
  auto capture = [&](uint64_t frame) {
    a.capture([&](uint32_t va) -> unsigned {
      assert(va >= 0x8565B4F0u + 0x5b10u);
      if (va == actor + 0x591C) return 45;
      if (va == actor + 0x591E) return hp;
      if (va == actor + 0x5932) return part;
      return 0;
    }, [&](uint32_t va) {
      assert(va >= actor+0x270 && va <= actor+0x278);
      return std::bit_cast<uint32_t>(va == actor + 0x270 ? 2.f : 0.f);
    });
    history.update(a, frame);
  };
  float root[12]{};
  root[3] = 2.f;
  auto match = [&] { return history.match(reinterpret_cast<uint8_t*>(root)); };
  capture(1); assert(!a.mask);
  hp = 0; part = 1;
  capture(2); assert(!a.mask);
  part = 65535;
  capture(3); assert(a.mask == 1u << slot && !match());
  capture(4); assert(match() == slot);
  root[3] = 2.2f;
  assert(!match());
  root[3] = 2.f;
  a.mask |= 2; a.at[1] = a.at[slot];
  history.update(a, 5); assert(!match());
  assert(history.classify(reinterpret_cast<uint8_t*>(root)).crowded);
  hp = 10;
  capture(6); assert(!match());
  hp = 0;
  capture(7); assert(!match());
  capture(8); assert(match() == slot);
  capture(10); assert(!match());
  RestMesh::Pose pose{};
  uint8_t bytes[96]{};
  assert(!pose.update(0, 32, bytes, 2, nullptr));
  pose.linked = true;
  assert(pose.update(1, 32, bytes, 2, nullptr) && pose.linked);
  assert(pose.update(2, 32, bytes, 1, nullptr) && !pose.linked);
  pose.linked = true;
  bytes[3] = 3;
  assert(!pose.update(3, 32, bytes, 1, nullptr) && !pose.linked);
  pose.linked = true;
  assert(pose.update(10, 32, bytes, 1, nullptr) && !pose.linked);
  pose.linked = true;
  assert(!pose.update(11, 64, bytes, 1, nullptr) && !pose.linked);
}

static void pageSpans() {
  using R = RestMesh;
  auto cache = std::make_unique<R>();
  constexpr R::Mesh big{0,1,9000,48,1};
  assert(big.fits() && big.size() > 192*1024 && big.pageCount() == 80);
  auto invalid = big; invalid.count = SkinStream::pageSize/big.stride + 1;
  assert(!invalid.fits());
  std::vector<uint8_t> stream(big.count * big.stride), output(R::bytes);
  uint8_t raw[48]{};
  raw[0] = raw[20] = raw[40] = 0x3f;
  raw[1] = raw[21] = raw[41] = 0x80;
  for (unsigned i = 0; i < 4000; ++i) {
    const float x = 3.f;
    std::memcpy(stream.data() + i * big.stride, &x, 4);
  }
  auto& pose = cache->history(32);
  R::Entry* visible = nullptr;
  for (unsigned i = 0; i < 21; ++i) {
    assert(pose.update(i,32,raw,1,nullptr) == (i != 0));
    visible = cache->prepare(i,0,big,pose,stream.data(),output.data());
    assert(bool(visible) == (i == 20));
  }
  assert(visible->ready() && visible->offset == 0 && visible->pins == 1);
  assert(!visible->associate(20, false));
  assert(visible->associate(20, true) && visible->associate(21, false));
  assert(!visible->associate(27, false));
  auto part = visible->range(50,500);
  assert(part.lo[0] == 3 && visible->range(3000,5100).lo[0] == 0);
  auto key = big;
  ++key.generation;
  assert(!cache->find(key,pose));
  uint32_t view[16]{};
  for (auto i : {0,5,10,15}) view[i] = 0x3f800000u;
  float ndc[4] = {1,1,0,0};
  pose.model.include(part);
  assert(pose.model.outside(part,view,ndc));
  assert(!pose.model.outside(visible->bounds,view,ndc));
  view[12] = std::bit_cast<uint32_t>(-3.f);
  assert(!pose.model.outside(part,view,ndc));
  view[12] = 0;
  pose.model.include(visible->bounds);
  assert(!pose.model.outside(part,view,ndc));
  assert(part.outside(view,ndc));
  // Fill all remaining spans with in-flight readers across all slots.
  for (unsigned i = 1; i < R::pages / big.pageCount(); ++i) {
    auto* e = cache->reserve(20, key);
    assert(e && e->offset == i * big.pageCount() * R::pageBytes);
    e->used = 20; e->joints = 1; e->pins = 1u << (i % 3);
    ++key.generation;
  }
  assert(!cache->reserve(40,key));
  cache->retire(1);
  assert(!cache->reserve(26,key));
  auto* freed = cache->reserve(27,key);
  assert(freed && freed->offset == big.pageCount() * R::pageBytes);
  assert(cache->find(big,pose) == visible && visible->ready() && visible->pins == 1);
  assert(cache->usedPages == std::count(cache->pageUsed.begin(),cache->pageUsed.end(),1));
}

static void independentCaster() {
  // Both passes share one live pose. Deliberately put the caster outside
  // the player camera and inside the light's view, then reverse the views.
  using R = RestMesh;
  auto cache = std::make_unique<R>();
  auto& pose = cache->history(64);
  uint8_t raw[48]{};
  raw[0] = raw[20] = raw[40] = 0x3f;
  raw[1] = raw[21] = raw[41] = 0x80;
  raw[12] = 0x40; raw[13] = 0x40;  // +3.0 in the guest root
  for (unsigned i = 0; i <= 3; ++i) pose.update(i,64,raw,1,nullptr);
  constexpr R::Mesh color{0,3,64,32,1}, caster{2048,3,64,28,1};
  std::vector<uint8_t> stream(4096), output(R::bytes);
  auto* main = cache->prepare(3,0,color,pose,stream.data(),output.data());
  auto* shadow = cache->prepare(3,0,caster,pose,stream.data(),output.data());
  assert(main && shadow && main != shadow && shadow->mesh.width() == 12);
  pose.model.include(main->bounds);
  pose.model.include(shadow->bounds);
  uint32_t camera[16]{}, light[16]{};
  for (unsigned i : {0,5,10,15}) camera[i] = light[i] = 0x3f800000u;
  light[12] = std::bit_cast<uint32_t>(-3.f);
  float ndc[] = {1,-1,0,0};
  auto rejected = [&](R::Entry* mesh, const uint32_t* projection) {
    const bool culled = pose.model.outside(mesh->bounds, projection, ndc);
    assert(culled == mesh->range(8,47).outside(projection, ndc));
    if (culled) assert(R::Bounds::check(output.data()+mesh->offset, mesh->mesh.width(),
        mesh->mesh.count, false, reinterpret_cast<const uint8_t*>(projection), ndc));
    return culled;
  };
  assert(rejected(main,camera) && !rejected(shadow,light));
  assert(!rejected(main,light) && rejected(shadow,camera));
  raw[12] = raw[13] = 0;
  assert(!pose.update(4,64,raw,1,nullptr));
  assert(!cache->find(caster,pose) && !cache->find(color,pose));
  assert(main->pins == 1 && shadow->pins == 1);
  const auto depthKey = R::poseKey(64,28);
  assert(depthKey != R::poseKey(64,32));
  auto& lightPose = cache->history(depthKey);
  uint8_t pair[96]{};
  for (unsigned f = 5; f < 9; ++f) {
    pair[48] = f;
    pose.update(f,64,pair,2,nullptr);
    lightPose.update(f,depthKey,pair,1,nullptr);
  }
  assert(!pose.warm(8) && lightPose.warm(8));
  auto read = [&](unsigned off, unsigned){ return stream.data()+caster.offset+off; };
  assert(!cache->prepareFrom(8,1,caster,lightPose,read,output.data(),16));
  assert(cache->left == R::perFrame - 16);
  assert(cache->prepareFrom(8,1,caster,lightPose,read,output.data()));
  assert(cache->left == R::perFrame - 64);
  pair[0] = 1;
  assert(!lightPose.update(9,depthKey,pair,1,nullptr) && !cache->find(caster,lightPose));
}

static void sharedPalette() {
  using P = RestMesh::Palette;
  auto cache = std::make_unique<RestMesh>();
  constexpr unsigned address = 0x14000;
  std::array<uint8_t, GeometryVertex::paletteBytes> raw{};
  std::array<uint8_t, GeometryVertex::paletteUploadBytes> ref{};
  // Valid coefficients, with two exceptions at the prefix boundaries.
  for (unsigned i = 0; i < raw.size(); i += 4) {
    raw[i] = 0x3f;
    raw[i+1] = 0x80;
  }
  raw[14*48] = raw[46*48] = 0xff;
  unsigned checked = 0;
  for (unsigned depth : {1u, 14u, 15u, 16u, 46u, 47u, 64u, 65u, 256u}) {
    for (unsigned color : {1u, 14u, 15u, 16u, 46u, 47u, 64u, 65u, 256u}) {
      for (unsigned reverse : {0u, 1u}) {
        P group{address};
        RestMesh::Mesh mesh[] = {{64, 7, 48, 32}, {256, 9, 16, 28}};
        unsigned lengths[]{color, depth};
        for (unsigned j : {reverse, reverse ^ 1}) group.add(cache.get(), 10, mesh[j], lengths[j]);
        assert(mesh[0] == mesh[1] && !mesh[0].count && group.cold == 3);
        assert(group.joints[group.pass(mesh[0])] == std::max(color, depth));
        P::Sample samples[2];
        group.observe(cache.get(), 10, raw.data(), samples);
        for (unsigned j : {0u, 1u}) {
          const auto n = lengths[j];
          auto* pose = samples[j].pose;
          if (n > RestMesh::maxJoints) { assert(!pose); continue; }
          GeometryVertex::pack(ref.data(), raw.data(), n);
          assert(pose && pose->address == (address | j) && pose->joints == n);
          assert(!std::memcmp(ref.data(), pose->packed, n * 48));
          assert(!std::memcmp(ref.data() + GeometryVertex::paletteBytes, pose->meta, sizeof(pose->meta)));
          ++checked;
        }
      }
    }
  }
  // Moving tail, stable shadow. Reversing the pose change before Swap
  // must not let a now-moving prefix retain a predicted static draw.
  for (unsigned frame = 20; frame <= 25; ++frame) {
    P group{address};
    RestMesh::Mesh main{64, 7, 48, 32}, caster{256, 9, 16, 28};
    group.add(cache.get(), frame, caster, 15);
    group.add(cache.get(), frame, main, 47);
    assert(!main.count && (caster.count != 0) == (frame >= 24));
    if (frame >= 24) assert(group.pass(main) == 0 && group.pass(caster) == 1 && group.cold == 1);
    raw[40*48+3]++;
    if (frame == 25) raw[3]++;
    P::Sample samples[2];
    group.observe(cache.get(), frame, raw.data(), samples);
    assert(!samples[0].stable && samples[1].stable == (frame == 23 || frame == 24));
  }
  RestMesh::CullTable decisions;
  for (unsigned epoch = 0; epoch < 3; ++epoch) {
    for (unsigned i = 0; i <= decisions.limit; ++i) {
      const auto id = decisions.reserve(i);
      assert(!decisions.omit(id));
      if (epoch != 1) decisions.confirm(i);
      assert(decisions.omit(id) == (i < decisions.limit && epoch != 1));
    }
  }
  std::printf("%u palette comparisons, independent moving tails and cull fallback passed\n", checked);
}

// A repeatable working set larger than the baked pool. Drive all 24
// histories, rotate the three slots and feed meshes through the actual
// preparation budget. This tests correctness under pressure, not GPU time.
static void densePalettes() {
  using R = RestMesh;
  auto cache = std::make_unique<R>();
  constexpr unsigned actors = 24;
  constexpr R::Mesh parts[] = {{0,1,24576,32,2}, {1<<20,1,24576,32,2}, {2<<20,1,3072,28,1}};
  std::vector<uint8_t> stream(3 << 20), output(R::bytes);
  std::array<std::array<uint8_t,96>, actors> bones{};
  for (unsigned a = 0; a < actors; ++a) {
    for (unsigned i : {0u,20u,40u,48u,68u,88u}) {
      bones[a][i] = 0x3f;
      bones[a][i+1] = 0x80;
    }
    const auto x = __builtin_bswap32(std::bit_cast<uint32_t>(float(a + 1)));
    std::memcpy(bones[a].data()+12, &x, 4);
  }
  unsigned vertices = 0, completed = 0;
  for (unsigned frame = 1; frame <= 3000 && completed < 3*actors; ++frame) {
    const unsigned slot = frame % 3;
    cache->retire(slot);
    const unsigned target = completed / 3;
    for (unsigned a = 0; a < actors; ++a) {
      R::Palette group{0x10000u + a*128};
      auto main = parts[0], shadow = parts[2];
      group.add(cache.get(), frame, main, 2);
      group.add(cache.get(), frame, shadow, 1);
      R::Palette::Sample obs[2];
      group.observe(cache.get(), frame, bones[a].data(), obs);
      if (a != target || !main.count || !shadow.count) continue;
      const auto& part = parts[completed % 3];
      const auto& sample = obs[group.pass(part)];
      assert(sample.stable);
      auto* ready = cache->prepare(frame, slot, part, *sample.pose, stream.data(), output.data());
      assert(cache->left <= R::perFrame && cache->usedPages <= R::pages);
      if (!ready) continue;
      assert(ready->ready() && ready->pins & (1u << slot));
      for (unsigned i = 0; i < part.count; ++i) {
        float x;
        std::memcpy(&x, output.data() + ready->offset + i*part.width(), 4);
        assert(x == float(a+1));
      }
      ++completed;
      vertices += part.count;
    }
  }
  assert(completed == 72 && vertices == 1253376);
  std::puts("24 concurrent poses, 72 meshes, 1253376 baked positions and slot recycling passed");
}

// Exercise a sustained working set after all direct slot matches disappear.
// Six palettes contribute nine different color or shadow streams each.
static void sustainedReuse() {
  using R = RestMesh;
  auto cache = std::make_unique<R>();
  constexpr unsigned parts = 9, count = 512, bytes = count * 32;
  std::vector<uint8_t> input(parts * bytes), output(R::bytes);
  uint8_t raw[48]{}, upload[GeometryVertex::paletteUploadBytes]{};
  for (unsigned i : {0u,20u,40u}) { raw[i] = 0x3f; raw[i+1] = 0x80; }
  unsigned carried = 0;
  for (unsigned frame = 0; frame <= 400; ++frame) {
    unsigned slot = frame % 3;
    cache->retire(slot);
    for (unsigned a = 0; a < 6; ++a) {
      auto address = 0x1c870000u + slot * 0xc0000u + a * 0x2d0u;
      auto& pose = cache->history(address);
      raw[12] = 0x40;
      raw[13] = 16 * a;
      pose.update(frame, address, raw, 1, upload);
      for (unsigned p = 0; p < parts; ++p) {
        R::Mesh mesh{p * bytes, 1, count, p == 0 ? 28u : 32u, 1};
        auto* entry = cache->find(mesh, pose);
        if (frame < 80) {
          cache->prepare(frame, slot, mesh, pose, input.data(), output.data());
          continue;
        }
        assert(entry && entry->ready());
        assert(entry->associate(frame, frame == 80));
        entry->used = frame;
        entry->pins |= 1u << slot;
        if (frame > 80) ++carried;
        ++mesh.generation;
        assert(!cache->find(mesh, pose));
      }
      if (frame == 400) {
        raw[13]++;
        pose.update(frame + 1, address, raw, 1, upload);
        assert(!cache->find({0,1,count,28,1}, pose));
      }
    }
  }
  assert(carried == 54 * 320);
  std::puts("54 streams over 320 frames after slot reuse, with generation and pose checks passed");
}

static void preparationOrder() {
  using R = RestMesh;
  for (const bool history : {false, true}) {
    assert(R::workQueue(1, true, true) < R::workQueue(0, false, history));
    assert(R::workQueue(1, false, history) < R::firstCaster);
    assert(R::workQueue(2, false, history) >= R::firstCaster);
    assert(R::workQueue(2, false, history) < R::workQueues);
    assert(R::workQueue(2, true, false) < R::workQueue(2, false, history));
  }
  for (unsigned p : {0u, 1u, 2u})
    assert(R::workQueue(p, false, true) < R::workQueue(p, false, false));

  // One old stream still needs seven slices when a new one-slice part
  // becomes stable. The previous slot's work arrives first at Swap.
  auto cache = std::make_unique<R>();
  std::vector<uint8_t> input(4608 * 32), output(R::bytes);
  constexpr R::Mesh previous{0,1,4096,32,1}, current{4096*32,1,512,32,1};
  uint8_t raw[48]{};
  auto& pose = cache->history(0x1000);
  for (unsigned i = 0; i <= 4; ++i) pose.update(i, 0x1000, raw, 1, nullptr);
  assert(!cache->prepare(4, 1, previous, pose, input.data(), output.data()));
  assert(cache->find(previous, pose)->completed == 512);
  for (unsigned i = 5; i <= 12; ++i) {
    pose.update(i, 0x1000, raw, 1, nullptr);
    cache->retire(i % 3);
    for (unsigned q = 0; q < R::workQueues; ++q)
      for (auto mesh : {previous, current}) {
        if (q != R::workQueue(mesh.priority(), mesh == current, true)) continue;
        cache->prepare(i, i % 3, mesh, pose, input.data(), output.data());
      }
    assert(cache->find(current, pose)->ready());
    assert(cache->find(previous, pose)->completed == (i-4)*512);
    assert(!cache->left);
  }
  std::puts("Fresh mesh ready on the first slice, historical mesh resumes within 512 vertices per frame");
}

static void depthOrder() {
  std::mt19937 rng(540);
  const auto f = [&]() { return float(int(rng() % 2001) - 1000) / 1000; };
  unsigned valid = 0;
  for (int i = 0; i < 16000; ++i) {
    const float lo[3]{-1, -2, -3}, hi[3]{1, 2, 3};
    float p[16]{};
    for (int j = 0; j < 3; ++j) {
      p[4*j + 2] = f() * .1f;
      p[4*j + 3] = f();
    }
    p[14] = f() + 1.f;
    p[15] = 4 + f()*3.f;
    const bool reverse = i&1;
    auto projected = [&] { return OpaqueSpan::project(lo, hi,
        reinterpret_cast<const uint32_t*>(p), reverse, !reverse); };
    const auto bounds = projected();
    assert(!bounds.nearer(bounds) && !bounds.nearer({}));
    if (bounds.valid()) {
      ++valid;
      for (int k = 0; k < 9; ++k) {
        float z = p[14], w = p[15];
        for (int j = 2; j >= 0; --j) {
          float a = k == 8 ? f() * hi[j] : (k & (1<<j)) ? hi[j] : lo[j];
          z += product(a,p[4*j + 2]);
          w += product(a,p[4*j + 3]);
        }
        const float d = reverse ? 1-z/w : z/w;
        assert(w > 0 && bounds.low <= d && d <= bounds.high);
      }
    }
    p[15] = NAN;
    assert(!projected().valid());
  }
  assert(valid > 3000);
  const float rows[][4] = {{0,0,.250002f,.25f},{},{},{0,0,9.9f,10}};
  const float lo[] = {-1,-1,-1}, hi[] = {1,1,1}, far[] = {100,1,1}, farLo[] = {95,-1,-1};
  auto range = [&](auto* l, auto* h) {
    return OpaqueSpan::project(l, h, reinterpret_cast<const uint32_t*>(rows), 1, 0);
  };
  assert(range(lo,hi).nearer(range(farLo,far)));
  assert(!range(lo,far).nearer(range(farLo,far)));
  assert((OpaqueSpan{.6f,.7f}.nearer({.1f,.2f})));
  assert((!OpaqueSpan{.6f,.7f}.nearer({.1f,.6f})));
  assert((!OpaqueSpan{.6f,.7f}.nearer({.1f,.65f})));
}

static void stableSpans() {
  RestMesh::Entry e{};
  e.mesh = {0, 1, 1024, 32};
  e.joints = 1;
  e.completed = e.mesh.count;
  std::vector<uint8_t> baked(e.mesh.size());
  std::array<uint8_t, 4096> indices;
  auto table = std::make_unique<RestRanges>();
  const float ndc[] = {1,-1,0,0};
  uint32_t matrix[16]{};
  matrix[0] = matrix[5] = matrix[10] = matrix[15] = std::bit_cast<uint32_t>(1.f);
  RestRanges::Key key{1, 0, 2048, 0, 1024};
  std::mt19937 rand(173);
  for (unsigned pass = 0; pass < 1200; ++pass) {
    key.generation++;
    e.sections.fill({});
    for (unsigned i = 0; i < 1024; ++i) {
      const float xyz[] = {i < 512 ? -4.f : i < 768 ? .5f : 4.f, .1f, .2f};
      std::memcpy(baked.data() + i*e.mesh.width(),xyz,12);
      e.sections[i/e.regionWidth()].extend(xyz);
    }
    for (unsigned j = 0; j < key.count; ++j) {
      const auto id = rand()%27 == 1 ? 65535u : j/128 * 64 + rand()%64;
      indices[2*j] = id >> 8;
      indices[2*j+1] = id;
    }
    auto trim = [&](unsigned frame, float shift) {
      matrix[12] = std::bit_cast<uint32_t>(shift);
      const auto result = table->trim(frame,key,indices.data(),e,matrix,ndc);
      assert(RestRanges::verify(result,key,indices.data(),baked.data(),e.mesh.width(),
                                reinterpret_cast<uint8_t*>(matrix),ndc));
      return result;
    };
    auto visible = trim(2*pass,0.f);
    assert(visible.begin && visible.count < key.count/2);
    auto moved = trim(2*pass+1,4.f);
    assert(!moved.begin && moved.count >= 1024);
    assert(trim(2*pass+1,16.f).count == 0);
  }
  std::puts("1200 stable submeshes and independent light projections passed");
}

static void rangeMasks() {
  RestMesh::Entry e{};
  std::mt19937_64 rng(1941);
  for (unsigned k = 0; k < 16384; ++k) {
    if (!(k % 128)) {
      for (auto& b : e.sections) {
        for (unsigned i = 0; i < 3; ++i) {
          b.lo[i] = float(int(rng()%65536)-32768)/16.f;
          b.hi[i] = b.lo[i] + float(rng()%128);
        }
      }
    }
    const uint64_t mask = k < 64 ? uint64_t{1} << k : k == 64 ? 0 : k == 65 ? ~uint64_t{} : rng();
    RestMesh::Bounds reference;
    for (unsigned i = 0; i < e.sections.size(); ++i) {
      if (mask & (uint64_t{1} << i)) {
        reference.extend(e.sections[i].lo);
        reference.extend(e.sections[i].hi);
      }
    }
    const auto box = RestRanges::combine(e, mask);
    for (unsigned i = 0; i < 3; ++i)
      assert(box.lo[i] == reference.lo[i] && box.hi[i] == reference.hi[i]);
  }

  // Deliberately collide in the directory and recycle a row. A match
  // must include the upper generation bits and all geometry fields.
  StripLookup lookup;
  std::array<RestRanges::Row,3> slots{};
  RestRanges::Key a{5, 0, 2048, 0, 2048}, b=a, c=a;
  b.generation += uint64_t{1} << 32;
  c.count = 512;
  for (unsigned i = 0; i < slots.size(); ++i) slots[i].touched = i;
  slots[0].key = a;
  slots[1].key = b;
  slots[2].key = c;
  for (unsigned i = 0; i < 10; ++i) {
    assert(lookup.find(slots, b, 0) == &slots[1]);
    assert(lookup.find(slots, a, 0) == &slots[0]);
    assert(lookup.find(slots, c, 0) == &slots[2]);
  }
  slots[2].key.generation++;
  assert(!lookup.find(slots, c, 0, true));
  assert(lookup.find(slots, c, 0) == &slots[0]);
  std::puts("16384 exact section unions, colliding lookups and generation changes passed");
}

// Repeatedly changing the projection must still use the live vertex data.
// With a fixed view the first pass warms the hints for a crowded frame.
static void crowdedSpans() {
  constexpr unsigned models = 32, count = 2048;
  auto table = std::make_unique<RestRanges>();
  RestMesh::Entry e{};
  e.mesh = {0, 1, 1024, 32};
  e.joints = 1;
  e.completed = e.mesh.count;
  std::vector<uint8_t> points(e.mesh.size());
  std::array<uint8_t, 2*count> indices;
  for (unsigned i = 0; i < e.mesh.count; ++i) {
    const float xyz[]{i < 384 ? -5.f : i < 640 ? 0.f : 5.f, 0.f, .1f};
    e.sections[i/e.regionWidth()].extend(xyz);
    std::memcpy(points.data() + i*e.mesh.width(), xyz, 12);
  }
  for (unsigned i = 0; i < count; ++i) {
    const unsigned id = (i % 149 == 0) ? 65535u : i/32*16 + (i*7)%16;
    indices[2*i] = id >> 8;
    indices[2*i+1] = id;
  }
  const float ndc[]{1,-1,0,0};
  uint32_t matrix[16]{};
  matrix[0] = matrix[5] = matrix[10] = matrix[15] = std::bit_cast<uint32_t>(1.f);
  auto test = [&](unsigned frame, unsigned model, float shift) {
    const RestRanges::Key key{model+1, model*count*2, count, 0, e.mesh.count};
    e.offset = model * e.mesh.size();
    matrix[12] = std::bit_cast<uint32_t>(shift);
    const auto p = table->trim(frame,key,indices.data(),e,matrix,ndc);
    assert(RestRanges::verify(p,key,indices.data(),points.data(),e.mesh.width(),
                              reinterpret_cast<const uint8_t*>(matrix),ndc));
    return p;
  };
  for (unsigned m = 0; m < models; ++m) test(m,m,0.f);
  for (unsigned m = 0; m < models; ++m) {
    const auto p = test(models,m,0.f);
    assert(p.begin && p.count < count/2);
  }
  assert(table->tests <= 192);
  // A rotated light sees the previously hidden end, then the opposite end.
  for (unsigned m = 0; m < models; ++m) {
    const auto frame = models+1+m;
    assert(test(frame,m,5.f).begin == 0);
    const auto tail = test(frame,m,-5.f);
    assert(tail.begin + tail.count == count);
    assert(!test(frame,m,9.f).count);
    assert(test(frame,m,0.f).count);
  }
  std::puts("32 simultaneous pose ranges, unchanged test budget and independent projections passed");
}

static void separatingPlanes() {
  using P = StripBlocks::Planes;
  using Box = StripBlocks::Box;
  P planes{};
#if defined(__aarch64__) && defined(__ARM_NEON)
  Box adjacent[4];
  auto compareLanes = [&](const Box& box, unsigned lane) {
    adjacent[lane] = box;
    unsigned expected = 0;
    for (unsigned i = 0; i < 4; ++i)
      if (!planes.outside(adjacent[i])) expected |= 1u << i;
    assert(planes.retained(adjacent) == expected);
  };
#endif
  // The outer test cannot weaken the rounding guard. Include equality
  // at both thresholds and a point just past the complete guard.
  Box point;
  for (unsigned i = 0; i < 3; ++i) point.lo[i] = point.hi[i] = 1;
  planes.error[0] = .25f;
  for (float edge : {0.f, .02f, std::nextafter(.02f, 1.f), .02f + .25f}) {
    planes.k[3][0] = edge;
    assert(!planes.outside(point));
#if defined(__aarch64__) && defined(__ARM_NEON)
    compareLanes(point, 1);
#endif
    assert(planes.classify<true>(point) == (edge > 0 ? P::split : P::retain));
  }
  planes.k[3][0] = std::nextafter(.02f + .25f, 1.f);
  assert(planes.outside(point) && planes.classify<true>(point) == P::reject);
  assert(planes.classify<true>(Box{}) == P::reject);
#if defined(__aarch64__) && defined(__ARM_NEON)
  compareLanes(point, 2);
#endif

  std::mt19937 rng(318);
  auto value = [&] { return float(int(rng() % 2049) - 1024) / 256.f; };
  for (unsigned n = 0; n < 32768; ++n) {
    uint32_t matrix[16];
    for (auto& word : matrix) word = std::bit_cast<uint32_t>(value());
    float ndc[]{(n & 1) ? -1.f : 1.f, (n & 2) ? -1.f : 1.f, value()/32, value()/32};
    assert(planes.prepare(matrix, ndc));
    Box box;
    float guard = .02f + planes.error[3];
    for (unsigned j = 0; j < 3; ++j) {
      const float a = value(), b = value();
      box.lo[j] = std::min(a, b);
      box.hi[j] = std::max(a, b);
      guard += std::max(std::abs(a), std::abs(b)) * planes.error[j];
    }
    // Independently enumerate the eight corners of the box.
    bool rejected = false, inside = true;
    for (unsigned plane = 0; plane < 4; ++plane) {
      bool allOutside = true;
      for (unsigned bits = 0; bits < 8; ++bits) {
        float dist = planes.k[3][plane];
        for (unsigned j = 0; j < 3; ++j)
          dist += planes.k[j][plane] * ((bits >> j) & 1 ? box.hi[j] : box.lo[j]);
        allOutside &= dist > guard;
        inside &= dist <= 0;
      }
      rejected |= allOutside;
    }
    assert(planes.classify<true>(box) == (rejected ? P::reject : inside ? P::retain : P::split));
    assert(planes.outside(box) == rejected);
#if defined(__aarch64__) && defined(__ARM_NEON)
    compareLanes(n % 19 ? box : Box{}, n % 4);
#endif
  }
}

static void segmentedStrips() {
  using Cache = StripBlocks;
  auto cache = std::make_unique<Cache>();
  std::mt19937 rng(2910);
  std::vector<uint8_t> indices(Cache::limit*2), result(Cache::limit*2+2);
  std::vector<uint8_t> points(Cache::limit*20);
  auto point = [&](unsigned i, float x) {
    uint32_t u = __builtin_bswap32(std::bit_cast<uint32_t>(x));
    std::memcpy(points.data()+20*i, &u, 4);
  };
  auto put = [&](unsigned i, unsigned id) {
    indices[2*i] = id >> 8;
    indices[2*i+1] = id;
  };
  uint32_t view[16]{};
  float ndc[] = {1,-1,1.f/960,-1.f/540};
  view[0] = view[5] = view[10] = view[15] = std::bit_cast<uint32_t>(1.f);
  unsigned stamp = 1, now = 0, matched = 0;
  Cache::Pages pages;
  std::vector<uint8_t> packed(pages.capacity);
  unsigned hits = 0;
  Cache::Key key{1, 0, 32, uint32_t(points.size()), 20, 7, Cache::limit};
  auto select = [&] {
    return cache->select(++now,key,indices.data(),stamp,
      [&](unsigned a, unsigned s, uint64_t old) { assert(a == key.address && s == key.size); return old == stamp; },
      [&](unsigned a, unsigned s) { assert(a == key.address && s == key.size); return points.data(); },view,ndc);
  };
  for (unsigned n = 0; n < 1800; ++n) {
    ++key.generation;
    key.count = n == 0 ? Cache::limit : 1025 + rng()%8000;
    for (unsigned i = 0; i < key.count; ++i) {
      point(i, (i/129 + n)%4 < 2 ? -3.f : .1f);
      const auto r = rng()%47;
      put(i,r == 0 ? 65535 : key.minimum + i - (r == 1 && i));
    }
    for (unsigned i = 0; i < key.blocks()/Cache::buildBudget; ++i) select();
    const auto filtered = select();
    if (!filtered.row) continue;
    ++matched;
    pages.retire(n % 3);
    if (filtered.count) {
      bool hit;
      auto off = filtered.store(pages,n % 3,packed.data(),indices.data(),hit);
      assert(!hit && off != pages.miss);
      assert(filtered.store(pages,(n+1)%3,packed.data(),indices.data(),hit) == off && hit);
      ++hits;
      assert(filtered.verify(indices.data(),packed.data()+off,points.data(),(uint8_t*)view,ndc));
    }
    result[filtered.count*2] = 55;
    filtered.write(result.data(),indices.data());
    assert(filtered.count*5 <= key.count*4 && result[filtered.count*2] == 55);
    assert(filtered.verify(indices.data(),result.data(),points.data(),(uint8_t*)view,ndc));
    view[12] = std::bit_cast<uint32_t>(2.5f);
    const auto rotated = select();
    if (rotated.row) {
      rotated.write(result.data(),indices.data());
      assert(rotated.verify(indices.data(),result.data(),points.data(),(uint8_t*)view,ndc));
    }
    view[12] = 0;
  }
  assert(matched > 1700 && hits > 1700);
  key.count = 25121;
  ++key.generation;
  for (unsigned i = 0; i < key.count; ++i) { point(i,2.f); put(i,i + key.minimum); }
  assert(!select().row);
  ++stamp; // Invalidate even a partly built row.
  for (unsigned i = 0; i < key.count; ++i) point(i,1.001f);
  for (int i = 0; i < 10; ++i) assert(!select().row);
  ++stamp;
  for (unsigned i = 0; i < key.count; ++i) point(i,2.f);
  for (int i = 0; i < 8; ++i) select();
  auto outside = select();
  assert(outside.row && !outside.count);
  assert(outside.verify(indices.data(),nullptr,points.data(),(uint8_t*)view,ndc));
  assert(cache->reusedTests == key.blocks() && cache->testLeft == Cache::testBudget);
  view[12] = std::bit_cast<uint32_t>(.25f);
  assert(select().row && cache->sharedTests == key.blocks() && !cache->reusedTests);
  assert(Cache::testBudget - cache->testLeft == 1);
  // Same projection bytes, different NDC offset. All vertices at x=2
  // move from outside to inside. Invalid NDC must not poison the cache.
  view[12] = std::bit_cast<uint32_t>(-.94f);
  assert(select().row && cache->testLeft == Cache::testBudget - 1);
  ndc[2] = -.1f;
  assert(!select().row && cache->insideBlocks == key.blocks());
  ndc[2] = NAN;
  assert(!select().row && !cache->prepared && cache->testLeft == Cache::testBudget);
  ndc[2] = 1.f / 960;
  assert(select().row && cache->prepared && cache->sharedTests == key.blocks());
  view[12] = std::bit_cast<uint32_t>(-2.f);
  assert(!select().row && !cache->reusedTests);
  assert(cache->insideBlocks >= 8 && Cache::testBudget - cache->testLeft < key.blocks());
  assert(!select().row && cache->reusedTests == key.blocks());
  view[12] = 0;
  ++stamp;
  point(100,NAN);
  for (int i = 0; i < 10; ++i) assert(!select().row);
  ++key.generation;
  point(100,2.f);
  put(2,key.minimum-1);
  assert(!select().row);
  std::puts("1800 segmented strips, restarts, parity, camera changes, stamp and build budgets passed");
}

static void pointRange() {
  RestMesh::Bounds box;
  uint32_t regs[16]{};
  auto set = [&](unsigned i, float x, float y, float z, float w) {
    float p[]{x,y,z,w};
    std::memcpy(regs + i*4,p,sizeof(p));
  };
  set(0, 4,0,0,1);
  assert(box.lightMask(regs, 1) == 1);
  float a[]{-1,-1,-1}, b[]{1,1,1};
  box.extend(a);
  box.extend(b);
  set(1, 0,-3,0,1);
  set(2, 0,0,2,1);
  set(3, 4,0,0,1);
  assert(box.lightMask(nullptr, 1) == 1 && box.lightMask(regs, 16) == 16);
  for (unsigned mask = 0; mask < 16; ++mask)
    assert(box.lightMask(regs, mask) == (mask & 4));
  set(2, 0,0,2.001f,1);
  assert(box.lightMask(regs, 15) == 4);
  set(2, 0,0,3,1);
  assert(box.lightMask(regs, 15) == 0);
  for (auto v : {NAN, INFINITY, -INFINITY, 65537.f}) {
    set(2, v,0,3,1);
    assert(box.lightMask(regs, 15) == 4);
    set(2, 0,0,3,v);
    assert(box.lightMask(regs, 15) == 4);
  }
  // Neither axis separates this light, but the nearest corner is farther
  // than its radius. At and inside the inflated boundary retain the light.
  set(2, 1.9f, 1.9f, 0, 1);
  assert(box.lightMask(regs, 15) == 0);
  set(2, 1.71f, 1.71f, 0, 1);
  assert(box.lightMask(regs, 15) == 4);
  set(0, 0,0,0,1);
  set(1, 0,0,0,1);
  set(2, 1.9f,1.9f,0,1);
  assert(box.lightMask(regs, 15) == 3 && box.lightMask(regs, 7) == 3);
  set(3, 0,0,0,1);
  assert(box.lightMask(regs, 15) == 11);
  // Compare the four-wide path to single-slot tests and a binary64
  // oracle. A tangent or interior sphere must never be dropped.
  std::mt19937 gen(217);
  std::uniform_real_distribution<float> pos(-512,512), size(0,256);
  for (unsigned n = 0; n < 30000; ++n) {
    for (unsigned j = 0; j < 3; ++j) {
      box.lo[j] = pos(gen);
      box.hi[j] = box.lo[j] + size(gen);
    }
    unsigned expected = 0, singles = 0;
    for (unsigned i = 0; i < 4; ++i) {
      float p[4]{pos(gen),pos(gen),pos(gen),size(gen)};
      set(i, p[0],p[1],p[2],p[3]);
      singles |= box.lightMask(regs, 1u << i);
      double sq = 0;
      for (unsigned j = 0; j < 3; ++j) {
        const double d = std::max({0.0, double(box.lo[j]) - p[j], double(p[j]) - box.hi[j]});
        sq += d*d;
      }
      if (sq <= double(p[3])*p[3]) expected |= 1u << i;
    }
    auto mask = box.lightMask(regs, 15);
    assert(mask == singles && !(expected & ~mask));
    const unsigned active = n & 15;
    assert(box.lightMask(regs, active) == (active & mask));
  }
  std::puts("120000 light bounds, individual slots and sphere intersections passed");
}

static void stripPointRange() {
  using C = StripBlocks;
  auto cache = std::make_unique<C>();
  constexpr unsigned count = 9*C::width + 2, stride = 20, first = 9;
  C::Key key{1, 0, 192, count*stride, stride, first, count};
  std::vector<uint8_t> indices(count*2), vertices(key.size);
  auto point = [&](unsigned i, float x) {
    auto u = __builtin_bswap32(std::bit_cast<uint32_t>(x));
    std::memcpy(vertices.data() + stride*i, &u, 4);
  };
  auto index = [&](unsigned i, unsigned id) {
    indices[2*i] = uint8_t(id >> 8);
    indices[2*i+1] = uint8_t(id);
  };
  for (unsigned i = 0; i < count; ++i) {
    index(i, first+i);
    point(i, i&1 ? 2.f : -2.f);
  }
  index(28, C::restart);
  index(29, C::restart);
  uint32_t view[16]{}, lamps[16]{};
  view[0] = view[5] = view[10] = view[15] = std::bit_cast<uint32_t>(1.f);
  float ndc[] = {1, -1, 0, 0};
  auto light = [&](unsigned i, float x, float r) {
    lamps[i*4] = std::bit_cast<uint32_t>(x);
    lamps[i*4+3] = std::bit_cast<uint32_t>(r);
  };
  for (unsigned i = 0; i < 4; ++i) light(i, 0, 0.125f);
  unsigned stamp = 1, frame = 0, reads = 0;
  C::LightSource src;
  auto read = [&](unsigned address, unsigned bytes) {
    assert(address >= key.address && address-key.address+bytes <= vertices.size());
    if (bytes == 12) ++reads;
    return vertices.data() + (address-key.address);
  };
  auto tick = [&]() {
    reads = 0;
    const C::Box* box = nullptr;
    cache->select(++frame, key, indices.data(), stamp, [&](auto,auto,auto old) { return old == stamp; },
                  read, view, ndc, &box, &src);
    if (!box) {
      assert(!src.blocks);
      return 15u;
    }
    assert(src.blocks && box == &src.blocks->all);
    const unsigned broad = box->lightMask(lamps, 15);
    const auto result = cache->refineLights(src, lamps, broad, read);
    assert(!(result & ~broad) && reads <= C::lightScanBudget*(C::width+2));
    return result;
  };
  // All spheres lie inside the box and between the vertices. Do not
  // publish a result when only the first eight blocks have been seen.
  assert(tick() == 15 && tick() == 15 && !reads);
  assert(tick() == 15 && reads && !cache->lightScans);
  assert(tick() == 15 && reads && !cache->lightScans);
  assert(tick() == 0 && reads);
  view[12] = std::bit_cast<uint32_t>(0.1f);
  assert(tick() == 0 && !reads);
  light(1, 2, 0.125f);
  assert(tick() == 15 && !reads);
  for (int i = 0; i < 2; ++i) assert(tick() == 15);
  assert(tick() == 3 && tick() == 3 && !reads);
  light(2, 0, 2.f);
  assert(tick() == 15 && tick() == 15 && tick() == 15);
  light(2, 0, 0.125f);
  light(1, 0, 0.125f);
  assert(tick() == 15 && tick() == 15 && reads);
  // An upload during a partial scan changes only the last vertex.
  point(count-1, 0);
  ++stamp;
  for (unsigned i = 0; i < 8; ++i) assert(tick() == 15);
  ++key.generation;
  index(count-1, first);
  for (unsigned i = 0; i < 4; ++i) assert(tick() == 15);
  assert(tick() == 0 && tick() == 0 && !reads);
  ++key.generation;
  index(count-1, first+count-1);
  for (unsigned i = 0; i < 8; ++i) assert(tick() == 15);
  cache->reset();
  assert(tick() == 15 && !src.blocks);
  std::puts("Point-light coverage, scan limits, slots, camera, mutable indices and vertices passed");
}

static void staticUVStreams() {
  using C = StaticUV;
  using K = C::Key;
  constexpr auto top = 512u << 20;
  constexpr auto key = K::range(4, 28 * 8000, 5, 7, 7006);
  static_assert(key == K{4+12*28,7000});
  static_assert(K::range(4, 28*8000, 0, 0, 7999).count == 8000);
  static_assert(!K::range(3, 28*8000, 0, 0, 7999).count);
  static_assert(!K::range(top-28, 29, 0, 0, 0).count);
  static_assert(!K::range(0, 28, ~0u, 0, 2).count);
  static_assert(!K::range(0, 28, 0, 1, 0).count);
  static_assert(!K::range(0, 28*65536, 0, 65530, 65535).count);
  static_assert(!K::range(0, 28*65536, 0, 0, C::maxVertices).count);
  static_assert(!K::range(0, 28*5-1, 0, 0, 4).count);

  auto cache = std::make_unique<C>();
  std::mt19937 rng(145);
  std::vector<uint8_t> src(8u<<20), dst(C::capacity + 32, 0x9f);
  for (auto& byte : src) byte = uint8_t(rng());
  uint64_t stamp = 1;
  unsigned written = 0, reads = 0, maps = 0;
  bool available = true;
  auto lookup = [&](unsigned frame, unsigned slot, K k) {
    return cache->lookup(frame, slot, k, stamp,
        [&](uint32_t at, uint32_t size, uint64_t old) {
          assert(at == k.address && size == k.bytes());
          return old == stamp;
        },
        [&](uint32_t at, uint32_t size) {
          assert(size && size % 28 == 0 && at >= k.address && at + size <= k.address + k.bytes());
          assert(at + size <= src.size());
          ++reads;
          return src.data() + at;
        },
        [&]() -> uint8_t* { ++maps; return available ? dst.data() : nullptr; }, written);
  };
  auto check = [&](K k, unsigned offset) {
    assert(offset % C::page == 0 && offset + k.count * 24 <= C::capacity);
    for (unsigned i = 0; i < k.count; ++i)
      for (unsigned j = 0; j < 24; ++j)
        assert(dst[offset + i*24+j] == src[k.address + i*28 + (j ^ (j < 16 ? 3 : 1))]);
  };
  assert(lookup(0,0,{}) == C::miss && lookup(0,3,key) == C::miss && !maps);
  assert(lookup(1,0,key) == C::miss && lookup(1,0,key) == C::miss && !maps);
  available = false;
  assert(lookup(2,0,key) == C::miss && !reads && !written);
  available = true;
  assert(lookup(3,0,key) == C::miss && written == C::budget*24 && reads == 1);
  assert(lookup(3,0,key) == C::miss && !written && reads == 1);
  // Change an already converted byte. No partial result can be published.
  src[key.address] ^= 1;
  ++stamp;
  assert(lookup(4,0,key) == C::miss && !written);
  assert(lookup(5,0,key) == C::miss && written == C::budget * 24);
  assert(lookup(6,0,key) == C::miss);
  const unsigned first = lookup(7,0,key);
  assert(written == (key.count - 2*C::budget)*24);
  check(key, first);
  assert(lookup(7,0,key) == first && !written && lookup(7,1,key) == first);
  assert(cache->entries[cache->owner[first / C::page]-1].pins == 3);
  cache->retire(0);
  assert(cache->entries[cache->owner[first / C::page]-1].pins == 2);
  const auto before = dst[first+3];
  ++stamp;
  src[key.address] ^= 0x80;
  assert(lookup(8,2,key) == C::miss);
  assert(lookup(9,2,key) == C::miss && lookup(10,2,key) == C::miss);
  const auto next = lookup(11,2,key);
  assert(first != next && dst[first+3] == before);
  check(key, next);
  cache->retire(1);
  cache->retire(2);

  // Pin every page under one fence. No capacity fallback may change a
  // single published byte. Releasing another frame must not unlock it.
  cache = std::make_unique<C>();
  std::vector<std::pair<K, unsigned>> live;
  unsigned frame = 20;
  for (unsigned i = 0; live.size() < C::pages && i < C::pages*2; ++i) {
    const K k{i * 8192u, 128};
    assert(lookup(++frame,0,k) == C::miss);
    auto offset = lookup(++frame,0,k);
    if (offset != C::miss) live.emplace_back(k,offset);
  }
  assert(live.size() == C::pages);
  const K extra{128,129};
  for (unsigned j = 0; j < 8; ++j) {
    cache->retire(1);
    assert(lookup(++frame,2,extra) == C::miss && !written);
  }
  for (auto& [k, offset] : live) check(k, offset);
  cache->retire(0);
  check(extra,lookup(++frame,2,extra));
  cache->retire(2);

  // Concurrent slots with wraparound, nonuniform ranges and repeated
  // bindings. Verify the bytes just before each fence retires.
  std::vector<std::pair<K,unsigned>> pins[3];
  for (unsigned i = 0; i < 1200; ++i) {
    const auto slot = (++frame) % 3;
    for (auto& [k, offset] : pins[slot]) check(k,offset);
    cache->retire(slot);
    pins[slot].clear();
    unsigned total = 0;
    for (int j = 0; j < 24; ++j) {
      const unsigned index = (i/9 * 11 + j) % 120;
      K k{index * 65536u, 20 + index * 991u % 1981};
      auto at = lookup(frame,slot,k);
      total += written;
      if (at != C::miss) {
        pins[slot].emplace_back(k,at);
        assert(lookup(frame,slot,k) == at && !written);
      }
    }
    assert(total <= C::budget * 24);
  }
  for (unsigned i = C::capacity; i < dst.size(); ++i) assert(dst[i] == 0x9f);
  std::puts("Static UV packing, partial writes, invalidation, full capacity and 1200 retiring frames passed");
}

int main() {
  {
    // Compare all endpoint values and all positions in the BC1 punch-
    // through mask against the per-texel condition, including unaligned data.
    for (unsigned i = 0; i != 65536; ++i) {
      const bool rgb = (i >> 11) && ((i >> 5) & 63) && (i & 31);
      assert(PositiveRGB::block(i, true) == rgb);
      assert(PositiveRGB::block((uint64_t(i) << 16) | 0x5555555500000000ull, false) == rgb);
    }
    for (unsigned j = 0; j != 16; ++j) {
      uint64_t mask = 3ull << (32 + j * 2);
      assert(!PositiveRGB::block(mask | 0xffff0821, true));
      assert(PositiveRGB::block(mask | 0x0821ffff, true));
      assert(PositiveRGB::block(mask | 0xffff0821, false));
      assert(!PositiveRGB::block(mask | 0xffe0ffff, false));
    }
    for (bool bc1 : {false, true}) {
      const unsigned stride = bc1 ? 8 : 16;
      std::vector<uint8_t> memory(256 * 256 + 1, 0);
      auto* src = memory.data()+1;
      for (int i = 0; i < 4096; ++i) std::memset(src+(i+1)*stride-8, 255, 2);
      assert(PositiveRGB::scan(src, 256, 256, bc1, 1, 0x688));
      for (unsigned i = 0; i < 256; ++i) {
        auto& byte = src[(i+1)*stride-1];
        byte = 0x40;
        assert(!PositiveRGB::scan(src, 64, 64, bc1, 1, 0x688));
        byte = 0;
      }
      assert(!PositiveRGB::scan(nullptr, 4, 4, bc1, 1, 0x688));
      assert(!PositiveRGB::scan(src, 256, 256, bc1, 2, 0x688));
      assert(!PositiveRGB::scan(src, 4, 4, bc1, 1, 0x688 ^ 1));
      assert(!PositiveRGB::scan(src, 260, 4, bc1, 1, 0x688));
      assert(!PositiveRGB::scan(src, 3, 4, bc1, 1, 0x688));
    }
  }
  {
    // Independent RGB565 and selector check, including both endpoint
    // orderings, nonuniform alpha, tiny scans and unaligned uploads.
    std::mt19937 random(6731);
    for (unsigned i = 0; i != 65536; ++i) {
      const unsigned x = i & 1 ? 0 : random() & 65535;
      const unsigned y = i & 2 ? 0 : random() & 65535;
      const uint32_t s = (i & 4 ? 0u : 0x55555555u) ^ (i & 8 ? random() : 0u);
      bool empty = true;
      for (unsigned j = 0; j < 16; ++j) {
        const auto k = (s >> (2 * j)) & 3u;
        empty &= k == 0 ? !x : k == 1 ? !y : !x && !y;
      }
      assert(BlackMask::block(x | (uint64_t(y) << 16) | (uint64_t(s) << 32)) == empty);
    }
    std::vector<uint8_t> storage(256 * 256 + 1);
    auto* data = storage.data() + 1;
    for (unsigned j = 0; j < 256 * 256; j += 16)
      for (unsigned k = 0; k < 8; ++k) data[j + k] = random();
    assert(BlackMask::bc3(data, 256, 256, 1, 0x688));
    for (unsigned j = 0; j < 64 * 64; j += 16) {
      data[j + 8] = 1;
      assert(!BlackMask::bc3(data, 64, 64, 1, 0x688));
      data[j + 8] = 0;
    }
    assert(!BlackMask::bc3(data, 256, 256, 2, 0x688));
    assert(!BlackMask::bc3(data, 4, 4, 1, 0x68b));
    assert(!BlackMask::bc3(data, 4, 5, 1, 0x688));
    assert(!BlackMask::bc3(data, 260, 4, 1, 0x688));
    assert(!BlackMask::bc3(nullptr, 4, 4, 1, 0x688));
  }
  staticUVStreams();
  pointRange();
  stripPointRange();
  {
    ParticleRows state{};
    uint32_t view[16]{};
    view[0]=view[5]=view[10]=view[15]=std::bit_cast<uint32_t>(1.f);
    uint32_t stream[2]{3,98};
    float ndc[4]{1,-1,0,0};
    uint8_t vertices[96]{};
    state.modulation(view,stream,ndc,0,0);
    assert(ModulateQuad::classify(vertices,state)==ModulateQuad::zero);
    state.modulation(view,stream,ndc,-1.f,0);
    assert(ModulateQuad::classify(vertices,state)==ModulateQuad::visible);
    vertices[84] = 1;
    state.modulation(view,stream,ndc,.5f,0);
    assert(ModulateQuad::classify(vertices,state)==ModulateQuad::visible);
    std::mt19937 gen(514);
    unsigned clips = 0;
    for (unsigned i=0; i<10000; ++i) {
      view[12]=std::bit_cast<uint32_t>((int(gen()%2401)-1200)/200.f);
      state.modulation(view,stream,ndc,0,0);
      for (unsigned j=0;j<4;++j) {
        auto bits=__builtin_bswap32(std::bit_cast<uint32_t>((int(gen()%1201)-600)/200.f));
        std::memcpy(vertices+24*j,&bits,4);
      }
      if (ModulateQuad::classify(vertices,state)==ModulateQuad::outside) {
        ++clips;
        assert(RestMesh::Bounds::check(vertices,24,4,true,reinterpret_cast<uint8_t*>(view),ndc));
      }
    }
    assert(clips>1000);
    state.rows[17] = 97;
    assert(ModulateQuad::classify(vertices,state)==ModulateQuad::visible);
  }
  separatingPlanes();
  segmentedStrips();
  stableSpans();
  rangeMasks();
  crowdedSpans();
  depthOrder();
  preparationOrder();
  sustainedReuse();
  densePalettes();
  sharedPalette();
  cutRanges();
  independentCaster();
  std::puts("28-byte shadow and 32-byte color streams, opposite views and final pose invalidation passed");
  actorLifetimes();
  pageSpans();
  std::puts("Slot reuse, ambiguous roots, large mesh ranges, isolated cameras and pin pressure passed");
  parts();
  cutCache();
  quads();
  rigidStream();
  rigidPiece();
  std::puts("Rigid mesh reuse, moving camera, NDC, age and page invalidation passed");
  std::puts("10240 color/depth strip, winding and material cases, derived page pins and 20000 projected effects passed");
  reference();
  lifetime();
  multipart();
  clipping();
  staticBoundsScan();
  displacedBounds();
  sharedUVs();
  std::puts("40960 skinned vertices, multipart poses, collisions, budgets, fence retirement and 20000 clip checks passed");
}
