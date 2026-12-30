#pragma once

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace ng2::video {
// The Switch heap commits every allocation. Back only ranges actually
// uploaded, leaving guest addresses and overlapping vertex streams intact.
// Only the draw-recording thread reads or mutates the shadow.
class SwitchShadow {
  static constexpr uint32_t kPage = 256 * 1024;
  static constexpr uint32_t kBlock = kPage / 64;
  struct Page {
    std::unique_ptr<uint8_t[]> data;
    uint64_t initialized = 0;

    // A new scene often touches only a few KiB of a page, or replaces the
    // entire page. Zero just the holes a partial write or read could expose.
    uint8_t* Access(uint32_t offset, uint32_t bytes, bool writing) {
      if (!data) data.reset(new uint8_t[kPage]);
      if (initialized != ~uint64_t{} && bytes) {
        const uint32_t end = offset + bytes;
        const auto mask = (~uint64_t{} << (offset / kBlock)) &
                          (~uint64_t{} >> (63 - (end - 1) / kBlock));
        auto holes = mask & ~initialized;
        if (writing) {
          uint64_t edges = 0;
          if (offset % kBlock) edges |= uint64_t{1} << (offset / kBlock);
          if (end % kBlock) edges |= uint64_t{1} << ((end - 1) / kBlock);
          holes &= edges;
        }
        while (holes) {
          std::memset(data.get() + __builtin_ctzll(holes) * kBlock, 0, kBlock);
          holes &= holes - 1;
        }
        initialized |= mask;
      }
      return data.get() + offset;
    }
  };
  std::array<Page, (512u << 20) / kPage> pages_;
  std::vector<uint8_t> scratch_;

  uint8_t* Writable(uint32_t address, uint32_t bytes) {
    return pages_[address / kPage].Access(address % kPage, bytes, true);
  }

  // Only equality matters. Test whole aligned-size spans without finding
  // which byte sorts first. Keep all loads inside this backing allocation.
  static bool same(const uint8_t* a, const uint8_t* b, uint32_t n) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    while (n >= 256) {
      uint8x16_t lo = vdupq_n_u8(0), hi = lo;
      for (unsigned i = 0; i < 256; i += 32) {
        lo = vorrq_u8(lo, veorq_u8(vld1q_u8(a+i), vld1q_u8(b+i)));
        hi = vorrq_u8(hi, veorq_u8(vld1q_u8(a+i+16), vld1q_u8(b+i+16)));
      }
      if (vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(lo, hi)))) return false;
      a += 256;
      b += 256;
      n -= 256;
    }
#endif
    return !n || !std::memcmp(a, b, n);
  }

 public:
  // Walk the backing pages in place. A large vertex stream may span
  // several pages and does not need a contiguous scratch copy to compare.
  bool Matches(uint32_t address, const uint8_t* source, uint32_t size) {
    static constexpr uint8_t zeros[kBlock]{};
    while (size) {
      auto& page = pages_[address / kPage];
      uint32_t n = std::min(size, kPage - address % kPage);
      const uint8_t* data = zeros;
      if (page.data) data = page.Access(address % kPage, n, false);
      else n = std::min(n, kBlock);
      if (!same(source, data, n)) return false;
      address += n;
      source += n;
      size -= n;
    }
    return true;
  }

  const uint8_t* Read(uint32_t address, uint32_t size) {
    if (size <= kPage - address % kPage && pages_[address / kPage].data)
      return pages_[address / kPage].Access(address % kPage, size, false);
    scratch_.resize(size);
    auto* dst = scratch_.data();
    while (size) {
      auto& page = pages_[address / kPage];
      uint32_t n = std::min(size, kPage - address % kPage);
      if (page.data) std::memcpy(dst, page.Access(address % kPage, n, false), n);
      else std::memset(dst, 0, n);
      dst += n;
      address += n;
      size -= n;
    }
    return scratch_.data();
  }

  void Write(uint32_t address, const uint8_t* src, uint32_t size) {
    while (size) {
      uint32_t n = std::min(size, kPage - address % kPage);
      std::memcpy(Writable(address, n), src, n);
      src += n;
      address += n;
      size -= n;
    }
  }

  // A late stream can describe the entire remainder of a ring. Save the
  // changed blocks in the cached shadow first. Never use the uncached
  // upload mapping as scratch or read the guest again to fill the DMA.
  struct Changes {
    struct Span { uint32_t address, size; };
    std::array<Span, 8> spans{};
    unsigned count = 0;
    uint32_t forced = 0;

    void add(uint32_t address, uint32_t size) {
      if (count) {
        auto& last = spans[count - 1];
        // Bound command growth for scattered writes. The gap already
        // matches the GPU and is available in the same cached shadow.
        // Trimming the two edges must not split two adjacent dirty
        // pages into separate DMA commands. Gaps use the cached bytes.
        const auto lastPage = (last.address + last.size - 1) / kBlock;
        if (address / kBlock == lastPage + 1 || count == spans.size()) {
          last.size = address + size - last.address;
          return;
        }
      }
      spans[count++] = {address, size};
    }
  };

  // Requires an initial full upload. A later write to a neighbouring
  // view of the same ring can invalidate just the first or last page.
  // Restore all bytes on untrusted pages even if the shadow matches.
  template <typename ReadAlias, typename Trusted>
  Changes Update(uint32_t address, uint8_t* src, uint32_t size, ReadAlias readAlias, Trusted trusted) {
    Changes changes;
    while (size) {
      const auto n = std::min(size, kPage - address % kPage);
      auto* dst = pages_[address / kPage].Access(address % kPage, n, false);
      const auto* alias = readAlias(src, n);
      const auto* input = alias ? alias : src;
      for (uint32_t i = 0; i < n;) {
        const auto bytes = std::min(n - i, kBlock - (address + i) % kBlock);
        const bool known = trusted(address + i);
        if (!known) changes.forced += bytes;
        if (!known || !same(input + i, dst + i, bytes)) {
          // Narrow sparse changes without losing the full restore for
          // untrusted pages. Never create a hole in an adjacent copy.
          uint32_t first = 0, end = bytes;
          if (known && bytes >= 256) {
            if (!changes.count || changes.spans[changes.count - 1].address +
                changes.spans[changes.count - 1].size != address + i) {
              while (first + 64 < end && !std::memcmp(input+i+first, dst+i+first, 64)) first += 64;
            }
            while (end > first + 64 && !std::memcmp(input+i+end-64, dst+i+end-64, 64)) end -= 64;
          }
          std::memcpy(dst + i + first, input + i + first, end - first);
          changes.add(address + i + first, end - first);
        }
        i += bytes;
      }
      src += n;
      address += n;
      size -= n;
    }
    return changes;
  }

  void CopyChanged(Changes::Span span, uint8_t* upload) const {
    while (span.size) {
      const uint32_t n = std::min(span.size, kPage - span.address % kPage);
      std::memcpy(upload, pages_[span.address / kPage].data.get() + span.address % kPage, n);
      span.address += n;
      span.size -= n;
      upload += n;
    }
  }

  // Snapshot each page at submission time. The upload buffer can be uncached,
  // so fill it from our cached copy and never read it back on the console.
  // A page fits in a single 2 MiB SDK backing block, even for a large stream.
  template <typename ReadAlias>
  void UploadSnapshot(uint32_t address, uint8_t* src, uint8_t* upload, uint32_t size,
                  ReadAlias readAlias) {
    while (size) {
      uint32_t n = std::min(size, kPage - address % kPage);
      auto* dst = Writable(address, n);
      const uint8_t* alias = readAlias(src, n);
      const uint8_t* input = alias ? alias : src;
      uint32_t offset = 0;
#if defined(__aarch64__)
      // Feed both destinations from the same registers. Full cache lines
      // only, never load through the upload mapping or across a page edge.
      // Retain the library copies for small updates where the shadow
      // is still hot. Independent loads also allow paired ARM transfers.
      if (n >= (16u << 10) && !(reinterpret_cast<uintptr_t>(upload) & 15)) {
        for (; offset + 64 <= n; offset += 64) {
          const auto a = vld1q_u8(input + offset);
          const auto b = vld1q_u8(input + offset + 16);
          const auto c = vld1q_u8(input + offset + 32);
          const auto d = vld1q_u8(input + offset + 48);
          std::atomic_signal_fence(std::memory_order_seq_cst);
#ifdef NG2_NX_TEST_AFTER_LINE_LOAD
          NG2_NX_TEST_AFTER_LINE_LOAD(input + offset, 64);
#endif
          auto store = [&](uint8_t* p) {
            vst1q_u8(p, a);
            vst1q_u8(p + 16, b);
            vst1q_u8(p + 32, c);
            vst1q_u8(p + 48, d);
          };
          store(dst + offset);
          store(upload + offset);
        }
      }
#endif
      if (offset != n) {
        std::memcpy(dst + offset, input + offset, n - offset);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        std::memcpy(upload + offset, dst + offset, n - offset);
      }
      src += n;
      upload += n;
      address += n;
      size -= n;
    }
  }
};
}  // namespace ng2::video
