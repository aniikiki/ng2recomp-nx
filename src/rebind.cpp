// ng2 - Ninja Gaiden II static recompilation
//
// Controls: the keys and the controller's buttons for the game's actions
// (rebind.h; RECOMP SETTINGS' Controls page).
//
// The game binds actions, not buttons: the profile ([0x84C559E0]) holds an
// action id for each of 12 slots at +8 (A, B, X, Y, LB, RB, LT, RT, then
// four two-button pairs; 0 none), and play asks for an action's buttons
// (sub_823A29D0: the masks, table 0x83B0A068, of the slots holding it). Its
// own Controller Settings write Type A/B and the shoulder types there
// (tables 0x83B00C70 / 0x83B00CD0) and into a copy at 0x83C3EBE8; the
// player's cached masks (0x84F12720 + 96 * player) are made from them as a
// stage starts (sub_823ABB68). The menus read the buttons themselves, so
// Confirm and Back stay A and B.
//
// The slots stay the game's own layout (as its Controller Settings make
// them); the controller is remapped instead, each read in play (Remap, as
// NGB does): a button bound to an action presses the action's buttons in
// that layout, so Wind Run on RB presses X + A, and every move the game reads
// those buttons for (Guillotine Throw, #176) follows. Two buttons bound
// together press the action's while both are held. The menus, and play
// while the bindings are the layout's, get the controller as it is. The
// prompts follow the bindings: each slot's letters (0x83AB3618: 12-byte
// entries, slot, index, a UTF-16 letter; one for each button's slot, two
// for each pair's) are written with them.

// The keyboard: each action's two keys press the controller button(s) it is
// bound to, through the SDK's keyboard pad (keybind_*: keys for each
// button), whose lists are made from these once any differs from its
// default; movement is the left stick, the item menus the d-pad, and Return
// and Backspace stay on A and B for the menus. The camera keys and the stick
// clicks are left to keybind_*.

#include "rebind.h"

#include <cstdlib>
#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/input/input_system.h>
#include <rex/runtime.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/window.h>
#include <rex/ui/window_listener.h>

#include "aspect.h"
#include "gpu/guest.h"
#include "menu_mouse.h"
#include "recomp_i18n.h"

// A controller binding as rebind.h has it: -1 none, 0-9 a button (A, B, X,
// Y, LB, RB, LT, RT, L3, R3), 0x100 | first << 4 | second two together.
REXCVAR_DEFINE_INT32(pad_jump, 0, "Controls",
                     "Jump's button (-1 none, 0 A, 1 B, 2 X, 3 Y, 4 LB, 5 RB, 6 LT, 7 RT, 8 L3, 9 R3)");
REXCVAR_DEFINE_INT32(pad_quick_attack, 2, "Controls", "Quick Attack's button");
REXCVAR_DEFINE_INT32(pad_strong_attack, 3, "Controls", "Strong Attack's button");
REXCVAR_DEFINE_INT32(pad_projectile, 1, "Controls", "Projectile Weapon's button");
REXCVAR_DEFINE_INT32(pad_ninpo, 0x113, "Controls", "Ninpo's button, or two (0x100 + 16 * first + second)");
REXCVAR_DEFINE_INT32(pad_water_run, 0x102, "Controls", "Wind Run's button, or two");
REXCVAR_DEFINE_INT32(pad_block, 6, "Controls", "Block's button");
REXCVAR_DEFINE_INT32(pad_center_camera, 7, "Controls", "Center Camera's button");
REXCVAR_DEFINE_INT32(pad_first_person, 4, "Controls", "1st-Person View's button");
REXCVAR_DEFINE_INT32(pad_interact, 5, "Controls", "Interact's button");

REXCVAR_DEFINE_STRING(key_jump, "Space", "Controls", "Jump's keys (one or two, comma-separated)");
REXCVAR_DEFINE_STRING(key_quick_attack, "LMB,J", "Controls", "Quick Attack's keys");
REXCVAR_DEFINE_STRING(key_strong_attack, "RMB,K", "Controls", "Strong Attack's keys");
REXCVAR_DEFINE_STRING(key_projectile, "E", "Controls", "Projectile Weapon's keys");
REXCVAR_DEFINE_STRING(key_ninpo, "F", "Controls", "Ninpo's keys");
REXCVAR_DEFINE_STRING(key_water_run, "C", "Controls", "Wind Run's keys");
REXCVAR_DEFINE_STRING(key_block, "Shift", "Controls", "Block's keys");
REXCVAR_DEFINE_STRING(key_center_camera, "Q,MMB", "Controls", "Center Camera's keys");
REXCVAR_DEFINE_STRING(key_first_person, "R", "Controls", "1st-Person View's keys");
REXCVAR_DEFINE_STRING(key_interact, "V", "Controls", "Interact's keys");
REXCVAR_DEFINE_STRING(key_move_forward, "W", "Controls", "Move Forward's keys");
REXCVAR_DEFINE_STRING(key_move_back, "S", "Controls", "Move Back's keys");
REXCVAR_DEFINE_STRING(key_move_left, "A", "Controls", "Move Left's keys");
REXCVAR_DEFINE_STRING(key_move_right, "D", "Controls", "Move Right's keys");
REXCVAR_DEFINE_STRING(key_items_up, "Up", "Controls", "The d-pad's up (item menus)");
REXCVAR_DEFINE_STRING(key_items_down, "Down", "Controls", "The d-pad's down");
REXCVAR_DEFINE_STRING(key_items_left, "Left", "Controls", "The d-pad's left");
REXCVAR_DEFINE_STRING(key_items_right, "Right", "Controls", "The d-pad's right");
REXCVAR_DEFINE_STRING(key_inventory, "Escape", "Controls", "START's keys (the inventory)");
REXCVAR_DEFINE_STRING(key_menu, "Tab", "Controls", "BACK's keys (the in-game menu)");

bool HudInPlay();  // extras.cpp
// extras.cpp: 0 none, 1-5 a mission's briefing (3: waiting for a press), 6-21 its results.
uint32_t MissionScreenState();

namespace ng2::rebind {

namespace {

using ng2::guest::Load32;

constexpr uint32_t kProfile = 0x84C559E0;
constexpr uint32_t kSlots = 8, kSlotCount = 12;  // in the profile
constexpr uint32_t kSlotsCopy = 0x83C3EBE8;
constexpr uint32_t kMasks = 0x83B0A068;
constexpr uint32_t kCached = 0x84F12720, kCachedSize = 96, kPlayers = 4;
constexpr uint32_t kLayouts = 0x83B00C70, kShoulderLayouts = 0x83B00CD0, kLayoutSize = 48;
constexpr uint32_t kLayoutType = 56, kShoulderType = 57;  // in the profile
// The players' pad records (68 bytes each), then the merged one.
constexpr uint32_t kPadRecords = 0x83C07FF0, kPadRecordSize = 68;
// The prompts' letters for the first two pair slots: 12-byte entries (slot,
// index, a UTF-16 letter), X A for slot 8 and Y B for 9.
constexpr uint32_t kLetters = 0x83AB3618, kLetter = 8;
// (the button font's: the game's pad tags at 0x83AB3390 map to them, Rd to A;
// the clicks show the sticks, LS and RS)
constexpr char16_t kButtonLetters[kButtons] = {u'A', u'B', u'X', u'Y', u'l', u'r', u'L', u'R', u'(', u')'};

// The game's action ids (0: one of ours only, with no slot).
enum Id : uint32_t {
  kNoId = 0, kNinpo = 1, kWindRun = 2, kJump = 3, kProjectile = 4, kQuick = 5, kStrong = 6,
  kBlock = 7, kCenterCamera = 8, kInteract = 12, kFirstPerson = 13,
};
// The cached masks: the action at each field of a player's.
constexpr std::pair<uint32_t, Id> kCachedFields[] = {
    {8, kQuick}, {12, kProjectile}, {16, kNinpo},  {24, kStrong},
    {28, kJump}, {32, kBlock},      {36, kWindRun}, {72, kCenterCamera},
};

struct Action {
  const char16_t* name;
  const char* key;       // its keys' setting
  const char* pad;       // its controller binding's (null: fixed)
  Id id;
  const char* button;    // fixed: the keyboard pad's list its keys go to
  const char16_t* fixed;  // and what the page shows for the controller
};
constexpr Action kTable[kActions] = {
    {u"Jump", "key_jump", "pad_jump", kJump},
    {u"Quick Attack", "key_quick_attack", "pad_quick_attack", kQuick},
    {u"Strong Attack", "key_strong_attack", "pad_strong_attack", kStrong},
    {u"Projectile Weapon", "key_projectile", "pad_projectile", kProjectile},
    {u"Ninpo", "key_ninpo", "pad_ninpo", kNinpo},
    {u"Wind Run", "key_water_run", "pad_water_run", kWindRun},
    {u"Block", "key_block", "pad_block", kBlock},
    {u"Center Camera", "key_center_camera", "pad_center_camera", kCenterCamera},
    {u"1st-Person View", "key_first_person", "pad_first_person", kFirstPerson},
    {u"Interact", "key_interact", "pad_interact", kInteract},
    {u"Move Forward", "key_move_forward", nullptr, kNoId, "keybind_lstick_up", u"@[pad:LS]"},
    {u"Move Back", "key_move_back", nullptr, kNoId, "keybind_lstick_down", u"@[pad:LS]"},
    {u"Move Left", "key_move_left", nullptr, kNoId, "keybind_lstick_left", u"@[pad:LS]"},
    {u"Move Right", "key_move_right", nullptr, kNoId, "keybind_lstick_right", u"@[pad:LS]"},
    {u"Item Menu Up", "key_items_up", nullptr, kNoId, "keybind_dpad_up", u"@[pad:Lu]"},
    {u"Item Menu Down", "key_items_down", nullptr, kNoId, "keybind_dpad_down", u"@[pad:Ld]"},
    {u"Item Menu Left", "key_items_left", nullptr, kNoId, "keybind_dpad_left", u"@[pad:Ll]"},
    {u"Item Menu Right", "key_items_right", nullptr, kNoId, "keybind_dpad_right", u"@[pad:Lr]"},
    {u"Inventory", "key_inventory", nullptr, kNoId, "keybind_start", u"@[pad:Start]"},
    {u"In-Game Menu", "key_menu", nullptr, kNoId, "keybind_back", u"@[pad:Select]"},
};

void (*g_store)(const char* name, const std::string& value) = nullptr;

// The bindings are settings looked up by name (a hash and a string each):
// what reads them once a frame keeps its own copy, taken again after a
// write here, and a few times a second for writes from elsewhere (the
// settings file, the console).
std::atomic<uint32_t> g_bindingsVersion{1};
constexpr int64_t kBindingsRecheckMs = 250;

int64_t NowMs();

void Store(const char* name, const std::string& value) {
  if (g_store) {
    g_store(name, value);
  } else {
    rex::cvar::SetFlagByName(name, value);
  }
  g_bindingsVersion.fetch_add(1);
}

std::array<std::string, 2> Keys(int action) {
  std::string list = rex::cvar::GetFlagByName(kTable[action].key);
  std::array<std::string, 2> keys;
  size_t n = 0;
  for (size_t at = 0; at <= list.size() && n < 2;) {
    size_t comma = std::min(list.find(',', at), list.size());
    if (comma > at) {
      keys[n++] = list.substr(at, comma - at);
    }
    at = comma + 1;
  }
  return keys;
}

void StoreKeys(int action, const std::array<std::string, 2>& keys) {
  // (the first slot first)
  const std::string& a = keys[0].empty() ? keys[1] : keys[0];
  const std::string& b = keys[0].empty() ? std::string() : keys[1];
  Store(kTable[action].key, b.empty() ? a : a + "," + b);
}

int PadOfNow(int action) {
  if (!kTable[action].pad) {
    return kNone;
  }
  int binding = std::atoi(rex::cvar::GetFlagByName(kTable[action].pad).c_str());
  bool pair = IsPair(binding) && PadPairs(action) && First(binding) < kButtons &&
              Second(binding) < kButtons && First(binding) < Second(binding) && binding < 0x200;
  return pair || (binding >= 0 && binding < kButtons) ? binding : kNone;
}

int PadOf(int action) {
  static std::atomic<int> copy[kActions];
  static std::atomic<uint32_t> copyVersion{0};
  static std::atomic<int64_t> copyAt{0};
  uint32_t version = g_bindingsVersion.load();
  int64_t now = NowMs();
  if (copyVersion.load() != version || now - copyAt.load() >= kBindingsRecheckMs) {
    for (int a = 0; a < kActions; a++) {
      copy[a].store(PadOfNow(a), std::memory_order_relaxed);
    }
    copyAt.store(now);
    copyVersion.store(version);
  }
  return copy[action].load(std::memory_order_relaxed);
}

bool AllDefault() {
  for (const Action& action : kTable) {
    for (const char* name : {action.key, action.pad}) {
      if (!name) {
        continue;
      }
      const auto* info = rex::cvar::GetFlagInfo(name);
      if (info && rex::cvar::GetFlagByName(name) != info->default_value) {
        return false;
      }
    }
  }
  return true;
}

void Store32(uint32_t address, uint32_t value) {
  value = rex::byte_swap(value);
  std::memcpy(ng2::guest::Virtual(address), &value, 4);
}
void Store16(uint32_t address, uint16_t value) {
  value = rex::byte_swap(value);
  std::memcpy(ng2::guest::Virtual(address), &value, 2);
}


void AddKeys(std::string& list, const std::string& key) {
  if (!key.empty()) {
    list += (list.empty() ? "" : ",") + key;
  }
}

// The keyboard pad's lists from the actions' keys.
void ApplyKeys() {
  static uint32_t checkedVersion = 0;
  static int64_t checkedAt = 0;
  uint32_t version = g_bindingsVersion.load();
  int64_t now = NowMs();
  if (checkedVersion == version && now - checkedAt < kBindingsRecheckMs) {
    return;
  }
  checkedVersion = version, checkedAt = now;
  std::string signature;
  for (int a = 0; a < kActions; a++) {
    signature += rex::cvar::GetFlagByName(kTable[a].key) + ';' + std::to_string(PadOf(a)) + ';';
  }
  static std::string applied;
  static bool made = false;
  if (signature == applied) {
    return;
  }
  applied = signature;
  // Left as they are (the game's defaults, controls.cpp, or the player's
  // own keybind_*) until something here differs from its default.
  if (!made && AllDefault()) {
    return;
  }
  made = true;
  static constexpr const char* kButtonBinds[] = {
      "keybind_a", "keybind_b", "keybind_x", "keybind_y", "keybind_left_shoulder",
      "keybind_right_shoulder", "keybind_left_trigger", "keybind_right_trigger",
      "keybind_lstick_press", "keybind_rstick_press"};
  std::string lists[kButtons];
  for (int a = 0; a < kActions; a++) {
    auto keys = Keys(a);
    if (kTable[a].button) {
      rex::cvar::SetFlagByName(kTable[a].button, keys[1].empty() ? keys[0] : keys[0] + "," + keys[1]);
      continue;
    }
    int binding = PadOf(a);
    if (binding == kNone) {
      continue;
    }
    for (int button : {First(binding), IsPair(binding) ? Second(binding) : -1}) {
      if (button >= 0) {
        AddKeys(lists[button], keys[0]);
        AddKeys(lists[button], keys[1]);
      }
    }
  }
  // Kept after the actions' keys (matching controls.cpp) so FirstKey() still
  // names the player's Jump / Projectile key on scrolls and prompts (#238).
  AddKeys(lists[0], "Return");  // the menus' Confirm and Back
  AddKeys(lists[1], "Backspace");
  for (uint32_t i = 0; i < 8; i++) {
    rex::cvar::SetFlagByName(kButtonBinds[i], lists[i]);
  }
  // The sticks' clicks keep their own keys (Z, X: controls.cpp, or the
  // player's keybind_*) until an action is bound to one, and get them back
  // when none is.
  static bool clicksSet[2] = {};
  static std::string clicksOwn[2];
  for (uint32_t i = 8; i < kButtons; i++) {
    if (!lists[i].empty()) {
      if (!clicksSet[i - 8]) {
        clicksOwn[i - 8] = rex::cvar::GetFlagByName(kButtonBinds[i]);
      }
      rex::cvar::SetFlagByName(kButtonBinds[i], lists[i]);
      clicksSet[i - 8] = true;
    } else if (clicksSet[i - 8]) {
      rex::cvar::SetFlagByName(kButtonBinds[i], clicksOwn[i - 8]);
      clicksSet[i - 8] = false;
    }
  }
}

// Key capture: the next key or mouse button pressed, ahead of the keyboard
// driver.
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::atomic<bool> g_capturing{false};
std::atomic<int64_t> g_lastPollMs{0};  // when the page last asked about the wait
std::mutex g_capturedMutex;
std::string g_captured;  // (guarded)
std::chrono::steady_clock::time_point g_captureStart;  // (guarded)
constexpr auto kCaptureTime = std::chrono::seconds(10);  // then given up
bool g_eaten[256] = {};  // keys whose press was taken (UI thread): their release too

class CaptureListener final : public rex::ui::WindowInputListener {
 public:
  void OnKeyDown(rex::ui::KeyEvent& e) override {
    // A taken key's repeats are ours too (its release is): the driver would
    // hold it down otherwise.
    if (g_eaten[uint32_t(e.virtual_key()) & 0xFF]) {
      e.set_handled(true);
      return;
    }
    // A wait its page no longer asks about (the menu closed under it): over.
    if (g_capturing.load() && NowMs() - g_lastPollMs.load() > 300) {
      std::lock_guard lock(g_capturedMutex);
      g_capturing.store(false);
    }
    if (g_capturing.load() && !e.prev_state()) {  // (not the confirming key's repeats)
      std::string name = rex::ui::VirtualKeyToString(e.virtual_key());
      if (name == "Escape") {  // leaves it as it was
        std::lock_guard lock(g_capturedMutex);
        g_capturing.store(false);
      } else {
        Take(std::move(name));
      }
      g_eaten[uint32_t(e.virtual_key()) & 0xFF] = true;
      e.set_handled(true);
    }
  }
  void OnKeyUp(rex::ui::KeyEvent& e) override {
    // Only a taken key's release: another one (the key that confirmed the
    // row, let go after) reaches the keyboard driver.
    if (bool& eaten = g_eaten[uint32_t(e.virtual_key()) & 0xFF]; eaten) {
      eaten = false;
      e.set_handled(true);
    }
  }
  void OnMouseDown(rex::ui::MouseEvent& e) override {
    using Button = rex::ui::MouseEvent::Button;
    if (g_capturing.load() && NowMs() - g_lastPollMs.load() > 300) {
      std::lock_guard lock(g_capturedMutex);
      g_capturing.store(false);
    }
    if (!g_capturing.load()) {
      return;
    }
    switch (e.button()) {
      case Button::kLeft: Take("LMB"); break;
      case Button::kRight: Take("RMB"); break;
      case Button::kMiddle: Take("MMB"); break;
      default: return;
    }
    e.set_handled(true);
  }

 private:
  static void Take(std::string name) {
    if (name.empty()) {
      return;
    }
    std::lock_guard lock(g_capturedMutex);
    if (g_capturing.load()) {
      g_captured = std::move(name);
      g_capturing.store(false);
    }
  }
};
CaptureListener g_listener;

}  // namespace

std::u16string_view Name(int action) {
  std::string key = std::string("controls.") + kTable[action].key;
  return ng2::i18n::Tr(key, kTable[action].name);
}
std::string Key(int action, int slot) {
  return Keys(action)[slot & 1];
}
void SetKey(int action, int slot, const std::string& key) {
  if (!key.empty()) {
    for (int other = 0; other < kActions; other++) {
      auto keys = Keys(other);
      bool had = false;
      for (int s = 0; s < 2; s++) {
        if (keys[s] == key && !(other == action && s == slot)) {
          keys[s].clear();
          had = true;
        }
      }
      if (had) {
        StoreKeys(other, keys);
      }
    }
  }
  auto keys = Keys(action);
  keys[slot & 1] = key;
  StoreKeys(action, keys);
}
bool PadFixed(int action) {
  return kTable[action].pad == nullptr;
}
bool PadPairs(int action) {
  // (the others' prompts show one button)
  return kTable[action].id == kNinpo || kTable[action].id == kWindRun;
}
int Pad(int action) {
  return PadOf(action);
}
const char16_t* PadFixedText(int action) {
  return kTable[action].fixed ? kTable[action].fixed : u"";
}
bool SetPad(int action, int binding) {
  if (PadFixed(action) || (IsPair(binding) && !PadPairs(action))) {
    return false;
  }
  // Interact always keeps a button: without one nothing can be examined or
  // picked up, and the game shows no button for it.
  auto needsOne = [](int a) { return kTable[a].id == kInteract; };
  if (binding == kNone && needsOne(action)) {
    return false;
  }
  // A button, or a pair, swaps with whatever had it: that one gets this
  // one's (none if it can't take a pair, then refused for Interact). A
  // button taken alone doesn't break a pair it is part of: the two can be
  // both, as the game's Ninpo on Strong Attack's and Projectile's.
  int old = PadOf(action);
  if (binding != kNone && binding != old) {
    for (int other = 0; other < kActions; other++) {
      if (other == action || PadFixed(other) || PadOf(other) != binding) {
        continue;
      }
      int given = IsPair(old) && !PadPairs(other) ? kNone : old;
      if (given == kNone && needsOne(other)) {
        return false;
      }
    }
    for (int other = 0; other < kActions; other++) {
      if (other != action && !PadFixed(other) && PadOf(other) == binding) {
        Store(kTable[other].pad, std::to_string(IsPair(old) && !PadPairs(other) ? kNone : old));
      }
    }
  }
  Store(kTable[action].pad, std::to_string(binding));
  return true;
}
bool Default(int action) {
  // The button first, through SetPad (swapped with the action that had it);
  // refused, nothing changes.
  if (const auto* info = kTable[action].pad ? rex::cvar::GetFlagInfo(kTable[action].pad) : nullptr) {
    if (!SetPad(action, int(std::strtol(info->default_value.c_str(), nullptr, 0)))) {
      return false;
    }
  }
  if (const auto* info = kTable[action].key ? rex::cvar::GetFlagInfo(kTable[action].key) : nullptr) {
    Store(kTable[action].key, info->default_value);
  }
  return true;
}
void Defaults() {
  // All at once: the defaults together hold no button twice (one by one, a
  // swap refused for Interact could leave one out).
  for (int a = 0; a < kActions; a++) {
    for (const char* name : {kTable[a].key, kTable[a].pad}) {
      if (const auto* info = name ? rex::cvar::GetFlagInfo(name) : nullptr) {
        Store(name, info->default_value);
      }
    }
  }
  // The game's own Controller Settings to its defaults too (Type A), so it
  // shows these.
  uint32_t profile = Load32(kProfile);
  if (profile >= 0x40000000u && profile < 0xA0000000u) {
    ng2::guest::Virtual(profile)[kLayoutType] = 0;
    ng2::guest::Virtual(profile)[kShoulderType] = 0;
  }
}
void SetStore(void (*store)(const char* name, const std::string& value)) {
  g_store = store;
}

void StartKeyCapture() {
  g_lastPollMs.store(NowMs());
  std::lock_guard lock(g_capturedMutex);
  g_captured.clear();
  g_captureStart = std::chrono::steady_clock::now();
  g_capturing.store(true);
}
void CancelKeyCapture() {
  std::lock_guard lock(g_capturedMutex);
  g_capturing.store(false);
  g_captured.clear();
}
bool PollKeyCapture(std::string& key) {
  g_lastPollMs.store(NowMs());
  std::lock_guard lock(g_capturedMutex);
  if (g_capturing.load() && std::chrono::steady_clock::now() - g_captureStart > kCaptureTime) {
    g_capturing.store(false);
  }
  if (g_capturing.load()) {
    return true;
  }
  key = std::exchange(g_captured, {});
  return false;
}
// On the UI thread, once the window is up (controls.cpp).
void AddCaptureListener(rex::ui::Window* window) {
  constexpr size_t kAheadOfEverything = 100000;
  window->AddInputListener(&g_listener, kAheadOfEverything);
}

namespace {

// The game's pair slots' buttons (A+X, B+Y, X+Y, A+B) and their letters.
constexpr std::pair<int, int> kBuiltInPairs[4] = {{0, 2}, {1, 3}, {2, 3}, {0, 1}};
constexpr char16_t kBuiltInLetters[4][2] = {{u'X', u'A'}, {u'Y', u'B'}, {u'X', u'Y'}, {u'A', u'B'}};

// The game's layout for its Button Layout and Shoulder Buttons (14 in its
// tables: a slot the other table sets).
void GameLayout(uint8_t type, uint8_t shoulders, uint32_t (&slots)[kSlotCount]) {
  for (uint32_t i = 0; i < kSlotCount; i++) {
    uint32_t face = Load32(kLayouts + kLayoutSize * (type & 1) + 4 * i);
    uint32_t shoulder = Load32(kShoulderLayouts + kLayoutSize * (shoulders & 3) + 4 * i);
    slots[i] = shoulder != 14 ? shoulder : face != 14 ? face : 0;
  }
}

// The controller bindings a game layout gives (kNone for the fixed rows).
std::array<int, kActions> LayoutBindings(uint8_t type, uint8_t shoulders) {
  uint32_t slots[kSlotCount];
  GameLayout(type, shoulders, slots);
  std::array<int, kActions> bindings;
  bindings.fill(kNone);
  for (int a = 0; a < kActions; a++) {
    for (uint32_t i = 0; kTable[a].pad && i < kSlotCount; i++) {
      if (slots[i] == kTable[a].id) {
        bindings[a] = i < 8 ? int(i) : Pair(kBuiltInPairs[i - 8].first, kBuiltInPairs[i - 8].second);
        break;
      }
    }
  }
  return bindings;
}

// These settings are a game layout's, as it gives them.
bool PadIsLayout(int layout) {
  auto bindings = LayoutBindings(uint8_t(layout >> 2), uint8_t(layout & 3));
  for (int a = 0; a < kActions; a++) {
    if (kTable[a].pad && PadOf(a) != bindings[a]) {
      return false;
    }
  }
  return true;
}

// The game's layout as these settings (its own Controller Settings
// changed, or a save with another layout loaded).
void ImportLayout(uint8_t type, uint8_t shoulders) {
  auto bindings = LayoutBindings(type, shoulders);
  for (int a = 0; a < kActions; a++) {
    if (kTable[a].pad) {
      Store(kTable[a].pad, std::to_string(bindings[a]));
    }
  }
}

bool PadAllDefault() {
  for (const Action& action : kTable) {
    if (!action.pad) {
      continue;
    }
    const auto* info = rex::cvar::GetFlagInfo(action.pad);
    if (info && rex::cvar::GetFlagByName(action.pad) != info->default_value) {
      return false;
    }
  }
  return true;
}

uint32_t g_lastProfile = 0;
// When the game's Controller Settings page last ran.
std::atomic<int64_t> g_layoutPageMs{-1000000};

int g_lastLayout = -1;  // the profile's Button Layout and Shoulder Buttons, as last seen

// The controller in play, each read: its buttons go to the actions they are
// bound to, as the game's layout has those (NGB's xbox_pad_remap). The menus,
// cutscenes and loading screens get it as it is, and so does play while the
// bindings are the game's layout. The d-pad, START, BACK and the sticks are
// always as they are.
std::atomic<uint32_t> g_gameButtons[kActions] = {};  // the action's game buttons (bit per 0-7)
std::atomic<int> g_binding[kActions] = {};
std::atomic<bool> g_identity{true};

// The move list's button pictures (Techniques): sub_836DC4F0 draws an
// action's by its picture id (1 Quick Attack, 2 Strong Attack, 3 Projectile
// Weapon, 4 Jump, 5 Wind Run, 6 Center Camera, 7 Block), through a table of
// the entries of 0x82287A50 (12 bytes: a count, then that many pictures) the
// game fills with the slots of those actions (sub_836DB730, as it draws the
// list). With the slots the layout's, the entries here are the bindings':
// each id's index into 0x82287A50 (0: the game's own).
constexpr uint32_t kPictureEntries = 0x82287A50, kPictureEntry = 12, kPictureTable = 0x83AB4C98;
constexpr Id kPictureActions[] = {kNoId, kQuick, kStrong, kProjectile, kJump, kWindRun, kCenterCamera, kBlock};
constexpr uint32_t kPictures = std::size(kPictureActions);
std::atomic<uint32_t> g_pictureIndex[kPictures] = {};

constexpr uint16_t kButtonBits[6] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200};  // A B X Y LB RB
constexpr uint16_t kClickBits[2] = {0x0040, 0x0080};  // L3 R3
constexpr int kDown = 40;  // a trigger's value that counts as pressed

// Per user: the pairs' latches, a pair button's time down alone and the end
// of a tap let go in it (the controller's buttons, kButtons); the hold-back of
// a two-button move's own pair (the game's buttons, 8); what closed a menu,
// still held (bits: 1 A, 2 B, 4 START, 8 BACK).
struct RemapState {
  bool latched[kActions];
  int64_t aloneSince[kButtons], tapUntil[kButtons];
  int64_t downAt[8];
  bool was[8], heldBack[8], sent[kButtons];
  uint8_t menuHeld;
};
RemapState g_remap[4] = {};
// Per user, with bindings of the player's own: when Block's, Strong
// Attack's and 1st-Person View's bindings were last read down on the
// controller itself (NowMs; 0: up), whatever the game is given, for
// sub_82411598 and sub_823A29D0 below (#210).
std::atomic<int64_t> g_bindingDownAt[4][3] = {};
// Per user: when the controller last reached the game as it is, for a menu,
// with bindings of the player's own (NowMs; 0: the bindings are applied).
std::atomic<int64_t> g_menuRawAt[4] = {};

void ResetRemap(RemapState& s) {
  uint8_t menuHeld = s.menuHeld;
  s = {};
  s.menuHeld = menuHeld;
}

// The game's pause count: above 0 from the frame its Start or Back menu
// opens to the frame play goes on again (0 in play). Trusted only with a
// menu up, so a count left behind can't take the bindings away. The menus' own sign
// (menu_mouse::InMenu) lags behind that: a menu's fade-out and the NOW
// SAVING after the Back menu are drawn as menus, about 0.2 s after the Start
// menu and 1.5 s after the Back menu, and a press in it reached play as it
// was (#183: LB bound to Block opened 1st-Person View). Once the word drops,
// play has the bindings, until InMenu has gone too, play has ended (Quit
// Game: the title's menus follow with no gap) or 2 s.
constexpr uint32_t kGamePaused = 0x84C53A48;
// A chapter's card and a mission's briefing go the same way: still drawn,
// fading, for about 0.4 s after play has begun, most noticed on a restart
// after a death with Skip Death Screen and Auto Chapter Screen on (#183).
// Play that begins right after one has the bindings too. (Not before it
// begins: a cutscene there is skipped with the controller as it is.)
// (A menu opened in that time, the Quick Menu too, pauses: it has the
// controller as it is a frame later.)
constexpr uint32_t kChapterCardState = 0x8532DCD0;  // 0: none

bool InMenuForRemap() {
  static bool wasPaused = false, wasPlay = false, closing = false;
  static int64_t closedAt = 0, cardAt = -10000;
  bool menu = ng2::menu_mouse::InMenu();
  bool paused = int32_t(ng2::guest::Load32(kGamePaused)) > 0 && menu;
  int64_t now = NowMs();
  bool play = ng2::aspect::HudShown() || ::HudInPlay();
  const uint32_t mission = ::MissionScreenState();
  if (ng2::guest::Load32(kChapterCardState) != 0 || (mission >= 1 && mission <= 5)) {
    cardAt = now;
  }
  if ((wasPaused && !paused) || (play && !wasPlay && now - cardAt < 1000)) {
    closing = true;
    closedAt = now;
  }
  wasPaused = paused;
  wasPlay = play;
  if (paused) {
    return true;
  }
  if (closing && (!menu || !play || now - closedAt > 2000)) {
    closing = false;
  }
  return menu && !closing;
}

void Remap(uint32_t user, rex::input::X_INPUT_STATE& state) {
  if (user >= 4) {
    return;
  }
  RemapState& s = g_remap[user];
  auto& pad = state.gamepad;
  uint16_t buttons = pad.buttons;
  const bool inMenu = InMenuForRemap();
  {
    bool identity = g_identity.load(std::memory_order_relaxed);
    auto down = [&](int button) {
      return button < 6    ? (buttons & kButtonBits[button]) != 0
             : button == 6 ? pad.left_trigger > kDown
             : button == 7 ? pad.right_trigger > kDown
                           : (buttons & kClickBits[button - 8]) != 0;
    };
    bool held[3] = {};
    for (int a = 0; a < kActions && !identity; a++) {
      int binding = g_binding[a].load(std::memory_order_relaxed);
      Id id = kTable[a].id;
      if ((id == kBlock || id == kStrong || id == kFirstPerson) && kTable[a].pad && binding != kNone) {
        // (1st-Person View: only while still on the game's own button for
        // it, LB. On another, the game's test, on the controller as it is,
        // can't tell it from what LB is bound to now.)
        bool own = id != kFirstPerson || binding == 4;  // (4: LB)
        held[id == kBlock ? 0 : id == kStrong ? 1 : 2] =
            own && down(First(binding)) && (!IsPair(binding) || down(Second(binding)));
      }
    }
    int64_t now = NowMs();
    for (int i = 0; i < 3; i++) {
      g_bindingDownAt[user][i].store(held[i] ? now : 0, std::memory_order_relaxed);
    }
    g_menuRawAt[user].store(!identity && inMenu ? now : 0, std::memory_order_relaxed);
  }
  if (inMenu) {
    ResetRemap(s);
    s.menuHeld = (buttons & 0x1000 ? 1 : 0) | (buttons & 0x2000 ? 2 : 0) | (buttons & 0x10 ? 4 : 0) |
                 (buttons & 0x20 ? 8 : 0);
    return;
  }
  if (g_identity.load(std::memory_order_relaxed)) {
    ResetRemap(s);
    s.menuHeld = 0;  // (the same button in play: nothing to hold back)
    return;
  }
  // What closed a menu, held as it gives way to play: nothing until let go
  // (A closing a message and still down would do A's action in play).
  constexpr uint16_t kMenuBits[4] = {0x1000, 0x2000, 0x10, 0x20};
  for (int i = 0; i < 4; i++) {
    if ((s.menuHeld & (1 << i)) && !(buttons & kMenuBits[i])) {
      s.menuHeld &= ~(1 << i);
    }
    if (s.menuHeld & (1 << i)) {
      buttons &= ~kMenuBits[i];
    }
  }
  // (v: the controller's buttons, out: the game's, which has no clicks)
  int v[kButtons];
  for (int i = 0; i < 6; i++) {
    v[i] = buttons & kButtonBits[i] ? 255 : 0;
  }
  v[6] = pad.left_trigger, v[7] = pad.right_trigger;
  v[8] = buttons & kClickBits[0] ? 255 : 0;
  v[9] = buttons & kClickBits[1] ? 255 : 0;
  int out[8] = {};
  auto press = [&](int action, int value) {
    uint32_t game = g_gameButtons[action].load(std::memory_order_relaxed);
    for (int i = 0; i < 8; i++) {
      if (game & (1u << i)) {
        out[i] = std::max(out[i], value);
      }
    }
  };
  int64_t now = NowMs();
  // Two buttons held together first: their action. Each one's own action
  // waits: from the pair's press until both are let go (the second let go
  // after the first would do its own), and, as a pair's first button goes
  // down alone, a few frames for the second to join it (let go in them, a
  // tap: its own action, a moment).
  bool member[kButtons] = {}, inLatched[kButtons] = {}, quiet[kButtons] = {};
  int held[kButtons];
  std::copy(std::begin(v), std::end(v), held);
  uint32_t single[kButtons] = {};  // each button's own action's game buttons
  for (int a = 0; a < kActions; a++) {
    int binding = g_binding[a].load(std::memory_order_relaxed);
    if (kTable[a].pad && binding != kNone && !IsPair(binding)) {
      single[binding] |= g_gameButtons[a].load(std::memory_order_relaxed);
    }
  }
  bool natural[kActions] = {};
  uint32_t own = 0;  // the game pairs of two-button moves done by their own binding
  for (int a = 0; a < kActions; a++) {
    int binding = g_binding[a].load(std::memory_order_relaxed);
    int f = First(binding), b = Second(binding);
    // (a pair whose two buttons' own actions make its game pair: the game
    // tells the two apart itself, with no wait, and nothing is held back)
    natural[a] = kTable[a].pad && IsPair(binding) && single[f] && single[b] &&
                 (single[f] | single[b]) == g_gameButtons[a].load(std::memory_order_relaxed);
    if (!kTable[a].pad || !IsPair(binding) || natural[a]) {
      s.latched[a] = false;
      continue;
    }
    member[f] = member[b] = true;
    if (held[f] > kDown && held[b] > kDown) {
      press(a, std::min(held[f], held[b]));
      own |= g_gameButtons[a].load(std::memory_order_relaxed);
      s.latched[a] = true;
    } else if (held[f] <= kDown && held[b] <= kDown) {
      s.latched[a] = false;
    }
    if (s.latched[a]) {
      inLatched[f] = inLatched[b] = true;
    }
  }
  for (int p = 0; p < kButtons; p++) {  // then each pair button once (two pairs may share one)
    if (!member[p]) {
      continue;
    }
    if (inLatched[p]) {
      quiet[p] = true;
      s.aloneSince[p] = 0;
      continue;
    }
    // (let go before its own action went out, however short a press the
    // reads saw: a tap)
    if (held[p] <= kDown && s.aloneSince[p] && !s.sent[p] && now - s.aloneSince[p] < 250) {
      s.tapUntil[p] = now + 50;
    }
    if (held[p] <= kDown) {
      s.aloneSince[p] = 0;
    } else if (!s.aloneSince[p]) {
      s.aloneSince[p] = now;
      s.sent[p] = false;
    }
    if (s.aloneSince[p] && now - s.aloneSince[p] < 60) {  // 60 ms for the other
      quiet[p] = true;
    } else if (s.aloneSince[p]) {
      s.sent[p] = true;
    }
  }
  for (int p = 0; p < kButtons; p++) {
    if (quiet[p]) {
      v[p] = 0;
    } else if (s.tapUntil[p] > now && !v[p]) {
      v[p] = 255;
    }
  }
  for (int a = 0; a < kActions; a++) {
    int binding = g_binding[a].load(std::memory_order_relaxed);
    if (kTable[a].pad && binding != kNone && !IsPair(binding) && v[binding]) {
      press(a, v[binding]);
      uint32_t game = g_gameButtons[a].load(std::memory_order_relaxed);
      own |= std::popcount(game) == 2 ? game : 0;
    }
  }
  // A two-button move bound elsewhere: the game's own pair (X + A for Wind
  // Run) made by two other actions pressed together (within 40 ms of each
  // other, the game's two frames and a little) would still be it: the one of
  // the two that went down last waits until it is let go. One pressed while
  // the other is held longer (an attack in a jump) goes, and so does the
  // move's own button.
  for (int i = 0; i < 8; i++) {
    bool down = out[i] > kDown;
    if (down && !s.was[i]) {
      s.downAt[i] = now;
    }
    if (!down) {
      s.heldBack[i] = false;
    }
    s.was[i] = down;
  }
  for (int a = 0; a < kActions; a++) {
    uint32_t game = g_gameButtons[a].load(std::memory_order_relaxed);
    int binding = g_binding[a].load(std::memory_order_relaxed);
    if (!PadPairs(a) || std::popcount(game) != 2 || s.latched[a] ||
        (binding != kNone && !IsPair(binding) && v[binding])) {
      continue;  // (its own one button: the pair is it)
    }
    int b0 = std::countr_zero(game), b1 = 31 - std::countl_zero(game);
    if (natural[a] || out[b0] <= kDown || out[b1] <= kDown || s.heldBack[b0] ||
        s.heldBack[b1]) {
      continue;
    }
    int64_t gap = std::abs(s.downAt[b0] - s.downAt[b1]);
    if (gap < 40) {
      s.heldBack[s.downAt[b0] > s.downAt[b1] ? b0 : b1] = true;
    }
  }
  buttons &= ~(0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x0100 | 0x0200);
  // A click bound to an action is only that action's (the game's play reads
  // no clicks: kept out in case something does).
  for (int a = 0; a < kActions; a++) {
    int binding = g_binding[a].load(std::memory_order_relaxed);
    if (kTable[a].pad && binding != kNone) {
      for (int button : {First(binding), IsPair(binding) ? Second(binding) : -1}) {
        if (button >= 8) {
          buttons &= ~kClickBits[button - 8];
        }
      }
    }
  }
  for (int i = 0; i < 6; i++) {
    if (out[i] > kDown && (!s.heldBack[i] || (own & (1u << i)))) {
      buttons |= kButtonBits[i];
    }
  }
  pad.buttons = buttons;
  pad.left_trigger = uint8_t(s.heldBack[6] && !(own & 0x40) ? 0 : out[6]);
  pad.right_trigger = uint8_t(s.heldBack[7] && !(own & 0x80) ? 0 : out[7]);
}

}  // namespace

void GameControllerPage() {
  g_layoutPageMs.store(NowMs());
}

void ApplyPad() {
  uint32_t profile = Load32(kProfile);
  if (profile >= 0x40000000u && profile < 0xA0000000u) {
    // The game's own Controller Settings: its layout taken as these
    // settings when it changes there, or when a save with another layout
    // loads while these are the defaults.
    uint8_t type = ng2::guest::Virtual(profile)[kLayoutType] & 1;
    uint8_t shoulders = ng2::guest::Virtual(profile)[kShoulderType] & 3;
    int layout = type << 2 | shoulders;
    // (a change made on that page; another, a save loading, only while
    // these are still the layout the game had, or the defaults: custom ones
    // stay)
    if (layout != g_lastLayout || profile != g_lastProfile) {
      bool onPage = layout != g_lastLayout && profile == g_lastProfile && NowMs() - g_layoutPageMs.load() < 500;
      bool asTheGameHad = g_lastLayout >= 0 && PadIsLayout(g_lastLayout);
      if (onPage || ((asTheGameHad || PadAllDefault()) && !PadIsLayout(layout))) {
        ImportLayout(type, shoulders);
      }
    }
    g_lastProfile = profile, g_lastLayout = layout;
  }
  ApplyKeys();
  if (profile < 0x40000000u || profile >= 0xA0000000u) {
    return;
  }
  // The game's slots stay its own layout's (custom slots, as 0.9.1 and
  // before wrote them into profiles, put back): the controller is remapped
  // instead (Remap, below), so whatever the game reads its buttons for
  // follows the bindings (#176: Guillotine Throw, A + X, with Wind Run on
  // one button).
  uint8_t type = ng2::guest::Virtual(profile)[kLayoutType] & 1;
  uint8_t shoulders = ng2::guest::Virtual(profile)[kShoulderType] & 3;
  uint32_t slots[kSlotCount];
  GameLayout(type, shoulders, slots);
  auto layoutBindings = LayoutBindings(type, shoulders);
  bool identity = true;
  for (int a = 0; a < kActions; a++) {
    uint32_t buttons = 0;
    for (uint32_t i = 0; kTable[a].pad && i < kSlotCount; i++) {
      if (slots[i] != kTable[a].id) {
        continue;
      }
      buttons = i < 8 ? 1u << i
                      : (1u << kBuiltInPairs[i - 8].first) | (1u << kBuiltInPairs[i - 8].second);
      break;
    }
    g_gameButtons[a].store(buttons, std::memory_order_relaxed);
    g_binding[a].store(PadOf(a), std::memory_order_relaxed);
    identity &= !kTable[a].pad || PadOf(a) == layoutBindings[a];
  }
  g_identity.store(identity, std::memory_order_relaxed);
  // The prompts' letters: each slot's, the button(s) bound to its action
  // (the game's while these are its layout). The entries (slot, index, a
  // letter) are in the game's own order: RB, LB, RT, LT, A, B, X, Y, then
  // the pairs' two each.
  for (uint32_t e = 0; e < 16; e++) {
    uint32_t at = kLetters + 12 * e;
    uint32_t slot = Load32(at), index = Load32(at + 4);
    if (slot >= kSlotCount || index > 1) {
      continue;
    }
    int binding = kNone;
    for (int a = 0; !identity && a < kActions; a++) {
      if (kTable[a].pad && slots[slot] == kTable[a].id) {
        binding = PadOf(a);
      }
    }
    char16_t letter = slot < 8 ? kButtonLetters[slot] : kBuiltInLetters[slot - 8][index];
    int button = binding == kNone ? -1 : index && IsPair(binding) ? Second(binding) : First(binding);
    if (button >= 0) {
      letter = kButtonLetters[button];
    }
    Store16(at + kLetter, letter);
  }
  // The move list's pictures: the bindings' (the game's while these are its
  // layout), in entries of our own the game's table is pointed at.
  static uint32_t entries = rex::Runtime::instance()->memory()->SystemHeapAlloc(kPictures * kPictureEntry);
  for (uint32_t id = 1; id < kPictures; id++) {
    int binding = kNone;
    for (int a = 0; a < kActions; a++) {
      if (kTable[a].pad && kTable[a].id == kPictureActions[id]) {
        binding = PadOf(a);
      }
    }
    uint32_t index = 0;
    if (!identity && binding != kNone && entries) {
      // (a button's picture, from the game's entry for its slot; the clicks'
      // are the sticks', 8 and 9, which no entry has)
      auto picture = [](int button) {
        return button < 8 ? Load32(kPictureEntries + kPictureEntry * button + 4) : uint32_t(button);
      };
      uint32_t entry = entries + kPictureEntry * id;
      Store32(entry, IsPair(binding) ? 2 : 1);
      Store32(entry + 4, picture(First(binding)));
      Store32(entry + 8, IsPair(binding) ? picture(Second(binding)) : 0);
      // (kPictureEntries + 12 * index, in 32 bits as the game adds it: the
      // entry's distance in words over 3, 0xAAAAAAAB being 3's inverse)
      index = (entry - kPictureEntries) / 4 * 0xAAAAAAABu & 0x3FFFFFFFu;
    }
    g_pictureIndex[id].store(index, std::memory_order_relaxed);
  }
  static bool filtered = false;
  if (!filtered) {
    auto* runtime = rex::Runtime::instance();
    if (auto* input = runtime ? static_cast<rex::input::InputSystem*>(runtime->input_system()) : nullptr) {
      input->SetStateFilter(Remap);
      filtered = true;
    }
  }
  bool same = true;
  for (uint32_t i = 0; i < kSlotCount; i++) {
    same &= Load32(profile + kSlots + 4 * i) == slots[i];
  }
  if (same) {
    return;
  }
  for (uint32_t i = 0; i < kSlotCount; i++) {
    Store32(profile + kSlots + 4 * i, slots[i]);
    Store32(kSlotsCopy + 4 * i, slots[i]);
  }
  // The players' cached masks, as sub_823ABB68 makes them.
  for (uint32_t p = 0; p < kPlayers; p++) {
    for (auto [field, action] : kCachedFields) {
      uint32_t mask = 0;
      for (uint32_t i = 0; i < kSlotCount; i++) {
        mask |= slots[i] == action ? Load32(kMasks + 4 * i) : 0;
      }
      Store32(kCached + kCachedSize * p + field, mask);
    }
  }
}

}  // namespace ng2::rebind

// The game's own "an action's button held" (sub_82411598(action): the
// profile's slots holding it, each tested in the pad's held buttons; asked
// for Block, which holds essence back while held, and Strong Attack) tests
// LB's and RB's slots with other buttons' bits (0x400, 0x800, the sticks'
// clicks), not 0x1000 and 0x2000: an action on LB or RB is never held for
// it (#142: Block on RB let essence be absorbed), and a stick's click holds
// it. (The game's own layouts put only Interact and 1st-Person View there.)
// Answered here as it does, with LB's and RB's buttons: a button's slot by
// its bit, a pair's by both of its two.
REX_EXTERN(__imp__sub_82411598);
REX_HOOK_RAW(sub_82411598) {
  using namespace ng2::rebind;
  using ng2::guest::Load32;
  uint32_t action = ctx.r3.u32;
  uint32_t profile = Load32(kProfile);
  if (profile < 0x40000000u || profile >= 0xA0000000u) {
    __imp__sub_82411598(ctx, base);
    return;
  }
  // Its pad: the demo's (5) while one plays, else the player's.
  constexpr uint32_t kDemoMode = 0x83BD1C68, kPlayerPad = 0x84C3DA3E;
  uint32_t pad = Load32(kDemoMode) == 2 ? 5 : ng2::guest::Virtual(kPlayerPad)[0];
  uint32_t held = Load32(kPadRecords + kPadRecordSize * pad);
  // The pair slots' two buttons (A+X, B+Y, X+Y, A+B), as it tests them.
  constexpr uint32_t kPairBits[4] = {0x10 | 0x40, 0x20 | 0x80, 0x40 | 0x80, 0x10 | 0x20};
  bool isHeld = false;
  for (uint32_t slot = 0; slot < kSlotCount && !isHeld; slot++) {
    if (Load32(profile + kSlots + 4 * slot) != action) {
      continue;
    }
    uint32_t bits = slot < 8 ? Load32(kMasks + 4 * slot) : kPairBits[slot - 8];
    isHeld = bits != 0 && (held & bits) == bits;
  }
  // The action's own binding held on the controller counts too. With a menu
  // up the controller reaches the game as it is, for the menu, but the game
  // still asks this as the Quick Menu or a pause opens and closes: Block held
  // on its binding all along was not held for it there, and the essence held
  // back was absorbed (#210). The same in play while a binding's button is
  // kept from the game for a moment (what closed a menu, a pair's wait).
  if (!isHeld && (action == kBlock || action == kStrong)) {
    // (as of the controller's last read, a moment ago: one unplugged is read
    // no more)
    int64_t now = NowMs();
    for (auto& user : g_bindingDownAt) {
      int64_t at = user[action == kStrong].load(std::memory_order_relaxed);
      isHeld |= at != 0 && now - at < 250;
    }
  }
  ctx.r3.u64 = isHeld ? 1 : 0;
}

// An action's picture in the move list (r3: its id, above): the bindings'
// entry while the game's table points to it.
REX_EXTERN(__imp__sub_836DC4F0);
REX_HOOK_RAW(sub_836DC4F0) {
  using namespace ng2::rebind;
  uint32_t id = ctx.r3.u32;
  uint32_t index = id < kPictures ? g_pictureIndex[id].load(std::memory_order_relaxed) : 0;
  if (!index) {
    __imp__sub_836DC4F0(ctx, base);
    return;
  }
  uint32_t at = kPictureTable + 4 * id;
  uint32_t game = Load32(at);
  Store32(at, index);
  __imp__sub_836DC4F0(ctx, base);
  Store32(at, game);
}

// An action's buttons (sub_823A29D0(action): the masks of the slots holding
// it), which the game tests in the pad's held buttons for 1st-Person View.
// With a menu up the controller reaches the game as it is, and the game can
// still act on it for a moment: with Block on LB, opening the Quick Menu
// while Ryu's guard was broken turned to 1st-Person View, LB's own action
// (#210). While that lasts, 1st-Person View has no buttons unless it is still
// on LB and LB is held.
REX_EXTERN(__imp__sub_823A29D0);
REX_HOOK_RAW(sub_823A29D0) {
  using namespace ng2::rebind;
  uint32_t action = ctx.r3.u32;
  __imp__sub_823A29D0(ctx, base);
  if (action != kFirstPerson || ctx.r3.u32 == 0) {
    return;
  }
  int64_t now = NowMs();
  bool raw = false, down = false;
  for (int user = 0; user < 4; user++) {
    int64_t at = g_menuRawAt[user].load(std::memory_order_relaxed);
    raw |= at != 0 && now - at < 250;
    at = g_bindingDownAt[user][2].load(std::memory_order_relaxed);
    down |= at != 0 && now - at < 250;
  }
  if (raw && !down) {
    ctx.r3.u64 = 0;
  }
}
