#pragma once

#include <array>
#include <cstdint>

namespace ng2::nx {
// TU3 packs are arrays of 52-byte objects. Identify a few high-use arrays by
// their first texture shapes and relative page offsets, never guest pointers.
// A match only schedules speculative work. The real draw still has to match
// the entire texture key and the hash of the live base and all mip levels.
struct PackTexture {
  uint32_t format, width, height, page;
  bool operator==(const PackTexture&) const = default;
};

enum class TexturePhase { Opening, Exterior, Interior, Late };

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

template <typename Fetch>
class TextureSchedule {
  uint32_t next_ = 0, count_ = 0;
  PackPlan plan_;
  std::array<Fetch, kPackProbe> first_{};
  std::array<PackTexture, kPackProbe> head_{};

 public:
  template <typename Queue>
  void Observe(uint32_t object, const Fetch& f, Queue queue) {
    if (object != next_) {
      count_ = 0;
      plan_ = {};
    }
    next_ = object + 52;
    const uint32_t i = count_++;
    if (plan_.length) {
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
      plan_ = IdentifyPack(head_, count_);
      if (plan_.length)
        for (uint32_t n = 0; n < count_; ++n) queue(first_[n], plan_.phase);
    }
  }
};
}  // namespace ng2::nx
