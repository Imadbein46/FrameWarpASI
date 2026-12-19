# FrameWarp.asi: Reflex 2 Frame Warp for D3D11 and D3D12 games

An ASI plugin for [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader). Before each frame is shown,
NVIDIA's `nvngx_latewarp.dll` turns it towards where the mouse points now.

**Single-player only.** It injects into the game and hooks graphics and input functions. Anti-cheat may ban you.

## Status

| Part | State |
|---|---|
| Pure logic (camera maths, mouse history, frame stats) | Unit tests pass (`tests/core_test.cpp`) |
| Compile and link | Checked with MinGW. **The MSVC build (`build.bat`) has not been run** |
| D3D12 hooks, overlay, frame graph, F6-F9 toggles, resize | Ran under Wine with a test program |
| Startup through the real Ultimate ASI Loader 10.1.2 | Ran under Wine, D3D11 and D3D12, test program |
| D3D11 path (bridge to D3D12) | **Never run** (Wine lacks the shared fences it needs) |
| Frame Warp itself | **Never run** (needs an RTX card and NVIDIA's DLL) |
| Reflex low latency | **Never run** (needs an NVIDIA driver) |
| Real games (version 2, reported by the tester) | Overlay and Frame Warp ran in one game. Some setups only work with ReShade or OptiScaler present: **cause unknown**. NGX refused the feature (0xBAD0000B) in one game |

## Build

Run `build.bat` (Visual Studio 2022+ with C++ tools, Git with LFS). Or push this folder to a GitHub repository and
download the result of the `build` workflow.

## Install (64-bit games)

1. Put Ultimate ASI Loader x64 next to the game's exe, **named `dxgi.dll`** if that name is free. The game has to load
   the loader by itself: under a name it never asks for (often `version.dll`), it only loads while another mod such
   as ReShade or OptiScaler asks for it. If ReShade or OptiScaler holds `dxgi.dll`, keep them there and use
   `version.dll` or `winmm.dll` for the loader.
2. Put these together in the game folder or in `scripts\`: `FrameWarp.asi`, `FrameWarp.ini`, `nvngx_latewarp.dll`.
3. Get `nvngx_latewarp.dll` from a game you own that ships it. See the
   [reference project](https://github.com/chasmlol/reflex2-framewarp-reshade#1-get-the-frame-warp-file-from-the-finals).
4. Turn DLSS Frame Generation off. Keep the loader's default `DontLoadFromDllMain=1`.

Needs Windows 10 1703+, an RTX card for the warp, and the Visual C++ runtime.

## Keys

| Key | Action |
|---|---|
| F6 | FPS and latency on/off |
| F7 | Frame graph on/off |
| F8 | Reflex 2 Frame Warp on/off |
| Ctrl+F8 | First-person / third-person camera model (experimental) |
| F9 | Reflex low latency on/off. Leave off if the game has its own Reflex setting |
| F11 | Calibrate: press, turn **exactly** 360 degrees, press again |
| Ctrl+PageUp/PageDown | Sensitivity +/- 2% |

Toggles are saved to the ini.

## Set up per game

1. Set `HorizontalFov` to the game's horizontal field of view.
2. In a game, press F11, turn one full circle **slowly**, press F11 again. Results outside 0.005-0.15 degrees per count are refused.
3. Add `Keep1`..`Keep8` rectangles over the HUD and weapon.
4. If turning overshoots or stutters, try `DelayFrames` between 0.5 and 2.

## Third-person games (experimental)

Press **Ctrl+F8**, or set `ThirdPerson=1`. The plugin then assumes the camera swings round the character, and treats
the character as close and everything else as far, so the character stays put while the background turns. Set
`ShowCharacterRegion=1` and adjust `Character=` until the pink outline sits around the character. The model and the
maths are tested, but I could not test the look in a real game: compare with Ctrl+F8 and keep what looks better.

## Diagnosing the Frame Warp error 0xBAD0000B

The log now records your GPU and driver, the exact version and SHA-256 of `nvngx_latewarp.dll`, and what NVIDIA's own
requirements check says. The reference project was tested with `nvngx_latewarp.dll` 310.7.0 and says other builds
may behave differently.

## Limits

- Turning only. The plugin builds the camera from the mouse, because it cannot read each game's camera or depth.
  Walking, controllers and third-person cameras are not corrected.
- Aiming down sights changes sensitivity and FOV, so the warp is wrong while zoomed.
- The mouse is sampled when the frame is presented, not late-latched on the GPU.
- "Camera latency" is an estimate from mouse sample to GPU finish. It excludes the display, and with the warp off it
  relies on `DelayFrames`. Use it to compare, not as click-to-photon latency.
- MSAA back buffers, D3D9, Vulkan and 32-bit games are not supported.

## If the game crashes on launch

1. **Remove `FrameWarp.asi` and launch.** If it still crashes, the cause is the loader (wrong file name or bitness, or
   the game rejects it), not this plugin.
2. Put it back with `Enabled=0` in `FrameWarp.ini`. It then loads and does nothing.
3. Set `Enabled=1`, `RawInput=0`. It then never touches the game's mouse input.
4. Collect evidence: create an empty folder `CrashDumps` next to the loader DLL, and a `global.ini` there holding
   `[GlobalSets]` and `DebugLog=1`. Launch once.

Send `FrameWarp.log`, the loader's log (named after the loader, e.g. `version.log`) and `CrashDumps\*.log`.
`FrameWarp.log` is written next to the plugin, or in `%TEMP%` if that folder is read-only. Its last line shows how far
startup got. **No `FrameWarp.log` in either place means the plugin was never started.**

If F11 reports too little mouse movement, the plugin is not seeing the mouse in that game.

## Frame Warp error 0xBAD0000B

NVIDIA's library could not initialise the feature in that game. The overlay and Reflex low latency keep working. The
cause is not known. Worth trying, one at a time: run without ReShade/OptiScaler or frame generation, use a lower
resolution, update the GPU driver, or try a different copy of `nvngx_latewarp.dll`.

## Overlay tools

The plugin replaces `Present` in the swap chain's function table, because tools that patch the function's code (such
as RivaTuner Statistics Server) can wipe out a second code patch. If a game still shows no overlay, close RivaTuner /
MSI Afterburner and try again.

## Credits

`src/latewarp.*` and the raw input takeover come from
[chasmlol/reflex2-framewarp-reshade](https://github.com/chasmlol/reflex2-framewarp-reshade) (MIT, licence included).
NVIDIA's DLL and SDK are not included and stay under NVIDIA's licence. MinHook and Dear ImGui are fetched at build time.
