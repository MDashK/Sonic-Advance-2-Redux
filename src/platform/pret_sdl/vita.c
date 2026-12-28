// PS Vita support for the SDL platform layer: start-up, picture conversion, frame pacing, save file.
#ifdef __vita__

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arm_neon.h>

#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include "platform/port_vita.h"
#include "platform/port_net.h"

// the PC build runs with a 32 MB stack; the deepest use measured is far below this
unsigned int sceUserMainThreadStackSize = 4 * 1024 * 1024;
unsigned int _newlib_heap_size_user = 96 * 1024 * 1024;

/* ------------------------------------------------------------------------- */
/* Start and exit                                                            */
/* ------------------------------------------------------------------------- */

// opened and closed for every line (there are few), so that nothing is lost if the game stops working
void Vita_Log(const char *fmt, ...)
{
    static bool started;
    va_list ap;
    FILE *sLog = fopen(VITA_DATA_DIR "log.txt", started ? "a" : "w");

    if (sLog == NULL)
        return;
    started = true;
    va_start(ap, fmt);
    vfprintf(sLog, fmt, ap);
    va_end(ap);
    fputc('\n', sLog);
    fclose(sLog);
}

static void StartPaintThreads(void);

void Vita_Init(void)
{
    // the software renderer needs the full speed
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/SonicAdvance2Redux", 0777);
    sceIoMkdir("ux0:data/SonicAdvance2Redux/addon music", 0777);

    Vita_Log("Sonic Advance 2 Redux (PS Vita), built " __DATE__ " " __TIME__);
    Vita_Log("clocks: cpu %d bus %d gpu %d", scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency());
    Vita_LoadRomData();
    StartPaintThreads();
}

void Vita_Exit(void)
{
    Vita_Log("exit");
    sceKernelExitProcess(0);
    for (;;)
        ;
}

/* ------------------------------------------------------------------------- */
/* Picture                                                                   */
/* ------------------------------------------------------------------------- */

void Vita_ConvertFrame(uint16_t *dst, int dstPitchBytes, const uint16_t *src, int width, int height)
{
    const uint16x8_t red = vdupq_n_u16(0x001F);
    const uint16x8_t greenBlue = vdupq_n_u16(0x7FE0);
    const uint16x8_t greenLow = vdupq_n_u16(0x0020);

    for (int y = 0; y < height; y++) {
        uint16_t *d = (uint16_t *)((uint8_t *)dst + (size_t)y * dstPitchBytes);
        int x = 0;

        for (; x + 8 <= width; x += 8) {
            uint16x8_t c = vld1q_u16(src + x);
            uint16x8_t o = vandq_u16(c, red);
            o = vorrq_u16(o, vshlq_n_u16(vandq_u16(c, greenBlue), 1));
            o = vorrq_u16(o, vandq_u16(vshrq_n_u16(c, 4), greenLow));
            vst1q_u16(d + x, o);
        }
        for (; x < width; x++) {
            unsigned c = src[x];
            d[x] = (uint16_t)((c & 0x1F) | ((c & 0x7FE0) << 1) | ((c >> 4) & 0x20));
        }
        src += width;
    }
}

/* ------------------------------------------------------------------------- */
/* Painting threads                                                          */
/* ------------------------------------------------------------------------- */

#define PAINT_CHUNK 8 // lines taken at a time: some parts of the screen take much longer than others

static int sPaintThreads;
static SceUID sPaintStart[2], sPaintDone;
static void (*const *sPaint)(int, int);
static int sPaintNext, sPaintLines;

static void PaintChunks(int who)
{
    for (;;) {
        int from = __atomic_fetch_add(&sPaintNext, PAINT_CHUNK, __ATOMIC_ACQ_REL);
        int to = from + PAINT_CHUNK;

        if (from >= sPaintLines)
            break;
        sPaint[who](from, to < sPaintLines ? to : sPaintLines);
    }
}

static int PaintThread(SceSize argSize, void *args)
{
    int who = *(int *)args;
    (void)argSize;

    for (;;) {
        sceKernelWaitSema(sPaintStart[who - 1], 1, NULL);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        PaintChunks(who);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        sceKernelSignalSema(sPaintDone, 1);
    }
    return 0;
}

static void StartPaintThreads(void)
{
    static const int cores[2] = { SCE_KERNEL_CPU_MASK_USER_1, SCE_KERNEL_CPU_MASK_USER_2 };

    sPaintDone = sceKernelCreateSema("sa2_painted", 0, 0, 2, NULL);
    if (sPaintDone < 0)
        return;
    for (int i = 0; i < 2; i++) {
        int who = i + 1;
        SceUID thread;

        sPaintStart[i] = sceKernelCreateSema("sa2_paint", 0, 0, 1, NULL);
        thread = sceKernelCreateThread("sa2_paint", PaintThread, 0x10000100, 256 * 1024, 0, cores[i], NULL);
        if (sPaintStart[i] < 0 || thread < 0 || sceKernelStartThread(thread, sizeof(who), &who) < 0) {
            Vita_Log("painting thread %d not started", who);
            break;
        }
        sPaintThreads++;
    }
    sceKernelChangeThreadCpuAffinityMask(sceKernelGetThreadId(), SCE_KERNEL_CPU_MASK_USER_0);
}

int Vita_PaintThreads(void) { return sPaintThreads; }

void Vita_PaintLines(void (*const paint[3])(int from, int to), int lines)
{
    sPaint = paint;
    sPaintLines = lines;
    __atomic_store_n(&sPaintNext, 0, __ATOMIC_SEQ_CST);
    for (int i = 0; i < sPaintThreads; i++)
        sceKernelSignalSema(sPaintStart[i], 1);
    PaintChunks(0);
    for (int i = 0; i < sPaintThreads; i++)
        sceKernelWaitSema(sPaintDone, 1, NULL);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* ------------------------------------------------------------------------- */
/* Frame pacing and sound                                                    */
/* ------------------------------------------------------------------------- */

int gPortSkipPixels = 0;

int Vita_FrameSteps(double delta, double dt)
{
    static double late = 0.0; // time the game is behind (> 0) or ahead (< 0) of the clock
    int steps = 0;

    if (delta > dt * 3)
        delta = dt * 3; // after loading or after the console slept: do not race through the lost time
    late += delta;
    // the present call blocks until the next refresh, with up to two frames queued. Being ahead by more than that
    // means that it does not block (VSync off), so wait for the clock
    if (late >= -1.5 * dt) {
        steps = 1;
        late -= dt;
    }
    while (late >= dt) {
        steps++;
        late -= dt;
    }
    late *= 0.995; // the screen refreshes at 59.94 Hz, not 60: forget the difference instead of skipping a frame for it
    return steps;
}

int Vita_SoundBlock(int queuedFrames)
{
    static float level = VITA_SOUND_QUEUE, part;
    float want;
    int frames;

    // the queue is emptied in lumps, so a single reading says little: follow its average over about a second
    if (queuedFrames == 0)
        level = VITA_SOUND_QUEUE; // it has just been filled up again
    else
        level += (queuedFrames - level) / 64.0f;
    want = 48000.0f / 59.94f + (VITA_SOUND_QUEUE - level) / 256.0f;
    if (want < 784.0f)
        want = 784.0f;
    if (want > 816.0f) // the mixer's buffer holds six blocks of up to 817
        want = 816.0f;
    want += part;
    frames = (int)want;
    part = want - (float)frames;
    return frames;
}

/* ------------------------------------------------------------------------- */
/* Save file                                                                 */
/* ------------------------------------------------------------------------- */

#define SAVE_BLOCK 4096

static uint8_t *sSaveShadow; // what the file holds
static int sSaveWait;        // frames until the changes are written (the game changes several sectors in a row)
static int sSaveWhole;       // the file is new or too short: write everything

void Vita_SaveOpened(const uint8_t *data, size_t size, int fileIsComplete)
{
    sSaveShadow = malloc(size);
    if (sSaveShadow != NULL)
        memcpy(sSaveShadow, data, size);
    sSaveWhole = !fileIsComplete;
    if (sSaveWhole)
        sSaveWait = 1;
}

void Vita_SaveRequest(void) { sSaveWait = 3; }

void Vita_SaveTick(void *file, const uint8_t *data, size_t size, int force)
{
    FILE *f = file;
    int blocks = 0, bad = 0;

    if (sSaveWait == 0 || f == NULL)
        return;
    if (--sSaveWait > 0 && !force)
        return;
    sSaveWait = 0;

    if (sSaveWhole || sSaveShadow == NULL) {
        fseek(f, 0, SEEK_SET);
        bad = fwrite(data, 1, size, f) != size;
        blocks = (int)(size / SAVE_BLOCK);
        if (!bad && sSaveShadow != NULL)
            memcpy(sSaveShadow, data, size);
        sSaveWhole = bad;
    } else {
        for (size_t at = 0; at < size; at += SAVE_BLOCK) {
            size_t n = size - at < SAVE_BLOCK ? size - at : SAVE_BLOCK;
            if (memcmp(sSaveShadow + at, data + at, n) == 0)
                continue;
            fseek(f, (long)at, SEEK_SET);
            if (fwrite(data + at, 1, n, f) != n) {
                bad = 1;
                break;
            }
            memcpy(sSaveShadow + at, data + at, n);
            blocks++;
        }
    }
    if (blocks > 0 || bad) {
        if (fflush(f) != 0)
            bad = 1;
        fsync(fileno(f)); // the LiveArea can close the game at any moment
        if (bad)
            Vita_Log("save: write failed");
    }
}

/* ------------------------------------------------------------------------- */
/* Online play: not available on the console, the menus never get here       */
/* ------------------------------------------------------------------------- */

int Port_NetHost(const char *code) { (void)code; return 0; }
int Port_NetJoin(const char *code) { (void)code; return 0; }
void Port_NetPoll(void) { }
int Port_NetConnected(void) { return 0; }
int Port_NetIsHost(void) { return 0; }
int Port_NetId(void) { return 0; }
void Port_NetSetMode(int mode) { (void)mode; }
int Port_NetGetMode(void) { return 0; }
void Port_NetEngage(void) { }
int Port_NetEngaged(void) { return 0; }
void Port_NetClose(void) { }
int Port_NetRoomSecondsLeft(void) { return -1; }
const char *Port_NetStatusText(void) { return ""; }
int Port_NetCodeTaken(void) { return 0; }
int Port_NetError(void) { return NET_ERR_NONE; }
const char *Port_NetErrorText(int line) { (void)line; return ""; }
void Port_NetErrorAck(void) { }
void Port_NetWatch(void) { }
void Port_NetLog(const char *fmt, ...) { (void)fmt; }
unsigned Port_NetExchange(const unsigned char *send20, unsigned char *recv4x20, unsigned *connectedMask, int loadRequest)
{
    (void)send20;
    (void)loadRequest;
    memset(recv4x20, 0, 4 * 20);
    *connectedMask = 0;
    return 0;
}

#endif // __vita__
