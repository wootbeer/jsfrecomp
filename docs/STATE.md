# Current state

v0.0.1, bring-up. The repository was set up from Mad Dash Recomp (itself
from Orta Recomp v0.1.15): launcher, game-file picker (ISO or folder), F1
menu, settings, renderer, mixer, crash reports, Android project and the
xboxrecomp patches, renamed for Jedi Starfighter (`JediStarfighterRecomp`,
`jsfrecomp.ini`, `JSF_*`, `jsf_*`). The game recompiles (21,145 functions,
none failed) and builds. Without hooks, on the owner's full disc, it read
its paks and stopped in the real Direct3D's device set-up, waiting on the
GPU (no window). With Orta's Direct3D hooks (`d3d_hle.c`) it opened a
window and ran 113 frames (every draw dropped), loaded DirectSound's
effects image and crashed in SetLastError: the main thread's TIB in low
guest memory had been wiped. With DirectSound ported
(`dsound_hle.c`) it plays the LucasArts logo movie (Bink) at 30 fps with
sound streams open. The menus draw; a level was black
(sound playing): its declaration-only vertex shaders spread a vertex over
several streams, now copied together per draw. Then a level load froze
at 90 %: the CRT's tan() looping on a stale x87 C2 (patch 0050). In the
training level the ships draw; A did nothing in the pause menu (a run of
missed wrappers at 0x000683AC, now seeds; the pause menu works since).
The mission stopped after its first voice line: stream packets'
completion events are now set when a packet has played; with that the
first training level plays through. Widescreen (16:9, 21:9, HUD centered
or at the edges) is ours, at the Direct3D level (`widescreen.c`). Input
ported. The cloud has default.xbe
only. Facts: `docs/jsf-facts.md`.

## How it fits together

- `tools/recomp.py`: the USA `default.xbe` (or the ISO) -> `gen/` through
  xboxrecomp and patches 0001-0049 (0048: movsx from bp/sp, from Mad
  Dash; 0049: file reads logged only up to 2000, then failures; 0050:
  x87 transcendentals and fprem clear C2, or the CRT's tan() looped;
  0051: xbox_set_guest_event, for HLE code to signal a guest event;
  0052: fld/fstp tbyte, 80-bit x87 values, which the C runtime's math uses). Data sections `.data`, `DOLBY` and `BINKDATA` are excluded from
  the code sweep. 20 seeds from boots (`tools/jsf_seeds.json`).
- `src/xbe.c`, `tools/recomp.py`: title ID 4C410005, the one known dump
  hash and the section layout (keep the two in step).
- `src/assets.c`: a game folder needs `Common.pak` or `Streams` beside
  default.xbe (both are on the disc, in lower case).
- `src/guest/`: bring-up (`guest.c`), the dispatch (`program.c`, one
  program; `jsf_names.h`), ICALL/UNIMPL diagnostics (`guest_manual.c`),
  crash reports, vertex programs on the CPU (`vsh.c`), placeholder
  `widescreen.c`.
- `src/hle/d3d_hle.c`: Orta's Direct3D at JSF's addresses (XDK 4361,
  render states numbered as 4134; `docs/hle-port.md`).
- `src/hle/dsound_hle.c`: Orta's DirectSound at JSF's addresses.
- `src/hle/input_hle.c`: Mad Dash's input (from Orta's) at XAPI 4361's
  addresses, with vibration.
- The log's first line names the commit built.

## Next

1. Widescreen works in play, menus (4:3), the pause screen and briefings,
   with HUD Edges; target markers and brackets keep together, off-screen
   arrows only for targets off the wide screen. Check new levels for HUD
   pieces that come apart (an F12 capture shows the draws).
2. A green pixel or two near the bottom right of the main menu and level
   select (owner's report; a full-resolution capture needed).
3. The attract demo's cameras and ships look wrong (replay divergence?).
4. A red square for a frame or two when the profile dialog first opens.
5. The credits take a while to leave after the button press.
6. More levels: `[ICALL] Failed` lines into the seeds.
7. Camera-space reflection texture coordinates (TCI 0x30000) are not
   generated: shiny things lack their reflections.
8. Bink: lines like scanlines through the logo movies (owner's report).
9. The app icon (`tools/make_icon.py`) is still Mad Dash's design.

## Testing

- Cloud: gdb (`thread apply all bt`) on a stuck run names the game
  functions; lavapipe (`apt-get install mesa-vulkan-drivers`),
  `SDL_VIDEO_DRIVER=offscreen SDL_AUDIO_DRIVER=dummy`; `JSF_FAST=4`,
  `JSF_SCREENSHOT=dir`, `JSF_CAPTURE=frame`, `JSF_INPUT_SCRIPT` (they need
  the D3D and input hooks). The run does not exit on SIGTERM: use
  `timeout -s KILL`.
- Windows: build from a Developer PowerShell; `--log run.log`, not
  PowerShell redirection. F12 captures a frame, F11 dumps threads.
