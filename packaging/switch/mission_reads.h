#pragma once
#include "archive_reads.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <thread>
#include <condition_variable>
#include <mutex>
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

    bool load(const std::filesystem::path& source, size_t offset, size_t count,
              const std::atomic<bool>* cancel = nullptr) {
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
      bool ok = std::fseek(f, long(offset), SEEK_SET) == 0;
      size_t done = 0;
      while (ok && done < count) {
        if (cancel && cancel->load(std::memory_order_relaxed)) { ok = false; break; }
        constexpr size_t chunk = 512 * 1024;
        size_t n = cancel && count - done > chunk ? chunk : count - done;
        ok = std::fread(data.get() + done, 1, n, f) == n;
        done += n;
      }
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
  ArchiveReads archives;
  bool trace = false;

  // The first playable seconds of TU3 chapter 1 issue these exact reads.
  // Keep the gap in cmn.ng2. Never satisfy a nearby or partial request.
  struct Region { const char* name; size_t start, bytes; };
  static constexpr std::array<Region, 5> chapter{{
      {"other_rtm.ng2", 1802240, 6057984}, {"s_chap_01.ng2", 199000064, 26200064},
      {"cmn.ng2", 66945024, 8077312}, {"cmn.ng2", 75038720, 2129920},
      {"cmn.ng2", 77168640, 2504704}}};
  static constexpr size_t chapterIndex(size_t offset, size_t size) {
    for (size_t i = 0; i != chapter.size(); ++i)
      if (chapter[i].start == offset && chapter[i].bytes == size) return i;
    return chapter.size();
  }

  std::filesystem::path disc;
  std::array<std::atomic<uint8_t*>, chapter.size()> published{};
  std::atomic<bool> cancel{};
  std::thread reader;

  // Start the reader during scenario setup. Do not compete for SD bandwidth
  // while the opening's decoder, music and first scene are starting.
  std::mutex startMutex;
  std::condition_variable start;
  bool allowed = false;
  void allowChapterReads() {
    {
      std::lock_guard lock(startMutex);
      allowed = true;
    }
    start.notify_one();
  }
  void cancelChapter() {
    cancel.store(true, std::memory_order_relaxed);
    allowChapterReads();  // also wake a reader if the opening was skipped
  }
  void beginChapter(void (*setup)() = nullptr) {
    if (disc.empty() || reader.joinable()) return;
    try {
      reader = std::thread([this, setup] {
        if (setup) setup();
        {
          std::unique_lock lock(startMutex);
          start.wait(lock, [this] { return allowed; });
        }
        for (size_t i = 0; i != chapter.size() && !cancel.load(); ++i) {
          const auto& r = chapter[i];
          Range range;
          if (range.load(disc / r.name, r.start, r.bytes, &cancel) && !cancel.load())
            published[i].store(range.bytes.release(), std::memory_order_release);
        }
      });
    } catch (const std::system_error&) {
      // No worker available. Normal VFS reads remain authoritative.
    }
  }
  std::unique_ptr<uint8_t[]> takeChapter(const std::filesystem::path& path,
                                        size_t offset, size_t size) {
    const auto i = chapterIndex(offset, size);
    if (i == chapter.size() || !published[i].load(std::memory_order_acquire) ||
        Range::normalized(path) != disc / chapter[i].name) return {};
    // Only the winning reader owns the snapshot. Release after its copy.
    return std::unique_ptr<uint8_t[]>(published[i].exchange(nullptr, std::memory_order_acquire));
  }
  void stop() {
    archives.stop();
    cancelChapter();
    if (reader.joinable()) reader.join();
    for (auto& p : published) delete[] p.exchange(nullptr);
  }
  ~MissionReads() { stop(); }

  static constexpr bool candidate(size_t offset, size_t size) {
    return (!offset && size == spriteBytes) || (offset == menuStart && size == menuBytes) ||
           chapterIndex(offset, size) != chapter.size();
  }
  const uint8_t* lookup(const std::filesystem::path& file, size_t offset, size_t size) const {
    if (!candidate(offset, size)) return nullptr;
    const auto& r = offset ? menu : sprite;
    if (!r.bytes || r.start != offset || r.length != size || r.path != Range::normalized(file))
      return nullptr;
    return r.bytes.get();
  }
};

// The launcher and VFS must share the same immutable snapshots.
__attribute__((visibility("default"))) MissionReads& missionReads();
}  // namespace ng2::nx
