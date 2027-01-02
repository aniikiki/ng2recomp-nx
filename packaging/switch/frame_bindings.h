#pragma once

#include "draw_words.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {

// A zero bit proves that no resolve has targeted this page since the
// maps were cleared. Aliases, erased targets and failed allocations can
// only add lookups. Never infer that a marked address is still current.
class ResolvePages {
  std::array<uint64_t, 2048> pages_{};  // 512 MiB in 4 KiB pages
  static constexpr uint32_t word(uint32_t address) { return (address >> 18) & 2047u; }
  static constexpr uint64_t bit(uint32_t address) { return uint64_t{1} << ((address >> 12) & 63u); }
 public:
  void record(uint32_t address) { pages_[word(address)] |= bit(address); }
  bool possible(uint32_t address) const { return (pages_[word(address)] & bit(address)) != 0; }
  void clear() { pages_.fill(0); }
};

// The surface map owns these slots. Its node addresses survive rehash,
// and a resolve may exchange the image inside a slot. Never cache the
// image itself. Invalidate the hints before erasing any map nodes.
template<class Owner>
class SurfaceBindings {
  struct Hint { uint64_t tag; Owner* owner; };
  std::array<Hint, 512> hints_{};
  static constexpr unsigned index(uint64_t tag) {
    const uint32_t base = (tag >> 32) & 4095;
    return ((base * 2654435761u) >> 24) | ((tag & 4) << 6);
  }

 public:
  // Only bits 3..31 of dims encode the width and height.
  static constexpr uint64_t key(uint32_t info, uint32_t dims, uint32_t msaa, bool depth) {
    return (uint64_t(info) << 32) | (dims & ~7u) | (msaa & 3u) | (depth ? 4u : 0u);
  }
  Owner* find(uint64_t tag) const {
    const auto& h = hints_[index(tag)];
    return h.tag == tag ? h.owner : nullptr;
  }
  void remember(uint64_t tag, Owner& owner) { hints_[index(tag)] = {tag, &owner}; }
  void invalidate() { hints_.fill({}); }
};

// Direct lookup for guest shader objects. The map still owns the objects.
// RunCreateShader replaces a matching slot while holding the draw mutex.
// A collision only costs a map lookup. Never keep a failed lookup.
template<class Shader>
class ShaderBindings {
  struct Slot {
    uint32_t address = 0;
    Shader* shader = nullptr;
  };
  std::array<Slot, 128> slots{};
  static constexpr unsigned index(uint32_t address) {
    return (address * 0x9e3779b1u) >> 25;
  }

 public:
  Shader* find(uint32_t address) const {
    const auto& slot = slots[index(address)];
    return slot.address == address ? slot.shader : nullptr;
  }

  void remember(uint32_t address, Shader* shader) {
    if (address && shader) slots[index(address)] = {address, shader};
  }
};

// Only the byte ranges needed to recheck the texture are retained.
// The key covers the complete six-word fetch. Unlocks
// and writes still use the existing content hashing and replacement path.
struct TextureFootprint {
  struct Span {
    uint64_t guestSize, mipsSize;
    uint32_t mipAddress, levelCount;
    bool operator==(const Span&) const = default;
  } span{};
  std::array<uint32_t, 6> words{};

  template<class Layout>
  static Span summarize(const Layout& l) {
    return {l.levels[0].size, l.mipsSize, l.mipAddress, l.levelCount};
  }

  template<class Fetch>
  bool matches(const Fetch& f) const {
    static_assert(sizeof(f) == sizeof(words));
    return span.guestSize && !std::memcmp(words.data(), &f, sizeof(words));
  }
  template<class Fetch>
  void remember(const Fetch& f, Span s) {
    static_assert(sizeof(f) == sizeof(words));
    std::memcpy(words.data(), &f, sizeof(words));
    span = s;
  }
};

// The texture map owns its nodes until renderer shutdown. Cache a node
// and its key, never its current image or descriptor. Exact descriptor
// matching is required even if two views name the same physical page.
// Unlocks and content checks still run on the live node.
template<class Texture>
class TextureDirectory {
  struct Slot {
    Texture* node = nullptr;
    uint64_t key = 0;
  };
  std::array<Slot, 1024> slots_{};
  static constexpr unsigned index(uint32_t address) {
    return ((address >> 12) * 0x9e3779b9u) >> 22;
  }

 public:
  template<class Fetch>
  Texture* find(uint32_t address, const Fetch& fetch, uint64_t& key) const {
    const auto& s = slots_[index(address)];
    if (!s.node || !s.node->footprint.matches(fetch)) return nullptr;
    key = s.key;
    return s.node;
  }

  void remember(uint32_t address, Texture& texture, uint64_t key) {
    slots_[index(address)] = {&texture, key};
  }
};

// Different textures can use the same immutable plume sampler. The key
// contains exactly the fetch fields used by GetSampler, plus its three
// overrides. A different base page only matters if it becomes zero.
class SamplerBindings {
 public:
  struct Key {
    uint32_t modes, lod;
    int32_t bias, aniso;
    bool operator==(const Key&) const = default;
  };

  template<class Fetch>
  static Key key(const Fetch& f, bool smooth, int32_t bias, int32_t aniso) {
    const uint32_t modes = uint32_t(f.clamp_x) | (uint32_t(f.clamp_y) << 3) |
        (uint32_t(f.clamp_z) << 6) | (uint32_t(f.mag_filter) << 9) |
        (uint32_t(f.min_filter) << 11) | (uint32_t(f.mip_filter) << 13) |
        (uint32_t(f.aniso_filter) << 15) | (uint32_t(f.base_address != 0) << 18) |
        (uint32_t(smooth) << 19);
    // Xenos mip_min_level is four bits and lod_bias is signed.
    return {modes, uint32_t(f.mip_min_level) | (uint32_t(f.lod_bias) << 4), bias, aniso};
  }

  struct Slot {
    Key key{};
    uint32_t index = 0;
    bool matches(const Key& k) const { return index && k == key; }
  };

  Slot& slot(const Key& k) {
    return slots_[((k.modes ^ k.lod) * 0x9e3779b9u) >> 27];
  }

 private:
  std::array<Slot, 32> slots_{};
};

// A game draw broadcasts one viewport and scissor to all its color
// attachments. Compare the original bits, including signed zero, depth
// range and the sign of the viewport height used for the deko3d flip.
template<class Viewport, class Scissor>
class DrawBindings {
  static_assert(std::is_trivially_copyable_v<Viewport> && std::is_trivially_copyable_v<Scissor>);
  Viewport viewport_{};
  Scissor scissor_{};
  uint32_t count_ = 0;
  uint32_t address_ = 0, bytes_ = 0, stride_ = 0;

 public:
  void invalidate() { count_ = 0; }

  bool matches(const Viewport& v, const Scissor& s, uint32_t n) const {
    return count_ && count_ == n &&
           std::memcmp(&viewport_, &v, sizeof(v)) == 0 &&
           std::memcmp(&scissor_, &s, sizeof(s)) == 0;
  }

  // Slot zero refers to the same guest allocation throughout the list.
  // Frame-local instance streams and draws without a stream pass stride 0.
  bool matchesVertex(uint32_t address, uint32_t bytes, uint32_t stride) const {
    return count_ && stride && stride_ == stride && address_ == address && bytes_ == bytes;
  }

  void remember(const Viewport& v, const Scissor& s, uint32_t n,
                uint32_t address = 0, uint32_t bytes = 0, uint32_t stride = 0) {
    std::memcpy(&viewport_, &v, sizeof(v));
    std::memcpy(&scissor_, &s, sizeof(s));
    count_ = n;
    address_ = address;
    bytes_ = bytes;
    stride_ = stride;
  }
};

// cache.py verifies all reads of binding 2 in the corresponding DKSH
// sources, including alpha-test variants. Preserve the full binding and
// all byte offsets. Never use this layout for declared or instanced fetches.
struct SharedUpload {
  static constexpr uint32_t bytes = 110 * 16, compactBytes = (4 + 4 + 3) * 16;
  static constexpr bool raw(uint32_t lo, uint32_t mid, uint32_t hi) {
    return !lo && !mid && !(hi & 0x01ffffffu) && (hi & 0x80000000u);
  }
  // Row 43 ends with the first *texture* fetch. It changes frequently
  // and is never read by these programs. Rows 88..91 supply the vertex
  // fetches only for programs without a native input layout. Fresh uploads
  // always populate all three spans, even for native inputs. This lets a
  // later raw consumer compare to the original snapshot after a reuse.
  static bool same(const void* a, const void* b, bool nativeInputs = false) {
    const auto* x = static_cast<const uint8_t*>(a);
    const auto* y = static_cast<const uint8_t*>(b);
#if defined(__aarch64__) && defined(__ARM_NEON)
    // Most changes are in the eight boolean words. Test them before
    // reading the remaining state or the optional raw fetches.
    const auto diff = [&](unsigned off) { return veorq_u8(vld1q_u8(x + off), vld1q_u8(y + off)); };
    const auto any = [](uint8x16_t v) { return vmaxvq_u32(vreinterpretq_u32_u8(v)) != 0; };
    if (any(vorrq_u8(diff(640), diff(656)))) return false;

    // Join the two eight-byte ends without reading the gaps. The last
    // raw load overlaps by eight bytes to stop exactly at byte 1464.
    const auto half = [&](unsigned off) { return veor_u8(vld1_u8(x + off), vld1_u8(y + off)); };
    const auto state = vorrq_u8(diff(672), vcombine_u8(half(688), half(1720)));
    auto bits = vorrq_u8(state, vorrq_u8(diff(1728), diff(1744)));
    if (!nativeInputs) {
      const auto fetch = vorrq_u8(vorrq_u8(diff(1408), diff(1424)), vorrq_u8(diff(1440), diff(1448)));
      bits = vorrq_u8(bits, fetch);
    }
    return !any(bits);
#else
    return !std::memcmp(x + 40 * 16, y + 40 * 16, 56) &&
           (nativeInputs || !std::memcmp(x + 88 * 16, y + 88 * 16, 56)) &&
           !std::memcmp(x + 1720, y + 1720, 40);
#endif
  }
  static void copy(uint8_t* dst, const void* data) {
    const auto* src = static_cast<const uint8_t*>(data);
    std::memcpy(dst + 40 * 16, src + 40 * 16, 4 * 16);  // booleans, alpha, offsets, guest
    std::memcpy(dst + 88 * 16, src + 88 * 16, 4 * 16);  // raw slots 89..95
    std::memcpy(dst + 107 * 16, src + 107 * 16, 3 * 16);  // NDC, scale, debug color
  }
};

// Plume reads texture and sampler words on the CPU. Keep these snapshots
// stable until the frame is retired, independent of the GPU upload.
template<bool Packed>
class MaterialWords {
 public:
  static constexpr uint32_t bytes = Packed ? DrawWords::bytes : (4 * 32 + 32) * sizeof(uint32_t);

  const uint8_t* capture(const void* shared) {
    if (last_ && same(last_, shared)) return last_;
    return last_ = store(shared);
  }

  // Hash only for placement. Reuse requires exact equality of both
  // variable planes in compact mode or all five in the full layout.
  template<class Shared>
  const uint8_t* captureMaterial(const Shared& shared) {
    // Stream runs of unique materials, retaining adjacent reuse.
    if (misses_ >= 64) return capture(&shared);
    const auto* t = shared.textureIndices[0];
    auto& words = materials_[(t[0] ^ (t[1] << 2)) & 127u];
    if (words && same(words, &shared)) {
      misses_ = 0;
      return words;
    }
    ++misses_;
    return words = store(&shared);
  }

  void reset() {
    used_ = 0;
    last_ = nullptr;
    misses_ = 0;
    materials_.fill(nullptr);
  }

 protected:
  uint8_t* store(const void* shared) {
    const auto index = used_ / perBlock;
    if (index == blocks_.size()) blocks_.push_back(std::make_unique_for_overwrite<Block>());
    auto* dst = blocks_[index]->words[used_++ % perBlock];
    if constexpr (Packed) {
      std::memcpy(dst, shared, DrawWords::stride);
      std::memcpy(dst + DrawWords::stride, static_cast<const uint8_t*>(shared) + 512, DrawWords::stride);
    } else {
      std::memcpy(dst, shared, bytes);
    }
    return dst;
  }

 private:
  static bool same(const uint8_t* prior, const void* shared) {
    if constexpr (Packed) {
      return !std::memcmp(prior, shared, DrawWords::stride) &&
             !std::memcmp(prior + DrawWords::stride, static_cast<const uint8_t*>(shared) + 512, DrawWords::stride);
    }
    return !std::memcmp(prior, shared, bytes);
  }
  static constexpr uint32_t perBlock = 64;
  struct alignas(64) Block {
    uint8_t words[perBlock][bytes];
  };
  uint32_t misses_ = 0;
  std::array<const uint8_t*, 128> materials_{};
  std::vector<std::unique_ptr<Block>> blocks_;
  const uint8_t* last_ = nullptr;
  uint32_t used_ = 0;
};

class BindingWords : public MaterialWords<false> {
 public:
  // Both inputs are immutable allocations from this frame's directory.
  // The order is significant: particles select slot zero or one in
  // submission order. A collision can only evict a lookup, not its data.
  const uint8_t* capturePair(const uint8_t* first, const uint8_t* second) {
    const auto key = (uintptr_t(first) >> 7) ^ (uintptr_t(second) >> 7) * 17u;
    auto& e = pairs_[key & (pairs_.size() - 1)];
    if (e.first == first && e.second == second) return e.words;
    auto* words = store(first);
    for (unsigned offset : {0u, 512u})
      std::memcpy(words + offset + 4, second + offset, 4);
    e = {first, second, words};
    return words;
  }

  // DrawScratch restores every inactive slot to fixed defaults. When
  // only slot zero is live, 1D aliases 2D and the sampler is the only
  // other variable word. Reuse the immutable CPU indices, never texture
  // contents or a descriptor set. Collisions allocate another snapshot.
  template<class Shared>
  const uint8_t* captureDraw(const Shared& shared, uint32_t slots) {
    if (slots != 1 || shared.textureIndices[0][0] != shared.textureIndices[3][0]) {
      return captureMaterial(shared);
    }
    const uint32_t texture = shared.textureIndices[0][0];
    const uint32_t sampler = shared.samplerIndices[0];
    auto& entry = singles_[(texture ^ (sampler * 17u)) & (singles_.size() - 1)];
    if (entry.words && entry.texture == texture && entry.sampler == sampler) return entry.words;
    entry = {texture, sampler, store(&shared)};
    return entry.words;
  }

  void reset() {
    MaterialWords::reset();
    singles_.fill({});
    pairs_.fill({});
  }

 private:
  struct Single {
    uint32_t texture, sampler;
    const uint8_t* words;
  };
  struct Pair { const uint8_t *first, *second, *words; };
  std::array<Pair, 64> pairs_{};
  std::array<Single, 128> singles_{};
};

// One worker owns the table. Group fetches by physical page so a resolve
// can forget every view of an address without a second hash table. Links
// and the 32 recent slots are one-based indices, stable across growth.
template<class Texture = void>
class FrameBindings {
 public:
  struct alignas(64) Entry {
    uint32_t words[6];
    uint32_t base, next;
    uint32_t descriptor = 0;
    bool valid = false;
    bool smooth = false;
    bool resident = false;
    uint32_t epoch = 0;
    int32_t bias = 0, aniso = 0;
    uint32_t sampler = UINT32_MAX;
    // The owning map never erases a node during rendering. Reuse only
    // its identity on an exact fetch. Neither a descriptor nor a layout
    // is implied by this pointer after a resolve, unlock or frame change.
    Texture* node = nullptr;

    bool matches(const void* fetch, uint32_t address) const {
      return base == address && !std::memcmp(words, fetch, sizeof(words));
    }
    bool sampled(bool normals, int32_t lod, int32_t filtering) const {
      return sampler != UINT32_MAX && smooth == normals && bias == lod && aniso == filtering;
    }
  };

  Entry& find(uint32_t slot, const void* fetch, uint32_t base, uint64_t frame, uint64_t unlock) {
    if (frame != frame_ || unlock != unlock_) {
      frame_ = frame;
      unlock_ = unlock;
      // Immutable sampler objects outlive a frame. Image descriptors
      // never do. Bound catalogue growth even across level transitions.
      if (++epoch_ == 0 || entries_.size() > 4096) {
        epoch_ = 1;
        recent_.fill({});
        heads_.fill(0);
        entries_.clear();
      }
    }
    auto& recent = recent_[slot];
    // A slot alternates between many materials. Test the address here
    // before touching the previous material's cache line. The catalogue
    // never replaces a key in place. Still compare all six fetch words.
    if (recent.base == base && recent.id &&
        !std::memcmp(entries_[recent.id - 1].words, fetch, sizeof(Entry::words)))
      return current(entries_[recent.id - 1]);
    auto& head = heads_[bucket(base)];
    for (uint32_t id = head; id; id = entries_[id - 1].next) {
      auto& entry = entries_[id - 1];
      if (entry.matches(fetch, base)) {
        recent = {id, base};
        return current(entry);
      }
    }
    auto& entry = entries_.emplace_back();
    std::memcpy(entry.words, fetch, sizeof(entry.words));
    entry.base = base;
    entry.next = head;
    entry.epoch = epoch_;
    head = uint32_t(entries_.size());
    recent = {head, base};
    return entry;
  }

  void forget(uint32_t base) {
    for (uint32_t id = heads_[bucket(base)]; id; id = entries_[id - 1].next) {
      auto& entry = entries_[id - 1];
      if (entry.base == base) entry.valid = false;
    }
  }

 private:
  Entry& current(Entry& e) const {
    if (e.epoch != epoch_) {
      e.epoch = epoch_;
      e.valid = false;
      if (!e.resident) e.sampler = UINT32_MAX;
    }
    return e;
  }
  uint32_t epoch_ = 0;
  static constexpr uint32_t bucket(uint32_t base) {
    // Fold high page bits so allocations 16 MiB apart do not all alias.
    return ((base >> 12) ^ (base >> 24)) & 4095u;
  }
  struct Recent { uint32_t id, base; };
  std::array<uint32_t, 4096> heads_{};
  std::array<Recent, 32> recent_{};
  std::vector<Entry> entries_;
  uint64_t frame_ = ~0ull, unlock_ = ~0ull;
};
}  // namespace ng2::nx
