#pragma once

#include <cstdint>

namespace ng2::nx {
// Only the paired render-pass transitions in TU3's sub_822F16D0. On the
// native renderer, vertices are copied to a separate GPU buffer. The 360's
// post-pass read-only guard on those transient pages is redundant. Horizon
// otherwise unmaps the pages and traps on every subsequent CPU read.
class RenderRings {
  struct Ring {
    uint32_t begin, end, bytes;
    uint32_t active = 0;
    uint32_t seen[4]{};
    unsigned next = 0;
  };
  Ring rings_[5] = {
      {0x822F1A88, 0x822F1DE4, 0x60000}, {0x822F1AA0, 0x822F1DFC, 0xC0000},
      {0x822F1ABC, 0x822F1E18, 0x2D000}, {0x822F1AD4, 0x822F1E30, 0x4800},
      {0x822F1AF4, 0x822F1E50, 0xF000},
  };

 public:
  template <typename Writable>
  bool Reuse(uint32_t lr, uint32_t address, uint32_t size, uint32_t prot, Writable writable) {
    for (auto& ring : rings_) {
      if (lr != ring.begin && lr != ring.end) continue;
      const auto active = ring.active;
      ring.active = 0;
      if (!address || size != ring.bytes || address > UINT32_MAX - (size - 1)) return false;
      if (lr == ring.end)
        return prot == 2 && active == address && writable(address, size);
      if (prot != 1028) return false;
      ring.active = address;
      for (const auto previous : ring.seen) {
        if (previous == address) return writable(address, size);
      }
      // The first READWRITE|WRITECOMBINE for each allocation always runs.
      ring.seen[ring.next++ % 4] = address;
      return false;
    }
    return false;
  }
};
}  // namespace ng2::nx
