#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ng2::nx {

// Hints come from TU3's size query and file request, before the caller
// enters the kernel. The game's exact path and range still decide the hit.
struct ArchiveReads {
  static constexpr unsigned budget = 24u << 20, chunk = 256u << 10, files = 5099;
  static constexpr bool eligible(uint64_t bytes) {
    return bytes >= chunk && bytes <= (12u << 20) && !(bytes & 2047);
  }
  struct Region {
    uint32_t offset = 0, bytes = 0;
    uint16_t archive = 0, next = files;
  };
  struct Request {
    Region region;
    std::unique_ptr<uint8_t[]> data;
    std::atomic<unsigned> ready{};
    std::atomic<bool> cancel{};
    bool started = false;
    explicit Request(Region region) : region(region) {}
  };
  using Ref = std::shared_ptr<Request>;
  std::array<Region, files> index{};
  std::array<std::filesystem::path, 19> paths;
  std::array<Ref, 12> queue;
  std::mutex mutex;
  std::condition_variable wake;
  std::thread worker;
  std::atomic<bool> running{};
  unsigned used = 0;
  uint64_t issued = 0, hits = 0, bytes = 0;

  bool build(const std::filesystem::path& disc, const std::vector<uint8_t>& toc) {
    bool ok = true;
    auto word = [&](uint64_t i) -> uint32_t {
      if (i + 4 > toc.size() || (i & 3)) { ok = false; return 0; }
      return (uint32_t(toc[i]) << 24) | (uint32_t(toc[i+1]) << 16) |
             (uint32_t(toc[i+2]) << 8) | toc[i+3];
    };
    const char* fixed[] = {"cmn.ng2", "char.ng2", nullptr, "rtm.ng2", "other.ng2", "other_rtm.ng2"};
    unsigned archive = 0;
    for (unsigned slot = 0; slot < 6 && ok; ++slot) {
      for (unsigned a = 0; a < (slot == 2 ? 14u : 1u) && ok; ++a, ++archive) {
        char name[24];
        std::snprintf(name, sizeof(name), "s_chap_%02u.ng2", a + 1);
        paths[archive] = disc / (fixed[slot] ? fixed[slot] : name);
        auto table = [&](unsigned i) {
          return word(uint64_t(word(uint64_t(word(i * 4)) + slot * 4)) + a * 4);
        };
        uint64_t ids = table(0), offsets = table(2), sizes = table(3);
        unsigned count = table(1), previous = files;
        if (count > files) return false;
        for (unsigned j = 0; j < count && ok; ++j) {
          unsigned id = word(ids + j * 4), at = word(offsets + j * 4), n = word(sizes + j * 4);
          if (id >= files || !n || index[id].bytes || uint64_t(at) + n > INT32_MAX) {
            previous = files;
            continue;
          }
          index[id] = {at, n, uint16_t(archive), files};
          if (previous < files) index[previous].next = uint16_t(id);
          previous = id;
        }
      }
    }
    return ok && archive == paths.size();
  }

  void start(const std::filesystem::path& disc, void (*setup)() = nullptr) {
    if (disc.empty() || worker.joinable()) return;
    std::error_code ec;
    auto name = disc / "pack_img.bin";
    auto n = std::filesystem::file_size(name, ec);
    if (ec || !n || n > 1024 * 1024) return;
    std::vector<uint8_t> toc(n);
    auto* f = std::fopen(name.c_str(), "rb");
    if (!f) return;
    bool ok = std::fread(toc.data(), 1, n, f) == n;
    std::fclose(f);
    index.fill({});
    if (!ok || !build(disc, toc)) return;
    running = true;
    try {
      worker = std::thread([this, setup] {
        if (setup) setup();
        while (running) {
          Ref req;
          {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] {
              if (!running) return true;
              for (auto& r : queue) {
                if (!r || r->started) continue;
                r->started = true;
                req = r;
                return true;
              }
              return false;
            });
          }
          if (!req) break;
          read(*req);
        }
      });
    } catch (const std::system_error&) {
      running = false;
    }
  }
  void read(Request& r) {
    const auto& region = r.region;
    r.data.reset(new (std::nothrow) uint8_t[region.bytes]);
    if (!r.data || r.cancel) return;
    auto* f = std::fopen(paths[region.archive].c_str(), "rb");
    if (!f) return;
    if (!std::fseek(f, long(region.offset), SEEK_SET)) {
      for (unsigned n = 0; n < region.bytes && !r.cancel; ) {
        unsigned size = std::min(chunk, region.bytes - n);
        if (std::fread(r.data.get() + n, 1, size, f) != size) break;
        n += size;
        r.ready.store(n, std::memory_order_release);
      }
    }
    std::fclose(f);
  }
  void hint(unsigned id, unsigned following = 0) {
    if (id >= files || !running) return;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock || !running) return;
    bool added = false;
    for (unsigned i = 0; i <= following && id < files; ++i) {
      const auto& r = index[id];
      id = r.next;
      if (!eligible(r.bytes)) continue;
      Ref* empty = nullptr;
      bool known = false;
      for (auto& job : queue) {
        if (!job) {
          if (!empty) empty = &job;
        } else if (job->region.archive == r.archive && job->region.offset == r.offset) {
          known = true;
          break;
        }
      }
      if (known || !empty || r.bytes > budget - used) continue;
      *empty = std::make_shared<Request>(r);
      used += r.bytes;
      ++issued;
      added = true;
    }
    lock.unlock();
    if (added) wake.notify_one();
  }
  // Never wait for speculative I/O. Stop the worker at a chunk boundary.
  // The caller may use the published prefix and read the suffix itself.
  Ref take(const std::filesystem::path& path, uint64_t offset, size_t size, unsigned& prefix) {
    prefix = 0;
    if (!eligible(size) || !running) return {};
    std::lock_guard lock(mutex);
    for (auto& item : queue) {
      if (!item || item->region.bytes != size || item->region.offset != offset ||
          paths[item->region.archive] != path) continue;
      auto req = std::move(item);
      req->cancel = true;
      used -= req->region.bytes;
      prefix = req->ready.load(std::memory_order_acquire);
      if (prefix) {
        ++hits;
        bytes += prefix;
        return req;
      }
      break;
    }
    return {};
  }
  void clear() {
    std::lock_guard lock(mutex);
    for (auto& r : queue) {
      if (r) r->cancel = true;
      r.reset();
    }
    used = 0;
  }
  void stop() {
    running = false;
    clear();
    wake.notify_one();
    if (worker.joinable()) worker.join();
  }
  ~ArchiveReads() { stop(); }
};
}  // namespace ng2::nx
