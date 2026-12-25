#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <new>
#include <utility>

namespace ng2::nx {

// Two synchronous TU3 reads enter the first gameplay second and the first
// pause respectively. A level load can evict both from the SDK range cache.
// Read them after installing DLC, before launching guest threads.
struct MissionReads {
  static constexpr size_t spriteBytes = 2363904;
  static constexpr size_t menuStart = 324468736;
  static constexpr size_t menuBytes = 9830400;

  struct Range {
    std::filesystem::path path;
    std::unique_ptr<uint8_t[]> bytes;
    size_t start = 0, length = 0;

    static std::filesystem::path normalized(const std::filesystem::path& path) {
      // libnx accepts sdmc:/... as an absolute device path even when
      // libstdc++ considers it relative. Never prefix the launch path.
      if (path.native().rfind("sdmc:/", 0) == 0 || path.is_absolute())
        return path.lexically_normal();
      std::error_code ec;
      auto result = std::filesystem::absolute(path, ec);
      return ec ? std::filesystem::path{} : result.lexically_normal();
    }

    bool load(const std::filesystem::path& source, size_t offset, size_t count) {
      bytes.reset();
      std::error_code ec;
      auto file = normalized(source);
      if (file.empty() || !std::filesystem::is_regular_file(file, ec)) return false;
      auto size = std::filesystem::file_size(file, ec);
      if (ec || offset > size || count > size - offset) return false;
      auto data = std::unique_ptr<uint8_t[]>(new (std::nothrow) uint8_t[count]);
      if (!data) return false;
      auto* f = std::fopen(file.c_str(), "rb");
      if (!f) return false;
      bool ok = std::fseek(f, long(offset), SEEK_SET) == 0 && std::fread(data.get(), 1, count, f) == count;
      std::fclose(f);
      if (!ok) return false;
      path = std::move(file);
      start = offset;
      length = count;
      bytes = std::move(data);
      return true;
    }
  };
  Range sprite, menu;
  bool trace = false;

  static constexpr bool candidate(size_t offset, size_t size) {
    return (!offset && size == spriteBytes) || (offset == menuStart && size == menuBytes);
  }
  const uint8_t* lookup(const std::filesystem::path& file, size_t offset, size_t size) const {
    if (!candidate(offset, size)) return nullptr;
    const auto& r = offset ? menu : sprite;
    if (!r.bytes || r.start != offset || r.length != size || r.path != Range::normalized(file))
      return nullptr;
    return r.bytes.get();
  }
};

// The launcher and VFS must share a single pair of immutable snapshots.
__attribute__((visibility("default"))) MissionReads& missionReads();
}  // namespace ng2::nx
