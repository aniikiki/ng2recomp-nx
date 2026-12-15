// ng2 - Ninja Gaiden II static recompilation
//
// Cross-platform environment variable helpers (header-only, no runtime deps).

#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>

namespace ng2::env {

inline std::optional<std::string> Get(const char* name) {
  if (!name || !*name) {
    return std::nullopt;
  }
#ifdef _WIN32
  char* val = nullptr;
  size_t len = 0;
  if (_dupenv_s(&val, &len, name) != 0 || !val) {
    return std::nullopt;
  }
  std::string out(val);
  std::free(val);
  return out;
#else
  const char* val = std::getenv(name);
  if (!val) {
    return std::nullopt;
  }
  return std::string(val);
#endif
}

// True when the environment variable is set and begins with '1'.
inline bool IsOne(const char* name) {
  auto v = Get(name);
  return v && !v->empty() && (*v)[0] == '1';
}

// True when the environment variable is set and non-empty (and not "0").
inline bool IsEnabled(const char* name) {
  auto v = Get(name);
  return v && !v->empty() && *v != "0";
}

// Parses a base-10 integer from the environment variable, or returns fallback.
inline int64_t GetInt(const char* name, int64_t fallback) {
  auto v = Get(name);
  if (!v || v->empty()) {
    return fallback;
  }
  int64_t parsed = fallback;
  const char* begin = v->data();
  const char* end = begin + v->size();
  auto [ptr, ec] = std::from_chars(begin, end, parsed);
  if (ec != std::errc{} || ptr != end) {
    return fallback;
  }
  return parsed;
}

}  // namespace ng2::env
