// ng2 - Ninja Gaiden II static recompilation
//
// Reading guest memory from the renderer: big-endian loads from virtual and
// physical addresses.

#pragma once

#include <cstdint>
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#include "packaging/switch/asset_pages.h"
#endif

#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

namespace ng2::guest {

// Memory::TranslateVirtual's result without its calls: only the heap at
// 0xE0000000-0xFFCFFFFF has a host offset (a page, where the host's allocation
// granularity is over 4 KB: macOS on ARM), the same for the whole run.
struct Bases {
  uint8_t* virtualBase;
  uint8_t* physicalBase;
  uint32_t e0Offset;

  // A draw can take one reference to the immutable address bases. Translate
  // every field independently, including either edge of the biased view.
  uint8_t* Virtual(uint32_t address) const {
    return virtualBase + address +
           (address >= 0xE0000000u && address < 0xFFD00000u ? e0Offset : 0u);
  }
  uint8_t* Physical(uint32_t address) const {
    return physicalBase + (address & 0x1FFFFFFF);
  }
  uint32_t Load32(uint32_t address) const {
    return rex::byte_swap(*reinterpret_cast<const uint32_t*>(Virtual(address)));
  }
  uint16_t Load16(uint32_t address) const {
    return rex::byte_swap(*reinterpret_cast<const uint16_t*>(Virtual(address)));
  }
};
inline const Bases& GetBases() {
  static const Bases bases = [] {
    auto* memory = rex::Runtime::instance()->memory();
    return Bases{memory->virtual_membase(), memory->physical_membase(),
                 uint32_t(memory->TranslateVirtual<uint8_t*>(0xE0000000) -
                          (memory->virtual_membase() + 0xE0000000u))};
  }();
  return bases;
}

inline uint8_t* Virtual(uint32_t address) {
  return GetBases().Virtual(address);
}

inline uint8_t* Physical(uint32_t address) {
  return GetBases().Physical(address);
}

inline uint32_t Load32(uint32_t address) {
  return GetBases().Load32(address);
}

inline uint16_t Load16(uint32_t address) {
  return GetBases().Load16(address);
}

inline int32_t LoadS32(uint32_t address) {
  return int32_t(Load32(address));
}

inline float LoadFloat(uint32_t address) {
  uint32_t bits = Load32(address);
  float value;
  __builtin_memcpy(&value, &bits, sizeof(value));
  return value;
}

inline void Store32(uint32_t address, uint32_t value) {
  *reinterpret_cast<uint32_t*>(Virtual(address)) = rex::byte_swap(value);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  ng2::nx::AssetPages::guestWrite(GetBases().virtualBase, address, 4);
#endif
}

inline uint64_t Load64(uint32_t address) {
  return rex::byte_swap(*reinterpret_cast<const uint64_t*>(Virtual(address)));
}

inline void Store64(uint32_t address, uint64_t value) {
  *reinterpret_cast<uint64_t*>(Virtual(address)) = rex::byte_swap(value);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  ng2::nx::AssetPages::guestWrite(GetBases().virtualBase, address, 8);
#endif
}

// D3D device fields (docs/d3d-map-*.md).
namespace device {
constexpr uint32_t kRenderTargets = 0x3090;  // 4 x D3DSurface*
constexpr uint32_t kDepthStencil = 0x30A0;   // D3DSurface*
}  // namespace device

// A texture's GPUTEXTURE_FETCH_CONSTANT (6 dwords) sits at +28.
constexpr uint32_t kTextureFetchConstant = 28;

}  // namespace ng2::guest
