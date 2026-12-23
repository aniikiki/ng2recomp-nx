// TU3 uses the same Marketplace row and the same show_fps cvar as the PC menu.
#include "settings.h"

#include <atomic>
#include <fstream>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include "gpu/guest.h"
#include "guest_addrs.h"
#include "overlay.h"

void TitleMenuFrame();

namespace {
using ng2::guest::Load32;
using ng2::guest::Virtual;
constexpr uint32_t kEntries = 0x853A3B60, kEntrySize = 0x140;
constexpr uint32_t kCount = 0x853A4A60, kCursor = 0x853A4A64;
constexpr uint32_t kAction = 0x124, kOnline = 0x130, kMarketplace = 6;
constexpr uint32_t kPauseState = 0x83D0176C;
constexpr uint32_t kPressed = 0x83C07FF8;
constexpr uint32_t kA = 0x10, kB = 0x20, kY = 0x80;
std::atomic<bool> titleOpen{};
bool pauseOpen = false;
std::filesystem::path settingsPath;

uint32_t Pressed() {
  const unsigned player = *Virtual(ng2::addrs::options::kPlayerPad);
  return player < 4 ? Load32(kPressed + player * 0x44) : 0;
}

bool Enabled() {
  return rex::cvar::GetFlagByName("show_fps") == "true";
}

void Toggle() {
  const char* value = Enabled() ? "false" : "true";
  if (!rex::cvar::SetFlagByName("show_fps", value)) {
    REXLOG_ERROR("NG2 NX: show_fps unavailable");
    return;
  }
  // The SDK's generic SaveConfig rewrites all overrides, including test-only
  // paths. Keep this single preference separate from the player's ng2.toml.
  std::ofstream file(settingsPath);
  file << "show_fps = " << value << '\n';
  file.close();
  if (!file) REXLOG_WARN("NG2 NX: cannot save {}", settingsPath.string());
  REXLOG_INFO("NG2 NX: show_fps={}", value);
  rex::FlushLogging();
}

void Panel(bool inGame) {
  const float x = inGame ? 867.0f : 490.0f;
  const float y = inGame ? 390.0f : 538.0f;
  ng2::overlay::SetPanel({
      {x, y, u"RECOMP SETTINGS", 1.0f, 32},
      {x, y + 54, u"Show FPS", 1.0f, 30},
      {x + 204, y + 54, Enabled() ? u"< On >" : u"< Off >", 1.0f, 30, 0xFAD58A},
      {x, y + 108, u"A   Toggle         B   Back", 0.88f, 24},
  }, 0x30);
}

bool UpdatePanel(uint32_t pressed, bool inGame) {
  if (pressed & kB) {
    ng2::overlay::SetPanel({});
    REXLOG_INFO("NG2 NX: settings closed");
    return false;
  }
  if (pressed & kA) Toggle();
  Panel(inGame);
  return true;
}
}  // namespace

void ng2::nx::LoadSettings(const std::filesystem::path& userRoot) {
  settingsPath = userRoot / "switch.toml";
  std::error_code ec;
  if (std::filesystem::is_regular_file(settingsPath, ec)) rex::cvar::LoadConfig(settingsPath);
  REXLOG_INFO("NG2 NX: loaded show_fps={}", Enabled());
}

void ng2::nx::ConfigureTitle() {
  titleOpen = false;
  pauseOpen = false;
  ng2::overlay::SetPanel({});
  const auto count = Load32(kCount);
  for (unsigned i = 0; i < count && i < 12; ++i) {
    const auto entry = kEntries + i * kEntrySize;
    if (Load32(entry + kAction) == kMarketplace) {
      *reinterpret_cast<uint32_t*>(Virtual(entry + kOnline)) = 0;
      REXLOG_INFO("NG2 NX: Recomp Settings row {}", i);
    }
    if (Load32(entry + kAction) == 5) REXLOG_INFO("NG2 NX: Options row {}", i);
  }
}

bool ng2::nx::TitleSettingsOpen() { return titleOpen.load(); }

REX_EXTERN(__imp__sub_8366FBC0);
REX_HOOK_RAW(sub_8366FBC0) {
  TitleMenuFrame();
  const auto pressed = Pressed();
  if (titleOpen) {
    titleOpen = UpdatePanel(pressed, false);
    return;
  }
  const auto cursor = Load32(kCursor);
  if ((pressed & (kA | 0x140)) && cursor < Load32(kCount) && cursor < 12 &&
      Load32(kEntries + cursor * kEntrySize + kAction) == kMarketplace) {
    titleOpen = true;
    Panel(false);
    REXLOG_INFO("NG2 NX: title settings opened");
    return;
  }
  __imp__sub_8366FBC0(ctx, base);
}

// Minus opens the game's own pause menu. Only its top-level list handles Y.
REX_EXTERN(__imp__sub_823E8720);
REX_HOOK_RAW(sub_823E8720) {
  if (Load32(kPauseState) == 0) {
    const auto pressed = Pressed();
    if (pauseOpen) {
      pauseOpen = UpdatePanel(pressed, true);
      return;
    }
    if (pressed & kY) {
      pauseOpen = true;
      Panel(true);
      REXLOG_INFO("NG2 NX: pause settings opened");
      return;
    }
    ng2::overlay::SetPanel({{870, 404, u"Y   Recomp Settings", 1.0f, 26, 0xFAD58A}}, 0x30);
  } else {
    pauseOpen = false;
  }
  __imp__sub_823E8720(ctx, base);
}
