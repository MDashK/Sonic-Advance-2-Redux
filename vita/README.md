# Sonic Advance 2 Redux for PS Vita

Built from the same source as the PC version. Online play is left out: Start on the title screen goes straight to the
single player menu.

## Build

Needs Linux or WSL with VitaSDK (including its SDL2 package), and your own Sonic Advance 2 (USA) ROM
(SHA-1 `7bcd6a07af7c894746fa28073fe0c0e34408022d`):

```
bash vita/build.sh path/to/rom.gba
```

The result is `sa2_redux.vpk` in the project folder. The build runs on a copy in `~/build/sa2-vita` (change it with
`SA2_VITA_BUILD`), and the files extracted from the ROM stay there. Later builds only compile what changed.

The VPK contains data from the ROM: it is for your own use, do not share it.

### Without ROM data

```
bash vita/norom.sh path/to/rom.gba
```

makes `sa2_redux_norom.vpk`, which has nothing that was taken from the ROM. Whoever installs it copies their own Sonic
Advance 2 (USA) ROM, a `.gba` file with any name, to `ux0:data/SonicAdvance2Redux/`. The game checks it (SHA-1) and reads
it each time it starts; without it, it says what is missing. Everything else is the same as in the normal version.

`norom.py` builds the game three times, once from the ROM and twice from scrambled versions of it. What differs between
them is what comes from the ROM. Those bytes are taken out, and `romdata.bin` in the VPK lists where in the ROM they are
(only positions and lengths). The three programs then have to be identical, otherwise nothing is written. `vita_rom.c`
puts the bytes back on the console.

What Redux has in its own public source stays in: its code, and its own art, some of which was made with pieces of the
original's pictures.

## How it differs from the PC version

- The picture is painted on three processor cores (`gpsp_renderer.cc`, `gpsp_band1.cc`, `gpsp_band2.cc`).
- The Tiny Chao Garden and the OPTIONS screen are drawn line by line and from tables (`tcg_rt.c`, `port_options_ui.c`): the
  picture is the same as before, but looking up every pixel on its own was too slow for the console.
- The save file is written a moment after the game saves, and only the parts that changed: the whole file has 2 MB.
- The screen shows 59.94 pictures per second and the sound runs at 48000 Hz, so the mixer is asked for blocks of 800 or 801
  samples as needed (`Vita_SoundBlock`). The finished sound is never stretched: that makes the pitch tremble.
- Everything else specific to the console is in `src/platform/pret_sdl/vita.c`.

## On the console

Install the VPK with VitaShell. Everything the game writes is in `ux0:data/SonicAdvance2Redux/`:

| File | What it is |
| --- | --- |
| `*.gba` | your ROM, only for the version without ROM data |
| `sa2.sav` | save data; the one from the PC version works too |
| `port_settings.cfg` | settings |
| `log.txt` | log of the last run, useful when something fails |
| `addon music/` | optional music add-on, the same files as on PC |

## Buttons

| Button | Action |
| --- | --- |
| Cross | jump (A) |
| Circle, Square | attack (B) |
| L, R | L, R |
| D-pad, left stick | move |
| Triangle | settings of the port |

Triangle and Square can be given another job in the settings, under CONTROLS.

"SHOW FPS", under DISPLAY, shows the speed of the game, the time the processor needs for one frame, and how much of it goes
into painting. Up to 16.7 ms means full speed. Above that the game leaves pictures out, but it does not slow down.
