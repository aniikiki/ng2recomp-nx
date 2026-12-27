// ng2 - Ninja Gaiden II static recompilation
//
// Runtime translation loader and lookup for RECOMP SETTINGS (recomp_i18n.h).

#include "recomp_i18n.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

REXCVAR_DEFINE_STRING(menu_language, "auto", "Interface",
                      "RECOMP SETTINGS language: 'auto' follows the game, or a language code "
                      "(for example 'en', 'zh-CN')");

namespace ng2::i18n {
namespace {

struct Entry {
  std::string code;
  Table table;
};

// Filled once by Load, before the game runs; read-only once g_ready is set.
std::vector<Entry> g_languages;
std::vector<std::string> g_codes;
std::atomic<bool> g_ready{false};
std::atomic<int32_t> g_gameLanguage{-1};

// The *.toml files of a mod's language folder. A language another mod brought
// already stays that one's, as with the game files.
void LoadDir(const std::filesystem::path& dir) {
  std::error_code ec;
  std::vector<std::filesystem::path> files;
  for (auto it = std::filesystem::directory_iterator(dir, ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    std::error_code e;
    if (it->is_regular_file(e) &&
        LowerAscii(rex::path_to_utf8(it->path().extension())) == ".toml") {
      files.push_back(it->path());
    }
  }
  std::sort(files.begin(), files.end());
  for (const auto& file : files) {
    std::string code = rex::path_to_utf8(file.stem());
    const std::string lower = LowerAscii(code);
    if (std::any_of(g_languages.begin(), g_languages.end(),
                    [&](const Entry& e) { return LowerAscii(e.code) == lower; })) {
      REXLOG_INFO("i18n: {}: '{}' is another mod's already", rex::path_to_utf8(file), code);
      continue;
    }
    std::ifstream in(file, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    if (!in) {
      REXLOG_WARN("i18n: can't read {}", rex::path_to_utf8(file));
      continue;
    }
    Table table = ParseToml(text.str());
    if (table.strings.empty()) {
      REXLOG_WARN("i18n: {}: no texts in it: left out", rex::path_to_utf8(file));
      continue;
    }
    if (table.displayName.empty()) {
      table.displayName = Utf8ToUtf16(code);
    }
    REXLOG_INFO("i18n: '{}' from {}, {} text(s)", code, rex::path_to_utf8(file), table.strings.size());
    g_languages.push_back({std::move(code), std::move(table)});
  }
}

const Entry* ActiveEntry() {
  if (!Available()) {
    return nullptr;
  }
  std::string chosen = REXCVAR_GET(menu_language);
  std::string lower = LowerAscii(chosen);
  int idx = -1;
  if (!lower.empty() && lower != "auto") {
    idx = FindMatchingCode(g_codes, chosen);
  }
  if (idx < 0) {  // Auto, or a language no mod brings any more (the row says Auto)
    uint32_t userLang = 1;
    std::string ul = rex::cvar::GetFlagByName("user_language");
    if (!ul.empty()) {
      userLang = uint32_t(std::strtoul(ul.c_str(), nullptr, 10));
    }
    std::string_view autoCode = ResolveAutoCode(g_gameLanguage.load(std::memory_order_relaxed), userLang);
    idx = FindMatchingCode(g_codes, autoCode);
  }
  if (idx < 0 || size_t(idx) >= g_languages.size()) {
    return nullptr;
  }
  return &g_languages[size_t(idx)];
}

}  // namespace

void Load(const std::vector<std::filesystem::path>& folders) {
  for (const auto& folder : folders) {
    LoadDir(folder);
  }
  if (g_languages.empty()) {
    return;
  }
  // English, the texts in the program, can always be chosen.
  if (std::none_of(g_languages.begin(), g_languages.end(),
                   [](const Entry& e) { return LowerAscii(e.code) == "en"; })) {
    g_languages.push_back({"en", {u"English", {}}});
  }
  std::sort(g_languages.begin(), g_languages.end(), [](const Entry& a, const Entry& b) {
    bool aEn = LowerAscii(a.code) == "en";
    bool bEn = LowerAscii(b.code) == "en";
    if (aEn != bEn) return aEn;
    return LowerAscii(a.code) < LowerAscii(b.code);
  });
  for (const Entry& e : g_languages) {
    g_codes.push_back(e.code);
  }
  g_ready.store(true, std::memory_order_release);
}

bool Available() {
  return g_ready.load(std::memory_order_acquire);
}

void SetGameLanguage(uint32_t gameLang) {
  if (gameLang < 10) {
    g_gameLanguage.store(int32_t(gameLang), std::memory_order_relaxed);
  }
}

std::u16string_view Tr(std::string_view key, std::u16string_view fallback) {
  const Entry* entry = ActiveEntry();
  if (!entry) {
    return fallback;
  }
  return entry->table.Lookup(key, fallback);
}

std::u16string TrFormat2(std::string_view key, std::u16string_view fallback, uint32_t a, uint32_t b) {
  return FormatU32Pair(Tr(key, fallback), a, b);
}

uint32_t ChoiceCount() {
  return Available() ? uint32_t(1 + g_languages.size()) : 1;
}

std::u16string_view ChoiceLabel(uint32_t index) {
  if (index == 0) {
    return Tr("choices.auto", u"Auto");
  }
  size_t i = size_t(index - 1);
  if (i < g_languages.size()) {
    return g_languages[i].table.displayName;
  }
  return u"English";
}

std::string ChoiceCode(uint32_t index) {
  if (index == 0) {
    return "auto";
  }
  size_t i = size_t(index - 1);
  if (i < g_languages.size()) {
    return g_languages[i].code;
  }
  return "en";
}

uint32_t IndexOfCode(std::string_view code) {
  std::string lower = LowerAscii(code);
  if (lower.empty() || lower == "auto") {
    return 0;
  }
  int idx = Available() ? FindMatchingCode(g_codes, code) : -1;
  return idx >= 0 ? uint32_t(idx + 1) : 0;
}

}  // namespace ng2::i18n
