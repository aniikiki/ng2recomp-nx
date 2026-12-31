// ng2 - Ninja Gaiden II static recompilation
//
// Keyboard and mouse. The SDK's keyboard-and-mouse driver plays as a pad (its
// keybind_* settings: a list of keys per button; a key may be in two lists,
// pressing both buttons, as the game's two-button actions need). This game's
// keys, for the settings the player hasn't set (the game's own actions, from
// its Controller Settings, in brackets):
//
//   W A S D    left stick (move)          mouse       right stick (camera)
//   left mouse, J   X (quick attack)      right mouse, K   Y (strong attack)
//   Space      A (jump)                   E           B (projectile weapon)
//   F          Y + B (ninpo)              C           A + X (wind run)
//   Shift      LT (block)                 Q, middle mouse   RT
//   R          LB                         V           RB
//   Z / X      stick clicks               Tab         BACK
//   Escape     START (B in the menus)     arrows      d-pad
//   Return, Backspace: A and B too (menus)
//
// Whichever of the keyboard and a pad was used last is the one in use (the
// SDK's input system, input_last_used_only): only it plays, and a key or
// click while a pad is in use only makes the keyboard the one in use (the
// keys play from the next press: a key bumped presses nothing, #141); the
// button prompts follow it (gpu/prompts.cpp), the
// mouse moves the camera only then, and the pointer is hidden while a pad
// is in use. (Shift can be bound: SDK patch 0017.)

#include "controls.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <SDL3/SDL.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <rex/cvar.h>
#include <rex/input/input_system.h>
#include <rex/input/mnk/mnk_input_driver.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context.h>

#include "aspect.h"
#include "gpu/guest.h"
#include "menu_mouse.h"
#include "rebind.h"

namespace ng2::extras {
bool CardUp();  // extras.cpp
}

bool HudInPlay();  // extras.cpp

namespace ng2::controls {

namespace {

rex::ui::WindowedAppContext* g_appContext = nullptr;

}  // namespace

void SetAppContext(rex::ui::WindowedAppContext* context) {
  g_appContext = context;
}

Device ActiveDevice() {
  auto* runtime = rex::Runtime::instance();
  auto* input = runtime ? static_cast<rex::input::InputSystem*>(runtime->input_system()) : nullptr;
  if (!input) {
    return Device::kUnknown;
  }
  switch (input->ActiveKind(0)) {
    case rex::input::DeviceKind::kXbox: return Device::kXbox;
    case rex::input::DeviceKind::kPlayStation: return Device::kPlayStation;
    case rex::input::DeviceKind::kNintendo: return Device::kNintendo;
    case rex::input::DeviceKind::kKeyboard: return Device::kKeyboard;
    default: return Device::kUnknown;
  }
}

void ApplyDefaults() {
  static constexpr std::pair<const char*, const char*> kDefaults[] = {
      {"mnk_mode", "true"},
      {"input_last_used_only", "true"},  // (the keys don't play while a pad is in use: #141)
      {"mnk_mouse", "true"},
      {"keybind_a", "Space,C,Return"},
      {"keybind_b", "E,F,Backspace"},
      {"keybind_x", "LMB,J,C"},
      {"keybind_y", "RMB,K,F"},
      {"keybind_left_trigger", "Shift"},
      {"keybind_right_trigger", "Q,MMB"},
      {"keybind_left_shoulder", "R"},
      {"keybind_right_shoulder", "V"},
      {"keybind_lstick_up", "W"},
      {"keybind_lstick_down", "S"},
      {"keybind_lstick_left", "A"},
      {"keybind_lstick_right", "D"},
      {"keybind_lstick_press", "Z"},
      {"keybind_rstick_up", "Numpad8"},
      {"keybind_rstick_down", "Numpad5"},
      {"keybind_rstick_left", "Numpad4"},
      {"keybind_rstick_right", "Numpad6"},
      {"keybind_rstick_press", "X"},
      {"keybind_dpad_up", "Up"},
      {"keybind_dpad_down", "Down"},
      {"keybind_dpad_left", "Left"},
      {"keybind_dpad_right", "Right"},
      {"keybind_back", "Tab"},
      {"keybind_start", "Escape"},
  };
  for (auto [name, value] : kDefaults) {
    const auto* info = rex::cvar::GetFlagInfo(name);
    if (info && info->source == rex::cvar::Source::kDefault) {
      rex::cvar::SetFlagByName(name, value);
    }
  }
}

void Frame() {
  // The mouse moves the camera (and is captured) only while the keyboard and
  // mouse are in use: a pad player's pointer is left alone, and a key or a
  // click hands the camera back to the mouse. The pointer is hidden while a
  // pad is in use. The driver hides it while it captures and, on releasing,
  // puts back what it found, so the pointer is checked again on the UI
  // thread on a change and twice a second: hidden while a pad is in use,
  // auto-hidden while the keyboard is and the driver isn't capturing.
  static std::atomic<bool> queued{false}, keyboardInUse{false}, overlayOpen{false};
  static Device last = Device::kUnknown;
  static bool lastOverlay = false;
  static uint32_t frames = 0, soon = 0;
  // Nothing used yet (at start, or a pad of no known kind): no mouse look,
  // as with a pad. An overlay of the SDK's open (F3, F4): the pointer free
  // and shown for it.
  Device device = ActiveDevice();
  auto* runtime = rex::Runtime::instance();
  auto* input = runtime ? static_cast<rex::input::InputSystem*>(runtime->input_system()) : nullptr;
  bool overlay = input && input->IsOverlayOpen();
  ng2::menu_mouse::FrameStart();
  // A menu up: the pointer free and shown, its buttons and wheel the
  // menus' (menu_mouse.cpp).
  // (not in play: the title's screens, loading; or a menu over play)
  bool play = ng2::aspect::HudShown() || HudInPlay();
  if (play) {
    ng2::menu_mouse::NoteStage(true);
  }
  bool menuItself = ng2::aspect::MenuShown() || ng2::menu_mouse::MenuInputLately();
  bool menu = !play || menuItself;
  // (not under the SDK's own overlay, F3/F4: its clicks are its own)
  // Escape goes back in a menu, but stays START on a chapter card or a briefing (drawn as menus, with
  // nothing to go back to) and once play goes on while a closed menu is still drawn, fading (its pause
  // count: rebind.cpp's InMenuForRemap).
  constexpr uint32_t kGamePaused = 0x84C53A48;
  bool closed = play && int32_t(ng2::guest::Load32(kGamePaused)) <= 0;
  ng2::menu_mouse::SetMenu(menu && !overlay, menuItself && !closed && !ng2::extras::CardUp());
  // There the pointer shows once the mouse is used, and hides again when a
  // controller's button is pressed (the merged pad's presses, unless the
  // mouse's own).
  constexpr uint32_t kMergedPressed = 0x83C08100 + 8;
  // (and again only once it's used in the next menu: not over cutscenes
  // and loading screens after mouse look in play)
  static bool mouseShown = false;
  bool pad = device != Device::kKeyboard && device != Device::kUnknown;
  if (ng2::menu_mouse::TakeMouseUsed()) {
    mouseShown = true;
  } else if (!menu || (pad && ng2::guest::Load32(kMergedPressed) != 0 && !ng2::menu_mouse::PressedThisFrame())) {
    mouseShown = false;
  }
  bool noLook = overlay || menu;  // (no mouse look in a menu either way)
  overlay |= menu && mouseShown;
  bool keyboard = device == Device::kKeyboard && !noLook;
  rex::input::mnk::SetMouseLookActive(keyboard);
  keyboardInUse.store(keyboard);
  overlayOpen.store(overlay);
  if (device != last || overlay != lastOverlay) {
    soon = 10;  // the next frames too, after the driver's own release
  }
  last = device;
  lastOverlay = overlay;
  bool now = soon > 0 || ++frames % 30 == 0;
  if (soon > 0) {
    soon--;
  }
  if (!now || !g_appContext || queued.exchange(true)) {
    return;
  }
  g_appContext->CallInUIThreadDeferred([] {
    queued.store(false);
    bool keyboard = keyboardInUse.load();
    auto* runtime = rex::Runtime::instance();
    auto* window = runtime ? runtime->display_window() : nullptr;
    if (!window) {
      return;
    }
    static bool captureListener = false;
    if (!captureListener) {
      ng2::rebind::AddCaptureListener(window);  // the Controls page's keys
      ng2::menu_mouse::AddListener(window);
      captureListener = true;
    }
    using Visibility = rex::ui::Window::CursorVisibility;
    if (overlayOpen.load()) {
      if (window->GetCursorVisibility() != Visibility::kVisible) {
        window->SetCursorVisibility(Visibility::kVisible);
      }
    } else if (!keyboard) {
      if (window->GetCursorVisibility() != Visibility::kHidden) {
        window->SetCursorVisibility(Visibility::kHidden);
      }
    } else if (!window->IsMouseCaptureRequested() &&
               window->GetCursorVisibility() == Visibility::kHidden) {
      window->SetCursorVisibility(Visibility::kAutoHidden);
    }
#ifdef _WIN32
    // SDL meant it hidden, but it puts its blank cursor in only while it
    // takes the mouse to be over the window: Windows' own shown instead.
    static const bool rehide = [] {
      const char* v = std::getenv("NG2_POINTER_FIX");
      return !(v && v[0] == '0');
    }();
    if (rehide && !SDL_CursorVisible()) {
      if (SDL_Window* focus = SDL_GetKeyboardFocus()) {
        HWND own = static_cast<HWND>(
            SDL_GetPointerProperty(SDL_GetWindowProperties(focus), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        POINT pt{};
        if (own && GetForegroundWindow() == own && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) &&
            ci.hCursor && GetCursorPos(&pt) && WindowFromPoint(pt) == own) {
          // SDL took the mouse to have left (a leave right after the focus
          // came back, with relative mode off for that moment): it shows the
          // arrow there, put back at each move. Its focus back: relative mode
          // on again sets it, a warp to where the pointer is does otherwise.
          const bool hadMouse = SDL_GetMouseFocus() != nullptr;
          if (!hadMouse) {
            if (SDL_GetWindowRelativeMouseMode(focus)) {
              SDL_SetWindowRelativeMouseMode(focus, false);
              SDL_SetWindowRelativeMouseMode(focus, true);
            } else {
              POINT client = pt;
              ScreenToClient(own, &client);
              float density = SDL_GetWindowPixelDensity(focus);
              density = density > 0 ? density : 1.0f;
              SDL_WarpMouseInWindow(focus, float(client.x) / density, float(client.y) / density);
            }
          }
        }
      }
    }
#endif
  });
}

}  // namespace ng2::controls
