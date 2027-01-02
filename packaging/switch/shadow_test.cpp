#include "src/gpu/switch_shadow.h"
#include "resolve_read.h"
#include "frame_pipeline.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <sys/mman.h>

static bool AllTrusted(uint32_t) { return true; }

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
  // Compare two discontiguous aliases. Touch only the first and
  // last byte of an unaligned span crossing a physical backing edge.
  constexpr uint32_t start = block - 91, bytes = 91 + 307201;
  assert(!shadow.Update(start, raw + start, bytes, mapped, AllTrusted).count);
  *alias(raw + start) ^= 1;
  *alias(raw + start + bytes - 1) ^= 1;
  const auto edges = shadow.Update(start, raw + start, bytes, mapped, AllTrusted);
  assert(edges.count == 2 && edges.spans[0].address == start && edges.spans[0].size == 91);
  assert(edges.spans[1].address == start + bytes - 1 && edges.spans[1].size == 1);
  *alias(raw + start) ^= 1;
  *alias(raw + start + bytes - 1) ^= 1;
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

static void TestLateChanges() {
  ng2::video::SwitchShadow shadow;
  constexpr uint32_t slot = 384u << 10, size = 3 * slot;
  std::vector<uint8_t> src(size, 0x73), gpu(src), upload(size + 2, 0xCC);
  auto direct = [](uint8_t*, uint32_t) -> const uint8_t* { return nullptr; };
  shadow.Write(0, src.data(), size);
  std::mt19937 rng(134);
  for (unsigned round = 0; round != 600; ++round) {
    uint32_t start = round % 3 * slot, n = slot;
    if (round >= 6) {
      start = rng() % (size - 1);
      n = 1 + rng() % (size - start);
    }
    if (round == 3) {
      for (auto block : {0, 3, 4, 95}) src[start + 4096 * block] ^= 1;
    } else if (round == 4) {
      for (unsigned i = 0; i < n; i += 8192) src[start + i] ^= 1;
    } else if (round >= 5) {
      const unsigned changes = rng() % 60;
      for (unsigned i = 0; i < changes; ++i) src[start + rng() % n] ^= 1;
    }
    auto delta = shadow.Update(start, src.data() + start, n, direct, AllTrusted);
    if (round < 3) assert(!delta.count);
    if (round == 3) {
      assert(delta.count == 3 && delta.spans[0].size == 64 && delta.spans[2].size == 64);
      assert(delta.spans[1].address == start + 3*4096 && delta.spans[1].size == 4096 + 64);
    }
    if (round == 4) assert(delta.count == delta.spans.size());
    uint32_t end = start;
    // DMA must never source a subsequent guest write.
    src[start] ^= 1;
    for (unsigned j = 0; j < delta.count; ++j) {
      const auto span = delta.spans[j];
      assert(span.size && span.address >= end && span.address + span.size <= start + n);
      end = span.address + span.size;
      upload[span.size + 1] = 0xCC;
      shadow.CopyChanged(span, upload.data() + 1);
      assert(upload.front() == 0xCC && upload[span.size + 1] == 0xCC);
      std::memcpy(gpu.data() + span.address, upload.data() + 1, span.size);
    }
    src[start] ^= 1;
    assert(src == gpu && shadow.Matches(0, gpu.data(), size));
  }
  std::puts("OK: exact sparse late DMA, rotated rings, immutable snapshots and bounded command count");
}

static void TestNestedDma() {
  using ng2::nx::LateSpan;
  constexpr uint32_t end = 0x1c9f0000;
  auto direct = [](uint8_t*, uint32_t) -> const uint8_t* { return nullptr; };
  // Actual fetch lengths from Mission 20. Exercise both orders, including
  // a boundary in the middle of a shadow page and a completely clean tail.
  for (auto pair : {std::array<uint32_t, 2>{393216, 368640}, {393216, 356352},
                    {780672, 779952}, {779952, 779232}}) {
    ng2::video::SwitchShadow shadow;
    const uint32_t base = end - pair[0];
    std::vector<uint8_t> original(pair[0], 0x46), guest(original), gpu(original);
    shadow.Write(base, original.data(), original.size());
    for (unsigned f = 0; f < 20; ++f) {
      if (f % 4) {
        guest.front() ^= 1;
        guest.back() ^= 1;
        guest[pair[0] - pair[1]] ^= 1;
      }
      LateSpan first{end - pair[f & 1], pair[f & 1]};
      LateSpan next{end - pair[1 - (f & 1)], pair[1 - (f & 1)]};
      auto expected = original;
      for (const auto& full : {first, next})
        std::memcpy(expected.data() + (full.address - base), guest.data() + (full.address - base), full.size);
      assert(next.trim(first.address, first.size, 1, [](auto...) { return true; }));
      assert(next.size == (f & 1 ? pair[0] - pair[1] : 0));
      const auto delta = shadow.Update(first.address, guest.data() + (first.address - base),
                                       first.size, direct, AllTrusted);
      for (unsigned i = 0; i < delta.count; ++i) {
        auto span = delta.spans[i];
        shadow.CopyChanged(span, gpu.data() + (span.address - base));
      }
      if (next.size) shadow.UploadSnapshot(next.address, guest.data(), gpu.data(), next.size, direct);
      assert(gpu == expected && shadow.Matches(base, expected.data(), original.size()));
    }
  }
  std::puts("OK: overlapping 384 and 768 KiB ring views match full DMA in both orders");
}

static void TestLateInvalidation() {
  // Two overlapping views differ by 720 bytes. A write immediately
  // before the larger tail shares its first 4 KiB page. Even without
  // any shadow differences this first fragment MUST be restored.
  constexpr uint32_t start = 0x1c931680, n = 780672, page = 4096;
  constexpr uint32_t leading = page - start % page;
  ng2::video::SwitchShadow shadow;
  std::vector<uint8_t> bytes(n, 0x46), gpu(bytes);
  shadow.Write(start, bytes.data(), n);
  auto direct = [](uint8_t*, uint32_t) -> const uint8_t* { return nullptr; };
  auto known = [](uint32_t at) { return at / page != (start - 720) / page; };
  auto delta = shadow.Update(start, bytes.data(), n, direct, known);
  assert(delta.forced == leading && delta.count == 1);
  assert(delta.spans[0].address == start && delta.spans[0].size == leading);
  gpu[leading-1] ^= 1;
  bytes[n-1] ^= 1;
  delta = shadow.Update(start, bytes.data(), n, direct, known);
  assert(delta.forced == leading && delta.count == 2);
  for (unsigned i = 0; i < delta.count; ++i)
    shadow.CopyChanged(delta.spans[i], gpu.data() + (delta.spans[i].address - start));
  assert(gpu == bytes);
  delta = shadow.Update(start, bytes.data(), n, direct, [](uint32_t) { return false; });
  assert(delta.count == 1 && delta.forced == n && delta.spans[0].size == n);
  std::puts("OK: late baseline invalidation, forced partial page and complete fallback");
}

static void TestPaletteWindow() {
  constexpr uint32_t page = 4096, ring = 384 << 10, palette = 256 * 48;
  constexpr uint32_t start = (256 << 10) - 128;
  ng2::video::SwitchShadow shadow;
  ng2::nx::LateBaseline history;
  std::vector<uint8_t> src(ring), gpu(ring, 77);
  std::vector<uint64_t> stamps((start + ring + page - 1) / page);
  uint64_t serial = 0;
  auto stamp = [&](uint32_t at, uint32_t bytes) {
    ++serial;
    for (uint32_t i = at / page; i <= (at + bytes - 1) / page; ++i) stamps[i] = serial;
  };
  auto read = [&](bool limited) {
    const auto length = limited ? palette : ring;
    const auto last = history.previous(limited);
    if (!last) {
      shadow.Write(start, src.data(), length);
      std::memcpy(gpu.data(), src.data(), length);
      stamp(start, length);
    } else {
      auto delta = shadow.Update(start, src.data(), length, [](uint8_t* p, uint32_t) { return p; },
                                 [&](uint32_t p) { return stamps[p / page] <= last; });
      for (unsigned i = 0; i < delta.count; ++i) {
        const auto span = delta.spans[i];
        assert(span.address >= start && span.address + span.size <= start + length);
        shadow.CopyChanged(span, gpu.data() + (span.address - start));
        stamp(span.address, span.size);
      }
    }
    history.record(limited, serial);
    assert(!std::memcmp(src.data(), gpu.data(), length));
  };
  read(true);
  assert(!history.previous(false) && gpu[palette] == 77);
  read(false);
  std::mt19937 rng(1902);
  for (unsigned i = 0; i < 512; ++i) {
    // Alias writes with an already matching shadow on both sides of the
    // boundary, including the page shared by joint 255 and the suffix.
    const auto offset = i % 2 ? palette : palette + rng() % (ring - palette);
    gpu[offset] ^= 1;
    stamp(start + offset, 1);
    src[palette - 1] ^= 127;
    src[rng() % palette] ^= 15;
    src[rng() % ring] ^= 3;
    read(true);
    read(true);
    if (i % 7 == 0) read(false);
  }
  read(false);
  history.record(false, 0);
  assert(!history.previous(true) && !history.previous(false));
  std::puts("OK: alternating byte-indexed palettes and full rings with overlapping writes");
}

int main() {
  TestPaletteWindow();
  TestLateInvalidation();
  TestLateUploads();
  TestLateChanges();
  TestNestedDma();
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
