#include "resolve_read.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <sys/mman.h>

int main() {
  using ng2::nx::ReadOnlySpan;
  constexpr size_t page = 4096, whole = 256 << 10, span = whole + page;
  // Model the Switch's unmapped window. Even the lookup must not touch it.
  auto* window = static_cast<uint8_t*>(
      mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(window != MAP_FAILED);
  std::array<uint8_t, span> backing{};
  auto map = [&](const uint8_t* p) { return backing.data() + (p - window); };
  size_t readOnlyBytes = span;
  auto readOnly = [&](const uint8_t* start, size_t length) {
    assert(start == window);
    return length <= readOnlyBytes;
  };

  assert(!ReadOnlySpan(window, 0, readOnly, map));
  assert(!ReadOnlySpan(window, whole + 1, readOnly, map));
  assert(ReadOnlySpan(window, whole, readOnly, map) == backing.data());
  // A read starting part way through a page needs the *next* page too.
  readOnlyBytes = page;
  int aliases = 0;
  auto lookup = [&](const uint8_t* p) { ++aliases; return map(p); };
  assert(ReadOnlySpan(window + 1, page - 1, readOnly, lookup) == backing.data() + 1);
  assert(aliases == 1);
  assert(!ReadOnlySpan(window + 1, page, readOnly, map));
  readOnlyBytes = 0;
  assert(!ReadOnlySpan(window, page, readOnly, map));
  readOnlyBytes = span;
  auto missing = [](const uint8_t*) -> const uint8_t* { return nullptr; };
  assert(!ReadOnlySpan(window, whole, readOnly, missing));
  auto split = [&](const uint8_t* p) { return map(p) + (p >= window + page ? page : 0); };
  assert(!ReadOnlySpan(window, whole, readOnly, split));
  auto* alias = ReadOnlySpan(window + 37, whole, readOnly, map);
  assert(alias == backing.data() + 37);
  backing[whole + 36] = 42;
  assert(alias[whole - 1] == 42);

  // Texture preparation can copy either read-only or read-write pages, but
  // must recheck every change of permission and never span a hole.
  using ng2::nx::CopyReadablePages;
  std::array<uint8_t, span + 2> out{};
  for (size_t i = 0; i < span; ++i) backing[i] = uint8_t(i * 7 + i / page);
  unsigned queries = 0;
  auto readable = [&](uint8_t* p, size_t bytes) {
    ++queries;
    assert(p >= window && p + bytes <= window + span && bytes <= whole);
    return (bytes + page - 1) & ~(page - 1);
  };
  aliases = 0;
  assert(CopyReadablePages(out.data() + 1, window, whole + 17, readable, lookup));
  assert(queries == 2 && aliases == 3);
  assert(!std::memcmp(out.data() + 1, backing.data(), whole + 17));
  assert(!out[0] && !out[whole + 18]);
  assert(!CopyReadablePages(out.data(), window + 1, page, readable, lookup));
  assert(!CopyReadablePages(out.data(), window, page, readable, missing));
  auto hole = [&](uint8_t* p, size_t) -> size_t { return p == window ? page : 0; };
  out.fill(0xEE);
  assert(!CopyReadablePages(out.data(), window, 3 * page, hole, map));
  assert(!std::memcmp(out.data(), backing.data(), page) && out[page] == 0xEE);
  // A second non-adjacent chunk starts at the second page. The rest of
  // this range is readable even though a bulk copy from page one is wrong.
  auto splitAfterOne = [&](const uint8_t* p) { return map(p) + (p >= window + page ? page : 0); };
  assert(CopyReadablePages(out.data(), window, 3 * page + 17, readable, splitAfterOne));
  assert(!std::memcmp(out.data(), backing.data(), page));
  assert(!std::memcmp(out.data() + page, backing.data() + 2 * page, 2 * page + 17));
  auto missingSecond = [&](const uint8_t* p) -> const uint8_t* {
    return p >= window + page ? nullptr : map(p);
  };
  assert(!CopyReadablePages(out.data(), window, 2 * page, readable, missingSecond));
  auto firstReadOnly = [&](uint8_t* p, size_t bytes) {
    return p == window ? page : readable(p, bytes);
  };
  assert(CopyReadablePages(out.data(), window, 3 * page, firstReadOnly, map));
  assert(!std::memcmp(out.data(), backing.data(), 3 * page));
  assert(munmap(window, span) == 0);
  std::puts("OK: protected window, read-only range, split and missing aliases, live data");
}
