#ifndef GUARD_PLATFORM_PORT_VITA_H
#define GUARD_PLATFORM_PORT_VITA_H

// PS Vita support for the SDL platform layer (src/platform/pret_sdl/vita.c).
// Independent of the game's headers, so that it can include the VitaSDK ones.
#ifdef __vita__

#include <stddef.h>
#include <stdint.h>

#define VITA_SCREEN_W 960
#define VITA_SCREEN_H 544

// Saves, settings, the log and the add-on music live here. A sa2.sav / port_settings.cfg of the PC version can be copied in.
#define VITA_DATA_DIR "ux0:data/SonicAdvance2Redux/"

void Vita_Init(void); // clocks, data folder, log file; call first thing in main()
void Vita_Exit(void); // does not return
void Vita_LoadRomData(void); // the version without ROM data: fills it in from the player's ROM (vita_rom.c)
void Vita_Log(const char *fmt, ...); // line in log.txt

// The game draws RGB555 (red in the low bits), which the GPU cannot read through SDL: converts a picture to BGR565
void Vita_ConvertFrame(uint16_t *dst, int dstPitchBytes, const uint16_t *src, int width, int height);

// How many game frames to run after `delta` seconds have gone by (dt = length of a game frame). One per screen refresh
// while the console keeps up, so that the scrolling is even; the game catches up when a frame took too long.
int Vita_FrameSteps(double delta, double dt);

// Painting on three cores (gpsp_renderer.cc). paint[n] is only called by thread n; returns when every line is painted.
int Vita_PaintThreads(void); // how many extra threads are running
void Vita_PaintLines(void (*const paint[3])(int from, int to), int lines);

// Set for a frame that will not be shown: the renderer runs the per-line effects but paints nothing
extern int gPortSkipPixels;

// The game follows the screen (59.94 Hz) and the sound chip its own clock (48000 Hz), so blocks of exactly 800 samples would
// slowly empty the sound queue. The mixer is asked for a slightly different length instead: nothing is resampled, so the
// pitch never changes. queuedFrames: what the queue holds before the current block goes in. Returns the length of the next.
#define VITA_SOUND_QUEUE 2400 // aim: three game frames, enough for a frame that comes 33 ms late
int Vita_SoundBlock(int queuedFrames);
extern int gPortSoundBlock; // the length the mixer has to use from the next block on (0: leave it)

// The save file is 2 MB and hardly ever changes: only the 4 KB blocks that differ from the file are written.
void Vita_SaveOpened(const uint8_t *data, size_t size, int fileIsComplete);
void Vita_SaveRequest(void); // the game changed its save data
void Vita_SaveTick(void *file, const uint8_t *data, size_t size, int force); // once per frame

#endif // __vita__

#endif // GUARD_PLATFORM_PORT_VITA_H
