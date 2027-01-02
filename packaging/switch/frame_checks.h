#pragma once
#include <array>
#include <atomic>
#include <cstdint>

namespace ng2::nx {

// Bounded single-writer queues. Dropped and stale entries are hints,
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

// The producer already knows how many commands have not reached replay
// when Swap is recorded. Use a full validation cycle to avoid reacting
// to the distribution of large streams across its four phases. A slow
// readback means the GPU was behind. Leave bandwidth to it for one cycle.
class ReplayPressure {
  static constexpr uint32_t phases = 4;
  uint32_t pending_[phases]{}, cursor_{}, quiet_{};
  std::atomic<bool> gpuBlocked_{};
 public:
  void readback(int64_t ns) {
    if (ns > 250'000) gpuBlocked_.store(true, std::memory_order_relaxed);
  }
  // The next two operations are serialized by the draw producer lock.
  void submitted(uint64_t pending) {
    pending_[cursor_++ % phases] = pending > 1024 ? 1024 : uint32_t(pending);
  }
  bool begin() {
    if (gpuBlocked_.load(std::memory_order_relaxed) &&
        gpuBlocked_.exchange(false, std::memory_order_relaxed)) quiet_ = phases;
    if (quiet_) {
      --quiet_;
      return false;
    }
    uint32_t sum = 0;
    for (auto n : pending_) sum += n;
    return sum > 96 * phases;
  }
};

class FrameChecks {
 public:
  static constexpr uint32_t interval = 8, limit = 128u << 10;
  static constexpr uint32_t streamInterval = 4, streamLimit = 768u << 10;
  static constexpr uint32_t streamBudget = 3u << 20;
  static constexpr bool streamRange(uint32_t base, uint32_t bytes) {
    return base && !(base % 4096) && bytes >= (64u << 10) && bytes <= streamLimit &&
           !(bytes % 4) && uint64_t(base) + bytes <= (512u << 20);
  }
  static constexpr uint64_t combine(uint64_t image, uint64_t levels) {
    return image ^ (levels * 0x9E3779B97F4A7C15ull);
  }
  struct Texture {
    uint64_t key, hash;
    uint32_t base, bytes, mip, mipBytes;
    // A primary stream uses the shadow stamp as its key and has no mips.
    bool stream = false;
    static Texture primary(uint32_t base, uint32_t bytes, uint64_t hash, uint64_t stamp) {
      return {stamp, hash, base, bytes, 0, 0, true};
    }
    bool operator==(const Texture&) const = default;
    uint32_t size() const { return bytes + mipBytes; }
    // A page check reads only the cards. The scratch buffer limit applies
    // exclusively to work sent to the copy-and-hash helper.
    bool textureRange(uint32_t minimum = 16384) const {
      return !stream && hash && base && bytes && !(base % 4096) && !(bytes % 4096) &&
             uint64_t(base) + bytes <= (512u << 20) &&
             (!mipBytes || (mip && !(mip % 4096) && !(mipBytes % 4096) &&
                            uint64_t(mip) + mipBytes <= (512u << 20))) &&
             size() >= minimum;
    }
    bool eligible() const {
      if (stream) return (hash & 1) && !mip && !mipBytes && streamRange(base, bytes);
      return bytes <= limit && mipBytes <= limit && textureRange();
    }
    // Each part fits in the same scratch buffer. The caller rechecks the
    // handoff before every copy and before starting each bounded hash.
    template<class ReadHash>
    bool matches(ReadHash read) const {
      uint64_t image, levels = 0;
      if (stream) return eligible() && read(base, bytes, image) && (image | 1) == hash;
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
    uint32_t streamBytes{};
    uint64_t streams{}, lastBinding{}, textures{};
  };
  ReplayPressure pressure;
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
  CheckQueue<Job, 64> streams_;
  // A draw that has already reached replay must not leave a large hash
  // running on the logic thread. A collision only cancels optional work.
  alignas(64) std::atomic<uint64_t> consumed_[64]{};
  static uint32_t bucket(uint32_t base) { return Recent<Hint>::slot(base) >> 7; }
  // A synchronous read already started on the replay thread. The helper
  // can drop that hint before copying the first page. A collision can
  // only lose a hint, never supply a digest or validate an upload.
  alignas(64) std::atomic<uint64_t> fallback_[256]{};
  alignas(64) std::atomic<uint64_t> skipped_{};
  static uint32_t slot(uint32_t base) { return Recent<Hint>::slot(base) >> 5; }
  static uint64_t tag(const Texture& t, uint64_t pass) {
    return t.key ^ (pass * 0x9E3779B97F4A7C15ull);
  }
  // Only the renderer issuing bindings accesses these tables.
  Recent<Hint> plans_[interval]{};
  uint64_t planned_[interval]{}, texturePlans_[interval]{};
  uint64_t next_{};
  alignas(64) std::atomic<uint64_t> running_{};
  // Only the replayer reads or writes this state.
  alignas(64) Recent<Job> confirmed_{};
  uint64_t replay_{}, logic_{};
  uint32_t boundary_{};
  bool streamReplay_{};

 public:
  // Producer. Called at a recorded logic boundary.
  void start(Producer& p, bool allowStreams = true) {
    p = {++next_};
    running_.store(p.pass, std::memory_order_release);
    Hint hint;
    while (hints_.pop(hint)) {
      if (hint.pass >= p.pass && hint.pass - p.pass < interval) {
        const auto i = hint.pass % interval;
        plans_[i].insert(hint.tex.base, hint);
        auto& mask = hint.tex.stream ? planned_[i] : texturePlans_[i];
        mask |= uint64_t{1} << bucket(hint.tex.base);
      }
    }
    const auto i = p.pass % interval;
    if (allowStreams) p.streams = planned_[i];
    p.textures = texturePlans_[i];
    planned_[i] = texturePlans_[i] = 0;
  }
  // This producer owns the whole plan until its next start(). It can
  // reject unrelated bindings before touching the hint table or reading
  // the load generation. Never clear a bit on a hit. Other textures may
  // share the bucket and still need the full check below.
  static bool texturePlanned(const Producer& p, uint32_t base) {
    return p.textures & (uint64_t{1} << bucket(base));
  }
  // Only request a check when a real D3D binding refers to that address.
  template<class Generation, class Signal>
  bool bind(Producer& p, uint32_t base, uint32_t load, Generation generation, Signal signal) {
    if (!p.pass || !base) return false;
    auto& h = plans_[p.pass % interval].find(base);
    if (h.pass != p.pass || h.tex.base != base || h.tex.stream || h.load != load) return false;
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

  // Slot 95 must actually be bound. Producer and replay can both be
  // ahead of a hint, in which case the ordinary check runs unchanged.
  template<class Generation, class Signal>
  bool bindStream(Producer& p, uint32_t base, uint32_t bytes, uint32_t load,
                  Generation generation, Signal signal) {
    if (!p.pass || !(p.streams & (uint64_t{1} << bucket(base))) ||
        !streamRange(base, bytes) || p.streamBytes + bytes > streamBudget) return false;
    auto& h = plans_[p.pass % interval].find(base);
    if (h.pass != p.pass || !h.tex.stream || h.tex.base != base || h.tex.bytes != bytes ||
        h.load != load || consumed_[bucket(base)].load(std::memory_order_acquire) == p.pass) return false;
    if (!streams_.push({h, generation(), p.boundary})) return false;
    h.pass = 0;
    if (!p.streamBytes && p.pulses < 3) {
      ++p.pulses;
      signal();
    }
    p.streamBytes += bytes;
    return true;
  }

  // Texture jobs have priority. The stream reader checks for a missed
  // deadline between blocks and before publishing the result.
  bool queued() const { return !pending_.empty() || !streams_.empty(); }
  bool textureQueued() const { return !pending_.empty(); }
  template<class Check>
  bool help(Check check, bool texturesOnly = false, bool measure = false) {
    Job j;
    if (!pending_.pop(j) && (texturesOnly || !streams_.pop(j))) return false;
    const auto valid = [&] {
      return running_.load(std::memory_order_acquire) == j.hint.pass &&
             (!j.hint.tex.stream || consumed_[bucket(j.hint.tex.base)].load(std::memory_order_acquire) != j.hint.pass);
    };
    if (!valid()) return true;
    const auto& t = j.hint.tex;
    if (!t.stream && fallback_[slot(t.base)].load(std::memory_order_relaxed) == tag(t, j.hint.pass)) {
      if (measure) skipped_.fetch_add(t.size(), std::memory_order_relaxed);
      return true;
    }
    if (check(j, valid) && valid()) finished_.push(j);
    return true;
  }

  // Draw worker. Invalidation or an unavailable result always means a
  // normal synchronous check with the current guest memory.
  void beginReplay(uint64_t pass, uint64_t logic, bool allowStreams = true) {
    replay_ = pass; logic_ = logic; boundary_ = 0;
    streamReplay_ = allowStreams;
  }
  bool streamReplay() const { return streamReplay_; }
  void fallback(const Texture& t, uint64_t logic) {
    if (replay_ && logic_ == logic && !t.stream)
      fallback_[slot(t.base)].store(tag(t, replay_), std::memory_order_relaxed);
  }
  // Counts queued bytes discarded between reports, on the helper's
  // clock. This is not a per-draw or per-frame timing measurement.
  uint64_t takeSkipped() { return skipped_.exchange(0, std::memory_order_relaxed); }
  void resolve() { ++boundary_; }
  void endReplay() {
    auto current = replay_;
    if (current) running_.compare_exchange_strong(current, 0, std::memory_order_acq_rel);
    replay_ = 0;
    streamReplay_ = false;
  }
  bool lookup(const Texture& tex, uint64_t logic, uint32_t load, uint64_t unlock) {
    if (!replay_ || logic_ != logic || !tex.eligible()) return false;
    if (tex.stream) consumed_[bucket(tex.base)].store(replay_, std::memory_order_release);
    Job j;
    while (finished_.pop(j)) {
      if (j.hint.pass == replay_) confirmed_.insert(j.hint.tex.base, j);
    }
    const auto& r = confirmed_.find(tex.base);
    return r.hint.pass == replay_ && r.boundary == boundary_ && r.unlock == unlock &&
           r.hint.logic == logic && r.hint.load == load && r.hint.tex == tex;
  }
  void remember(const Texture& tex, uint64_t logic, uint32_t load) {
    const auto delay = tex.stream ? streamInterval : interval;
    if (replay_ && logic_ == logic && tex.eligible())
      hints_.push({replay_ + delay, logic + delay, load, tex});
  }
};

extern FrameChecks frameChecks;
extern constinit thread_local FrameChecks::Producer checkIssuer;
void NotifyChecks();
bool HelpCheck();
void QueueTextureCheck(FrameChecks::Producer& issuer, uint32_t base);
inline void BindCheck(uint32_t word) {
  const auto base = __builtin_bswap32(word) & ~4095u;
  if (FrameChecks::texturePlanned(checkIssuer, base)) QueueTextureCheck(checkIssuer, base);
}
void BindStream(uint32_t address, uint32_t bytes);
}  // namespace ng2::nx
