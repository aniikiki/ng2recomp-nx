// ng2 - Ninja Gaiden II static recompilation
//
// Asset-free unit tests for pure host logic (env helpers, VFR pacing math,
// guest address constants). Runs without game files or GPU.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

#include "env.h"
#include "fov_math.h"
#include "guest_addrs.h"
#include "high_fps/vfr_math.h"
#include "recomp_i18n.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL (line %d): %s\n", line, expr);
    g_failures++;
  }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

void SetEnv(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

void TestEnvHelpers() {
  const char* kVar = "NG2_UNIT_TEST_VAR";
  SetEnv(kVar, nullptr);
  CHECK(!ng2::env::Get(kVar).has_value());
  CHECK(!ng2::env::IsOne(kVar));
  CHECK(!ng2::env::IsEnabled(kVar));
  CHECK(ng2::env::GetInt(kVar, 99) == 99);

  SetEnv(kVar, "0");
  CHECK(ng2::env::Get(kVar) == std::string("0"));
  CHECK(!ng2::env::IsOne(kVar));
  CHECK(!ng2::env::IsEnabled(kVar));
  CHECK(ng2::env::GetInt(kVar, 99) == 0);

  SetEnv(kVar, "1");
  CHECK(ng2::env::IsOne(kVar));
  CHECK(ng2::env::IsEnabled(kVar));
  CHECK(ng2::env::GetInt(kVar, 99) == 1);

  SetEnv(kVar, "-42");
  CHECK(!ng2::env::IsOne(kVar));
  CHECK(ng2::env::IsEnabled(kVar));
  CHECK(ng2::env::GetInt(kVar, 99) == -42);

  SetEnv(kVar, "12abc");
  CHECK(ng2::env::IsOne(kVar));
  CHECK(ng2::env::GetInt(kVar, 99) == 99);

  SetEnv(kVar, nullptr);
}

void TestSlotSubdivisions() {
  using ng2::high_fps::SlotSubdivisions;
  constexpr int64_t k60HzNs = 16'666'667LL;
  constexpr int64_t k30HzNs = 33'333'333LL;

  // Invalid / non-positive inputs
  CHECK(SlotSubdivisions(0, 8'333'333LL) == 0);
  CHECK(SlotSubdivisions(k60HzNs, 0) == 0);
  CHECK(SlotSubdivisions(-1, 8'333'333LL) == 0);

  // Even integer multiples of 60 Hz logic window
  CHECK(SlotSubdivisions(k60HzNs, 8'333'333LL) == 2);  // 120 Hz
  CHECK(SlotSubdivisions(k60HzNs, 5'555'556LL) == 3);  // 180 Hz
  CHECK(SlotSubdivisions(k60HzNs, 4'166'667LL) == 4);  // 240 Hz

  // Non-dividing refresh rates (117 Hz, 144 Hz) must return 0
  CHECK(SlotSubdivisions(k60HzNs, 8'547'008LL) == 0);  // 117 Hz
  CHECK(SlotSubdivisions(k60HzNs, 6'944'444LL) == 0);  // 144 Hz

  // 30 Hz cutscene window at 120 Hz -> 4 slots
  CHECK(SlotSubdivisions(k30HzNs, 8'333'333LL) == 4);
}

void TestGuestAddrs() {
  CHECK(ng2::addrs::kTitleUpdate3Size == 2416640);
  CHECK(ng2::addrs::render::kSceneActive == 0x859EF090u);
  CHECK(ng2::addrs::render::kRenderMgrSlotParity == 0x859EEB64u + 1316u);
  CHECK(ng2::addrs::options::kPage == 0x83D017B0u);
}

void TestFovMath() {
  using namespace ng2::fov;
  auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
  constexpr float kNative = 16.0f / 9.0f;
  constexpr float k4by3 = 4.0f / 3.0f;
  const float base50 = 50.0f * kPi / 180.0f;
  const float zoom25 = 25.0f * kPi / 180.0f;

  // 0 degrees = untouched at 16:9, Vert+ only at 4:3
  CHECK(ComputeEffectiveFov(base50, kNative, 0, false) == base50);
  const float expected4by3 = 2.0f * std::atan(std::tan(base50 * 0.5f) * kNative / k4by3);
  CHECK(near(ComputeEffectiveFov(base50, k4by3, 0, false), expected4by3));

  // 50 degrees matches default at 16:9
  CHECK(near(ComputeEffectiveFov(base50, kNative, 50, false), base50));

  // Proportional scaling preserves bow zoom ratio (50 -> 75, 25 -> 37.5)
  CHECK(near(ComputeEffectiveFov(base50, kNative, 75, false), 75.0f * kPi / 180.0f));
  CHECK(near(ComputeEffectiveFov(zoom25, kNative, 75, false), 37.5f * kPi / 180.0f));

  // Cutscenes ignore user FOV but keep Vert+ for narrow aspect
  CHECK(ComputeEffectiveFov(base50, kNative, 85, true) == base50);
  CHECK(near(ComputeEffectiveFov(base50, k4by3, 85, true), expected4by3));

  // Clamping: below 30 -> 30, above 100 -> 100, extreme 4:3 + 100 <= kMaxEffectiveFovRad
  CHECK(near(ApplyUserFov(base50, 10), 30.0f * kPi / 180.0f));
  CHECK(near(ApplyUserFov(base50, 150), 100.0f * kPi / 180.0f));
  CHECK(ComputeEffectiveFov(base50, k4by3, 100, false) <= kMaxEffectiveFovRad);

  // Non-finite / non-positive game FOV returned untouched
  CHECK(ComputeEffectiveFov(0.0f, k4by3, 75, false) == 0.0f);
  CHECK(ComputeEffectiveFov(-1.0f, k4by3, 75, false) == -1.0f);
  const float nan = std::nanf("");
  CHECK(std::isnan(ComputeEffectiveFov(nan, k4by3, 75, false)));
  const float inf = std::numeric_limits<float>::infinity();
  CHECK(ComputeEffectiveFov(inf, k4by3, 75, false) == inf);
}

void TestI18n() {
  using namespace ng2::i18n;
  const char* sample =
      "\xEF\xBB\xBF# comment\n"
      "name = \"简体中文\" # inline comment\n"
      "\n"
      "[categories]\n"
      "graphics = \"图形\"\n"
      "\n"
      "[settings]\n"
      "render_scale = \"渲染缩放\"\n"
      "bad line without equals\n"
      "empty_val = \"\"\n"
      "escaped = \"A \\\"quoted\\\" \\\\ \\u0042\"\n"
      "bad_surrogate = \"\\uD800\"\n"
      "bad_range = \"\\U00110000\"\n"
      "literal = 'raw \\n text'\n"
      "[bad section header]\n"
      "leaked = \"should be ignored\"\n"
      "[after]\n"
      "ok = \"resumed\"\n";
  Table t = ParseToml(sample);
  CHECK(t.displayName == Utf8ToUtf16("简体中文"));
  CHECK(t.Lookup("categories.graphics", u"Graphics") == Utf8ToUtf16("图形"));
  CHECK(t.Lookup("settings.render_scale", u"Render Scale") == Utf8ToUtf16("渲染缩放"));
  // Missing, empty, and malformed values fall back to English.
  CHECK(t.Lookup("categories.display", u"Display") == u"Display");
  CHECK(t.Lookup("settings.empty_val", u"Fallback") == u"Fallback");
  CHECK(t.Lookup("settings.escaped", u"") == u"A \"quoted\" \\ B");
  CHECK(t.Lookup("settings.bad_surrogate", u"Fallback") == u"Fallback");
  CHECK(t.Lookup("settings.bad_range", u"Fallback") == u"Fallback");
  CHECK(t.Lookup("settings.literal", u"") == u"raw \\n text");
  CHECK(t.Lookup("settings.leaked", u"Fallback") == u"Fallback");
  CHECK(t.Lookup("after.ok", u"") == u"resumed");

  CHECK(FormatU32Pair(u"{} / {} unlocked", 12, 70) == u"12 / 70 unlocked");
  CHECK(FormatU32Pair(u"已解锁 {}/{}", 3, 70) == Utf8ToUtf16("已解锁 3/70"));
  CHECK(FormatU32Pair(u"No placeholders", 1, 2) == u"No placeholders");

  CHECK(ResolveAutoCode(0, 1) == "ja");
  CHECK(ResolveAutoCode(6, 1) == "zh-TW");
  CHECK(ResolveAutoCode(1, 10) == "zh-CN");
  CHECK(ResolveAutoCode(1, 9) == "pt");
  CHECK(ResolveAutoCode(1, 2) == "en");
  CHECK(ResolveAutoCode(1, 1) == "en");
  CHECK(ResolveAutoCode(-1, 2) == "ja");
  CHECK(ResolveAutoCode(-1, 8) == "zh-TW");

  std::vector<std::string> codes = {"en", "zh", "zh-CN", "es"};
  CHECK(FindMatchingCode(codes, "zh-cn") == 2);
  CHECK(FindMatchingCode(codes, "zh-TW") == 1);
  CHECK(FindMatchingCode(codes, "ES") == 3);
  CHECK(FindMatchingCode(codes, "fr") == -1);
  CHECK(FindMatchingCode({"en", "pt-BR"}, "pt") == 1);
  CHECK(FindMatchingCode({"en", "zh-TW"}, "zh-CN") == -1);
}

}  // namespace

int main() {
  TestEnvHelpers();
  TestSlotSubdivisions();
  TestGuestAddrs();
  TestFovMath();
  TestI18n();
  if (g_failures > 0) {
    std::fprintf(stderr, "%d test(s) failed\n", g_failures);
    return 1;
  }
  std::printf("All ng2 unit tests passed.\n");
  return 0;
}
