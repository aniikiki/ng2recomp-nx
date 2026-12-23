#pragma once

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
      if (std::memcmp(source, data, n)) return false;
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
      std::memcpy(dst, alias ? alias : src, n);
      // Clang can otherwise forward the original source into the second
      // copy. Both destinations must contain the same snapshot, even if
      // a guest job writes the source between copies.
      std::atomic_signal_fence(std::memory_order_seq_cst);
      std::memcpy(upload, dst, n);
      src += n;
      upload += n;
      address += n;
      size -= n;
    }
  }
};
}  // namespace ng2::video
