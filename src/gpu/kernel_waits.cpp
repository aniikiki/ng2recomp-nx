// ng2 - Ninja Gaiden II static recompilation
//
// Kernel wait profiler (NG2_PROFILE=1), split from src/gpu/video.cpp.

#include "gpu/kernel_waits.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>

namespace ng2::video {

// With NG2_PROFILE, every 5 s: where the game's threads block in the kernel
// (sleeps, events, semaphores, critical sections), by thread and by the game
// code that waits (the address of its call). The game's threads wait for each
// other there, so a frame that is slow while no thread is busy shows up here.
namespace kernel_waits {
namespace {
struct Entry {
  const char* name;
  uint32_t call;
  int64_t ns;
  uint32_t count;
};
// A critical section waited for: who held it as the wait began, and where.
struct Held {
  uint32_t holder;  // (its handle: the thread names end with it, "(F8000080)"; 0 unknown)
  uint32_t holderCall, cs;
  int64_t ns;
  uint32_t count;
};
struct Buffer {
  std::mutex mutex;
  uint32_t tid = 0;
  std::unordered_map<uint64_t, Entry> entries;
  std::map<std::tuple<uint32_t, uint32_t, uint32_t>, Held> held;  // (holder, its call, lock)
};
std::mutex g_mutex;
std::vector<std::shared_ptr<Buffer>> g_buffers;

// A thread's name by id, looked up when reported (a new thread starts with
// its creator's name and the game names it after).
std::string ThreadName(uint32_t tid) {
  std::string name;
#if defined(_WIN32)
  using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
  static const auto getDescription = reinterpret_cast<GetDescription>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
  HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, DWORD(tid));
  if (thread) {
    PWSTR wide = nullptr;
    if (getDescription && SUCCEEDED(getDescription(thread, &wide)) && wide) {
      int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
      if (bytes > 1) {
        name.resize(size_t(bytes - 1));
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, name.data(), bytes, nullptr, nullptr);
      }
      LocalFree(wide);
    }
    CloseHandle(thread);
  }
#else
  if (FILE* f = std::fopen(fmt::format("/proc/self/task/{}/comm", tid).c_str(), "r")) {
    char text[64] = {};
    if (std::fgets(text, sizeof(text), f)) {
      name = text;
      while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) {
        name.pop_back();
      }
    }
    std::fclose(f);
  }
#endif
  return name.empty() ? fmt::format("thread {}", tid) : name;
}

uint32_t CurrentThreadId() {
#if defined(_WIN32)
  return uint32_t(GetCurrentThreadId());
#elif defined(__APPLE__)
  uint64_t tid = 0;
  pthread_threadid_np(nullptr, &tid);
  return uint32_t(tid);
#else
  return uint32_t(gettid());
#endif
}

Buffer& Mine() {
  thread_local std::shared_ptr<Buffer> mine;
  if (!mine) {
    mine = std::make_shared<Buffer>();
    mine->tid = CurrentThreadId();
    std::lock_guard lock(g_mutex);
    g_buffers.push_back(mine);
  }
  return *mine;
}
}  // namespace

void ObserveLock(uint32_t holderHandle, uint32_t holderLr, uint32_t cs, int64_t ns) {
  Buffer& mine = Mine();
  uint32_t call = holderLr ? holderLr - 4 : 0;
  std::lock_guard lock(mine.mutex);
  auto& held = mine.held[{holderHandle, call, cs}];
  held.holder = holderHandle, held.holderCall = call, held.cs = cs, held.ns += ns, held.count++;
}

void Observe(const char* name, uint32_t lr, uint32_t, int64_t ns) {
  Buffer& buffer = Mine();
  auto* mine = &buffer;
  std::lock_guard lock(mine->mutex);
  uint32_t call = lr - 4;
  auto& entry = mine->entries[(uint64_t(call) << 32) ^ uint64_t(uintptr_t(name))];
  entry.name = name, entry.call = call, entry.ns += ns, entry.count++;
}

void Report() {
  static bool started = false;
  static auto last = std::chrono::steady_clock::now();
  if (!started) {
    started = true;
    const char* off = std::getenv("NG2_PROFILE_KERNEL");  // (0: not timed)
    if (!off || std::strcmp(off, "0") != 0) {
      rex::SetWaitObserver(&Observe);
      rex::SetLockObserver(&ObserveLock);
    }
    return;
  }
  auto now = std::chrono::steady_clock::now();
  double seconds = std::chrono::duration<double>(now - last).count();
  if (seconds < 5.0) {
    return;
  }
  last = now;
  const uint32_t self = CurrentThreadId();
  struct Row {
    double ms;
    std::string text;
  };
  std::vector<Row> rows, heldRows;
  std::lock_guard lock(g_mutex);
  for (auto& buffer : g_buffers) {
    std::lock_guard bufferLock(buffer->mutex);
    if (buffer->entries.empty() && buffer->held.empty()) {
      continue;
    }
    std::string thread = ThreadName(buffer->tid);
    if (buffer->tid == self) {
      thread += " (renderer)";
    }
    for (auto& [key, entry] : buffer->entries) {
      double ms = entry.ns / 1e6 / seconds;
      if (ms >= 2.0) {
        const char* name = entry.name;
        if (std::strncmp(name, "__imp__", 7) == 0) {
          name += 7;
        }
        rows.push_back({ms, fmt::format("{}: {} at {:08X} {:.0f} ({:.0f} a second)", thread, name,
                                        entry.call, ms, entry.count / seconds)});
      }
    }
    buffer->entries.clear();
    for (auto& [key, held] : buffer->held) {
      double ms = held.ns / 1e6 / seconds;
      if (ms >= 2.0) {
        heldRows.push_back({ms, held.holder ? fmt::format("{} for {:08X} (its last call at {:08X}; lock {:08X}) {:.0f} ({:.0f} a second)",
                                                         thread, held.holder, held.holderCall, held.cs, ms,
                                                         held.count / seconds)
                                             : fmt::format("{} for a thread that had let go (lock {:08X}) {:.0f} ({:.0f} a second)",
                                                         thread, held.cs, ms, held.count / seconds)});
      }
    }
    buffer->held.clear();
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ms > b.ms; });
  std::string line;
  for (size_t i = 0; i < rows.size() && i < 24; i++) {
    line += fmt::format("{}{}", i ? "; " : " ", rows[i].text);
  }
  if (!line.empty()) {
    REXLOG_INFO("kernel waits, ms each second:{}", line);
  }
  // (critical sections: the waiting thread, the one that held it and its last call)
  std::sort(heldRows.begin(), heldRows.end(), [](const Row& a, const Row& b) { return a.ms > b.ms; });
  line.clear();
  for (size_t i = 0; i < heldRows.size() && i < 12; i++) {
    line += fmt::format("{}{}", i ? "; " : " ", heldRows[i].text);
  }
  if (!line.empty()) {
    REXLOG_INFO("locks waited for, ms each second:{}", line);
  }
}
}  // namespace kernel_waits

}  // namespace ng2::video
