# PBZ Hook + PBZ Trainer

An unofficial in-game overlay and trainer for **Phantom Blade Zero** on PC (DirectX 12), split the
way Script Hook V is for GTA V:

| | Script Hook V | Here |
|---|---|---|
| Engine, loaded with the game | `ScriptHookV.dll` | `version.dll` (**PBZ Hook**) next to `PBZ.exe` |
| Scripts / trainers | `*.asi` | `PBZHook\plugins\*.dll` (e.g. **PBZ Trainer**) |
| SDK | `main.h`, `natives.h` | `sdk\pbz_sdk.h` |

The engine owns everything game-wide: the DirectX 12 overlay and menu, Unreal Engine reflection
(objects, properties, functions), calling game functions on the game thread, byte-pattern search,
code hooks and patches, the log and the plugin loader. Plugins only use the engine's API, so a
plugin can be rebuilt and dropped in while the game runs: the engine unloads the old copy
(removing its hooks) and loads the new one.

The menu (Insert) opens only while a save is loaded, in game or in the pause menu: the engine
watches whether the player controller possesses a pawn. On the start menu and during loading
screens the key shows a message instead, and an open menu closes. Notifications show anytime. If
the game's data can't be read for a minute, the menu is allowed so its PBZ Hook tab can say why.

> For single-player use. Not affiliated with or endorsed by S-GAME. Use at your own risk and keep
> a backup of your saves. A game update can make features unavailable until their byte patterns
> are updated. Tested on Windows 11 with the November 2026 build of the game (the PE timestamp
> of `PBZ.exe` is 2026-11-01).

## Install

1. Download `pbz-hook-v<version>.zip` from [Releases](https://github.com/kaixenberg/pbz-hook/releases).
2. Extract it into the game folder, the one that holds `PBZ.exe`: `version.dll` lands next to
   `PBZ.exe` and `PBZTrainer.dll` in `PBZHook\plugins\`.
3. Start the game and load a save, then press Insert for the menu.

Building from source instead? `.\build.ps1 -Install` puts both DLLs in place (see Building).
Don't run another trainer that patches the same game code at the same time.

## Files and settings

```
<game>\version.dll                      PBZ Hook
<game>\PBZHook\PBZHook.ini              engine settings (see below)
<game>\PBZHook\PBZHook.log              log (previous session: PBZHook.prev.log)
<game>\PBZHook\PBZHook.cache            pattern-search results, per game build
<game>\PBZHook\dump\sdk.txt             SDK dump (menu: PBZ Hook tab > Dump SDK)
<game>\PBZHook\captures\                frames saved by the "capture" command
<game>\PBZHook\plugins\PBZTrainer.dll   the trainer
<game>\PBZHook\plugins\PBZTrainer.ini   trainer settings: toggles, values, hotkeys, saved locations
```

Uninstall: delete `version.dll` and the `PBZHook` folder.

`PBZHook.ini` (`[PBZHook]`; edits made while the game runs apply within a second):

| Key | Meaning |
|---|---|
| `UIScale` | menu size, 0.6 to 2.0 (menu: PBZ Hook tab > Size; applied when the slider is let go) |
| `MenuRight`, `MenuTop` | menu distance from the screen's top-right corner, in 1080p pixels |
| `MenuKey` | virtual-key code of the menu key (default 45, Insert) |
| `HDRMode` | 0 automatic, 1 SDR, 2 HDR10, 3 scRGB: how the game's picture encodes colour |
| `HDRBrightness` | overlay white on an HDR screen, in nits; 0 = Windows' SDR content brightness |

`PBZHook\command.txt` runs one command per line within a second (for scripts and testing):
`dump`, `reload` (plugins), `menu` (show/hide), `toast <text>`, and `capture`, which saves the
next frame, overlay included, as `PBZHook\captures\frame-<time>.raw` + `.txt`.
`python tools\capture_to_png.py <capture>.txt` turns it into a PNG.

## HDR

With HDR on, the game's back buffer holds HDR10 (PQ curve, BT.2020) or scRGB (linear) values.
ImGui draws in 8-bit sRGB, so drawn straight in, its colours come out far too bright and saturated,
and the soft edges of text land on the steep part of the PQ curve: text looks jagged. The overlay
is therefore drawn into its own 8-bit texture and blended onto the game's picture by a shader
(`engine\overlay_composite.cpp`) that converts it to the picture's encoding at the chosen
brightness. Which encoding the game uses comes from its `SetColorSpace1` call when the hooks see
it, otherwise from the screen's HDR state, the back buffer format and the game's HDR setting. The
PBZ Hook tab shows what was detected and lets you override it.

`tests\overlay_composite_test.cpp` (built by `.\build.ps1 -Tests`) renders a menu-like panel into
SDR, HDR10 and scRGB back buffers on the WARP software renderer, both the old way and through the
compositor; `tools\capture_to_png.py --diff` compares the results with the SDR one.
`docs\hdr-old-vs-new.png` shows its HDR10 output both ways, viewed as an SDR screen shows it.

## Building

Everything compiles inside Docker (Docker Desktop with Linux containers), so no compiler is
installed on Windows: `docker\Dockerfile` pins Dear ImGui and MinHook, and `docker\build.sh`
cross-compiles with MinGW-w64. Builds are reproducible.

```powershell
.\build.ps1             # dist\version.dll and dist\plugins\PBZTrainer.dll
.\build.ps1 -Install    # and copy them into the game folder
.\build.ps1 -Tests      # and build the standalone tests into dist\tests
```

`-Install` finds the game folder (the one holding `PBZ.exe`) from `-GameDir`, the
`PBZ_GAME_DIR` environment variable, or a `gamedir.txt` next to `build.ps1` (ignored by git).
Unchanged files are skipped. While the game runs, the trainer is reloaded at once and the engine
takes effect the next time the game starts.

`.\release.ps1 -Version 1.2.3` packages the built DLLs as `dist\release\pbz-hook-v1.2.3.zip`,
laid out like the game folder, with the license, a short readme and the third-party notices
(`docker\notices.sh` assembles them from the license files in the build image).

## Writing a plugin

```cpp
#include "pbz_sdk.h"
#include "imgui.h"   // same Dear ImGui version as the engine (build.sh)

static const PBZApi* api;
static PBZPlugin* self;

static void Tick(void*) { /* engine thread, ~100 Hz */ }

static void Menu(void*) {
    // Point this DLL's ImGui at the engine's context (see trainer\menu.cpp, SyncImGui).
    ImGui::Text("Hello from a plugin");
}

extern "C" PBZ_PLUGIN_EXPORT int PBZPlugin_Load(PBZPlugin* s, const PBZApi* a) {
    if (a->version < PBZ_API_VERSION) return 0;
    api = a; self = s;
    api->SetPluginInfo(self, "My Plugin", "1.0");
    api->OnTick(self, Tick, nullptr);
    api->OnMenu(self, "My Plugin", Menu, nullptr);   // a tab in the PBZ Hook menu
    return 1;
}

extern "C" PBZ_PLUGIN_EXPORT void PBZPlugin_Unload(void) {}
```

What the API offers (all in `sdk\pbz_sdk.h`):

* **Objects and reflection**: `FindObject`, `FindClass`, `ForEachObject`, `GetObjectInfo`,
  `IsAlive`, `FindProperty` (offset, size, type, bool masks, inner types), `FindFunction`.
* **Game functions**: `RunOnGameThread` queues work for the game thread (run during its message
  pump); there `CallFunction` calls any UFunction through `UObject::ProcessEvent`.
  `FunctionImpl` returns the C++ code behind a native UFunction, for hooking.
* **Code**: `FindPattern` (cached per game build), `CreateMidHook` (a handler sees and can change
  every register; it can run or skip the original instructions), `CreatePatch`.
* **Memory**: `Read` / `Write` never crash on a bad address.
* **UI**: menu tabs, `Notify` (toasts), `IsGameForeground` and `WantsTextInput` for hotkeys.

## How hooks work

PBZ.exe's code is surrounded by memory the game reserves at startup, so nothing can be allocated
within the ±2 GB that a relative jump reaches (MinHook fails here). A hook therefore overwrites
at least 6 bytes with `jmp qword ptr [rip+x]`, where the 8-byte target sits in int3 padding
between two of the game's own functions. The target is a per-hook thunk that saves all registers,
calls the plugin's handler, and then runs a relocated copy of the original instructions (or skips
them). Hooks are switched on only while a feature needs them; patches are written with all other
threads suspended.

## PBZ Trainer

Hotkeys follow the FLiNG trainer (NumLock on; Ctrl+Shift+Home turns them all off and on) and can
be rebound in the menu or in `PBZTrainer.ini`. Edits to the INI while the game runs are applied
within a second.

| Feature | Hotkey | How |
|---|---|---|
| God Mode / Ignore Hits | Num1 | hook: hit target cleared when it is you |
| Infinite Health / Sha-Chi / Sha-Chi Essence / Remnant Spark | Num2-5 | attributes refilled |
| Stealth Mode | Num6 | patch: detection check |
| Fast Weapon Swap | Num7 | hook: swap cooldown 0.1 s |
| One Hit Break / Break Multiplier | Num8 / Num9 | hook: Sha-Chi damage to enemies |
| One Hit Kills / Damage Multiplier | Num0 / Num. | hook: Health damage to enemies |
| Defense Multiplier | Num+ | hook: Health damage to you |
| Sha-Chi Consumption / Essence Gain Rate | Num/ / Num* | hook: attribute changes |
| Edit Remnant Dust / Days Remaining | Ctrl+Num1 / Ctrl+Num3 | player fields |
| Remnant Dust Multiplier | Ctrl+Num2 | hook: MindDustAdditiveMultiplier reads |
| Edit Selected Item (+ inventory editor) | Ctrl+Num4 | hook remembers the item the inventory shows |
| Medicines / Items / Shop Stock Won't Decrease | Ctrl+Num5-7 | hooks and a patch |
| Ignore Upgrade Requirements | Alt+Num1 | patch: `HasEnoughItems` returns true |
| Unlock 66 Days Difficulty | Alt+Num2 | `PBZGameSystem.bCanSelectNightMare` (press on the title screen) |
| Game / Player Speed | Alt+Num3 / Alt+Num5 | time dilation |
| Move Speed / AI Speed | Alt+Num4 / Alt+Num6 | hooks |
| Jump Height / Gravity / Field of View | Alt+Num7-9 | hooks |
| Fly Mode / Fly Up / Fly Down | Alt+Num0 / Alt+Num+ / Alt+Num- | movement mode; teleport |
| Save Location / Teleport / Undo | Alt+Num/ / Alt+Num* / Alt+Num. | `K2_TeleportTo` on the game thread |

The hook sites are the game functions FLiNG's trainer patches (found by the same byte patterns),
with handlers written for this plugin. After a game update a pattern may no longer match; that
feature then shows as unavailable and the rest keep working.

## License and credits

PBZ Hook and PBZ Trainer are licensed under the GNU General Public License v3.0 (see `LICENSE`).

* [Dear ImGui](https://github.com/ocornut/imgui) by Omar Cornut (MIT) draws the menu.
* The HDE64 instruction-length decoder from [MinHook](https://github.com/TsudaKageyu/minhook)
  (BSD 2-Clause) sizes the instructions a hook moves.
* The trainer's feature list, default hotkeys and hook sites follow FLiNG's Phantom Blade Zero
  trainer; the code here is written for this project.

Both libraries are downloaded when the build container is created; their licenses apply to the
parts of them compiled into the DLLs.
