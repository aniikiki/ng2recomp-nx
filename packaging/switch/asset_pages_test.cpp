#include "asset_pages.h"
#include "index_cache.h"
#include <cassert>
#include <memory>
#include <thread>
#include <vector>

using namespace ng2::nx;
using State = AssetPages::State;
using Range = AssetPages::Range;
using Proof = AssetPages::Proof;

static void TestIndices() {
  auto table = std::make_unique<AssetPages>();
  static constexpr unsigned page = AssetPages::page, addr = 0x330000;
  static constexpr Range root{addr, 16 * page}, sub{addr + 6 * page - 2, page + 6};
  const auto shape = AssetPages::indexShape(root.bytes);
  assert(shape && shape != root.bytes && shape != AssetPages::blockShape(18, 15, 15));
  assert(!AssetPages::indexShape(3) && !AssetPages::indexShape(65535));
  uint32_t epoch = 4;
  uint64_t tick = 12;
  AssetPages::IndexProof ok{epoch, addr, root.bytes, tick};
  auto state = [&](const auto& proof, Range ib, Range slice) {
    return table->checkIndices(nullptr, epoch, ib, slice, tick, proof);
  };
  const AssetPages::IndexProof empty{};
  assert(state(empty, root, sub) == State::Untracked);
  table->relocated(epoch + 1, addr, shape);
  assert(state(empty, root, sub) == State::Verify && state(ok, root, sub) == State::Reuse);
  assert(state(ok, {addr, root.bytes - 2}, sub) == State::Untracked);
  assert(state(ok, root, {sub.address - 1, sub.bytes}) == State::Untracked);
  assert(state(ok, root, {addr - 2, sub.bytes}) == State::Untracked);
  assert(state(ok, root, {addr + root.bytes - 2, 4}) == State::Untracked);
  assert(state(ok, root, {sub.address, ~1u}) == State::Untracked);
  tick += 16;
  assert(state(ok, root, sub) == State::Verify);
  for (auto view : {0xa0000000u, 0xc0000000u, 0xe0000000u - page}) {
    for (auto at : {addr, sub.address - page, sub.address, sub.address + 2, sub.address + sub.bytes - 1}) {
      epoch += 2;
      table->relocated(epoch + 1, addr, shape);
      ok = {epoch, addr, root.bytes, tick};
      assert(state(empty, root, sub) == State::Verify && state(ok, root, sub) == State::Reuse);
      MarkGuestStore(nullptr, view + at);
      assert(state(ok, root, sub) == State::Dirty && state(empty, root, sub) == State::Dirty);
    }
  }
  IndexCache cache;
  std::vector<uint8_t> in(sub.bytes, 0x32), shadow(IndexCache::capacity), mapped(shadow.size());
  epoch += 2;
  table->relocated(epoch + 1, addr, shape);
  State seen{};
  auto draw = [&] {
    seen = State::Untracked;
    return cache.store(0, sub.address, in.data(), sub.bytes, shadow.data(), mapped.data(), false,
      [&](const AssetPages::IndexProof& proof, AssetPages::IndexProof& next) {
        seen = state(proof, root, sub);
        if (seen == State::Verify) next = {epoch, addr, root.bytes, tick};
        return seen == State::Reuse;
      });
  };
  auto initial = draw();
  assert(!initial.reused && initial.offset != IndexCache::miss);
  assert(draw().reused && seen == State::Verify);
  assert(draw().reused && seen == State::Reuse);
  tick += 16;
  assert(draw().reused && seen == State::Verify);
  MarkGuestStore(nullptr, 0xa0000000u + sub.address + sub.bytes - 1);
  in.back() = 0xfa;
  assert(draw().offset == IndexCache::miss && seen == State::Dirty);
  const auto fresh = draw();
  assert(!fresh.reused && fresh.offset != initial.offset);
  assert(mapped[initial.offset + sub.bytes-2] == 0x32 && mapped[fresh.offset + sub.bytes-2] == 0xfa);
  assert(draw().reused && seen == State::Dirty);
  epoch += 2;
  table->relocated(epoch + 1, addr, shape);
  in.front()++;
  assert(draw().offset == IndexCache::miss && seen == State::Verify);
  assert(!draw().reused && draw().reused && seen == State::Verify);
}

static void TestRefresh() {
  static_assert(sizeof(Proof) == 40);
  for (uint32_t period : {4u, 8u}) {
    for (uint64_t tick : {0ull, 1234ull, 0x100000023ull}) {
      std::array<uint32_t, 8> counts{};
      for (uint32_t p = 2; p < 4098; ++p) {
        const Range block{p * 4096, 16384};
        const Proof first{2, tick, block, {}, 19, period};
        const uint32_t dt = first.firstCheck;
        assert(dt && !(dt % period) && dt <= period * 8);
        assert(first.fresh(tick + dt - 1, period) && !first.fresh(tick + dt, period));
        assert(!first.fresh(tick - 1, period));
        ++counts[dt / period - 1];
        const Proof next{2, tick + dt, block, {}, 19};
        assert(next.fresh(next.frame + 8 * period - 1, period));
        assert(!next.fresh(next.frame + 8 * period, period));
        assert(!next.matches(4, block, {}, 19) && !next.matches(2, block, {}, 20));
      }
      for (auto count : counts) assert(count >= 480 && count <= 544);
    }
  }
}

static void TestSmallTextures() {
  auto pages = std::make_unique<AssetPages>();
  constexpr uint32_t page = AssetPages::page;
  constexpr Range base{0x1500000, 2 * page}, levels{0x21a0000, 6 * page};
  uint32_t load = 2;
  for (auto format : {18u, 20u}) {
    const auto shape = AssetPages::blockShape(format, 127, 127);
    for (Range tail : {Range{}, levels}) {
      for (auto view : {0xa0000000u, 0xc0000000u, 0xe0000000u - page}) {
        for (auto offset : {base.address, base.address + base.bytes - 1,
                            tail.address, tail.address + tail.bytes - 1}) {
          if (!tail.bytes && (!offset || offset == ~0u)) continue;
          load += 2;
          pages->relocated(load + 1, base.address, shape);
          auto state = [&](uint32_t frame, Proof proof) {
            return pages->check(nullptr, load, shape, frame, 8, proof, base, tail, 77);
          };
          Proof proof{load, 12, base, tail, 77};
          assert(state(12, {}) == State::Verify);
          assert(state(75, proof) == State::Reuse);
          assert(state(76, proof) == State::Verify);
          assert(state(18, {load, 12, base, tail, 78}) == State::Verify);
          MarkGuestStore(nullptr, view + offset);
          assert(state(21, proof) == State::Dirty);
          assert(state(21, {}) == State::Dirty);
        }
      }
    }
  }
  for (auto key : {base.bytes, AssetPages::indexShape(base.bytes), AssetPages::blockShape(6, 127, 127)}) {
    load += 2;
    pages->relocated(load + 1, base.address, key);
    assert(pages->check(nullptr, load, key, 0, 8, {}, base, {}, 77) == State::Untracked);
  }
  const auto shape = AssetPages::blockShape(18, 127, 127);
  assert(!AssetPages::smallTexture(shape, {base.address, page}, levels));
  assert(!AssetPages::smallTexture(shape, base, {levels.address, 1}));
}

int main() {
  TestSmallTextures();
  TestRefresh();
  TestIndices();
  auto table = std::make_unique<AssetPages>();
  auto& a = *table;
  constexpr uint32_t page = 4096, base = 0x1234000, bytes = 65536;
  constexpr Range main{base, bytes}, mips{base + 256 * page, 8292};
  constexpr auto shape = AssetPages::blockShape(18, 255, 511);
  constexpr Proof proof{2, 32, main, mips, 123};
  auto probe = [&](Proof p, uint32_t now = 36, uint32_t load = 2, uint32_t key = AssetPages::blockShape(18, 255, 511)) {
    return a.check(nullptr, load, key, now, 8, p, main, mips, 123);
  };
  assert(probe({}) == State::Untracked);
  a.relocated(2, base, shape);
  assert(probe({}) == State::Untracked);
  a.relocated(3, base, shape);
  assert(probe({}, 36, 3) == State::Untracked);
  assert(probe({}) == State::Verify);
  assert(probe(proof) == State::Reuse);
  assert(probe({2,32,main,mips,124}) == State::Verify);
  assert(probe({2,32,main,{},123}) == State::Verify);
  assert(probe({2,32,{base,bytes-4},mips,123}) == State::Verify);
  assert(probe(proof, 32+8*8) == State::Verify);
  assert(probe(proof, 36, 2, shape+1) == State::Untracked);
  assert(probe(proof, 36, 4) == State::Untracked);
  MarkGuestStore(nullptr, 0xe0000000 + mips.address - page + mips.bytes - 1);
  assert(probe(proof) == State::Dirty);
  assert(probe({}) == State::Dirty);
  for (auto view : {0xa0000000u, 0xc0000000u, 0xe0000000u}) {
    for (unsigned pos : {0u, 1u, bytes/2, bytes-1, ~0u}) {
      static uint32_t load=4;
      load+=2;
      const auto alloc = base + view - (view==0xe0000000u ? page : 0);
      a.relocated(load+1, base, shape);
      assert(probe(proof,36,load) == State::Verify);
      Proof fresh{load,36,main,mips,123};
      assert(probe(fresh,40,load) == State::Reuse);
      std::thread writer([&] { MarkGuestStore(nullptr, alloc+pos); });
      writer.join();
      assert(probe(fresh,40,load) == State::Dirty);
      assert(probe({},40,load) == State::Dirty);
    }
  }
  a.relocated(101,base,shape);
  assert(probe({},40,100) == State::Verify);
  AssetPages::written(nullptr,base+bytes-8,24);
  assert(probe({100,40,{},{},0},44,100) == State::Dirty);
  const auto near=base+bytes-page;
  a.relocated(101,near,bytes);
  assert(a.check(nullptr,100,bytes,45,4,{}, {near,bytes},{}, 456) == State::Dirty);
  assert(probe({100,40,{},{},0},46,100) == State::Dirty);
  a.relocated(103,base,shape);
  assert(probe({},48,102) == State::Verify);
  AssetPages::guestWrite(nullptr,0xc0000000 + base - 2*page, 4*page);
  assert(probe({102,48,{},{},0},50,102) == State::Dirty);
  // A fresh streaming pack must be verified before reuse. A second
  // relocation, even to the exact same address, cancels that proof.
  a.streamed(nullptr, 104, base, bytes, shape);
  assert(probe({}, 55, 104) == State::Verify);
  Proof streamed{104, 55, main, mips, 123};
  assert(probe(streamed, 60, 104) == State::Reuse);
  a.streamed(nullptr, 104, base, bytes, shape);
  assert(probe(streamed, 61, 104) == State::Dirty);
  a.streamed(nullptr, 104, base, bytes, shape + 1);
  assert(probe({}, 62, 104, shape + 1) == State::Untracked);
  assert(probe({}, 62, 104) == State::Dirty);
  a.streamed(nullptr, 106, base, bytes, 0);
  assert(probe({}, 65, 106) == State::Untracked);
  a.streamed(nullptr, 106, base, bytes, shape);
  assert(probe({}, 66, 106) == State::Verify);
  a.streamed(nullptr, 104, base, bytes, shape + 1);
  assert(probe({}, 67, 106) == State::Dirty);
  assert(probe({}, 67, 104, shape + 1) == State::Untracked);
  // The last 16 bytes of a tagged range overlap a vector write. All
  // trailing scalar fields of the effect record lie on the next page.
  a.relocated(109, base, shape);
  assert(probe({}, 68, 108) == State::Verify);
  const Proof lastPage{108, 68, main, mips, 123};
  const auto dst = 0xe0000000u + base - page + bytes - 16;
  MarkGuestStore(nullptr, dst + 80);
  assert(probe(lastPage, 69, 108) == State::Reuse);
  MarkGuestStore(nullptr, dst);
  assert(probe(lastPage, 69, 108) == State::Dirty);
  for (auto r : {Range{}, Range{base+1,bytes}, Range{base,0}, Range{0x1fcff000,bytes}, Range{base,~0u}})
    assert(!r.valid());
}
