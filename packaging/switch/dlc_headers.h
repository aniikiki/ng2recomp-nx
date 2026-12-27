#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sys/stat.h>

namespace ng2::nx {
// A TU3 mission re-enumerates the same four common Marketplace packages
// during play. Keep discovery live, caching only successful SDK header
// reads for this process. Never use this for saves or per-profile data.
class DlcHeaders {
  static constexpr size_t headerSize = 0x148;
  struct Entry {
    std::filesystem::path path;
    struct stat stamp{};
    std::array<uint8_t, headerSize> bytes{};
  };
  std::array<Entry, 8> entries{};
  size_t next = 0;
  std::mutex mutex;

  static bool same(const struct stat& a, const struct stat& b) {
#ifdef __linux__
    if (a.st_mtim.tv_nsec != b.st_mtim.tv_nsec || a.st_ctim.tv_nsec != b.st_ctim.tv_nsec)
      return false;
#endif
    return a.st_size == b.st_size && a.st_mtime == b.st_mtime && a.st_ctime == b.st_ctime &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino;
  }

 public:
  static constexpr bool common(uint64_t user, uint32_t title, uint32_t type) {
    return !user && title == 0x544307D5u && type == 2;
  }

  // Guard SDK rewrites even on SD filesystems with coarse timestamps.
  std::unique_lock<std::mutex> writing(const std::filesystem::path& path) {
    std::unique_lock lock(mutex);
    for (auto& e : entries) if (e.path == path) e.path.clear();
    return lock;
  }

  template<class Header, class Read>
  auto read(const std::filesystem::path& path, Header& out, Read load, bool& hit) {
    static_assert(sizeof(Header) == headerSize);
    hit = false;
    std::lock_guard lock(mutex);
    struct stat before{};
    // Both SDK layouts may append a four-byte license. Never cache that
    // license, a short header or a different on-disk format.
    if (stat(path.c_str(), &before) || !S_ISREG(before.st_mode) ||
        (before.st_size != headerSize && before.st_size != headerSize + sizeof(uint32_t))) {
      for (auto& e : entries) if (e.path == path) e.path.clear();
      return load();
    }
    for (auto& e : entries) {
      if (e.path != path) continue;
      if (!same(before, e.stamp)) {
        e.path.clear();
        break;
      }
      std::memcpy(&out, e.bytes.data(), headerSize);
      hit = true;
      return decltype(load()){};  // X_ERROR_SUCCESS
    }
    const auto status = load();
    struct stat after{};
    if (status == 0 && !stat(path.c_str(), &after) && same(before, after)) {
      auto& e = entries[next++ % entries.size()];
      e.path = path;
      e.stamp = after;
      std::memcpy(e.bytes.data(), &out, headerSize);
    }
    return status;
  }
};
}  // namespace ng2::nx
