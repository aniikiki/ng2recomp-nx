// Synthetic exercise of the generated placement loop. Included by instance_oracle.py.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <sys/mman.h>
#include <vector>

using namespace ng2::nx;
using namespace ng2::nx::instances;
static constexpr unsigned obj = 0x84000000, sp = 0x800000, tbl = 0x600000, pos = 0x400000,
                          stream = 0xf1000000;
static void require(bool good) {
  if (!good) {
    printf("bad layout\n");
    std::exit(2);
  }
}
static uint8_t* base;
static unsigned long nTotal, nVis, ctxDiff;
static std::mt19937 rng(174);
float fr(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); }
static void make(unsigned frame, unsigned n, unsigned k, unsigned slots) {
  auto* o = base + obj;
  PutBigWord(o, slots * 3);
  PutBigWord(o + 4, n);
  PutBigWord(o + 16, 3);
  PutBigWord(o + 80, k);
  PutBigWord(o + 2852, frame % 2);
  PutBigWord(o + 2844 + 4 * (frame % 2), tbl);
  PutBigWord(base + sp + 524, pos);
  for (unsigned i = 0; i < n; i++) {
    if (frame % 4 && i % 11 != 0) continue;
    uint8_t* m = base + pos + 48 * i;
    StoreFloats(m, Vec{fr(-40, 40), fr(-20, 20), fr(-40, 40), 1});
    StoreFloats(m + 16, Vec{fr(-4, 4), fr(-4, 4), fr(-4, 4), 0});
    if (frame % 33 == 0 && i == n / 2) StoreFloats(m + 16, Vec{NAN, 0, 0, 0});
  }
  for (unsigned j = 0; j < k; ++j) {
    StoreFloats(o + 2864 + 16 * j, Vec{fr(-1, 1), fr(-1, 1), fr(-1, 1), fr(0.001f, 2.f)});
  }
  for (unsigned h = 0; h < slots; h++) {
    auto addr = tbl + 0x10000 + 0x1000 * h;
    PutBigWord(base + tbl + 40 * h, addr);
    for (unsigned j = 0; j < k; j++) {
      auto* r = base + addr + 64 * j;
      StoreFloats(r, Vec{fr(-1, 1), fr(-1, 1), fr(-1, 1), 0});
      StoreFloats(r + 16, Vec{fr(-1, 1), fr(-1, 1), fr(-1, 1), 0});
      StoreFloats(r + 32, Vec{fr(-1, 1), fr(-1, 1), fr(-1, 1), 0});
      StoreFloats(r + 48, Vec{fr(-6, 6), fr(-6, 6), fr(-6, 6), 1});
    }
  }
  auto v = o + 3104;
  StoreFloats(v, Vec{fr(-30, 30), fr(-30, 30), fr(-30, 30), 1});
  Vec a{fr(-1, 1), fr(-1, 1), fr(-1, 1), fr(-1, 1)};
  a = vmulq_n_f32(a, 1.f / std::sqrt(vaddvq_f32(vmulq_f32(a, a))));
  StoreFloats(v + 16, a);
  StoreFloats(v + 32, Vec{fr(0.4, 1.6), fr(-1.6, -0.4), fr(0.4, 1.6), fr(-1.6, -0.4)});
  StoreFloats(v + 48, Vec{fr(.01, 2), fr(20, 200), 0, 1});
}
static void reset(unsigned n, unsigned k, unsigned frame) {
  memset(base + sp - 1024, 0xaa, 1536);
  PutBigWord(base + sp + 524, pos);
  for (unsigned j = 0; j < k; j++) {
    auto part = base + obj + 84 + 184 * j;
    PutBigWord(part, stream + j * 0x20000);
    PutBigWord(part + 124, frame % 3);
    PutBigWord(part + 180, frame % 13 ? n : n / 5);
    PutBigWord(part + 112 + 4 * (frame % 3), 0);
    memset(base + stream + j * 0x20000, 0xaa, n * 48);
  }
}
int main() {
  base = (uint8_t*)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  require(base != MAP_FAILED);
  auto* f = fopen("out/nx/shaders/default.img", "rb");
  require(f);
  require(fread(base + 0x82000000, 1, 0x1000000, f) == 0x1000000);
  fclose(f);
  for (unsigned r = 0; r < 1000; r++) {
    unsigned n = (r / 8) % 3 == 0 ? 1120 : 231, k = 1 + (r / 4) % 15, slots = 1 + (r / 4) % 64;
    make(r, n, k, slots);
    nTotal += n * k;
    PPCContext a{}, b{};
    std::memcpy(&b, &a, sizeof(a));
    a.r1.u64 = b.r1.u64 = sp;
    a.r3.u64 = b.r3.u64 = obj;
    reset(n, k, r);
    stock(a, base);
    std::vector<uint8_t> out;
    for (unsigned j = 0; j < k; j++) {
      auto p = base + stream + j * 0x20000;
      out.insert(out.end(), p, p + n * 48);
    }
    uint8_t fields[2760];
    memcpy(fields, base + obj + 84, sizeof(fields));
    reset(n, k, r);
    fast(b, base);
    if (memcmp(&a, &b, sizeof(a))) ctxDiff++;
    if (memcmp(fields, base + obj + 84, sizeof(fields))) {
      printf("counts r=%u n=%u k=%u slots=%u\n", r, n, k, slots);
      return 4;
    }
    for (unsigned j = 0; j < k; j++) {
      nVis += BigWord(base + obj + 84 + 184 * j + 112 + 4 * (r % 3));
      if (memcmp(&out[n * 48 * j], base + stream + j * 0x20000, n * 48)) {
        printf("rows r=%u j=%u\n", r, j);
        return 5;
      }
    }
  }
  printf("1000 runs, %lu children, %lu writes, guest context discrepancies %lu\n", nTotal, nVis,
         ctxDiff);
  printf("Native placements %lu\n", nativeGroups);
  require(nativeGroups > 0 && nVis > 0);
  munmap(base, 1ull << 32);
  return ctxDiff != 0;
}
