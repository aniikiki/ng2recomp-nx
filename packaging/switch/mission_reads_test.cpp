#include "mission_reads.h"
#include <cassert>
#include <chrono>
#include <vector>

using ng2::nx::MissionReads;
namespace fs = std::filesystem;

int main(int argc, char** argv) {
  MissionReads cache;
  const auto temp = fs::temp_directory_path() / ("ng2-reads-" + std::to_string(
      std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(temp));
  const auto file = temp / "asset";
  assert(!cache.sprite.load(file, 0, cache.spriteBytes));
  assert(!cache.lookup(file, 0, cache.spriteBytes));
  assert(MissionReads::Range::normalized("sdmc:/switch/ng2-runtime/disc/other.ng2") ==
         "sdmc:/switch/ng2-runtime/disc/other.ng2");
  std::vector<uint8_t> src(cache.menuBytes);
  for (size_t i = 0; i < src.size(); ++i) src[i] = uint8_t((i*37) ^ (i >> 8));
  auto* f = std::fopen(file.c_str(), "wb");
  assert(f);
  assert(std::fwrite(src.data(), 1, cache.spriteBytes, f) == cache.spriteBytes);
  // Sparse fixture, with a different first byte at the second offset.
  src.front() ^= 0x80;
  assert(!std::fseek(f, cache.menuStart, SEEK_SET));
  assert(std::fwrite(src.data(), 1, src.size(), f) == src.size());
  assert(!std::fclose(f));
  auto compare = [&](const auto& path, size_t start, size_t bytes) {
    auto& range = start ? cache.menu : cache.sprite;
    assert(range.load(path, start, bytes));
    auto* data = cache.lookup(path.parent_path() / "." / path.filename(), start, bytes);
    assert(data);
    assert(!cache.lookup(temp / "different", start, bytes));
    assert(!cache.lookup(path, start+1, bytes));
    assert(!cache.lookup(path, start, bytes-1));
    assert(!cache.lookup(path, start, bytes+1));
    auto* original = std::fopen(path.c_str(), "rb");
    assert(original && !std::fseek(original, start, SEEK_SET));
    std::vector<uint8_t> reference(bytes);
    assert(std::fread(reference.data(), 1, bytes, original) == bytes);
    assert(!std::fclose(original));
    assert(!std::memcmp(data, reference.data(), bytes));
  };
  compare(file, 0, cache.spriteBytes);
  compare(file, cache.menuStart, cache.menuBytes);
  assert(cache.sprite.bytes[0] == 0 && cache.menu.bytes[0] == 0x80);
  fs::resize_file(file, cache.spriteBytes - 1);
  assert(!cache.sprite.load(file, 0, cache.spriteBytes));
  assert(!cache.menu.load(file, cache.menuStart, cache.menuBytes));
  assert(!cache.lookup(file, 0, cache.spriteBytes));
  assert(!cache.lookup(file, cache.menuStart, cache.menuBytes));
  assert(cache.sprite.load(file, 0, 32) && !cache.lookup(file, 0, cache.spriteBytes));
  assert(fs::remove(file) && fs::remove(temp));
  MissionReads absent;
  absent.disc = temp;
  absent.beginChapter();
  absent.stop();
  for (const auto& r : cache.chapter)
    assert(!absent.takeChapter(temp / r.name, r.start, r.bytes));
  if (argc == 2) {
    cache.disc = fs::absolute(argv[1]);
    auto first = cache.chapter.front();
    assert(!cache.takeChapter(cache.disc / first.name, first.start, first.bytes));
    cache.beginChapter();
    cache.beginChapter();
    assert(!cache.takeChapter(cache.disc / first.name, first.start, first.bytes));
    cache.allowChapterReads();
    cache.reader.join();
    for (const auto& r : cache.chapter) {
      auto path = cache.disc / r.name;
      assert(cache.candidate(r.start, r.bytes));
      assert(!cache.takeChapter(path, r.start + 1, r.bytes));
      assert(!cache.takeChapter(path, r.start, r.bytes - 1));
      assert(!cache.takeChapter(temp / r.name, r.start, r.bytes));
      MissionReads::Range source;
      assert(source.load(path, r.start, r.bytes));
      std::atomic<int> hits{};
      auto read = [&] {
        if (auto data = cache.takeChapter(path, r.start, r.bytes)) {
          assert(!std::memcmp(data.get(), source.bytes.get(), r.bytes));
          ++hits;
        }
      };
      std::thread other(read);
      read();
      other.join();
      assert(hits == 1 && !cache.takeChapter(path, r.start, r.bytes));
    }
    MissionReads interrupted;
    interrupted.disc = cache.disc;
    interrupted.beginChapter();
    interrupted.stop();
    for (const auto& p : interrupted.published) assert(!p.load());
    std::puts("Five chapter reads matched disc, single consumer and cancellation passed");
  }
  if (argc == 3) {
    compare(fs::absolute(argv[1]), 0, cache.spriteBytes);
    compare(fs::absolute(argv[2]), cache.menuStart, cache.menuBytes);
    std::puts("Both real asset ranges match byte for byte");
  }
  std::puts("Mission range offsets, contents, short files and cache misses passed");
}
