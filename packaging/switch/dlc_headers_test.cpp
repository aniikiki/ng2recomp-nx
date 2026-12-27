#include "dlc_headers.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

int main() {
  using ng2::nx::DlcHeaders;
  namespace fs = std::filesystem;
  static_assert(DlcHeaders::common(0, 0x544307D5u, 2));
  static_assert(!DlcHeaders::common(0, 0x544307D5u, 1));
  static_assert(!DlcHeaders::common(1, 0x544307D5u, 2));
  static_assert(!DlcHeaders::common(0, 0, 2));
  const auto dir = fs::temp_directory_path() / ("ng2-headers-" + std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(dir));
  DlcHeaders cache;
  const auto path = dir / "package.header";
  using Record = std::array<uint8_t, 0x148>;
  auto write = [&](uint8_t value, bool license) {
    auto guard = cache.writing(path);
    Record data;
    data.fill(value);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), data.size());
    if (license) out.write("mask", 4);
    assert(out.good());
  };
  auto probe = [&](int status, bool cached, uint8_t expected = 0) {
    Record data{};
    bool hit = false;
    const auto result = cache.read(path, data, [&] {
      assert(!cached);
      std::ifstream file(path, std::ios::binary);
      return file.read(reinterpret_cast<char*>(data.data()), data.size()) ? 0 : 2;
    }, hit);
    assert(result == status && hit == cached);
    if (!result) for (auto b : data) assert(b == expected);
  };
  probe(2, false);
  for (bool license : {true, false}) {
    write(42, license);
    probe(0, false, 42);
    probe(0, true, 42);
    std::thread concurrent([&] { probe(0, true, 42); });
    probe(0, true, 42);
    concurrent.join();
    write(67, license);
    probe(0, false, 67);
    probe(0, true, 67);
    fs::resize_file(path, 16);
    probe(2, false);
    fs::remove(path);
    probe(2, false);
  }
  fs::remove(dir);
  std::puts("Common TU3 DLC headers, concurrent reads, missing files, rewrites and licenses passed");
}
