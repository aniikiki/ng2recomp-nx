# Settings Reference

Everything is in the game's own menus: **RECOMP SETTINGS** on the title menu, and **Recomp
Settings** in the in-game menu (Back, under Save Method). Changes apply at once and are saved;
each defaults to the game's own behaviour.

## Menu Categories

- **Graphics**: Render Scale (1x to 8x, with the resolution it draws at, as "2x 2240x1168");
  Anti-Aliasing (off, or 2x MSAA as on the console, 4x, 8x); Texture Filtering (the game's, or
  4x to 16x anisotropic); Texture LOD Bias (the game's, 0 or -1: less shimmer at higher render
  scales); Normal Map Filtering (the game's, or trilinear: normal maps filtered between their mip
  levels too, so no bands slide over lit surfaces); Shadows (the game's, or Hi-Res: the 1024x1024 shadow map in fights
  too, where the game drops to 512x512); Bloom (on, reduced, off); Post-Effects (off: no blur, no white
  flashes); Screen Shake (off: the camera doesn't shake on hits, finishers and explosions)
- **Display**: Window Mode (windowed, borderless, fullscreen) and Window Size; Aspect Ratio (16:9,
  16:10, 21:9, 32:9, 4:3); Field of View (Default, or 45 to 90 vertical degrees; custom values 30 to
  100 can also be set via `fov` in `ng2.toml`; cutscenes that can be skipped keep the
  game's own FOV; one that can't may be drawn with yours); V-Sync (Off, FIFO, Mailbox, Adaptive; a mode the driver lacks falls back
  to FIFO); Frame Pacing (Timer, the game's own 60 Hz clock, or Auto: the game's frames on the
  display's own refreshes, measured from the frames reaching the screen, so no frame is shown
  twice for the drift on a screen a little off 60 Hz, as 59.94; it needs VK_KHR_present_wait, or on
  Windows, where the driver lacks it (AMD), it follows the monitor's own refreshes; else it runs as
  Timer). Timer is the default: use it on a variable-refresh display, G-Sync or FreeSync.
  In the Steam Deck's Game Mode (and any game run through gamescope) Auto acts as Timer: there it
  gave me uneven frame pacing. Input Latency Lowest there keeps the game's frames on the display's
  refreshes by itself, whichever Frame Pacing is set; Frame Rate (60 FPS, 120 FPS (Fixed) or Variable
  (VFR), experimental: the game's renderer draws extra frames between each of the game's 60 Hz ticks, from
  game state blended between the ticks; Variable draws as many as the display holds, up to its VFR FPS
  Limit, Match Refresh or 120 FPS)
- **Cheats**: Infinite Health; Infinite Ninpo (each cast's ninpo filled back); One Hit Kill (any
  hit that does damage kills the enemy); Instant Charge (Ultimate Techniques charge at once); Infinite Ammo
  (arrows and special shuriken aren't used up); Auto Guard (Ryu automatically blocks any hit he could have
  guarded, without blocking unblockables or interrupting moves); Unlock Costumes;
  All Weapons and Ninpo (Level 1 or 3: every melee and projectile weapon, ninpo and ammo, given at a
  new game, a load and a stage's start; what it gives stays in the save when it's turned off, as
  items found); All Crystal Skulls; Max HP and Ninpo (the life and ninpo upgrades full while it's
  on; the save keeps your own)
- **Interface**: HUD (shown, fading out when not fighting, hidden); Hi-Res Font (text drawn from
  glyphs twice the size, sharper above 720p; from the next start); Smooth HUD and Menus (the 2D
  always filtered); Show FPS; Button Prompts (Auto follows the device in use; Xbox, PlayStation,
  Nintendo, Keyboard); Mouse Sensitivity (0.25 to 8); Achievement Notifications; Menu Language
  (only with a mod that translates these settings; Auto follows the game's language)
- **Extras**: Skip Intro; Allow Skipping Cutscenes (any, watched or
  not); Auto Skip Cutscenes (by themselves); Skip Death Screen (straight to the
  game over menu); Auto Chapter Screen (chapter cards and mission briefings go on by themselves);
  More Blood (twice the blood sprays and stains)
- **Gameplay**: Input Latency (Original, the default: each frame shown after the game's wait for the vblank,
  as on the console; Low: shown as soon as it is drawn, up to a refresh sooner (about 14 ms on a 165 Hz display); Lowest: also no finished
  frame waits for the screen, which needs VK_KHR_present_wait; under gamescope, as in the Steam Deck's
  Game Mode, that needs VK_EXT_present_timing, which SteamOS has from 3.10, and acts as Low without it); Unlock Difficulties (every path in New Game and Mission Mode, at once
  either way); Modern Camera (Master Edition's camera, from the modern versions of the game: a
  freer camera that follows less tightly); OT/UT Free Camera
  (the camera stays under your control during Obliteration Techniques, Ultimate Techniques and
  throws); Ultimate Techniques (Original, the default; No Essence: essence orbs are not drawn in to
  immediately charge Ultimate Techniques; Off: disables Ultimate Technique charging)
- **Controls**: a table of the game's actions, each with two keys (or mouse buttons) and a
  controller button. Confirm on a cell, then press the key or the button (Ninpo and Wind Run take
  one button or two held together); X clears a cell, Y gives the row its defaults, and Default
  Controls brings everything back. A key or button given to an action leaves the one that had it.
  The sticks' clicks (L3, R3), which the game leaves unused, can be given to an action too. The
  sticks, the d-pad, START and BACK stay the controller's, and the menus keep A and B (Return
  and Escape on the keyboard). The game's own prompts show the buttons chosen.

The game's own Options (camera, controller, sound, screen) are where they always were.

## `ng2.toml`-Only Settings

Some settings have no menu entry; they go in `ng2.toml`:

- `async_pipelines = false`: make render pipelines as they're needed instead of in the background
  (a new effect can stutter, but never appears a frame late)
- `log_hitches = true`: log every frame that takes over 25 ms with what the renderer spent it on
- `half_pixel_offset = false`: drop the console's half-pixel shift
- `frame_pacing_phase = 5`: where in a refresh Frame Pacing Auto starts a frame (% of it)
