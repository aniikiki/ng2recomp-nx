#include "src/gpu/switch_shadow.h"
#include "resolve_read.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <sys/mman.h>

static void TestLateUploads() {
  constexpr uint32_t block = 2u << 20, length = 2 * block, slot = 384 << 10;
  auto* raw = static_cast<uint8_t*>(
      mmap(nullptr, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(raw != MAP_FAILED);
  // The two backing blocks are deliberately in reverse order. Reading even
  // one byte of the protected view instead of an alias would fault.
  std::vector<uint8_t> backing(length);
  auto alias = [&](uint8_t* p) { return backing.data() + ((p - raw) ^ block); };
  auto readOnly = [](uint8_t*, size_t) { return true; };
  auto mapped = [&](uint8_t* p, uint32_t n) {
    return ng2::nx::ReadOnlySpan(p, n, readOnly, alias);
  };
  ng2::video::SwitchShadow shadow;
  auto check = [&](uint32_t addr, uint32_t size) {
    std::vector<uint8_t> aligned(size + 48, 0xCD);
    const size_t start = 16 - (uintptr_t(aligned.data()) & 15);
    shadow.UploadSnapshot(addr, raw + addr, aligned.data() + start, size, mapped);
    assert(aligned[start - 1] == 0xCD && aligned[start + size] == 0xCD);
    assert(shadow.Matches(addr, aligned.data() + start, size));
    std::vector<uint8_t> out(size + 2, 0xCD);
    shadow.UploadSnapshot(addr, raw + addr, out.data() + 1, size, mapped);
    assert(out.front() == 0xCD && out.back() == 0xCD);
    const uint8_t* cached = shadow.Read(addr, size);
    for (uint32_t i = 0; i < size; ++i) {
      assert(out[i + 1] == *alias(raw + addr + i));
      assert(out[i + 1] == cached[i]);
      assert(out[i + 1] == aligned[start + i]);
    }
  };
  // Both stream orders occur in the opening. Revisit each ring slot with
  // different data so a retained pointer or stale snapshot will fail.
  for (uint32_t frame = 0; frame < 12; ++frame) {
    const uint32_t base = (frame % 3) * slot + (512 << 10);
    for (uint32_t i = 0; i < slot; ++i)
      *alias(raw + base + i) = uint8_t(i * 17 + (i >> 13) + frame);
    if (frame >= 3 && (frame & 1)) check(base + (12 << 10), 372 << 10);
    check(base + (108 << 10), 276 << 10);
    if (frame >= 3 && !(frame & 1)) check(base + (12 << 10), 372 << 10);
  }
  std::fill_n(alias(raw + block - 91), 91, 0x2A);
  std::fill_n(alias(raw + block), 307201, 0x5E);
  check(block - 91, 91 + 307201);
  // When the second piece becomes readable in the normal view, only that
  // piece may fall back to it. Its old alias holds different bytes.
  assert(mprotect(raw + block, 4096, PROT_READ | PROT_WRITE) == 0);
  std::memset(raw + block, 0x77, 4096);
  std::array<uint8_t, 512> out{};
  shadow.UploadSnapshot(block - 91, raw + block - 91, out.data(), out.size(),
                    [&](uint8_t* p, uint32_t n) {
                      return p < raw + block ? mapped(p, n) : nullptr;
                    });
  assert(!std::memcmp(shadow.Read(block - 91, out.size()), out.data(), out.size()));
  for (uint32_t i = 0; i < out.size(); ++i) assert(out[i] == (i < 91 ? 0x2A : 0x77));
  assert(munmap(raw, length) == 0);
  std::puts("OK: late ring, nested ranges, split blocks, inaccessible pages and direct fallback");
}

int main() {
  TestLateUploads();
  {
    ng2::video::SwitchShadow sparse;
    constexpr uint32_t page = 256 << 10;
    std::vector<uint8_t> expected(page * 4);
    auto write = [&](uint32_t offset, uint32_t length, uint8_t value) {
      std::fill_n(expected.data() + offset, length, value);
      sparse.Write(offset, expected.data() + offset, length);
    };
    write(4093, 10, 1);
    write(page - 1, 2, 2);
    write(page + 4096, 4096, 3);
    write(2 * page + 17, page - 35, 4);
    write(3 * page, page, 5);
    assert(!std::memcmp(sparse.Read(0, page), expected.data(), page));
    assert(!std::memcmp(sparse.Read(page - 57, 2 * page + 75), expected.data() + page - 57,
                        2 * page + 75));
    write(4095, 2, 6);
    write(page + 10, 31, 7);
    assert(!std::memcmp(sparse.Read(0, expected.size()), expected.data(), expected.size()));
  }
  ng2::video::SwitchShadow shadow;
  std::vector<uint8_t> reference(2 << 20);
  assert(shadow.Matches(1, reference.data(), reference.size() - 1));
  reference.back() = 1;
  assert(!shadow.Matches(0, reference.data(), reference.size()));
  reference.back() = 0;
  std::mt19937 rng(544307);
  for (int i = 0; i < 1000; ++i) {
    const uint32_t size = 1 + rng() % 350000;
    const uint32_t start = rng() % (reference.size() - size);
    if (i % 3 == 0) {
      std::fill_n(reference.data() + start, size, uint8_t(i));
      shadow.Write(start, reference.data() + start, size);
    }
    assert(shadow.Matches(start, reference.data() + start, size));
    const uint32_t flip = start + (i % 2 ? size - 1 : size / 2);
    reference[flip] ^= 1;
    assert(!shadow.Matches(start, reference.data() + start, size));
    reference[flip] ^= 1;
    assert(!std::memcmp(shadow.Read(start, size), reference.data() + start, size));
  }
  uint8_t last = 123;
  shadow.Write((512u << 20) - 1, &last, 1);
  assert(*shadow.Read((512u << 20) - 1, 1) == last);
}
