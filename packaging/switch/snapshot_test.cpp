// Run in the Linux build with --wrap=memcpy. Mutate the guest bytes just
// after the first copy, without racing a second thread or relying on timing.
#include <cstddef>
#include <cstdint>
static void Mutate(const void* src, size_t n);
#define NG2_NX_TEST_AFTER_LINE_LOAD Mutate
#include "src/gpu/switch_shadow.h"

#include <cassert>
#include <cstdio>

namespace {
uint8_t* watched;
bool changed;
}

extern "C" void* __real_memcpy(void*, const void*, size_t);
static void Mutate(const void* src, size_t n) {
  if (watched && src == watched) {
    std::memset(watched, 0xBB, n);
    watched = nullptr;
    changed = true;
  }
}

extern "C" void* __wrap_memcpy(void* dst, const void* src, size_t n) {
  void* result = __real_memcpy(dst, src, n);
  Mutate(src, n);
  return result;
}

// Retain variable-length memcpy calls as in the game's late upload.
__attribute__((noinline)) static void Snapshot(ng2::video::SwitchShadow& shadow, uint32_t address,
                                              uint8_t* source, uint8_t* upload, uint32_t size) {
  shadow.UploadSnapshot(address, source, upload, size,
                    [](uint8_t*, uint32_t) -> const uint8_t* { return nullptr; });
}

int main() {
  ng2::video::SwitchShadow shadow;
  constexpr uint32_t address = 0x1B9F5000;
  for (uint32_t size : {237u, 2336u, 4096u, 16383u, 16384u, 16385u, 48000u, 48013u}) {
    std::vector<uint8_t> source(size, 0xAA), upload(size);
    watched = source.data();
    changed = false;
    Snapshot(shadow, address, source.data(), upload.data(), size);
    assert(changed && source.front() == 0xBB);
    const auto* cached = shadow.Read(address, size);
    assert(cached[0] == 0xAA && !std::memcmp(cached, upload.data(), size));
  }
  std::puts("OK: the cached guest copy and GPU upload use the same snapshot");
}
