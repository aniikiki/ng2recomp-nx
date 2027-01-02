#pragma once

#include <array>
#include <cstdint>

namespace ng2::nx {
// The TU3 chapter card exposes the HUD for four input updates between
// closing the menu and starting event 3. Keep the already prepared images
// across that transition. This affects only resource lifetime, never input,
// the streaming flag or the cutscene and gameplay clocks.
struct ChapterHud {
  uint32_t load = 0;
  unsigned updates = 0;
  bool release(uint32_t generation, bool playing, bool chapterStart, uint16_t event) {
    if (generation != load || !playing) {
      load = generation;
      updates = 0;
    }
    return playing && (!chapterStart || event != 0xffff || ++updates > 4);
  }
};

// Stage table entries 58..108 are the mission scenarios. Only recognised
// pack layouts are queued and live contents are always checked at first use.
constexpr bool MissionLoad(uint32_t scenario) { return scenario >= 58 && scenario <= 108; }

// TU3 packs are arrays of 52-byte objects. Identify a few high-use arrays by
// their first texture shapes and relative page offsets, never guest pointers.
// A match only schedules speculative work. The real draw still has to match
// the entire texture key and the hash of the live base and all mip levels.
struct PackTexture {
  uint32_t format, width, height, page;
  bool operator==(const PackTexture&) const = default;
};

enum class TexturePhase { Opening, Exterior, Interior, Late, MissionEnemy };

// Room streaming is independent of the loading profiles below. Spend
// spare draw-worker time only on small packs. Timings never determine
// which image the real draw sees.
struct StreamBudget {
  static constexpr unsigned capacity = 512, images = 48, bytes = 3u << 20;
  static constexpr unsigned maxNs = 250'000, cooldown = 60;
  static constexpr unsigned perSwap = 128u << 10, age = 180;
  static constexpr unsigned probes = 6, holdFrames = 1800;
  static constexpr bool retain(unsigned count, uint64_t size) {
    return count && count <= 64 && size <= (6u << 20);
  }
  static constexpr bool candidate(uint32_t format, uint32_t width, uint32_t height) {
    if (format < 18 || format > 20 || width > 4096 || height > 4096) return false;
    const unsigned size = ((width+3)/4) * ((height+3)/4) * (format == 18 ? 8u : 16u);
    return size >= 8192 && size <= perSwap;
  }
  static constexpr bool spare(int64_t start, int64_t end, bool readback) {
    return !readback && start > 0 && end >= start && end-start < 11'000'000;
  }
  static constexpr bool fits(uint64_t size, uint64_t ready, unsigned count) {
    return size && size <= perSwap && ready <= bytes-size && count < images;
  }
};

// Large, dense runs of BC images can become visible together. Observe
// only allocation order and physical extent, never stage or asset IDs.
// A run is a hint for loading. It cannot validate a texture at draw time.
struct TexturePacks {
  static constexpr unsigned run = 32, pending = 128, images = 96;
  static constexpr unsigned bytes = 8u << 20, perSwap = 640u << 10;
  // Leave room for several independently visible groups. Mip padding
  // is charged separately to the hard byte limit at preparation time.
  static constexpr unsigned maxRunBytes = bytes / 4;
  static constexpr unsigned lifetime = 90 * 60;
  static constexpr bool fits(uint64_t size, uint64_t held, unsigned count) {
    return size && size <= perSwap && held <= bytes - size && count < images;
  }
  static constexpr bool live(uint32_t current, uint32_t epoch, uint64_t now, uint64_t since) {
    return (epoch & 1u) && current && (current | 1u) == epoch && now >= since &&
           now - since < lifetime;
  }
};

template<class Fetch>
class TexturePackProbe {
  uint32_t load_{}, first_{}, last_{}, count_{};
  uint64_t bytes_{};
  std::array<Fetch, TexturePacks::run> images_{};
 public:
  // Bound the entire run before admitting it. Ignore a trailing partial
  // run and never split a long scenery array into smaller candidates.
  template<class Offer>
  void observe(uint32_t load, const Fetch& f, bool bc, Offer offer) {
    const uint32_t page = f.base_address & 0x1ffffu;
    if (!bc || !page || load != load_ || page < first_ || page > last_) {
      if (load == load_ && count_ >= 4 && count_ <= images_.size() &&
          bytes_ >= (1u << 20) && bytes_ <= TexturePacks::maxRunBytes)
        offer(images_, count_);
      load_ = load;
      count_ = 0;
      bytes_ = 0;
      if (!bc || !page) return;
    }
    const uint64_t blocks = uint64_t(f.size_2d.width / 4 + 1) * (f.size_2d.height / 4 + 1);
    const uint64_t size = blocks * (uint32_t(f.format) == 18 ? 8 : 16);
    const uint32_t pages = (size + 4095) / 4096;
    // Allow room for mipmaps and allocation alignment.
    first_ = page + pages;
    last_ = page + 2 * pages + 8;
    if (count_ <= images_.size()) {
      if (count_ < images_.size()) images_[count_] = f;
      ++count_;
      bytes_ += size;
    }
  }
};

// Track base-level page boundaries of confirmed loads, never mip aliases.
// A large, cold pack can otherwise consume the entire CPU staging budget.
// Proximity is only a scheduling hint. It never authorizes a cache hit.
class TextureNeighborhood {
  static constexpr uint32_t pages = (512u << 20) >> 12, radius = 8;
  using Marks = std::array<uint64_t, pages/64>;
  Marks starts{}, ends{};
  uint32_t serial = 0;
  bool known = false;

  static bool valid(uint32_t base, uint64_t bytes) {
    return bytes && !(base & 4095) && base < (pages << 12) && bytes <= (pages << 12) - base;
  }
  static void mark(Marks& map, unsigned page) {
    map[page >> 6] |= uint64_t{1} << (page & 63);
  }
  static bool has(const Marks& map, unsigned page) {
    return page < pages && (map[page >> 6] & (uint64_t{1} << (page & 63)));
  }

 public:
  void note(uint32_t load, uint32_t base, uint64_t bytes) {
    if (!valid(base, bytes)) return;
    if (serial != (load >> 1)) {
      starts.fill(0);
      ends.fill(0);
      serial = load >> 1;
    }
    known = true;
    const uint32_t first = base >> 12, end = first + ((bytes + 4095) >> 12);
    for (unsigned i = 0; i <= radius; ++i) {
      if (first >= i) mark(starts, first-i);
      if (end+i < pages) mark(ends, end+i);
    }
  }
  bool active(uint32_t load) const { return known && serial == (load >> 1); }
  bool near(uint32_t load, uint32_t base, uint64_t bytes) const {
    if (!active(load) || !valid(base, bytes)) return false;
    const uint32_t first = base >> 12, end = first + ((bytes + 4095) >> 12);
    return has(ends, first) || has(starts, end);
  }
};

// One TU3 enemy can reach its first draw at swap 24 or around swap 51.
// Reserve only part of the existing mission cache for that later use.
// The reservation lasts for one load and cannot grow as entries are used.
struct MissionEnemyWindow {
  static constexpr uint32_t normalSwaps = 24, lastSwap = 56;
  uint32_t marked = 0, bytes = 0;

  bool mark(uint32_t size) {
    if (!size || marked >= 28 || size > (2u << 20) - bytes) return false;
    bytes += size;
    ++marked;
    return true;
  }
};

// Release up to six unused textures per swap. Chapter loads pass zero.
// A retained texture is still matched by full key and live contents.
template<class Ready, class Retire>
void RetireStageTextures(Ready& ready, uint32_t missionSwap, Retire retire) {
  const bool keepEnemy = missionSwap && missionSwap <= MissionEnemyWindow::lastSwap;
  unsigned retired = 0;
  for (auto it = ready.begin(); it != ready.end() && retired < 6;) {
    if (keepEnemy && it->second.enemy) {
      ++it;
      continue;
    }
    retire(it->second);
    it = ready.erase(it);
    ++retired;
  }
}

struct PackPlan {
  uint32_t length = 0;
  TexturePhase phase = TexturePhase::Opening;
};

// Three TU3 arrays start with four identical BC3 descriptors. One switches
// format at the fifth entry, another ends at nine. Wait for a unique prefix.
constexpr uint32_t kPackProbe = 10;
inline PackPlan IdentifyPack(const std::array<PackTexture, kPackProbe>& head, uint32_t count) {
  constexpr uint32_t bc1 = 18, bc3 = 20;
  if (count == 5 || count == kPackProbe) {
    const uint32_t prefix = count == 5 ? 4 : kPackProbe;
    for (uint32_t i = 0; i < prefix; ++i)
      if (head[i] != PackTexture{bc3,128,128,4 * i}) return {};
    if (count == kPackProbe) return {384, TexturePhase::Late};
    if (head[4] == PackTexture{bc1,128,128,16}) return {92, TexturePhase::Late};
    return {};
  }
  if (count == 2 && head[0] == PackTexture{bc1,128,128,0} &&
      head[1] == PackTexture{bc1,256,128,2}) return {2};
  if (count == 4 && head[0] == PackTexture{bc1,256,256,0} &&
      head[1] == PackTexture{bc1,256,256,8} && head[2] == PackTexture{bc1,256,256,16}) {
    if (head[3] == PackTexture{bc1,128,128,24}) return {12};
    if (head[3] == PackTexture{bc3,256,256,24}) return {50, TexturePhase::Interior};
  }
  if (count == 4 && head[0] == PackTexture{bc3,128,128,0} &&
      head[1] == PackTexture{bc3,512,512,4} && head[2] == PackTexture{bc3,512,512,100} &&
      head[3] == PackTexture{bc1,256,256,196}) return {15, TexturePhase::Interior};
  if (count != 3) return {};
  struct Pack {
    uint32_t length;
    PackTexture a, b, c;
    TexturePhase phase = TexturePhase::Opening;
  };
  static constexpr Pack hints[] = {
      {170, {bc3,64,64,0},    {bc1,256,256,4},   {bc1,128,128,12}},
      {360, {bc1,128,128,0},  {bc1,128,128,2},   {bc1,256,512,4}},
      {354, {bc1,256,512,0},  {bc1,512,512,26},  {bc1,128,128,74}},
      { 26, {bc1,128,128,0},  {bc3,256,256,2},   {bc3,256,256,18}},
      {  4, {bc3,128,128,0},  {bc1,256,256,4},   {bc1,128,128,20}},
      {  8, {bc3,64,64,0},    {bc3,64,64,4},     {bc1,64,64,8}},
      { 18, {bc1,64,64,0},    {bc3,128,128,2},   {bc3,128,128,6}, TexturePhase::Interior},
      {  4, {bc3,128,128,0},  {bc3,128,128,4},   {bc1,128,128,8}, TexturePhase::Interior},
      {  9, {bc1,1024,1024,0},{bc3,1024,1024,128},{bc1,1024,1024,384}, TexturePhase::Interior},
      { 18, {bc3,1024,1024,0},{bc3,1024,1024,256},{bc3,1024,1024,512}, TexturePhase::Interior},
      { 23, {bc1,128,128,0},  {bc1,128,256,2},   {bc1,128,128,6}, TexturePhase::Late},
      {  3, {bc3,128,128,0},  {bc1,128,128,4},   {bc3,128,128,6}, TexturePhase::Late},
      { 10, {bc1,256,256,0},  {bc1,256,256,8},   {bc1,128,128,20}, TexturePhase::Interior},
      { 10, {bc1,512,256,0},  {bc1,128,128,26},  {bc1,128,128,28}, TexturePhase::Interior},
      { 15, {bc1,256,256,0},  {bc1,256,256,8},   {bc1,64,64,20}, TexturePhase::Interior},
      {  3, {bc1,1024,1024,0},{bc3,512,512,128}, {bc1,1,1,192}, TexturePhase::Interior},
  };
  for (const Pack& p : hints)
    if (head[0] == p.a && head[1] == p.b && head[2] == p.c) return {p.length, p.phase};
  return {};
}

// The mission loader relocates over a thousand entries. The first big
// effect pack alone can fill the entire preparation budget. Match the
// arena, costume and enemy arrays by relative BC pages instead. A custom
// pack with another layout remains eligible for normal on-demand upload.
inline PackPlan IdentifyMissionPack(const std::array<PackTexture, kPackProbe>& head, uint32_t count) {
  if (count != 3) return {};
  struct Pack {
    uint32_t length;
    PackTexture a, b, c;
    TexturePhase phase = TexturePhase::Opening;
  };
  constexpr Pack hints[] = {
      { 24, {20,512,1024,0}, {20,256,128,128}, {20,256,256,136}},
      { 10, {20,64,64,0},    {20,128,64,4},    {18,128,128,8}},
      {  7, {18,64,512,0},   {18,256,256,8},   {20,64,64,16}},
      {203, {18,128,128,0},  {18,128,128,2},   {18,128,128,4}},
      { 18, {20,128,128,0},  {20,512,512,4},   {20,512,256,100}},
      {  5, {18,64,64,0},    {18,128,256,2},   {18,256,256,6}},
      { 28, {18,256,256,0},  {18,256,256,8},   {18,256,256,16}, TexturePhase::MissionEnemy},
      // The next two waves of TU3 enemy textures first appear at
      // gameplay offsets 10 and 23. The existing 24-swap hold covers
      // both. Do not enqueue the unused final entry of the 39-slot pack.
      { 15, {20,128,128,0},  {20,512,512,4},   {20,512,512,100}},
      {  6, {20,128,64,0},   {18,128,64,4},    {18,256,128,6}},
      { 38, {20,128,128,0},  {18,512,512,4},   {20,512,512,36}},
      {  4, {18,512,512,0},  {20,256,256,32},  {18,256,256,48}},
  };
  for (const auto& p : hints)
    if (head[0] == p.a && head[1] == p.b && head[2] == p.c) return {p.length, p.phase};
  return {};
}

// Mission 09's first shot uses 109 of the 150 arena descriptors, one
// common sprite and five props. The prop and large effects arrays have
// identical prefixes, so also check the individual relative pages.
inline bool MissionOpeningTexture(const std::array<PackTexture, kPackProbe>& h, uint32_t i,
                             const PackTexture& t) {
  if (h[0] == PackTexture{18,256,256,0} && h[1] == PackTexture{20,128,128,8} &&
      h[2] == PackTexture{20,64,64,12})
    return i == 20 || (i >= 39 && i <= 147 && i != 93);
  if (i == 3 && h[0] == PackTexture{20,256,128,0} && h[1] == PackTexture{20,256,128,8} &&
      h[2] == PackTexture{20,128,128,16}) return t == PackTexture{20,128,128,20};
  if (h[0] != PackTexture{20,128,128,0} || h[1] != PackTexture{20,128,128,4} ||
      h[2] != PackTexture{20,128,128,8}) return false;
  switch (i) {
    case 52:  return t == PackTexture{18,1024,1024,384};
    case 124: return t == PackTexture{20,512,256,1160};
    case 136: return t == PackTexture{18,512,256,1234};
    case 140: return t == PackTexture{20,512,128,1294};
    case 141: return t == PackTexture{20,256,256,1310};
    // Only these eight slots from the shared 424-entry effects array
    // join the second wave. Match the layout as well as the slot index.
    case 256: return t == PackTexture{20,128,128,1114};
    case 257: return t == PackTexture{18,64,64,1118};
    case 260: return t == PackTexture{20,64,64,1128};
    case 262: return t == PackTexture{20,64,64,1136};
    case 273: return t == PackTexture{20,128,128,1180};
    case 275: return t == PackTexture{20,128,128,1188};
    case 276: return t == PackTexture{20,128,128,1192};
    case 277: return t == PackTexture{20,128,128,1196};
    default: return false;
  }
}

// The opening scenery and the shared effect array both begin with small
// BC3 images. Buffer only the distinguishing prefix. Never schedule the
// 424-entry effect array just because the first three images matched.
constexpr uint32_t kSceneryPrefix = 24;
template<typename Fetch>
bool MissionScenery(const std::array<Fetch, kSceneryPrefix>& first) {
  auto shape = [&](unsigned i) {
    const auto& f = first[i];
    return PackTexture{uint32_t(f.format), f.size_2d.width + 1u, f.size_2d.height + 1u,
                       uint32_t(f.base_address) - first[0].base_address};
  };
  if (shape(21) != PackTexture{18,1024,512,84} || shape(22) != PackTexture{18,512,512,148} ||
      shape(23) != PackTexture{18,512,1024,196}) return false;
  for (unsigned i = 0; i < 21; ++i)
    if (shape(i) != PackTexture{20,128,128,i * 4}) return false;
  return true;
}

template <typename Fetch>
class TextureSchedule {
  uint32_t next_ = 0, count_ = 0;
  PackPlan plan_;
  uint32_t mission_ = 0;
  std::array<Fetch, kSceneryPrefix> first_{};
  std::array<PackTexture, kPackProbe> head_{};

 public:
  template <typename Queue>
  void Observe(uint32_t object, const Fetch& f, Queue queue, uint32_t mission = 0) {
    if (object != next_ || mission_ != mission) {
      mission_ = mission;
      count_ = 0;
      plan_ = {};
    }
    next_ = object + 52;
    const uint32_t i = count_++;
    // Keep the two established wave profiles. In other stages, identical
    // enemy packs can first appear far past the 24/56-swap retention window.
    const bool waves = mission == 61 || mission == 62;
    if (mission && !plan_.length && i >= 3) {
      if (!waves) {
        if (i < first_.size()) {
          first_[i] = f;
          if (i + 1 == first_.size() && MissionScenery(first_)) {
            plan_ = {42};
            for (const auto& image : first_) queue(image, plan_.phase);
          }
        }
        return;
      }
      const PackTexture t{uint32_t(f.format), f.size_2d.width + 1u, f.size_2d.height + 1u,
                          uint32_t(f.base_address) - first_[0].base_address};
      if (MissionOpeningTexture(head_, i, t)) queue(f, TexturePhase::Opening);
      return;
    }
    if (plan_.length) {
      if (mission && plan_.length == 42 && i == 39) return;
      // Skip the long unused runs in the arena array. Any texture
      // requested by another camera or costume still loads on demand.
      if (mission && plan_.length == 203 &&
          ((i >= 15 && i <= 32) || (i >= 66 && i <= 78) || (i >= 122 && i <= 138) ||
           (i >= 175 && i <= 181) || (i >= 183 && i <= 196))) return;
      // The 15-slot enemy array has an unused 1x1 placeholder.
      if (mission && plan_.length == 15 && i == 13) return;
      // Only these three regions of the shared 384-entry pack were
      // sampled in the opening. Leave the rest to normal first use.
      if (plan_.length == 384 && i > 40 && (i < 104 || i > 106) &&
          (i < 177 || i > 185)) return;
      // In the last TU3 pack the night exterior sits between two groups
      // used in the very first shot. Prepare those groups first when the
      // player advances past the chapter card as soon as it is ready.
      const bool night = plan_.length == 354 && i >= 226 && i < 297;
      if (i < plan_.length) queue(f, night ? TexturePhase::Exterior : plan_.phase);
    } else if (i < head_.size()) {
      first_[i] = f;
      head_[i] = {uint32_t(f.format), f.size_2d.width + 1u, f.size_2d.height + 1u,
                  uint32_t(f.base_address) - first_[0].base_address};
      plan_ = mission ? IdentifyMissionPack(head_, count_) : IdentifyPack(head_, count_);
      if (mission && !waves) {
        // The common costume, weapon and accessory arrays are first-use
        // resources. Leave the last costume variant and later waves cold.
        if (plan_.length == 24) plan_.length = 23;
        else if (plan_.length != 10 && plan_.length != 7) plan_ = {};
      }
      if (plan_.length)
        for (uint32_t n = 0; n < count_; ++n) queue(first_[n], plan_.phase);
    }
  }
};
}  // namespace ng2::nx
