// ng2 - Ninja Gaiden II static recompilation
//
// Asset-free unit tests for pure host logic (env helpers, VFR pacing math,
// guest address constants). Runs without game files or GPU.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "env.h"
#include "guest_addrs.h"
#include "high_fps/vfr_math.h"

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

}  // namespace

int main() {
  TestEnvHelpers();
  TestSlotSubdivisions();
  TestGuestAddrs();
  if (g_failures > 0) {
    std::fprintf(stderr, "%d test(s) failed\n", g_failures);
    return 1;
  }
  std::printf("All ng2 unit tests passed.\n");
  return 0;
}
