#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ng2::nx {

// The SDK reports uniform permissions starting at the first 4 KiB page.
// Its backing chunks are multiples of 2 MiB. A resolve or a shadow page
// can span at most two chunks, and their aliases need not be adjacent.
template <typename ReadOnly, typename Alias>
const uint8_t* ReadOnlySpan(uint8_t* source, uint32_t size, ReadOnly readOnly, Alias alias) {
  if (!size || size > (256u << 10)) return nullptr;
  const size_t offset = reinterpret_cast<uintptr_t>(source) & 4095;
  if (!readOnly(source - offset, size + offset)) return nullptr;
  const auto* first = alias(source);
  // The SDK cannot change backing within a single mapped page.
  if (!first || size <= 4096 - offset) return first;
  const auto* last = alias(source + size - 1);
  if (!last || reinterpret_cast<uintptr_t>(last) != reinterpret_cast<uintptr_t>(first) + size - 1)
    return nullptr;
  return first;
}

// The SDK checks all pages in a uniform span under one lock. Limit the
// walk to 64 pages at a time, well below one 2 MiB backing block. A span
// can cross one block boundary. Fall back to per-page aliases in that case
// if the two blocks aren't adjacent. Never read the physical window itself.
template <typename Readable, typename Alias>
bool CopyReadablePages(uint8_t* dst, uint8_t* src, uint32_t bytes, Readable readable, Alias alias) {
  constexpr uint32_t page = 4096;
  if (reinterpret_cast<uintptr_t>(src) % page) return false;
  while (bytes) {
    uint32_t n = std::min(bytes, 64 * page);
    const size_t span = readable(src, n);
    if (span < page || span % page) return false;
    if (span < n) n = static_cast<uint32_t>(span);
    const auto* first = alias(src);
    if (!first) return false;
    const auto* last = n > page ? alias(src + n - 1) : first;
    if (!last) return false;
    if (n > page && reinterpret_cast<uintptr_t>(last) != reinterpret_cast<uintptr_t>(first) + n - 1) {
      for (uint32_t i = 0; i < n; i += page) {
        const auto* ptr = i ? alias(src + i) : first;
        if (!ptr) return false;
        std::memcpy(dst + i, ptr, std::min(page, n - i));
      }
    } else {
      std::memcpy(dst, first, n);
    }
    dst += n;
    src += n;
    bytes -= n;
  }
  return true;
}

}  // namespace ng2::nx
