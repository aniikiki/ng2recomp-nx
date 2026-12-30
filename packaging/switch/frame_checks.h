#pragma once
#include <array>
#include <atomic>
#include <cstdint>

namespace ng2::nx {

// Three bounded single-writer queues. Dropped and stale entries are hints,
// the replay path remains the authority and never waits for an answer.
template<class T, unsigned N> class CheckQueue {
  static_assert(N && !(N & (N - 1)));
  alignas(64) std::atomic<uint32_t> tail_{};
  alignas(64) std::atomic<uint32_t> head_{};
  alignas(64) T items_[N]{};
 public:
  bool empty() const {
    return tail_.load(std::memory_order_relaxed) == head_.load(std::memory_order_acquire);
  }
  bool push(const T& value) {
    const auto h = head_.load(std::memory_order_relaxed);
    if (h - tail_.load(std::memory_order_acquire) == N) return false;
    items_[h & (N - 1)] = value;
    head_.store(h + 1, std::memory_order_release);
    return true;
  }
  bool pop(T& value) {
    const auto t = tail_.load(std::memory_order_relaxed);
    if (t == head_.load(std::memory_order_acquire)) return false;
    value = items_[t & (N - 1)];
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }
};

class FrameChecks {
 public:
  static constexpr uint32_t interval = 8, limit = 128u << 10;
  static constexpr uint64_t combine(uint64_t image, uint64_t levels) {
    return image ^ (levels * 0x9E3779B97F4A7C15ull);
  }
  struct Texture {
    uint64_t key, hash;
    uint32_t base, bytes, mip, mipBytes;
    bool operator==(const Texture&) const = default;
    uint32_t size() const { return bytes + mipBytes; }
    bool eligible() const {
      return hash && base && bytes && !(base % 4096) && !(bytes % 4096) &&
             uint64_t(base) + bytes <= (512u << 20) &&
             (!mipBytes || (mip && !(mip % 4096) && !(mipBytes % 4096) &&
                            uint64_t(mip) + mipBytes <= (512u << 20))) &&
             bytes <= limit && mipBytes <= limit && size() >= 16384;
    }
    // Each part fits in the same scratch buffer. The caller rechecks the
    // handoff before every copy and before starting each bounded hash.
    template<class ReadHash>
    bool matches(ReadHash read) const {
      uint64_t image, levels = 0;
      return eligible() && read(base, bytes, image) &&
             (!mipBytes || read(mip, mipBytes, levels)) && combine(image, levels) == hash;
    }
  };
  struct Hint {
    uint64_t pass, logic;
    uint32_t load;
    Texture tex;
  };
  struct Job {
    Hint hint;
    uint64_t unlock;
    uint32_t boundary;
  };
  struct Producer {
    uint64_t pass{};
    uint32_t boundary{}, pulses{}, pending{};
  };
 private:
  // Index the most recent 256 messages by physical page. A stale index
  // or collision only loses a hint. Both readers check the complete
  // address and pass before accepting the entry.
  template<class Entry> struct Recent {
    uint8_t indices[8192]{};
    Entry entries[256]{};
    uint8_t next{};
    static uint32_t slot(uint32_t base) { return ((base >> 12) * 2654435769u) >> 19; }
    void insert(uint32_t base, const Entry& entry) {
      const auto i = next++;
      entries[i] = entry;
      indices[slot(base)] = i;
    }
    Entry& find(uint32_t base) { return entries[indices[slot(base)]]; }
  };
  CheckQueue<Hint, 256> hints_;
  CheckQueue<Job, 256> pending_, finished_;
  // Only the renderer issuing texture bindings reads this table.
  Recent<Hint> plans_[interval]{};
  uint64_t next_{};
  alignas(64) std::atomic<uint64_t> running_{};
  // Only the replayer reads or writes this state.
  alignas(64) Recent<Job> confirmed_{};
  uint64_t replay_{}, logic_{};
  uint32_t boundary_{};

 public:
  // Producer. Called at a recorded logic boundary.
  void start(Producer& p) {
    p = {++next_};
    running_.store(p.pass, std::memory_order_release);
    Hint hint;
    while (hints_.pop(hint)) {
      if (hint.pass >= p.pass && hint.pass - p.pass < interval)
        plans_[hint.pass % interval].insert(hint.tex.base, hint);
    }
  }
  // Only request a check when a real D3D binding refers to that address.
  template<class Generation, class Signal>
  bool bind(Producer& p, uint32_t base, uint32_t load, Generation generation, Signal signal) {
    if (!p.pass || !base) return false;
    auto& h = plans_[p.pass % interval].find(base);
    if (h.pass != p.pass || h.tex.base != base || h.load != load) return false;
    if (!pending_.push({h, generation(), p.boundary})) return false;
    h.pass = 0;
    p.pending += h.tex.size();
    if (p.pulses < 3 && p.pending >= (p.pulses ? 1024u << 10 : 384u << 10)) {
      ++p.pulses;
      p.pending = 0;
      signal();
    }
    return true;
  }

  // Logic thread. Stop claiming jobs before the worker releases the producer.
  bool queued() const { return !pending_.empty(); }
  template<class Check>
  bool help(Check check) {
    Job j;
    if (!pending_.pop(j)) return false;
    const auto valid = [&] { return running_.load(std::memory_order_acquire) == j.hint.pass; };
    if (valid() && check(j, valid) && valid()) finished_.push(j);
    return true;
  }

  // Draw worker. Invalidation or an unavailable result always means a
  // normal synchronous check with the current guest memory.
  void beginReplay(uint64_t pass, uint64_t logic) {
    replay_ = pass; logic_ = logic; boundary_ = 0;
  }
  void resolve() { ++boundary_; }
  void endReplay() {
    auto current = replay_;
    if (current) running_.compare_exchange_strong(current, 0, std::memory_order_acq_rel);
    replay_ = 0;
  }
  bool lookup(const Texture& tex, uint64_t logic, uint32_t load, uint64_t unlock) {
    if (!replay_ || logic_ != logic || !tex.eligible()) return false;
    Job j;
    while (finished_.pop(j)) {
      if (j.hint.pass == replay_) confirmed_.insert(j.hint.tex.base, j);
    }
    const auto& r = confirmed_.find(tex.base);
    return r.hint.pass == replay_ && r.boundary == boundary_ && r.unlock == unlock &&
           r.hint.logic == logic && r.hint.load == load && r.hint.tex == tex;
  }
  void remember(const Texture& tex, uint64_t logic, uint32_t load) {
    if (replay_ && logic_ == logic && tex.eligible())
      hints_.push({replay_ + interval, logic + interval, load, tex});
  }
};

extern FrameChecks frameChecks;
extern thread_local FrameChecks::Producer checkIssuer;
void NotifyChecks();
bool HelpCheck();
void BindCheck(uint32_t word);
}  // namespace ng2::nx
