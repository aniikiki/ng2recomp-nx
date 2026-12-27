// ng2 - Ninja Gaiden II static recompilation
//
// The texts of RECOMP SETTINGS in other languages (#230): a mod's
// language/<code>.toml (docs/menu-language.toml has every text, in English).
// What a file leaves out stays English.

#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ng2::i18n {

// Converts UTF-8 text to UTF-16 (replacing invalid sequences with U+FFFD).
inline std::u16string Utf8ToUtf16(std::string_view text) {
  std::u16string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    uint8_t b0 = uint8_t(text[i]);
    uint32_t cp = 0xFFFDu;
    if (b0 < 0x80u) {
      cp = b0;
      i += 1;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < text.size()) {
      uint8_t b1 = uint8_t(text[i + 1]);
      if ((b1 & 0xC0u) == 0x80u) {
        cp = ((uint32_t(b0 & 0x1Fu) << 6) | uint32_t(b1 & 0x3Fu));
        if (cp < 0x80u) cp = 0xFFFDu;
        i += 2;
      } else {
        i += 1;
      }
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < text.size()) {
      uint8_t b1 = uint8_t(text[i + 1]), b2 = uint8_t(text[i + 2]);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
        cp = ((uint32_t(b0 & 0x0Fu) << 12) | (uint32_t(b1 & 0x3Fu) << 6) | uint32_t(b2 & 0x3Fu));
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0xFFFDu;
        i += 3;
      } else {
        i += 1;
      }
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < text.size()) {
      uint8_t b1 = uint8_t(text[i + 1]), b2 = uint8_t(text[i + 2]), b3 = uint8_t(text[i + 3]);
      if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
        cp = ((uint32_t(b0 & 0x07u) << 18) | (uint32_t(b1 & 0x3Fu) << 12) |
              (uint32_t(b2 & 0x3Fu) << 6) | uint32_t(b3 & 0x3Fu));
        if (cp < 0x10000u || cp > 0x10FFFFu) cp = 0xFFFDu;
        i += 4;
      } else {
        i += 1;
      }
    } else {
      i += 1;
    }
    if (cp >= 0x10000u) {
      cp -= 0x10000u;
      out += char16_t(0xD800u + (cp >> 10));
      out += char16_t(0xDC00u + (cp & 0x3FFu));
    } else {
      out += char16_t(cp);
    }
  }
  return out;
}

inline std::string LowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = char(c - 'A' + 'a');
    }
  }
  return out;
}

namespace detail {

inline std::string_view Trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
    s.remove_suffix(1);
  }
  return s;
}

inline int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

inline void AppendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80u) {
    out += char(cp);
  } else if (cp < 0x800u) {
    out += char(0xC0u | (cp >> 6));
    out += char(0x80u | (cp & 0x3Fu));
  } else if (cp < 0x10000u) {
    out += char(0xE0u | (cp >> 12));
    out += char(0x80u | ((cp >> 6) & 0x3Fu));
    out += char(0x80u | (cp & 0x3Fu));
  } else if (cp <= 0x10FFFFu) {
    out += char(0xF0u | (cp >> 18));
    out += char(0x80u | ((cp >> 12) & 0x3Fu));
    out += char(0x80u | ((cp >> 6) & 0x3Fu));
    out += char(0x80u | (cp & 0x3Fu));
  }
}

inline bool ParseStringValue(std::string_view raw, std::string& out) {
  raw = Trim(raw);
  if (raw.empty()) {
    return false;
  }
  if (raw.front() == '\'') {
    // TOML literal string (no escape processing).
    size_t close = raw.find('\'', 1);
    if (close == std::string_view::npos) {
      return false;
    }
    std::string_view tail = Trim(raw.substr(close + 1));
    if (!tail.empty() && tail.front() != '#') {
      return false;
    }
    out.assign(raw.substr(1, close - 1));
    return true;
  }
  if (raw.front() != '"') {
    return false;
  }
  out.clear();
  for (size_t i = 1; i < raw.size(); i++) {
    char c = raw[i];
    if (c == '"') {
      std::string_view tail = Trim(raw.substr(i + 1));
      return tail.empty() || tail.front() == '#';
    }
    if (c == '\\') {
      if (i + 1 >= raw.size()) {
        return false;
      }
      char esc = raw[++i];
      switch (esc) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u':
        case 'U': {
          size_t digits = esc == 'u' ? 4 : 8;
          if (i + digits >= raw.size()) {
            return false;
          }
          uint32_t cp = 0;
          for (size_t d = 0; d < digits; d++) {
            int h = HexDigit(raw[++i]);
            if (h < 0) {
              return false;
            }
            cp = (cp << 4) | uint32_t(h);
          }
          if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
            return false;
          }
          AppendUtf8(out, cp);
          break;
        }
        default:
          return false;
      }
    } else {
      out += c;
    }
  }
  return false;
}

inline bool ValidBareKey(std::string_view key) {
  if (key.empty()) {
    return false;
  }
  for (char c : key) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.';
    if (!ok) {
      return false;
    }
  }
  return true;
}

}  // namespace detail

struct Table {
  std::u16string displayName;
  std::map<std::string, std::u16string, std::less<>> strings;

  std::u16string_view Lookup(std::string_view key, std::u16string_view fallback) const {
    auto it = strings.find(key);
    if (it != strings.end() && !it->second.empty()) {
      return it->second;
    }
    return fallback;
  }
};

// Parses a TOML translation file into a flat dot-keyed table (e.g. [settings]
// render_scale = "..." -> key "settings.render_scale"; top-level name = "..."
// sets displayName). Malformed lines are ignored so partial or older files
// still load cleanly.
inline Table ParseToml(std::string_view content) {
  Table table;
  // Strip UTF-8 BOM if present.
  if (content.size() >= 3 && uint8_t(content[0]) == 0xEFu && uint8_t(content[1]) == 0xBBu &&
      uint8_t(content[2]) == 0xBFu) {
    content.remove_prefix(3);
  }
  std::string section;
  bool invalidSection = false;
  while (!content.empty()) {
    size_t nl = content.find('\n');
    std::string_view line = nl == std::string_view::npos ? content : content.substr(0, nl);
    content = nl == std::string_view::npos ? std::string_view() : content.substr(nl + 1);
    line = detail::Trim(line);
    if (line.empty() || line.front() == '#') {
      continue;
    }
    if (line.front() == '[') {
      invalidSection = true;
      size_t close = line.find(']');
      if (close == std::string_view::npos) {
        continue;
      }
      std::string_view tail = detail::Trim(line.substr(close + 1));
      if (!tail.empty() && tail.front() != '#') {
        continue;
      }
      std::string_view sec = detail::Trim(line.substr(1, close - 1));
      if (detail::ValidBareKey(sec)) {
        section.assign(sec);
        invalidSection = false;
      }
      continue;
    }
    if (invalidSection) {
      continue;
    }
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    std::string_view key = detail::Trim(line.substr(0, eq));
    if (!detail::ValidBareKey(key)) {
      continue;
    }
    std::string valUtf8;
    if (!detail::ParseStringValue(line.substr(eq + 1), valUtf8)) {
      continue;
    }
    std::u16string val = Utf8ToUtf16(valUtf8);
    if (section.empty()) {
      if (key == "name") {
        table.displayName = std::move(val);
      } else {
        table.strings[std::string(key)] = std::move(val);
      }
    } else {
      table.strings[section + "." + std::string(key)] = std::move(val);
    }
  }
  return table;
}

// Formats a translated string containing up to two "{}" placeholders with
// decimal unsigned integers (used for "{} / {} unlocked").
inline std::u16string FormatU32Pair(std::u16string_view pattern, uint32_t first, uint32_t second) {
  auto toU16 = [](uint32_t v) {
    std::string s = std::to_string(v);
    return std::u16string(s.begin(), s.end());
  };
  std::u16string out;
  out.reserve(pattern.size() + 16);
  size_t pos = 0;
  uint32_t vals[2] = {first, second};
  int which = 0;
  while (pos < pattern.size()) {
    size_t hit = which < 2 ? pattern.find(u"{}", pos) : std::u16string_view::npos;
    if (hit == std::u16string_view::npos) {
      out.append(pattern.substr(pos));
      break;
    }
    out.append(pattern.substr(pos, hit - pos));
    out.append(toU16(vals[which++]));
    pos = hit + 2;
  }
  return out;
}

// Maps the game's text language id (0..9 from sub_8367F948, or -1 if unknown)
// and the console's XLanguage user_language id (1..12) to a BCP-47-style code.
inline std::string_view ResolveAutoCode(int32_t gameLang, uint32_t userLang) {
  switch (gameLang) {
    case 0: return "ja";
    case 1:
      // NG2 has no built-in Portuguese or Simplified Chinese text table, so
      // players with those console languages land on in-game English (1).
      if (userLang == 9) return "pt";
      if (userLang == 10) return "zh-CN";
      return "en";
    case 2: return "fr";
    case 3: return "de";
    case 4: return "it";
    case 5: return "es";
    case 6: return "zh-TW";
    case 7: return "ko";
    case 8: return "pl";
    case 9: return "ru";
    default: break;  // unknown (-1): fall back to console user_language
  }
  switch (userLang) {
    case 2: return "ja";
    case 3: return "de";
    case 4: return "fr";
    case 5: return "es";
    case 6: return "it";
    case 7: return "ko";
    case 8: return "zh-TW";
    case 9: return "pt";
    case 10: return "zh-CN";
    case 11: return "pl";
    case 12: return "ru";
    default: return "en";
  }
}

// Finds the index in `codes` best matching `want`: exact (case-insensitive),
// then the base language before '-' or '_' ("zh" for "zh-CN"), then, for a
// base language, any region's ("pt-BR" for "pt"), or -1.
inline int FindMatchingCode(const std::vector<std::string>& codes, std::string_view want) {
  std::string lowerWant = LowerAscii(want);
  for (size_t i = 0; i < codes.size(); i++) {
    if (LowerAscii(codes[i]) == lowerWant) {
      return int(i);
    }
  }
  size_t sep = lowerWant.find_first_of("-_");
  if (sep != std::string::npos) {
    std::string_view base = std::string_view(lowerWant).substr(0, sep);
    for (size_t i = 0; i < codes.size(); i++) {
      if (LowerAscii(codes[i]) == base) {
        return int(i);
      }
    }
    return -1;
  }
  for (size_t i = 0; i < codes.size(); i++) {
    std::string lower = LowerAscii(codes[i]);
    if (lower.substr(0, lower.find_first_of("-_")) == lowerWant) {
      return int(i);
    }
  }
  return -1;
}

// Reads the translations in these folders (the enabled mods' language folders,
// in the mods' order). Called once, before the game runs (mods.cpp).
void Load(const std::vector<std::filesystem::path>& folders);
// A mod brought one.
bool Available();
void SetGameLanguage(uint32_t gameLang);

std::u16string_view Tr(std::string_view key, std::u16string_view fallback);
std::u16string TrFormat2(std::string_view key, std::u16string_view fallback, uint32_t a, uint32_t b);

// Choices for the Interface -> Menu Language setting (0 = Auto, 1+ = loaded languages).
uint32_t ChoiceCount();
std::u16string_view ChoiceLabel(uint32_t index);
std::string ChoiceCode(uint32_t index);
uint32_t IndexOfCode(std::string_view code);

}  // namespace ng2::i18n
