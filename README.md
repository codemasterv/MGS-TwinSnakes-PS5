# Twin Snakes Native Port

A **PS5 static recompilation** of Metal Gear Solid: The Twin Snakes (GameCube, 2004)
into native Windows and Linux builds.

The game's PowerPC code is translated ahead of time into C, compiled with a
normal host compiler, and linked against a runtime that reimplements the
GameCube SDK on SDL3 and Vulkan. At runtime there is no PowerPC, no interpreter
and no JIT: the game's own logic runs as native machine code, so behaviour,
saves and physics match the original disc exactly.

PS5 build, through the title and NEW GAME into the opening cutscene
and the Dock area. **USA (GGSEA4) also reaches its opening cutscene** —
Konami/Dolby logos, menus and GAME START, the opening FMV and the
real-time cutscene (submarine, "Alaska - Bering Sea") all play with
sound and no fault, after the last PAL-pinned host/module addresses
were made per-build (PRs #9/#10) — and a windowed drive now takes
the US build through the codec call (Campbell, 140.85) into the
Dock area, the same milestone PAL reached first. The movement blocker was a single host bug,
not per-build: the synthesized controller poll response lacked the
analog-valid bit (0x80 in reply byte 1) that real controllers always
set, so the SDK zeroed both sticks on every build while buttons kept
working (PR #13). Progression past the Dock, save/load over a long
session, and a full human playthrough are not yet claimed. Upstream's
phase plan is in
[MILESTONES.md](MILESTONES.md); the detail is in
the fork-status section below. ([HANDOFF.md](HANDOFF.md) is upstream's
running log and predates this fork's work.)

---

# MGS: The Twin Snakes PS5 (PPSA42069) — Build Guide


## About this build

Build **2026-12-02g** (source commit f45a199) is a native PS5 homebrew port of Metal Gear Solid: The Twin Snakes (USA, GGSEA4), title ID **PPSA42069**. It is built from your own disc's code and is for your own console only; no game data, BIOS or disc images are included.

The first lines of `log.txt` name the build, so you can always tell which eboot is running: `[ps5] build 2026-12-02g (L1 = Z, first-person invert Y, rumble, notices, controller port, disc 2)`.

What this build includes:

- 16:9 widescreen that widens the game's own camera, so nothing at the sides is cut off; codec and save screens stay 4:3 in the middle.
- GPU rendering at 1x or 2x the GameCube's resolution, with 4x anti-aliasing by default.
- HD texture packs in Dolphin's format (PNG and DDS).
- Save states, controller port switching (for Psycho Mantis), short on-screen notices, and rumble from the game.
- Automatic swap to disc 2 when the story asks for it.
- Y-axis invert (always, or only in first-person view) and L1 as a second Z button.
- Your own dash icon, dash background, launch background and dash music.

## Setup

Copy the `PPSA42069` folder to your PS5, put both disc images inside its `twin-snakes` folder, and install it with your homebrew loader.

1. Unzip `TwinSnakes-PS5-PPSA42069.zip`. It contains one folder, `PPSA42069`.
2. Copy the whole `PPSA42069` folder to the place your homebrew loader installs titles from: the same place you put earlier builds.
3. Copy both disc images into `PPSA42069/twin-snakes/`. Any file names work, as `.iso` or `.gcm`; the port reads the disc number from each image. Disc 2 is needed for the automatic swap later in the story.
4. Copy `env.example.txt` (in the same folder) to `env.txt` and edit it. Without an `env.txt`, every setting uses its default.
5. Optional: put an HD texture pack's `GGSEA4` folder in `PPSA42069/twin-snakes/textures/`, so the path is `twin-snakes/textures/GGSEA4/...`.
6. Install or register the title with your loader and start it from the dash.

When updating, replace the `PPSA42069` folder but keep your `env.txt`, `saves` folder, `textures` folder and disc images. The dash icon, backgrounds and music only refresh when the title is installed again.

### Folder layout

```
PPSA42069/
  eboot.bin
  sce_sys/                    icon, dash and launch backgrounds, dash music
  twin-snakes/
    <Disc 1>.iso              your disc 1 image (any name)
    <Disc 2>.iso              your disc 2 image (any name)
    env.txt                   your settings (copy of env.example.txt)
    env.example.txt           every setting, documented
    textures/GGSEA4/...       optional HD texture pack
    saves/slot_a.raw          memory card in slot A (created by the game)
    saves/state.bin           save state (created by touch pad + L3)
    log.txt                   output of the last run
```

If the title folder is read-only, as with an installed package, the log and saves go to `/data/twin-snakes/` instead.

At startup the log confirms what was found: each `env` setting it read, then `GGSEA4 disc 1` and `GGSEA4 disc 2`, and `[texpack] N replacement textures` when a pack is present.

## Controller

Hold the **touch pad** (click it down) and press a second button to use the port's own features; each fires once per press.

### Touch pad combos

| Combo | What it does | On-screen notice |
| --- | --- | --- |
| Touch pad + L3 | Save a state to `saves/state.bin` (overwrites the last one) | STATE SAVED, or STATE SAVE FAILED |
| Touch pad + R3 | Load `saves/state.bin` | STATE LOADED, or NO STATE TO LOAD |
| Touch pad + d-pad right | Move the controller up one port, to port 4 at most | CONTROLLER PORT 2 (3, 4) |
| Touch pad + d-pad left | Move the controller down one port, to port 1 at least | CONTROLLER PORT 1 (2, 3) |

- There is one save-state slot. A state remembers which disc it was made on and loads with that disc.
- While the touch pad is held, the game does not see the d-pad, so switching ports does not move Snake or open menus.
- Each port change also buzzes the controller, longer for higher ports.
- The game only reads port 1, except where the story asks for another port. For **Psycho Mantis**, move to port 2 when he starts reading your moves, then back to port 1 after the fight.
- Notices show for 2 seconds near the top of the screen and are only drawn on the way to the screen; the game and save states never see them.

### Button layout

| DualSense | GameCube button |
| --- | --- |
| Cross | A |
| Circle | B |
| Square | X |
| Triangle | Y |
| R1 and L1 | Z (first-person view) |
| L2 / R2 | L / R (analog) |
| Options | Start |
| D-pad | D-pad |
| Left stick | Control stick |
| Right stick | C-stick |

L1 as a second Z is on by default (`MGS_L1_Z`). For the first-person-only invert, set the game's First-Person View option to **Hold Down** (see `MGS_INVERT_Y` below).

### Rumble and disc 2

- **Rumble** follows the game's own vibration, on whichever port the controller is in, at 75% strength by default (`MGS_RUMBLE`). The game's Vibration option still applies.
- **Disc 2** loads by itself when the story asks for it; a DISC 2 notice shows. Both disc images must be in the `twin-snakes` folder.

## env.txt settings

`twin-snakes/env.txt` holds one `KEY=VALUE` per line; a line starting with `#` is ignored, and a setting left out uses its default. The log lists every setting it read at startup (`[ps5] env MGS_ASPECT=16:9`).

### Picture

| Setting | Values | Default | What it does |
| --- | --- | --- | --- |
| `MGS_ASPECT` | `4:3`, `16:9`, `16:10` | `4:3` | Screen shape. Widescreen shows more of the 3D scene at the sides; codec and save screens stay 4:3. |
| `MGS_RES_SCALE` | `1`, `2` | `1` | Internal resolution, times the GameCube's 640x528. 2 shows HD textures and text in full detail but costs speed. |
| `MGS_MSAA` | `1`, `2`, `4`, `8` | `4` | Anti-aliasing; 1 is off. |
| `MGS_BRIGHTNESS` | `1.0` to `1.4` | `1.2` | 1.0 is as the game draws it. |
| `MGS_SCALE` | `linear`, `nearest` | `linear` | How the picture is stretched to the TV: smooth or sharp and blocky. |
| `PS5_REFRESH` | `60`, `120` | `60` | Display refresh rate, if the TV offers it. |

### Sound

| Setting | Values | Default | What it does |
| --- | --- | --- | --- |
| `MGS_AUDIO_SLACK_MS` | milliseconds | `200` | Sound buffer. 200 to 400 is plenty; higher rides out slowdowns at the cost of a little delay. |
| `MGS_AUDIO_DRC` | `1`, `0` | `1` | Sound speed matching, which keeps the buffer steady. 0 is for comparison only. |

### Controls

| Setting | Values | Default | What it does |
| --- | --- | --- | --- |
| `MGS_INVERT_Y` | `fp`, `left`, `right`, `both`, `0` | `0` | Inverts up and down. `fp` flips the left stick only while first-person view (R1 or L1) is held; needs the game's First-Person View set to Hold Down. `left` always flips the left stick, movement included. `right` flips the C-stick. |
| `MGS_L1_Z` | `1`, `0` | `1` | L1 works as Z, like R1. |
| `MGS_RUMBLE` | `0` to `100` | `75` | Rumble strength in percent; 0 turns it off. |
| `MGS_PAD_PORT` | `1` to `4` | `1` | The port the controller starts in. Change it in-game with touch pad + d-pad instead. |
| `MGS_LOAD_STATE` | `1` | off | Loads `saves/state.bin` a few seconds after the game starts. |

### HD texture packs

Put the pack's `GGSEA4` folder in `twin-snakes/textures/`. PNG and DDS files in Dolphin's naming are both read.

| Setting | Values | Default | What it does |
| --- | --- | --- | --- |
| `MGS_TEXPACK_MAX` | pixels | `2048` | Largest side kept; bigger textures are halved until they fit. 1024 saves memory and load time. |
| `MGS_TEXPACK_MB` | MB | `1536` | Memory for loaded pack textures; the least recently used are dropped first. |
| `MGS_TEXPACK` | `0` | on | 0 turns packs off without removing the folder. |

### Memory

| Setting | Values | Default | What it does |
| --- | --- | --- | --- |
| `MGS_GPU_TEX_MB` | MB | `512` (`2048` with a pack) | GPU memory for textures. |
| `MGS_TEX_BUDGET_MB` | MB | `192` | Memory for decoded game textures. Lower it if the game freezes after long cutscenes. |

### For comparison and troubleshooting only

These switch back to older or slower behavior to compare a picture or sound fault. Leave them out for normal play.

| Setting | What it does |
| --- | --- |
| `MGS_OLD_WIDE_CAMERA=1` | Uses the previous camera widening instead of the game's own wide views. |
| `MGS_NO_WIDE_CAMERA=1` | With `MGS_OLD_WIDE_CAMERA=1`: stretch only, no wider view. |
| `MGS_GPU_XFORM=0` | Transforms and lights 3D models on the CPU (slower). |
| `MGS_PRESENT_LATE=0` | Waits for each frame to finish drawing instead of showing it one flip late; can starve the sound. |
| `MGS_SYNC_READBACK=1` | Waits for the GPU every frame. |
| `MGS_NO_LIGHTING=1` | Turns off the GameCube lighting. |
| `MGS_NO_GPU=1` | Draws on the CPU (very slow). |
| `MGS_TRACE_DISC=1` | Logs every time the game checks which disc is in the drive. |

### Recommended env.txt

```
MGS_ASPECT=16:9
MGS_BRIGHTNESS=1.4
MGS_RES_SCALE=2
MGS_AUDIO_SLACK_MS=300
MGS_TEXPACK_MAX=1024
MGS_INVERT_Y=fp
```

## Troubleshooting

After any problem, send `log.txt` from the `twin-snakes` folder (or `/data/twin-snakes/`), and a save state from just before the spot if you can.

| Symptom | What to check |
| --- | --- |
| No notices, no port switching, no rumble | The log's first lines should say `build 2026-12-02g`. If not, the console is still running an old eboot: replace the whole `PPSA42069` folder. |
| Old icon or background on the dash | Install the title again; copying the folder over is not enough. |
| Game asks for disc 2 and stalls | Check the log lists `GGSEA4 disc 2` at startup. Then send a save state from just before and a log with `MGS_TRACE_DISC=1`. |
| Sound crackles in busy scenes | Raise `MGS_AUDIO_SLACK_MS` (300 to 400), or try `MGS_RES_SCALE=1`. |
| Freezes after long cutscenes | Lower `MGS_TEX_BUDGET_MB` (for example 96). |
| HD textures missing | Check the log for `[texpack] N replacement textures`, and that the path is `twin-snakes/textures/GGSEA4/...`. |
| First-person invert does nothing | Set the game's First-Person View option to Hold Down, and use `MGS_INVERT_Y=fp`. |

The log lines `[notice] ...`, `[pad] touch pad + d-pad ...` and `[rumble] ...` show whether each feature ran.

| [docs/legal-position.md](docs/legal-position.md) | What protects this work, the conditions attached, and where it is exposed. |
