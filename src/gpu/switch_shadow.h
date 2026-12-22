#pragma once

#include <algorithm>
#include <array>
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
  std::array<std::unique_ptr<uint8_t[]>, (512u << 20) / kPage> pages_;
  std::vector<uint8_t> scratch_;

 public:
  const uint8_t* Read(uint32_t address, uint32_t size) {
    if (size <= kPage - address % kPage && pages_[address / kPage])
      return pages_[address / kPage].get() + address % kPage;
    scratch_.resize(size);
    auto* dst = scratch_.data();
    while (size) {
      auto& page = pages_[address / kPage];
      uint32_t n = std::min(size, kPage - address % kPage);
      if (page) std::memcpy(dst, page.get() + address % kPage, n);
      else std::memset(dst, 0, n);
      dst += n;
      address += n;
      size -= n;
    }
    return scratch_.data();
  }

  void Write(uint32_t address, const uint8_t* src, uint32_t size) {
    while (size) {
      auto& page = pages_[address / kPage];
      if (!page) page = std::make_unique<uint8_t[]>(kPage);
      uint32_t n = std::min(size, kPage - address % kPage);
      std::memcpy(page.get() + address % kPage, src, n);
      src += n;
      address += n;
      size -= n;
    }
  }
};
}  // namespace ng2::video
