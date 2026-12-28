// Tiny Chao Garden runtime: memory map, BIOS calls, interrupts and the hand-off to the port each frame.
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "global.h"
#include "core.h"
#include "lib/agb_flash/flash_internal.h"
#define TCG_TYPES_DEFINED
#include "platform/tcg_rt.h"
#ifdef __vita__
#include "platform/port_vita.h"
#endif

extern void VBlankIntrWait(void);
extern void Platform_StoreSaveFile(void);

// the program itself, as SA2 carries it (extracted from the ROM with the other assets)
#define TCG_IMAGE_SIZE 0x2EB6C // chao_garden/data/rom_data.bin
#ifdef TCG_LAB
extern const u8 sTcgImage[TCG_IMAGE_SIZE]; // the test program embeds it itself
#else
static const u8 sTcgImage[] = INCBIN_U8("chao_garden/data/rom_data.bin");
#endif

u32 gTcgR[16];
// aligned: the compiler may read or write neighbouring words with one instruction, which ARM only allows on aligned addresses
u8 gTcgEwram[TCG_EWRAM_SIZE] __attribute__((aligned(8)));
u8 gTcgIwram[TCG_IWRAM_SIZE] __attribute__((aligned(8)));

static u8 sIo[0x400] __attribute__((aligned(8)));  // the program's I/O registers, GBA layout
static u8 sOam[0x400] __attribute__((aligned(8))); // the program's OAM, GBA layout

static jmp_buf sExit;
static u32 sPolls;
static u8 sSaveDirty;

#define IO16(off) (*(u16 *)&sIo[(off)])
#define IO32(off) (*(u32 *)&sIo[(off)])

// ---------------------------------------------------------------- code copied to IWRAM

// IntrMain and the sound mixer are copied from EWRAM into IWRAM and called there
static struct {
    u32 dst, src, len;
} sCodeCopies[16];
static int sCodeCopyCount;

static void NoteCopy(u32 src, u32 dst, u32 bytes)
{
    if ((src >> 24) == 2 && (dst >> 24) == 3 && src < 0x02012510 && sCodeCopyCount < 16) {
        sCodeCopies[sCodeCopyCount].dst = dst;
        sCodeCopies[sCodeCopyCount].src = src;
        sCodeCopies[sCodeCopyCount].len = bytes;
        sCodeCopyCount++;
    }
}

static u32 CodeAddress(u32 a, u32 thumb)
{
    int k;
    if ((a >> 24) == 3) {
        u32 m = 0x03000000 | (a & (TCG_IWRAM_SIZE - 1));
        for (k = 0; k < sCodeCopyCount; k++)
            if (m >= sCodeCopies[k].dst && m < sCodeCopies[k].dst + sCodeCopies[k].len)
                return sCodeCopies[k].src + (m - sCodeCopies[k].dst);
        {
            // copied some other way (a loop onto the stack, like the flash helpers): find the translated function
            // whose first bytes are the same
            const u8 *p = &gTcgIwram[m & (TCG_IWRAM_SIZE - 1)];
            u32 room = TCG_IWRAM_SIZE - (m & (TCG_IWRAM_SIZE - 1));
            u32 n, best = 0;
            for (n = 4; n <= 32 && n <= room; n += 4) {
                int i, hits = 0;
                u32 one = 0;
                for (i = 0; i < gTcgFuncCount; i++) {
                    u32 e = gTcgFuncs[i].addr;
                    u32 off = (e & ~1u) - 0x02000000;
                    if ((e & 1) != thumb || off + n > TCG_IMAGE_SIZE)
                        continue;
                    if (memcmp(&sTcgImage[off], p, n) == 0) {
                        hits++;
                        one = e & ~1u;
                    }
                }
                if (hits == 0)
                    break;
                best = one;
                if (hits == 1)
                    break;
            }
            if (best) // not remembered: the same stack space holds different helpers over time
                return best;
        }
    }
    return a;
}

static void Fail(const char *what, u32 a)
{
    fprintf(stderr, "[tcg] %s %08X (lr %08X)\n", what, a, gTcgR[14]);
    longjmp(sExit, 2);
}

u32 gTcgUnwind;

#define TCG_RET_TOKEN 0xFFFFFFE1u // see tcg_dec.h

void tcg_call(u32 addr)
{
    if ((addr | 1) == TCG_RET_TOKEN) { // translated code returning to decompiled code through a saved copy of lr
        gTcgUnwind = TCG_RET_TOKEN;
        return;
    }
    u32 a = CodeAddress(addr & ~1u, addr & 1) | (addr & 1);
    int lo = 0, hi = gTcgFuncCount - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        u32 m = gTcgFuncs[mid].addr;
        if (m == a) {
            gTcgFuncs[mid].fn();
            return;
        }
        if (m < a)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    if ((a >> 24) == 2 && (a & ~1u) < 0x02012510) {
        gTcgUnwind = a | 1; // never 0, even for an ARM address
        return;
    }
    Fail("no translated function at", addr);
}

u32 tcg_cpsr(u32 n, u32 z, u32 c, u32 v) { return (n << 31) | (z << 30) | (c << 29) | (v << 28) | 0x1F; }

// ---------------------------------------------------------------- flash (sectors 10-15 of SA2's 64KB chip)

static u8 sFlashState, sFlashCmd, sFlashId;

static u32 FlashRead(u32 a)
{
    a &= 0xFFFF;
    if (sFlashId)
        return a == 0 ? 0xC2 : a == 1 ? 0x1C : 0xFF; // Macronix MX29L512
    return FLASH_BASE[a];
}

static void FlashWrite(u32 a, u8 v)
{
    a &= 0xFFFF;
    if (sFlashCmd == 0xA0) { // program one byte
        FLASH_BASE[a] &= v;
        sFlashCmd = 0;
        sSaveDirty = 1;
        return;
    }
    switch (sFlashState) {
        case 0:
            if (a == 0x5555 && v == 0xAA)
                sFlashState = 1;
            else if (v == 0xF0)
                sFlashId = 0;
            break;
        case 1:
            sFlashState = (a == 0x2AAA && v == 0x55) ? 2 : 0;
            break;
        case 2:
            sFlashState = 0;
            if (sFlashCmd == 0x80 && v == 0x30) { // sector erase
                memset(&FLASH_BASE[a & 0xF000], 0xFF, 0x1000);
                sFlashCmd = 0;
                sSaveDirty = 1;
            } else if (sFlashCmd == 0x80 && v == 0x10 && a == 0x5555) {
                // chip erase: the garden only ever erases its own sectors, never SA2's
                sFlashCmd = 0;
            } else if (v == 0x90) {
                sFlashId = 1;
            } else if (v == 0xF0) {
                sFlashId = 0;
            } else {
                sFlashCmd = v;
            }
            break;
    }
}

// ---------------------------------------------------------------- I/O

static u32 sVcount;

static u32 IoRead16(u32 off)
{
    switch (off) {
        case 0x004: { // DISPSTAT
            u32 v = IO16(0x004) & 0xFFF8;
            if (sVcount >= 160 && sVcount < 227)
                v |= 1;
            if (sVcount == (u32)(IO16(0x004) >> 8))
                v |= 4;
            return v | ((sVcount & 1) << 1);
        }
        case 0x006: // VCOUNT: moves on every read so waiting loops finish
            sVcount = (sVcount + 1) % 228;
            return sVcount;
        case 0x100:
        case 0x104:
        case 0x108:
        case 0x10C: // timer counters
            IO16(off) += 0x31;
            return IO16(off);
        case 0x130:
            return REG_KEYINPUT;
        case 0x206:
            return 0;
    }
    return IO16(off);
}

static void RunDma(int ch);
static void BuildTerrain(void);
static void PsgWrite8(u32 off, u32 v);
static void StartFifo(int ch);

static void IoWrite16(u32 off, u32 v)
{
    if (off >= 0x60 && off < 0xA0) {
        IO16(off) = (u16)v;
        PsgWrite8(off, v & 0xFF);
        PsgWrite8(off + 1, v >> 8);
        return;
    }
    switch (off) {
        case 0x202: // IF: writing 1 acknowledges
            IO16(0x202) &= ~v;
            return;
        case 0x0BA:
        case 0x0C6:
        case 0x0D2:
        case 0x0DE: {
            int ch = (off - 0x0BA) / 12;
            u32 was = IO16(off);
            IO16(off) = (u16)v;
            if ((v & 0x8000) && !(was & 0x8000) && ((v >> 12) & 3) == 0)
                RunDma(ch);
            if ((v & 0x8000) && !(was & 0x8000) && ((v >> 12) & 3) == 3 && (ch == 1 || ch == 2))
                StartFifo(ch);
            return;
        }
    }
    IO16(off) = (u16)v;
}

// ---------------------------------------------------------------- sound
// The garden's m4a mixer writes 8-bit samples that DMA 1 and 2 feed to the sound FIFOs at the
// sample rate. Each frame takes the samples the hardware would have played and queues them.

extern void Platform_QueueAudio(const s16 *data, uint32_t bytesCount);
#if PORT_HAS_OPTIONS
extern int Port_VolumeQ8(void);
#endif

static u32 sFifoPos[2]; // next byte to play, FIFO A and FIFO B
static int sFifoOn[2];

static void StartFifo(int ch)
{
    u32 base = 0xB0 + ch * 12;
    int fifo = (IO32(base + 4) & 0xFF) == 0xA4;
    sFifoPos[fifo] = IO32(base);
    sFifoOn[fifo] = 1;
}

#define TCG_OUT_RATE 48000
#define TCG_OUT_PER_FRAME (TCG_OUT_RATE / 60)
#ifdef __vita__
// the screen and the sound chip of the Vita have clocks of their own (see Vita_SoundBlock)
#define TCG_OUT_MAX   832
#define TCG_OUT_COUNT ((gPortSoundBlock > 0 && gPortSoundBlock <= TCG_OUT_MAX) ? gPortSoundBlock : TCG_OUT_PER_FRAME)
#else
#define TCG_OUT_MAX   TCG_OUT_PER_FRAME
#define TCG_OUT_COUNT TCG_OUT_PER_FRAME
#endif


// The GB sound channels (two squares, wave, noise), driven by the garden's writes to their registers
// and rendered at the output rate. m4a plays instruments and many sound effects on them.

static struct {
    int on, dac, vol, vol0, envDir, envPer, envTimer, len, lenOn, freq, duty;
    u32 pos; // phase, 16.16 of one waveform period (wave: of the whole sample table)
    int swPer, swDir, swShift, swTimer;
    u16 lfsr;
    int width7, ratio, shift;
    u32 noiseAcc;
} sCh[4];
static u8 sWave[2][16];
static int sWaveDim, sWaveBank, sWaveVolCode, sWaveForce75, sPsgOn = 1;
static u32 sSeqAcc;
static int sSeqStep;

static void PsgTrigger(int c)
{
    sCh[c].on = sCh[c].dac;
    if (sCh[c].len == 0)
        sCh[c].len = c == 2 ? 256 : 64;
    sCh[c].vol = sCh[c].vol0;
    sCh[c].envTimer = sCh[c].envPer;
    sCh[c].pos = 0;
    if (c == 0)
        sCh[0].swTimer = sCh[0].swPer ? sCh[0].swPer : 8;
    if (c == 3)
        sCh[3].lfsr = 0x7FFF;
}

static void PsgEnvelope(int c, u32 v)
{
    sCh[c].vol0 = v >> 4;
    sCh[c].envDir = (v >> 3) & 1;
    sCh[c].envPer = v & 7;
    sCh[c].dac = (v & 0xF8) != 0;
    if (!sCh[c].dac)
        sCh[c].on = 0;
}

static void PsgWrite8(u32 off, u32 v)
{
    v &= 0xFF;
    if (off >= 0x90 && off < 0xA0) { // the CPU reaches the bank that isn't playing
        sWave[sWaveBank ^ 1][off - 0x90] = (u8)v;
        return;
    }
    switch (off) {
        case 0x60:
            sCh[0].swPer = (v >> 4) & 7;
            sCh[0].swDir = (v >> 3) & 1;
            sCh[0].swShift = v & 7;
            break;
        case 0x62:
        case 0x68:
            sCh[off == 0x62 ? 0 : 1].duty = v >> 6;
            sCh[off == 0x62 ? 0 : 1].len = 64 - (v & 63);
            break;
        case 0x63:
        case 0x69:
            PsgEnvelope(off == 0x63 ? 0 : 1, v);
            break;
        case 0x64:
        case 0x6C:
        case 0x74:
            sCh[off == 0x64 ? 0 : off == 0x6C ? 1 : 2].freq = (sCh[off == 0x64 ? 0 : off == 0x6C ? 1 : 2].freq & 0x700) | v;
            break;
        case 0x65:
        case 0x6D:
        case 0x75:
        case 0x7D: {
            int c = off == 0x65 ? 0 : off == 0x6D ? 1 : off == 0x75 ? 2 : 3;
            if (c != 3)
                sCh[c].freq = (sCh[c].freq & 0xFF) | ((v & 7) << 8);
            sCh[c].lenOn = (v >> 6) & 1;
            if (v & 0x80)
                PsgTrigger(c);
            break;
        }
        case 0x70:
            sWaveDim = (v >> 5) & 1;
            sWaveBank = (v >> 6) & 1;
            sCh[2].dac = (v >> 7) & 1;
            if (!sCh[2].dac)
                sCh[2].on = 0;
            break;
        case 0x72:
            sCh[2].len = 256 - v;
            break;
        case 0x73:
            sWaveVolCode = (v >> 5) & 3;
            sWaveForce75 = v >> 7;
            break;
        case 0x78:
            sCh[3].len = 64 - (v & 63);
            break;
        case 0x79:
            PsgEnvelope(3, v);
            break;
        case 0x7C:
            sCh[3].ratio = v & 7;
            sCh[3].width7 = (v >> 3) & 1;
            sCh[3].shift = v >> 4;
            break;
        case 0x84:
            sPsgOn = (v >> 7) & 1;
            if (!sPsgOn) {
                int c;
                for (c = 0; c < 4; c++)
                    sCh[c].on = 0;
            }
            break;
    }
}

// one 512 Hz step of the frame sequencer: lengths, sweep, envelopes
static void PsgSequencer(void)
{
    int c;
    if ((sSeqStep & 1) == 0)
        for (c = 0; c < 4; c++)
            if (sCh[c].lenOn && sCh[c].len > 0 && --sCh[c].len == 0)
                sCh[c].on = 0;
    if ((sSeqStep & 3) == 2 && sCh[0].swPer && --sCh[0].swTimer <= 0) {
        int nf;
        sCh[0].swTimer = sCh[0].swPer;
        nf = sCh[0].freq + (sCh[0].swDir ? -(sCh[0].freq >> sCh[0].swShift) : (sCh[0].freq >> sCh[0].swShift));
        if (nf > 2047)
            sCh[0].on = 0;
        else if (sCh[0].swShift && nf >= 0)
            sCh[0].freq = nf;
    }
    if ((sSeqStep & 7) == 7)
        for (c = 0; c < 4; c++)
            if (c != 2 && sCh[c].envPer && --sCh[c].envTimer <= 0) {
                sCh[c].envTimer = sCh[c].envPer;
                if (sCh[c].envDir && sCh[c].vol < 15)
                    sCh[c].vol++;
                else if (!sCh[c].envDir && sCh[c].vol > 0)
                    sCh[c].vol--;
            }
    sSeqStep = (sSeqStep + 1) & 7;
}

// how far a tone or wave channel moves on in one sample; base: its frequency at the highest setting
static u32 PsgStep(int c, u32 base)
{
    static u32 sStep[3], sDiv[3];
    u32 div = 2048 - (sCh[c].freq & 0x7FF); // never 0
    if (div != sDiv[c]) {
        sDiv[c] = div;
        sStep[c] = (u32)((u64)(base / div) * 65536 / TCG_OUT_RATE);
    }
    return sStep[c];
}

// this sample of each channel, -15..15
static void PsgSample(int out[4])
{
    static const u8 sDuty[4] = { 1, 2, 4, 6 }; // high steps out of 8
    int c;
    for (c = 0; c < 4; c++)
        out[c] = 0;
    for (c = 0; c < 2; c++)
        if (sCh[c].on) {
            out[c] = ((sCh[c].pos >> 13) & 7) < sDuty[sCh[c].duty] ? sCh[c].vol : -sCh[c].vol;
            sCh[c].pos += PsgStep(c, 131072);
        }
    if (sCh[2].on) {
        static const u8 sShift[4] = { 8, 0, 1, 2 };
        u32 steps = sWaveDim ? 64 : 32;
        u32 i = (sCh[2].pos >> 16) & (steps - 1);
        int bank = sWaveDim ? (int)(i >> 5) ^ sWaveBank : sWaveBank;
        int n = (sWave[bank][(i & 31) >> 1] >> ((i & 1) ? 0 : 4)) & 15;
        int v = (n - 8) * 2;
        out[2] = sWaveForce75 ? v * 3 / 4 : (sShift[sWaveVolCode] == 8 ? 0 : v >> sShift[sWaveVolCode]);
        sCh[2].pos += PsgStep(2, 2097152); // samples per second
    }
    if (sCh[3].on) {
        static const u32 sBase[8] = { 1048576, 524288, 524288 / 2, 524288 / 3, 524288 / 4, 524288 / 5, 524288 / 6, 524288 / 7 };
        u32 hz = sBase[sCh[3].ratio] >> (sCh[3].shift + 1);
        sCh[3].noiseAcc += hz;
        while (sCh[3].noiseAcc >= TCG_OUT_RATE) {
            u16 bit = (sCh[3].lfsr ^ (sCh[3].lfsr >> 1)) & 1;
            sCh[3].noiseAcc -= TCG_OUT_RATE;
            sCh[3].lfsr = (u16)((sCh[3].lfsr >> 1) | (bit << 14));
            if (sCh[3].width7)
                sCh[3].lfsr = (u16)((sCh[3].lfsr & ~0x40) | (bit << 6));
        }
        out[3] = (sCh[3].lfsr & 1) ? -sCh[3].vol : sCh[3].vol;
    }
}

// left and right for one output frame, in the DMA channels' units (a full-volume 8-bit sample)
static void PsgRender(s32 *left, s32 *right, int count)
{
    u16 cntl = IO16(0x80), cnth = IO16(0x82);
    static const int sRatio[4] = { 1, 2, 4, 4 }; // 25%, 50%, 100%
    int k, c, ratio = sRatio[cnth & 3];
    for (k = 0; k < count; k++) {
        int out[4];
        s32 l = 0, r = 0;
        sSeqAcc += 512;
        while (sSeqAcc >= TCG_OUT_RATE) {
            sSeqAcc -= TCG_OUT_RATE;
            PsgSequencer();
        }
        PsgSample(out);
        if (!sPsgOn) {
            left[k] = right[k] = 0;
            continue;
        }
        for (c = 0; c < 4; c++) {
            if ((cntl >> (12 + c)) & 1)
                l += out[c];
            if ((cntl >> (8 + c)) & 1)
                r += out[c];
        }
        // on the GBA a channel at full volume with both master levels up spans a quarter of what a
        // full DMA sample does (+-0x80 against +-0x200)
        left[k] = l * (1 + ((cntl >> 4) & 7)) * ratio / 15;
        right[k] = r * (1 + (cntl & 7)) * ratio / 15;
    }
}

static u32 sFrame;
static void PlaySound(void)
{
    static s16 sOut[TCG_OUT_MAX * 2];
    static s32 sPsg[2][TCG_OUT_MAX];
    u32 info = tcg_rd32(0x03007FF0);
    s32 n = 0;
    int k, side, haveDma;
    const int count = TCG_OUT_COUNT;
    u32 buf[2] = { 0, 0 };
    u16 cnth = IO16(0x82);
    static u32 sPos[TCG_OUT_MAX]; // where each output sample is in the frame's samples, in 1/256
    static s32 sPosN, sPosCount;
#if PORT_HAS_OPTIONS
    const s32 volume = Port_VolumeQ8();
#endif

    PsgRender(sPsg[0], sPsg[1], count);
    // The garden's m4a uses 4 of the 12 sample channels its mixer has, so sound effects took notes away
    // from the music. Let it use all of them.
    if ((info >> 24) == 3 && tcg_rd32(info) - 0x68736D53u <= 1 && tcg_rd8(info + 6) < 12)
        tcg_wr8(info + 6, 12);
    if ((info >> 24) == 3 && tcg_rd32(info) - 0x68736D53u <= 1)
        n = (s32)tcg_rd32(info + 0x10); // samples per frame
    haveDma = n > 0 && n <= 2048 && (sFifoOn[0] || sFifoOn[1]);
    if (haveDma) {
        // The buffer holds one segment per frame of the DMA period; the counter says which one the
        // FIFOs played during the frame that just ended (it counts down before the next VBlank).
        s32 period = tcg_rd8(info + 0x0B), counter = tcg_rd8(info + 0x04), seg = period - counter;
        if (seg < 0 || seg >= period)
            seg = 0;
        buf[0] = info + 0x350 + (u32)(seg * n); // FIFO A (DMA 1)
        buf[1] = buf[0] + 0x630;                // FIFO B (DMA 2)
    }
    if (haveDma && (sPosN != n || sPosCount != count)) {
        sPosN = n;
        sPosCount = count;
        for (k = 0; k < count; k++)
            sPos[k] = (u32)k * (u32)n * 256 / (u32)count;
    }
    for (side = 0; side < 2; side++) { // left, right
        s16 *o = sOut + side;
        // SOUNDCNT_H: FIFO A to the right (bit 8) or left (bit 9), FIFO B bits 12 and 13; bits 2 and 3 full volume
        int use[2], full[2];
        use[0] = (cnth >> (side ? 8 : 9)) & 1;
        use[1] = (cnth >> (side ? 12 : 13)) & 1;
        full[0] = (cnth >> 2) & 1;
        full[1] = (cnth >> 3) & 1;
        for (k = 0; k < count; k++) {
            s32 v = sPsg[side][k];
            int q;
            if (haveDma) {
                u32 pos = sPos[k];
                u32 i = pos >> 8, f = pos & 255, j = i + 1 < (u32)n ? i + 1 : i;
                for (q = 0; q < 2; q++)
                    if (use[q]) {
                        s32 d = ((s8)tcg_rd8(buf[q] + i) * (s32)(256 - f) + (s8)tcg_rd8(buf[q] + j) * (s32)f) >> 8;
                        v += full[q] ? d : d / 2;
                    }
            }
            v *= 80; // a little under the GBA's full level, closer to the main game's volume
#if PORT_HAS_OPTIONS
            v = v * volume >> 8;
#endif
            if (v > 32767)
                v = 32767;
            if (v < -32768)
                v = -32768;
            o[k * 2] = (s16)v;
        }
    }
    Platform_QueueAudio(sOut, (u32)count * 2 * sizeof(s16));
}

static void RunDma(int ch)
{
    u32 base = 0xB0 + ch * 12;
    u32 src = IO32(base), dst = IO32(base + 4);
    u32 cnt = IO16(base + 8), ctl = IO16(base + 10);
    int word = (ctl >> 10) & 1, step = word ? 4 : 2;
    int dstc = (ctl >> 5) & 3, srcc = (ctl >> 7) & 3;
    u32 k;

    if (cnt == 0)
        cnt = ch == 3 ? 0x10000 : 0x4000;
    for (k = 0; k < cnt; k++) {
        if (word)
            tcg_wr32(dst, tcg_rd32(src));
        else
            tcg_wr16(dst, tcg_rd16(src));
        if (srcc == 0)
            src += step;
        else if (srcc == 1)
            src -= step;
        if (dstc == 0 || dstc == 3)
            dst += step;
        else if (dstc == 1)
            dst -= step;
    }
    if (!(ctl & 0x0200) || ((ctl >> 12) & 3) == 0)
        IO16(base + 10) = (u16)(ctl & ~0x8000);
}

// ---------------------------------------------------------------- slow memory paths

static u32 VramOff(u32 a)
{
    u32 off = a & 0x1FFFF;
    if (off >= 0x18000)
        off -= 0x8000;
    return off;
}

static u32 sRomReads;

static u32 RomRead8(u32 a)
{
    static const char sGameCode[4] = { 'A', '2', 'N', 'E' }; // Sonic Advance 2 (USA)
    if ((a & 0x01FFFFFF) == 0xB2)
        return 0x96; // the fixed header byte: a cartridge is there
    if ((a & 0x01FFFFFF) >= 0xAC && (a & 0x01FFFFFF) < 0xB0)
        return (u8)sGameCode[(a & 0x01FFFFFF) - 0xAC];
    if (sRomReads++ < 16)
        fprintf(stderr, "[tcg] cartridge read %08X\n", a);
    return 0;
}

u32 tcg_rd8_slow(u32 a)
{
    a &= 0x0FFFFFFF; // the bus ignores the top address bits
    switch (a >> 24) {
        case 4:
            return (a & 0x3FF) < 0x400 ? (IoRead16(a & 0x3FE) >> ((a & 1) * 8)) & 0xFF : 0;
        case 5:
            return ((u8 *)PLTT)[a & 0x3FF];
        case 6:
            return VRAM[VramOff(a)];
        case 7:
            return sOam[a & 0x3FF];
        case 8:
        case 9:
        case 10:
        case 11:
        case 12:
        case 13:
            return RomRead8(a);
        case 14:
        case 15:
            return FlashRead(a);
    }
    return 0;
}

u32 tcg_rd16_slow(u32 a)
{
    a &= 0x0FFFFFFF; // the bus ignores the top address bits
    switch (a >> 24) {
        case 4:
            return IoRead16(a & 0x3FE);
        case 5:
            return *(u16 *)&((u8 *)PLTT)[a & 0x3FE];
        case 6:
            return *(u16 *)&VRAM[VramOff(a & ~1u)];
        case 7:
            return *(u16 *)&sOam[a & 0x3FE];
    }
    return tcg_rd8_slow(a) | (tcg_rd8_slow(a + 1) << 8);
}

u32 tcg_rd32_slow(u32 a)
{
    a &= 0x0FFFFFFF; // the bus ignores the top address bits
    if ((a >> 24) == 4)
        return IoRead16(a & 0x3FC) | (IoRead16((a & 0x3FC) + 2) << 16);
    return tcg_rd16_slow(a) | (tcg_rd16_slow(a + 2) << 16);
}

static u8 sGamePal[256]; // BG colours the game has loaded, even into banks no map uses yet (the speech bubble's)

void tcg_wr16_slow(u32 a, u32 v)
{
    a &= 0x0FFFFFFF; // the bus ignores the top address bits
    switch (a >> 24) {
        case 4:
            IoWrite16(a & 0x3FE, v & 0xFFFF);
            return;
        case 5:
            *(u16 *)&((u8 *)PLTT)[a & 0x3FE] = (u16)v;
            if ((a & 0x3FE) < 0x200 && (v & 0x7FFF))
                sGamePal[(a & 0x1FE) >> 1] = 1;
            return;
        case 6:
            *(u16 *)&VRAM[VramOff(a & ~1u)] = (u16)v;
            return;
        case 7:
            *(u16 *)&sOam[a & 0x3FE] = (u16)v;
            return;
        case 14:
        case 15:
            FlashWrite(a, (u8)v);
            return;
    }
}

void tcg_wr8_slow(u32 a, u32 v)
{
    a &= 0x0FFFFFFF; // the bus ignores the top address bits
    switch (a >> 24) {
        case 4: {
            u32 off = a & 0x3FF;
            if (off == 0x202 || off == 0x203) { // IF
                IO16(0x202) &= ~((v & 0xFF) << ((off & 1) * 8));
                return;
            }
            sIo[off] = (u8)v;
            if (off >= 0x60 && off < 0xA0)
                PsgWrite8(off, v);
            if (off == 0x0BB || off == 0x0C7 || off == 0x0D3 || off == 0x0DF) {
                u32 h = off & ~1u;
                u32 ctl = IO16(h);
                IO16(h) = (u16)(ctl & 0x7FFF);
                IoWrite16(h, ctl);
            }
            return;
        }
        case 5: // 8-bit palette / BG VRAM writes store the byte in both halves
            *(u16 *)&((u8 *)PLTT)[a & 0x3FE] = (u16)((v & 0xFF) * 0x101);
            if ((a & 0x3FE) < 0x200 && (v & 0xFF))
                sGamePal[(a & 0x1FE) >> 1] = 1;
            return;
        case 6:
            if (VramOff(a) < 0x10000)
                *(u16 *)&VRAM[VramOff(a & ~1u)] = (u16)((v & 0xFF) * 0x101);
            return;
        case 7:
            return; // ignored by the hardware
        case 14:
        case 15:
            FlashWrite(a, (u8)v);
            return;
    }
}

void tcg_wr32_slow(u32 a, u32 v)
{
    a &= 0x0FFFFFFF; // the bus ignores the top address bits
    tcg_wr16_slow(a, v & 0xFFFF);
    tcg_wr16_slow(a + 2, v >> 16);
}

// ---------------------------------------------------------------- BIOS

static void Lz77(u32 src, u32 dst, int vram)
{
    u32 hdr = tcg_rd32(src);
    u32 size = hdr >> 8, done = 0;
    u8 buf[2] = { 0, 0 };
    src += 4;
#define PUT(b)                                                                                                                             \
    do {                                                                                                                                   \
        if (vram) {                                                                                                                        \
            buf[done & 1] = (u8)(b);                                                                                                       \
            if (done & 1)                                                                                                                  \
                tcg_wr16(dst + done - 1, buf[0] | (buf[1] << 8));                                                                         \
        } else {                                                                                                                           \
            tcg_wr8(dst + done, (b));                                                                                                      \
        }                                                                                                                                  \
        done++;                                                                                                                            \
    } while (0)
    while (done < size) {
        u32 flags = tcg_rd8(src++);
        int b;
        for (b = 0; b < 8 && done < size; b++, flags <<= 1) {
            if (flags & 0x80) {
                u32 x = (tcg_rd8(src) << 8) | tcg_rd8(src + 1);
                u32 len = (x >> 12) + 3, disp = (x & 0xFFF) + 1, n;
                src += 2;
                for (n = 0; n < len && done < size; n++) {
                    u32 from = dst + done - disp;
                    u32 c = vram ? ((from >= dst + (done & ~1u)) ? buf[from & 1] : tcg_rd8(from)) : tcg_rd8(from);
                    PUT(c);
                }
            } else {
                PUT(tcg_rd8(src++));
            }
        }
    }
#undef PUT
}

static void CpuSetSwi(u32 src, u32 dst, u32 ctl, int fast)
{
    u32 n = ctl & 0x1FFFFF, k;
    int fill = (ctl >> 24) & 1;
    int word = fast || ((ctl >> 26) & 1);
    if (fast)
        n = (n + 7) & ~7u;
    src &= word ? ~3u : ~1u; // the BIOS ignores the low address bits
    dst &= word ? ~3u : ~1u;
    NoteCopy(src, dst, n * (word ? 4 : 2));
    for (k = 0; k < n; k++) {
        if (word)
            tcg_wr32(dst + k * 4, tcg_rd32(src + (fill ? 0 : k * 4)));
        else
            tcg_wr16(dst + k * 2, tcg_rd16(src + (fill ? 0 : k * 2)));
    }
}

static void TcgFrame(void);

void tcg_swi(int num)
{
    switch (num) {
        case 0x00: // SoftReset: the player left the garden
            longjmp(sExit, 1);
        case 0x01: // RegisterRamReset (just before leaving)
            return;
        case 0x05: // VBlankIntrWait
            TcgFrame();
            return;
        case 0x06: { // Div
            s32 a = (s32)gTcgR[0], b = (s32)gTcgR[1];
            if (b == 0)
                b = 1;
            gTcgR[0] = (u32)(a / b);
            gTcgR[1] = (u32)(a % b);
            gTcgR[3] = (u32)((a / b) < 0 ? -(a / b) : (a / b));
            return;
        }
        case 0x08: // Sqrt
            gTcgR[0] = (u32)sqrt((double)gTcgR[0]);
            return;
        case 0x0A: { // ArcTan2(x, y)
            double ang = atan2((double)(s16)gTcgR[1], (double)(s16)gTcgR[0]);
            if (ang < 0)
                ang += 2 * M_PI;
            gTcgR[0] = (u32)(ang / (2 * M_PI) * 65536.0) & 0xFFFF;
            return;
        }
        case 0x0B:
            CpuSetSwi(gTcgR[0], gTcgR[1], gTcgR[2], 0);
            return;
        case 0x0C:
            CpuSetSwi(gTcgR[0], gTcgR[1], gTcgR[2], 1);
            return;
        case 0x0F: { // ObjAffineSet(src, dst, count, stride)
            u32 src = gTcgR[0], dst = gTcgR[1], n = gTcgR[2], st = gTcgR[3], k;
            for (k = 0; k < n; k++, src += 8) {
                s32 sx = (s16)tcg_rd16(src), sy = (s16)tcg_rd16(src + 2);
                double th = (tcg_rd16(src + 4) >> 8) * (2 * M_PI / 256.0);
                s32 c = (s32)lround(cos(th) * 16384.0), s = (s32)lround(sin(th) * 16384.0);
                tcg_wr16(dst, (u16)((c * sx) >> 14));
                tcg_wr16(dst + st, (u16)((-s * sx) >> 14));
                tcg_wr16(dst + st * 2, (u16)((s * sy) >> 14));
                tcg_wr16(dst + st * 3, (u16)((c * sy) >> 14));
                dst += st * 4;
            }
            return;
        }
        case 0x11:
            Lz77(gTcgR[0], gTcgR[1], 0);
            return;
        case 0x12:
            Lz77(gTcgR[0], gTcgR[1], 1);
            return;
    }
    Fail("unhandled BIOS call", (u32)num);
}

// ---------------------------------------------------------------- interrupts and frames

static void Interrupt(u32 flag)
{
    u32 save[16];
    IO16(0x202) |= (u16)flag;
    if (!(IO16(0x208) & 1) || !(IO16(0x200) & flag))
        return;
    memcpy(save, gTcgR, sizeof(save));
    gTcgR[13] = 0x03007FA0; // the IRQ stack
    gTcgR[14] = 0xFFFFFFF0; // returns to the "BIOS"
    tcg_call(0x0200005C);   // IntrMain (ARM)
    memcpy(gTcgR, save, sizeof(save));
}

// I/O and OAM of the program -> the port's registers (different layout in widescreen builds)
// ---------------------------------------------------------------- wide screen
// The garden is a 240x160 program. On the wide screen its other screens sit in the middle and their
// bottom background continues past the edges as a mirror image. The garden itself keeps its field's
// top-left corner (the GBA screen edges) and grows right and down: the field continues as a mirror
// image, the status panel moves to the right edge at full height, and the cursor and the chao may use
// all of it (their limits are raised in the translated code, see emit.py).

extern void (*gPortTcgBgLine)(unsigned layer, int y, int x0, int x1, u8 *out);
extern u8 gPortWideScreen;

#define TCG_OX       ((DISPLAY_WIDTH - 240) / 2)
#define TCG_OY       ((DISPLAY_HEIGHT - 160) / 2)
#define PANEL_LX     174 // the panel's left edge in the garden's own picture
#define PANEL_W      (240 - PANEL_LX)
#define PANEL_SX     (DISPLAY_WIDTH - PANEL_W)
#define PANEL_DX     (PANEL_SX - PANEL_LX)
#define PANEL_DY     TCG_OY

static int sGardenLayout;
static int sBottomBg;
// Other screens: the margins repeat a patch of the bottom background that repeats itself (a plaid, a
// pattern), so menus and text drawn on that background are not copied; mirroring is the fallback.
static int sPatchP; // size of that patch (0: none)
static u8 sPatch[32][32];
static u32 sPatchKey;
static u8 sPatchStale = 1; // look for it again whatever the key says
static u8 sRowOnField[3][160]; // BG0..BG2 rows with something left of the panel: a box over the field
// The chao's speech bubble can't follow it past the GBA screen's width: there it is moved over, so its
// tail points at the chao again.
static int sBubShift, sBubX0, sBubX1, sBubY0, sBubY1;
static void FindSpeechBubble(void);
// A box centred on the GBA screen (the pause menu) is moved to the middle of the wide play area, with the
// sprites on it.
static int sBoxShift, sBoxX0, sBoxX1, sBoxY0, sBoxY1, sBoxPrio;
static void FindCenteredBox(int right, int centre);

// The minigames: a play area on the left and a score panel on the right (x sPanelLX..239). The panel goes
// to the screen's right edge at full height (extended with its own checker strip) and the play area is
// centred in the rest, its background continued: the memory game's grid of cells, the ring game's tall
// picture (more of it above and below, repeated sideways).
static int sPanelLayout, sPanelLX, sBandY0, sTallBg3, sTallH;
#define MG_PANEL_W  (240 - sPanelLX)
#define MG_PANEL_SX (DISPLAY_WIDTH - MG_PANEL_W)
#define MG_PANEL_DX (MG_PANEL_SX - sPanelLX)
#define MG_FIELD_OX (sTallBg3 ? MG_PANEL_SX - sPanelLX : (MG_PANEL_SX - sPanelLX) / 2)
// The ring game's picture has a house cut off by the panel at its right edge, so it stays against the panel
// and grows to the left only, out of a strip with no houses or rainbow in it (sky, stars, grass, bushes),
// mirrored back and forth; under the picture there is plain grass.
// Its height: what lies below it in video memory is left over from the screen before (the memory game's)
#define RING_PIC_H   320
#define RING_STRIP_X 72
#define RING_STRIP_W 48
#define RING_GRASS_X 32 // a 16x16 patch of plain grass at the bottom of the picture
#define RING_GRASS_Y 296
// A house stands at the field's left edge, against the invisible wall Cream stops at. Its colours go in
// palette entries that neither the picture nor the other backgrounds use.
#include "tcg_house.h"
// The clouds are sprites that only drift across the GBA's field. They are drawn into the picture instead,
// so they pass behind the house, and a second set fills the sky over the grown part (turned round and
// higher up, over the roofs).
#define CLOUD_TILE 60
#define CLOUD_PAL  1
#define CLOUD_DY   (-48)
#define MAX_CLOUDS 8
static s16 sCloudX[MAX_CLOUDS], sCloudY[MAX_CLOUDS], sCloudOX[MAX_CLOUDS];
static int sCloudCount;
static u16 sCloudPal[15];
static u8 sHouseSlot[HOUSE_COLORS + 15];
static u8 sHouseTaken[256]; // entries the game itself rewrites every frame
static int sHouseOn;
static u8 sVanillaFrame;
// The picture's sky continued by mirroring cuts its stars in half where the copies meet. There, the sky is
// its plain colour for the row instead, with whole stars, copied from the picture, scattered over it.
#define STAR_MAX   16
#define STAR_SZ    12
#define STAR_CELLW 40
#define STAR_CELLH 36
static u8 sSkyColor[512], sSkyRow[512];
static u8 sStarPix[STAR_MAX][STAR_SZ][STAR_SZ], sStarW[STAR_MAX], sStarH[STAR_MAX];
static int sStarCount, sStarsReady, sTallFrames;
// The memory game: the chao walks in and out through the ring of cells just outside the GBA's field
// (6x5 cells of 32 pixels). Those cells are green, and the chao goes behind them.
#define CELL_SZ   32
#define FIELD_COLS 6
#define FIELD_ROWS 5
static const u16 sCellBlue[3] = { 0x7E8D, 0x7F35, 0x7FDD }; // the cells' three blues
static const u16 sCellMint[3] = { 0x32C8, 0x5794, 0x77FD };
static u8 sCellSlot[3];
static int sCellOn;
// The garden screen's added scenery and flowers (see tcg_house.h), in palette entries nothing else uses, or
// in the nearest colours there are when no entries are free
static u8 sGardenSlot[GARDEN_ADD_COLORS];
static int sGardenOn;
static u8 sFlowerLayer[GARDEN_ADD_H][GARDEN_ADD_W];
static u8 sFlowerPose[GARDEN_FLOWERS];
static u16 sFlowerTick;
static u16 sVanillaTick;

// The grown field: the scenery is mirrored at the right and bottom edges, but the grass checkerboard is
// drawn on (a mirrored checkerboard would show doubled cells along the seam), and the pond is left out
// on the right side, where a mirrored half pond would look wrong.
#define FIELD_W 176 // BG3's picture is 22 tiles wide; the panel covers its last 2 pixels
#define GRASS_X 56  // a 16x16 patch of plain grass, on the checkerboard's own grid
#define GRASS_Y 16
static u8 sField[160][FIELD_W];
static u8 sPond[160][FIELD_W];
static u8 sGrass0, sGrass1;

// What each pixel of the original field is, for building the part to its right
enum { KIND_GRASS, KIND_POND, KIND_DIRT, KIND_DECOR };
static u8 sKind[160][FIELD_W];
static u8 sDecor[160][FIELD_W]; // 1 + which bush or tree clump, 0 for none
#define MAX_DECOR 48
static int sDecorCount;
static s16 sDecorShift[MAX_DECOR + 1]; // how far right its copy moves
// The dirt patch ran off the GBA screen's right edge. Past it, each row where the patch reached the edge
// gets the patch's own left edge for that row, turned round (DIRT_W pixels from its first dirt pixel),
// narrowing over the last rows into a rounded corner with the patch's border colour along the bottom.
#define DIRT_W 24
static u8 sDirtW[160];  // width of the closing piece in this row (0: the patch doesn't reach the edge)
static s16 sDirtL[160]; // the patch's left edge in this row
static u8 sDirtEdge;    // its border colour

static int Reflect(int v, int n)
{
    int p = 2 * n;
    v %= p;
    if (v < 0)
        v += p;
    return v < n ? v : p - 1 - v;
}

static int BgSample(unsigned bg, int px, int py);

// The backgrounds as they are on the garden's own 240x160 picture (palette indexes, 0: clear). Finding out what is on the
// screen and drawing it looks at every pixel several times. A picture is only decoded again when something it is made
// of has changed.
static u8 sPic[4][160][240] __attribute__((aligned(8)));
static u8 sPicReady[4];
static u32 sPicSerial[4]; // counts how often each one was decoded: what was worked out from it stays valid as long as it is the same
static u16 sTwoPix[16][256]; // the two pixels in a byte of a 16-colour tile, for each palette

static void MakeTwoPix(void)
{
    int bank, k;
    for (bank = 0; bank < 16; bank++)
        for (k = 0; k < 256; k++)
            sTwoPix[bank][k] = (u16)(((k & 15) ? bank * 16 + (k & 15) : 0) | (((k >> 4) ? bank * 16 + (k >> 4) : 0) << 8));
}

// n pixels of a row of a background's whole map, 0 where it is clear: the same as BgSample() one by one. Returns which 2 KB
// blocks of the video memory they came from. The Vita's painting threads call it at the same time.
static u32 BgRun(unsigned bg, int px, int py, int n, u8 *out)
{
    const u8 *vram = (const u8 *)VRAM;
    const u16 cnt = IO16(0x08 + bg * 2);
    const int size = cnt >> 14, w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256, full = cnt & 0x80;
    const u32 tiles = ((cnt >> 2) & 3) * 0x4000;
    u32 map = ((cnt >> 8) & 31) * 0x800, blocks = 0;
    int ty, fy;

    py &= h - 1;
    ty = py >> 3;
    fy = py & 7;
    map += (u32)((ty >> 5) * (w == 512 ? 2 : 1)) * 0x800 + (u32)(ty & 31) * 64;
    px &= w - 1;
    while (n > 0) {
        const int tx = px >> 3, first = px & 7, count = 8 - first < n ? 8 - first : n;
        const u32 mo = map + (u32)(tx >> 5) * 0x800 + (u32)(tx & 31) * 2;
        const u16 e = mo + 1 < 0x10000 ? *(const u16 *)&vram[mo] : 0;
        const int line = (e & 0x800) ? 7 - fy : fy;
        const u32 to = tiles + (full ? (u32)(e & 0x3FF) * 64 + (u32)line * 8 : (u32)(e & 0x3FF) * 32 + (u32)line * 4);
        u32 pix[2] = { 0, 0 }; // the tile's 8 pixels in this row

        // tiles start at a multiple of 32, so a row is all inside or all outside
        if (mo + 1 < 0x10000 && to < 0x10000) {
            blocks |= (1u << (mo >> 11)) | (1u << (to >> 11));
            if (full) {
                memcpy(pix, &vram[to], 8);
                if (e & 0x400) {
                    u32 left = __builtin_bswap32(pix[1]);
                    pix[1] = __builtin_bswap32(pix[0]);
                    pix[0] = left;
                }
            } else {
                u32 four;
                memcpy(&four, &vram[to], 4);
                if (four != 0) {
                    const u16 *two = sTwoPix[e >> 12];
                    pix[0] = two[four & 255] | ((u32)two[(four >> 8) & 255] << 16);
                    pix[1] = two[(four >> 16) & 255] | ((u32)two[four >> 24] << 16);
                    if (e & 0x400) {
                        u32 left = __builtin_bswap32(pix[1]);
                        pix[1] = __builtin_bswap32(pix[0]);
                        pix[0] = left;
                    }
                }
            }
        }
        if (count == 8)
            memcpy(out, pix, 8);
        else
            memcpy(out, (const u8 *)pix + first, (size_t)count);
        out += count;
        px = (px + count) & (w - 1);
        n -= count;
    }
    return blocks;
}

static void DecodePictures(void)
{
    static u8 sVramWas[0x10000] __attribute__((aligned(8)));
    static u32 sBlocks[4]; // what each picture is made of
    static u16 sRegs[4][3];
    const u8 *vram = (const u8 *)VRAM;
    u32 changed = 0;
    int bg, y, k;
    for (k = 0; k < 32; k++)
        if (memcmp(&sVramWas[k * 0x800], &vram[k * 0x800], 0x800) != 0) {
            memcpy(&sVramWas[k * 0x800], &vram[k * 0x800], 0x800);
            changed |= 1u << k;
        }
    for (bg = 0; bg < 4; bg++) {
        const u16 cnt = IO16(0x08 + bg * 2), x0 = IO16(0x10 + bg * 4) & 0x1FF, y0 = IO16(0x12 + bg * 4) & 0x1FF;
        const int was = sPicReady[bg];
        sPicReady[bg] = (IO16(0x00) >> (8 + bg)) & 1;
        if (!sPicReady[bg] || (was && cnt == sRegs[bg][0] && x0 == sRegs[bg][1] && y0 == sRegs[bg][2] && !(sBlocks[bg] & changed)))
            continue;
        sRegs[bg][0] = cnt, sRegs[bg][1] = x0, sRegs[bg][2] = y0;
        sPicSerial[bg]++;
        sBlocks[bg] = 0;
        for (y = 0; y < 160; y++)
            sBlocks[bg] |= BgRun((unsigned)bg, x0, y + y0, 240, sPic[bg][y]);
    }
}

// The first and the last pixel that isn't clear in each row of BG0 and BG1, left of `right` (first: -1 if there is none)
static s16 sRowFirst[2][160], sRowLast[2][160];
static void FindRowEnds(int l, int right)
{
    static u32 sSerial[2];
    static int sRight[2];
    int x, y;
    if (sSerial[l] == sPicSerial[l] && sRight[l] == right)
        return;
    sSerial[l] = sPicSerial[l];
    sRight[l] = right;
    for (y = 0; y < 160; y++) {
        const u8 *row = sPic[l][y];
        for (x = 0; x < right && !row[x]; x++)
            ;
        if (x == right) {
            sRowFirst[l][y] = sRowLast[l][y] = -1;
            continue;
        }
        sRowFirst[l][y] = (s16)x;
        for (x = right - 1; !row[x]; x--)
            ;
        sRowLast[l][y] = (s16)x;
    }
}

// palette index of a background pixel at a point of the garden's own 240x160 picture, -1 if clear
static int BgPixel(unsigned bg, int lx, int ly)
{
    if (sPicReady[bg] && (unsigned)lx < 240 && (unsigned)ly < 160)
        return sPic[bg][ly][lx] ? sPic[bg][ly][lx] : -1;
    return BgSample(bg, lx + (IO16(0x10 + bg * 4) & 0x1FF), ly + (IO16(0x12 + bg * 4) & 0x1FF));
}

// palette index at a point of a background's whole map, -1 if clear
static int BgSample(unsigned bg, int px, int py)
{
    const u8 *vram = (const u8 *)VRAM;
    u16 cnt = IO16(0x08 + bg * 2);
    int size = cnt >> 14, w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256;
    int tx, ty, fx, fy;
    u32 blk;
    px &= w - 1;
    py &= h - 1;
    tx = px >> 3;
    ty = py >> 3;
    fx = px & 7;
    fy = py & 7;
    blk = (tx >> 5) + (ty >> 5) * (w == 512 ? 2 : 1);
    u32 mo = ((cnt >> 8) & 31) * 0x800 + blk * 0x800 + ((ty & 31) * 32 + (tx & 31)) * 2;
    u16 e;
    u32 to;

    if (mo + 1 >= 0x10000)
        return -1;
    e = *(const u16 *)&vram[mo];
    if (e & 0x400)
        fx = 7 - fx;
    if (e & 0x800)
        fy = 7 - fy;
    if (cnt & 0x80) {
        to = ((cnt >> 2) & 3) * 0x4000 + (e & 0x3FF) * 64 + fy * 8 + fx;
        if (to >= 0x10000)
            return -1;
        return vram[to] ? vram[to] : -1;
    }
    to = ((cnt >> 2) & 3) * 0x4000 + (e & 0x3FF) * 32 + fy * 4 + (fx >> 1);
    if (to >= 0x10000)
        return -1;
    {
        int v = (fx & 1) ? vram[to] >> 4 : vram[to] & 15;
        return v ? (e >> 12) * 16 + v : -1;
    }
}

// The part of the garden's field that the GBA doesn't show (right of its picture and under it), without the added scenery.
// Made again only when the field or its colours change.
static u8 sGrown[DISPLAY_HEIGHT][PANEL_SX];

static void BuildGrown(void)
{
    static u8 moved[MAX_DECOR]; // the clumps whose copy moves
    int count = 0, x, y, k;
    for (k = 1; k <= sDecorCount; k++)
        if (sDecorShift[k])
            moved[count++] = (u8)k;
    for (y = 0; y < DISPLAY_HEIGHT; y++)
        for (x = y < 160 ? FIELD_W : 0; x < PANEL_SX; x++) {
            int fy = Reflect(y, 160), v;
            if (x < FIELD_W) { // below the original field: the pond carries on down
                v = sField[fy][x];
            } else {
                int fx = Reflect(x, FIELD_W), c = sDecor[fy][fx];
                v = -1;
                if (y < 160 && x < FIELD_W + sDirtW[y]) {
                    int d = x - FIELD_W, src = sDirtL[y] + sDirtW[y] - 1 - d;
                    if (y + 1 < 160 && x >= FIELD_W + sDirtW[y + 1] && sKind[y][src] == KIND_DIRT)
                        v = sDirtEdge; // the bottom of the corner
                    else if (src >= 0 && sKind[y][src] == KIND_DIRT)
                        v = sField[y][src];
                }
                if (v < 0 && c && !sDecorShift[c]) // the clumps that stay put
                    v = sField[fy][fx];
                for (k = 0; v < 0 && k < count; k++) {
                    int sx = x - sDecorShift[moved[k]];
                    if (sx < FIELD_W)
                        continue;
                    fx = Reflect(sx, FIELD_W);
                    if (sDecor[fy][fx] == moved[k])
                        v = sField[fy][fx];
                }
                if (v < 0)
                    v = sGrass0;
            }
            if (v == sGrass0 || v == sGrass1)
                v = sField[GRASS_Y + ((y - GRASS_Y) & 15)][GRASS_X + ((x - GRASS_X) & 15)];
            sGrown[y][x] = (u8)v;
        }
}

// One line of a background while it is put together: only x0..x1-1 is wanted
typedef struct {
    u8 *out; // for x0
    int x0, x1;
} Line;

// src[0] goes to x, up to x + n - 1
static void Put(const Line *l, int x, int n, const u8 *src)
{
    int a = x > l->x0 ? x : l->x0, b = x + n < l->x1 ? x + n : l->x1;
    if (a < b)
        memcpy(l->out + (a - l->x0), src + (a - x), (size_t)(b - a));
}

// the same, but only its pixels that aren't clear
static void PutOver(const Line *l, int x, int n, const u8 *src)
{
    int a = x > l->x0 ? x : l->x0, b = x + n < l->x1 ? x + n : l->x1;
    for (; a < b; a++)
        if (src[a - x])
            l->out[a - l->x0] = src[a - x];
}

// a part of a picture's row, from sx0 to sx1, moved right by shift
static void PutPart(const Line *l, const u8 *row, int sx0, int sx1, int shift)
{
    if (sx0 <= sx1)
        Put(l, sx0 + shift, sx1 - sx0 + 1, row + sx0);
}

static void GardenLine(unsigned layer, int y, const Line *l)
{
    int ly = y - PANEL_DY, k;
    const u8 *row;
    if (layer == 3) { // field
        Put(l, 0, PANEL_SX, sGrown[y]);
        if (y < 160)
            Put(l, 0, FIELD_W, sPic[3][y]);
        if (sGardenOn && y >= GARDEN_ADD_Y && y < GARDEN_ADD_Y + GARDEN_ADD_H) {
            const u8 *flowers = sFlowerLayer[y - GARDEN_ADD_Y], *add = sGardenAddPix[y - GARDEN_ADD_Y];
            int a = l->x0 > GARDEN_ADD_X ? l->x0 : GARDEN_ADD_X;
            int b = l->x1 < GARDEN_ADD_X + GARDEN_ADD_W ? l->x1 : GARDEN_ADD_X + GARDEN_ADD_W;
            for (; a < b; a++) {
                int c = flowers[a - GARDEN_ADD_X];
                if (!c)
                    c = add[a - GARDEN_ADD_X];
                if (c)
                    l->out[a - l->x0] = sGardenSlot[c - 1];
            }
        }
        return;
    }
    if (layer == 2) { // status panel, extended with its own blank rows
        if (ly < 0 || ly >= 160)
            ly = ((ly % 4) + 4) % 4;
        Put(l, PANEL_SX, PANEL_W, sPic[2][ly] + PANEL_LX);
        return;
    }
    // boxes over the field stay where they are, text on the panel moves with it
    if (y < 160 && sRowOnField[layer][y]) {
        row = sPic[layer][y];
        if (sBubShift && y >= sBubY0 && y <= sBubY1)
            PutPart(l, row, sBubX0, sBubX1, sBubShift);
        else if (sBoxShift && y >= sBoxY0 && y <= sBoxY1)
            PutPart(l, row, sBoxX0, sBoxX1, sBoxShift);
        else
            Put(l, 0, 240, row);
    }
    k = ly >= 0 && ly < 160 && !sRowOnField[layer][ly];
    if (k)
        PutOver(l, PANEL_SX, PANEL_W, sPic[layer][ly] + PANEL_LX);
}

// the ring game's tall picture
static void TallLine(int y, const Line *full)
{
    static const int border = 12; // the bush the GBA screen cut off at the picture's edge, completed
    const int ox = MG_FIELD_OX, sx = IO16(0x1C) & 0x1FF, row = y - TCG_OY + (IO16(0x1E) & 0x1FF);
    const int mrow = row < 0 ? -1 - row : row; // above the picture: its top, mirrored (night sky)
    Line part = *full;
    const Line *l = &part;
    u8 pic[256];
    int col, c, i;

    if (part.x1 > MG_PANEL_SX)
        part.x1 = MG_PANEL_SX;
    if (row >= sTallH) { // below the picture: grass
        u8 grass[16];
        BgRun(3, RING_GRASS_X, RING_GRASS_Y + ((row - RING_GRASS_Y) & 15), 16, grass);
        for (i = l->x0; i < l->x1; i++)
            l->out[i - l->x0] = grass[(i - ox - RING_GRASS_X) & 15];
    } else {
        int sky = sStarsReady && sSkyRow[mrow]; // continued by plain sky with stars instead of mirroring it
        int from = sky && row < 0 ? sPanelLX : 0; // the first column that comes from the picture itself
        BgRun(3, sx, mrow, sPanelLX, pic);
        PutPart(l, pic, from, sPanelLX - 1, ox);
        if (sky) {
            const int first = l->x0 - ox, last = (l->x1 - ox < from ? l->x1 - ox : from) - 1;
            const int cy = row >= 0 ? row / STAR_CELLH : -1 - (-1 - row) / STAR_CELLH;
            int cx;
            if (first <= last)
                memset(l->out, sSkyColor[mrow], (size_t)(last - first + 1));
            for (cx = first >= 0 ? first / STAR_CELLW : -1 - (-1 - first) / STAR_CELLW; sStarCount && cx * STAR_CELLW <= last; cx++) {
                u32 h = (u32)(cx * 73856093) ^ (u32)(cy * 19349663);
                int st, x, sy;
                h ^= h >> 13;
                h *= 0x5BD1E995u;
                if (h % 10 >= 6)
                    continue;
                st = (h >> 4) % sStarCount;
                x = cx * STAR_CELLW + 2 + (int)((h >> 8) % (STAR_CELLW - STAR_SZ - 4));
                sy = row - cy * STAR_CELLH - 2 - (int)((h >> 16) % (STAR_CELLH - STAR_SZ - 4));
                if (sy < 0 || sy >= sStarH[st])
                    continue;
                for (i = 0; i < sStarW[st]; i++)
                    if (x + i >= first && x + i <= last && sStarPix[st][sy][i])
                        l->out[x + i - first] = sStarPix[st][sy][i];
            }
        } else {
            for (i = l->x0; i < l->x1 && i < ox; i++) {
                col = i - ox;
                l->out[i - l->x0] = pic[col >= -border ? -1 - col : RING_STRIP_X + Reflect(-border - 1 - col, RING_STRIP_W)];
            }
        }
    }
    if (!sHouseOn)
        return;
    for (c = sCloudCount * 2 - 1; c >= 0; c--) { // the first ones are in front
        int cy = y - sCloudY[c >> 1] - (c & 1 ? CLOUD_DY : 0), left = c & 1 ? sCloudX[c >> 1] : sCloudOX[c >> 1];
        if (cy < 0 || cy >= 32)
            continue;
        for (i = 0; i < 32; i++) {
            int cx = c & 1 ? 31 - i : i, x = left + i, v;
            if (x < l->x0 || x >= l->x1)
                continue;
            v = ((const u8 *)VRAM)[0x10000 + (CLOUD_TILE + (cy >> 3) * 4 + (cx >> 3)) * 32 + (cy & 7) * 4 + ((cx & 7) >> 1)];
            v = (cx & 1) ? v >> 4 : v & 15;
            if (v)
                l->out[x - l->x0] = sHouseSlot[HOUSE_COLORS + v - 1];
        }
    }
    {
        int hy = row - (sTallH - HOUSE_H), hx0 = ox - sx - HOUSE_W - 3; // where its left edge is on the screen
        if (hy < 0 || hy >= HOUSE_H)
            return;
        for (i = 0; i < HOUSE_W; i++) {
            int x = hx0 + i, v = sHousePix[hy][i];
            if (hy >= VANILLA_Y && hy < VANILLA_Y + VANILLA_H && i >= VANILLA_X && i < VANILLA_X + VANILLA_W
                && sVanillaPix[sVanillaFrame][hy - VANILLA_Y][i - VANILLA_X])
                v = sVanillaPix[sVanillaFrame][hy - VANILLA_Y][i - VANILLA_X];
            if (v && x >= l->x0 && x < l->x1)
                l->out[x - l->x0] = sHouseSlot[v - 1];
        }
    }
}

// the memory game's grid of cells, which goes on past the GBA's screen
static void CellLine(int y, const Line *l)
{
    const int ox = MG_FIELD_OX, ly = y - TCG_OY, right = l->x1 < MG_PANEL_SX ? l->x1 : MG_PANEL_SX;
    const u8 *cell = sPic[3][((ly % 32) + 32) % 32];
    const int inside = ly >= 0 && ly < 160;
    int x, k;
    u8 ring[32];

    for (x = 0; x < 32; x++) {
        ring[x] = cell[x];
        for (k = 0; cell[x] && k < 3; k++)
            if ((((const u16 *)PLTT)[cell[x]] & 0x7FFF) == sCellBlue[k]) {
                ring[x] = sCellSlot[k];
                break;
            }
    }
    for (x = l->x0; x < right; x++)
        l->out[x - l->x0] = cell[(x - ox) & 31];
    if (inside)
        PutPart(l, sPic[3][ly], 0, sPanelLX - 1, ox);
    if (sCellOn && ly >= -CELL_SZ && ly < (FIELD_ROWS + 1) * CELL_SZ) {
        // the ring around the field: beside it on its own rows, above and below it on its own columns
        for (x = l->x0; x < right; x++) {
            int lx = x - ox;
            if (lx >= -CELL_SZ && lx < (FIELD_COLS + 1) * CELL_SZ && (lx < 0 || lx >= FIELD_COLS * CELL_SZ) == inside)
                l->out[x - l->x0] = ring[lx & 31];
        }
    }
}

static void PanelLine(unsigned layer, int y, const Line *l)
{
    const int ly = y - TCG_OY, ox = MG_FIELD_OX, panel = MG_PANEL_SX;
    if (layer == 3) {
        if (sTallBg3)
            TallLine(y, l);
        else
            CellLine(y, l);
        return;
    }
    if (ly >= 0 && ly < 160) {
        const u8 *row = sPic[layer][ly];
        if (sBoxShift && layer < 2 && ly >= sBoxY0 && ly <= sBoxY1) {
            if (sRowOnField[layer][ly])
                PutPart(l, row, sBoxX0, sBoxX1, ox + sBoxShift);
        } else {
            PutPart(l, row, 0, (sRowOnField[layer][ly] ? 240 : sPanelLX) - 1, ox);
        }
        if (layer != 2 && !sRowOnField[layer][ly]) // text written on the panel
            PutOver(l, panel, MG_PANEL_W, row + sPanelLX);
    }
    if (layer == 2) {
        int py = ly;
        if (py < 0 || py >= 160)
            py = sBandY0 + (((py - sBandY0) % 16) + 16) % 16;
        Put(l, panel, MG_PANEL_W, sPic[2][py] + sPanelLX);
    }
}

static void PlainLine(unsigned layer, int y, const Line *l)
{
    const int ly = y - TCG_OY;
    int x;
    if ((int)layer == sBottomBg) {
        const u8 *row = sPic[layer][Reflect(ly, 160)];
        const u8 *patch = sPatchP ? sPatch[((ly % sPatchP) + sPatchP) % sPatchP] : NULL;
        for (x = l->x0; x < l->x1; x++) {
            int lx = x - TCG_OX;
            if (patch != NULL)
                l->out[x - l->x0] = patch[lx & (sPatchP - 1)]; // 8, 16 or 32
            else
                l->out[x - l->x0] = row[Reflect(lx, 240)];
            if (lx == -1 && ly >= 0 && ly < 160)
                x += 240; // the picture itself, below
        }
    }
    if (ly >= 0 && ly < 160)
        Put(l, TCG_OX, 240, sPic[layer][ly]);
}

// A line of a background (palette indexes, 0: clear) from x0 to x1 - 1. The Vita's painting threads call it at the same
// time: it must not change anything.
static void TcgBgLine(unsigned layer, int y, int x0, int x1, u8 *out)
{
    const Line l = { out, x0, x1 };
    memset(out, 0, (size_t)(x1 - x0));
    if (!sPicReady[layer])
        return;
    if (sGardenLayout)
        GardenLine(layer, y, &l);
    else if (sPanelLayout)
        PanelLine(layer, y, &l);
    else
        PlainLine(layer, y, &l);
}

static int FindFreeSlots(u8 *slot, int count, int rows, int skipLoaded)
{
    static u8 used[256];
    int x, y, b, n = 0;
    memset(used, 0, sizeof(used));
    for (y = 0; y < rows; y++) {
        u8 row[256];
        BgRun(3, 0, y, 256, row);
        for (x = 0; x < 256; x++)
            used[row[x]] = 1;
    }
    used[0] = 1;
    for (b = 0; b < 3; b++) { // 16-colour backgrounds: every palette bank their maps name
        const u8 *vram = (const u8 *)VRAM;
        u16 cnt = IO16(0x08 + b * 2);
        u32 base = ((cnt >> 8) & 31) * 0x800, size = 0x800u << ((cnt >> 14) == 3 ? 2 : (cnt >> 14) ? 1 : 0);
        if (!((IO16(0x00) >> (8 + b)) & 1))
            continue;
        if (cnt & 0x80)
            return 0;
        for (x = 0; x < (int)size && base + x + 1 < 0x10000; x += 2)
            memset(&used[(*(const u16 *)&vram[base + x] >> 12) * 16], 1, 16);
    }
    for (x = 255; x > 0 && n < count; x--)
        if (!used[x] && !sHouseTaken[x] && !(skipLoaded && sGamePal[x]))
            slot[n++] = (u8)x;
    return n == count;
}

static void FindSkyAndStars(void)
{
    static u8 seen[512][256];
    int x, y, n, sx = IO16(0x1C) & 0x1FF;
    if (sTallH > 512)
        return;
    for (y = 0; y < sTallH; y++) { // the row's main colour, and whether it is plain sky (three fifths of it)
        int count[256] = { 0 }, best = 0;
        for (x = 0; x < sPanelLX; x++) {
            int v = BgSample(3, x + sx, y);
            count[v < 0 ? 0 : v]++;
        }
        for (n = 1; n < 256; n++)
            if (count[n] > count[best])
                best = n;
        sSkyColor[y] = (u8)best;
        sSkyRow[y] = best && count[best] * 5 >= sPanelLX * 3;
    }
    memset(seen, 0, sizeof(seen));
    sStarCount = 0;
    for (y = 0; y < sTallH && sStarCount < STAR_MAX; y++)
        for (x = 0; x < sPanelLX && sStarCount < STAR_MAX; x++) {
            static s16 stack[STAR_SZ * STAR_SZ * 4][2];
            int sp = 0, x0 = x, x1 = x, y0 = y, y1 = y, ok = 1, i, j, v = BgSample(3, x + sx, y);
            if (!sSkyRow[y] || seen[y][x] || v < 0 || v == sSkyColor[y])
                continue;
            stack[sp][0] = (s16)x, stack[sp++][1] = (s16)y; // the star: everything off the sky colour touching it
            seen[y][x] = 1;
            while (sp > 0) {
                int px = stack[--sp][0], py = stack[sp][1], dx, dy;
                if (px < x0) x0 = px;
                if (px > x1) x1 = px;
                if (py < y0) y0 = py;
                if (py > y1) y1 = py;
                for (dy = -1; dy <= 1; dy++)
                    for (dx = -1; dx <= 1; dx++) {
                        int qx = px + dx, qy = py + dy, qv;
                        if (qx < 0 || qx >= sPanelLX || qy < 0 || qy >= sTallH || seen[qy][qx])
                            continue;
                        qv = BgSample(3, qx + sx, qy);
                        if (qv < 0 || qv == sSkyColor[qy])
                            continue;
                        if (!sSkyRow[qy] || sp >= (int)(sizeof(stack) / sizeof(stack[0]))) {
                            ok = 0;
                            continue;
                        }
                        seen[qy][qx] = 1;
                        stack[sp][0] = (s16)qx, stack[sp++][1] = (s16)qy;
                    }
            }
            if (!ok || x1 - x0 >= STAR_SZ || y1 - y0 >= STAR_SZ || x1 - x0 < 2 || y1 - y0 < 2 || x0 == 0 || x1 == sPanelLX - 1)
                continue;
            sStarW[sStarCount] = (u8)(x1 - x0 + 1);
            sStarH[sStarCount] = (u8)(y1 - y0 + 1);
            for (j = 0; j < STAR_SZ; j++)
                for (i = 0; i < STAR_SZ; i++) {
                    int qv = (j <= y1 - y0 && i <= x1 - x0) ? BgSample(3, x0 + i + sx, y0 + j) : -1;
                    sStarPix[sStarCount][j][i] = (qv > 0 && qv != sSkyColor[y0 + j]) ? (u8)qv : 0;
                }
            sStarCount++;
        }
    sStarsReady = 1;
}

static void HouseFindSlots(void)
{
    sHouseOn = FindFreeSlots(sHouseSlot, HOUSE_COLORS + 15, sTallH, 0);
}

static void GardenPlaceFlower(int f, int pose, u8 draw)
{
    int i;
    for (i = sFlowers[f][3 + pose]; i < sFlowers[f][4 + pose]; i++) {
        int x = sFlowers[f][0] + sFlowerPix[i][0] - GARDEN_ADD_X, y = sFlowers[f][1] + sFlowerPix[i][1] - GARDEN_ADD_Y;
        if (x >= 0 && x < GARDEN_ADD_W && y >= 0 && y < GARDEN_ADD_H)
            sFlowerLayer[y][x] = draw ? (u8)sFlowerPix[i][2] : 0;
    }
}

static void GardenUpdate(void)
{
    static const u8 sSway[4] = { 0, 1, 0, 2 }; // upright, left, upright, right
    const u16 *pal = (const u16 *)PLTT;
    int k, f, step;
    for (k = 0; sGardenOn && k < GARDEN_ADD_COLORS; k++)
        if (pal[sGardenSlot[k]] != sGardenAddPal[k] && sGardenOn == 1) {
            sHouseTaken[sGardenSlot[k]] = 1;
            sGardenOn = 0;
        }
    if (!sGardenOn) {
        if (FindFreeSlots(sGardenSlot, GARDEN_ADD_COLORS, 256, 1))
            sGardenOn = 1;
        else {
            for (k = 0; k < GARDEN_ADD_COLORS; k++) { // the nearest colour already there
                int r = sGardenAddPal[k] & 31, g = (sGardenAddPal[k] >> 5) & 31, b = (sGardenAddPal[k] >> 10) & 31, i, best = 1, bd = 1 << 30;
                for (i = 1; i < 256; i++) {
                    int dr = (pal[i] & 31) - r, dg = ((pal[i] >> 5) & 31) - g, db = ((pal[i] >> 10) & 31) - b, d = dr * dr + dg * dg + db * db;
                    if (d < bd) {
                        bd = d;
                        best = i;
                    }
                }
                sGardenSlot[k] = (u8)best;
            }
            sGardenOn = 2;
        }
        memset(sFlowerPose, 0xFF, sizeof(sFlowerPose));
        memset(sFlowerLayer, 0, sizeof(sFlowerLayer));
    }
    if (sGardenOn == 1)
        for (k = 0; k < GARDEN_ADD_COLORS; k++)
            ((u16 *)PLTT)[sGardenSlot[k]] = sGardenAddPal[k];
    step = ++sFlowerTick / 15;
    for (f = 0; f < GARDEN_FLOWERS; f++) {
        int pose = sSway[(step - sFlowers[f][2]) & 3];
        if (pose == sFlowerPose[f])
            continue;
        if (sFlowerPose[f] != 0xFF)
            GardenPlaceFlower(f, sFlowerPose[f], 0);
        GardenPlaceFlower(f, pose, 1);
        sFlowerPose[f] = (u8)pose;
    }
}

// near[y][x]: whether there is something of `what` in the square that reaches `reach` pixels from x, y to every side
static void NearBy(u8 (*what)[FIELD_W], int reach, u8 (*near)[FIELD_W])
{
    static u8 sRow[160][FIELD_W];
    int x, y, last;
    for (y = 0; y < 160; y++) { // sideways first, then up and down on the result
        for (last = -1000, x = 0; x < FIELD_W + reach; x++) {
            if (x < FIELD_W && what[y][x])
                last = x;
            if (x >= reach)
                sRow[y][x - reach] = last >= x - 2 * reach;
        }
    }
    for (x = 0; x < FIELD_W; x++)
        for (last = -1000, y = 0; y < 160 + reach; y++) {
            if (y < 160 && sRow[y][x])
                last = y;
            if (y >= reach)
                near[y - reach][x] = last >= y - 2 * reach;
        }
}

// Finds out what every pixel of the garden's field is, and makes the part the GBA doesn't show from that. It is a lot of
// work, so it is only done when the field or the look of its colours is not the same as the last time.
static void StudyField(void)
{
    enum { WATER = 1, BUSH = 2, DIRT = 4 }; // what a colour can be; only this and the pixels decide the result
    static u8 sWater[160][FIELD_W], sNear[160][FIELD_W];
    static u8 sLook[256], sUsed[256];
    static u32 sSerial;
    const u16 *pal = (const u16 *)PLTT;
    u8 look[256];
    int x, y, k, same = 1;

    if (sSerial != sPicSerial[3] || !sPicReady[3]) {
        for (y = 0; y < 160; y++)
            if (memcmp(sField[y], sPic[3][y], FIELD_W) != 0) {
                memcpy(sField[y], sPic[3][y], FIELD_W);
                same = 0;
            }
        if (sSerial == 0)
            same = 0;
        sSerial = sPicSerial[3];
        if (!same) {
            memset(sUsed, 0, sizeof(sUsed));
            for (y = 0; y < 160; y++)
                for (x = 0; x < FIELD_W; x++)
                    sUsed[sField[y][x]] = 1;
        }
    }
    for (k = 0; k < 256; k++) {
        int r = pal[k] & 31, g = (pal[k] >> 5) & 31, b = (pal[k] >> 10) & 31;
        look[k] = !sUsed[k] ? 0
                            : ((k && b > g && b > r && b >= 12) ? WATER : 0) // blue
                | ((g > r * 2 && b >= 8) ? BUSH : 0) // bushes and trees: the bluish greens
                | ((r >= 12 && b < 8 && g >= 10) ? DIRT : 0);
    }
    if (same && memcmp(look, sLook, sizeof(look)) == 0)
        return;
    memcpy(sLook, look, sizeof(look));

    for (y = 0; y < 160; y++)
        for (x = 0; x < FIELD_W; x++) {
            sWater[y][x] = look[sField[y][x]] & WATER;
        }
        sGrass0 = sField[GRASS_Y][GRASS_X];
        sGrass1 = sField[GRASS_Y][GRASS_X + 8];
        // the pond: water and its rim (everything near the water except the bushes, which are green)
        NearBy(sWater, 9, sNear);
        for (y = 0; y < 160; y++)
            for (x = 0; x < FIELD_W; x++) {
                // the rim's grass-coloured edge pixels go with the pond
                sPond[y][x] = sWater[y][x] || (sNear[y][x] && !(look[sField[y][x]] & BUSH));
            }
        for (y = 0; y < 160; y++)
            for (x = 0; x < FIELD_W; x++) {
                int v = sField[y][x];
                if (v == sGrass0 || v == sGrass1 || v == 0)
                    sKind[y][x] = KIND_GRASS;
                else if (sPond[y][x])
                    sKind[y][x] = KIND_POND;
                else if (look[v] & BUSH)
                    sKind[y][x] = KIND_DECOR;
                else if (look[v] & DIRT)
                    sKind[y][x] = KIND_DIRT;
                else
                    sKind[y][x] = KIND_DECOR;
            }
        // the patch's border (dark and grass-coloured shades next to the dirt) belongs to the dirt
        {
            static u8 sCore[160][FIELD_W];
            int counts[256];
            memset(counts, 0, sizeof(counts));
            for (y = 0; y < 160; y++)
                for (x = 0; x < FIELD_W; x++)
                    sCore[y][x] = sKind[y][x] == KIND_DIRT;
            NearBy(sCore, 3, sNear);
            for (y = 0; y < 160; y++)
                for (x = 0; x < FIELD_W; x++) {
                    int v = sField[y][x];
                    if (sCore[y][x] || sKind[y][x] == KIND_POND || v == sGrass0 || v == sGrass1 || (look[v] & BUSH))
                        continue;
                    if (sNear[y][x]) {
                        sKind[y][x] = KIND_DIRT;
                        counts[v]++;
                    }
                }
            sDirtEdge = 0;
            for (x = 1; x < 256; x++)
                if (counts[x] > counts[sDirtEdge])
                    sDirtEdge = (u8)x;
        }
        {
            int last = -1;
            for (y = 0; y < 160; y++) {
                sDirtW[y] = 0;
                sDirtL[y] = 0;
                if (sKind[y][FIELD_W - 1] == KIND_DIRT || sKind[y][FIELD_W - 2] == KIND_DIRT) {
                    for (x = 80; x < FIELD_W && sKind[y][x] != KIND_DIRT; x++)
                        ;
                    sDirtL[y] = (s16)x;
                    sDirtW[y] = DIRT_W;
                    last = y;
                }
            }
            // round the bottom corner over its last rows
            for (y = 0; y < 10 && last - y >= 0; y++) {
                static const u8 sRound[10] = { 6, 11, 14, 17, 19, 21, 22, 23, 24, 24 };
                if (sDirtW[last - y] > sRound[y])
                    sDirtW[last - y] = sRound[y];
            }
        }
        // bush and tree clumps (8-connected), each with the centre that decides where its copy goes
        {
            static s16 sStack[160 * FIELD_W][2];
            int minx[MAX_DECOR + 1], maxx[MAX_DECOR + 1], miny[MAX_DECOR + 1], maxy[MAX_DECOR + 1];
            memset(sDecor, 0, sizeof(sDecor));
            sDecorCount = 0;
            for (y = 0; y < 160; y++)
                for (x = 0; x < FIELD_W; x++) {
                    int sp = 0, id;
                    if (sKind[y][x] != KIND_DECOR || sDecor[y][x] || sDecorCount >= MAX_DECOR)
                        continue;
                    id = ++sDecorCount;
                    minx[id] = maxx[id] = x;
                    miny[id] = maxy[id] = y;
                    sDecor[y][x] = (u8)id;
                    sStack[sp][0] = (s16)x;
                    sStack[sp++][1] = (s16)y;
                    while (sp) {
                        int cx = sStack[--sp][0], cy = sStack[sp][1], dx, dy;
                        for (dy = -1; dy <= 1; dy++)
                            for (dx = -1; dx <= 1; dx++) {
                                int nx = cx + dx, ny = cy + dy;
                                if (nx < 0 || ny < 0 || nx >= FIELD_W || ny >= 160 || sDecor[ny][nx] || sKind[ny][nx] != KIND_DECOR)
                                    continue;
                                sDecor[ny][nx] = (u8)id;
                                if (nx < minx[id]) minx[id] = nx;
                                if (nx > maxx[id]) maxx[id] = nx;
                                if (ny < miny[id]) miny[id] = ny;
                                if (ny > maxy[id]) maxy[id] = ny;
                                sStack[sp][0] = (s16)nx;
                                sStack[sp++][1] = (s16)ny;
                            }
                    }
                }
            for (x = 1; x <= sDecorCount; x++) {
                int cx = (minx[x] + maxx[x]) / 2, cy = (miny[x] + maxy[x]) / 2;
                // the bushes beside the pond: their copy would sit right next to the seam, so it goes
                // further out into the new grass
                sDecorShift[x] = (cx >= 88 && cx < 144 && cy >= 112) ? 56 : 0;
            }
        }
    BuildGrown();
}

static void ChooseLayout(void)
{
    int k, best = -1, bestPrio = -1;
    u16 disp = IO16(0x00);
    DecodePictures();
    // the garden screen: field on BG3 (256 colours), panel on BG2 scrolled to the right side
    sGardenLayout = (disp & 0x0C00) == 0x0C00 && (IO16(0x0E) & 0x80) && IO16(0x18) == (u16)(-171);
    for (k = 0; k < 4; k++) {
        int prio = IO16(0x08 + k * 2) & 3;
        if ((disp >> (8 + k)) & 1)
            if (prio > bestPrio || (prio == bestPrio && k > best)) {
                best = k;
                bestPrio = prio;
            }
    }
    sBottomBg = best;
    sPanelLayout = 0;
    sTallBg3 = 0;
    sBoxShift = 0;
    if (!sGardenLayout && (disp & 0x0C00) == 0x0C00) {
        // a panel on BG2 at the right, nothing of BG2 in the middle
        int x, y, lx = -1;
        for (x = 160; x < 236 && lx < 0; x += 8)
            if (BgPixel(2, x + 4, 60) > 0 && BgPixel(2, x + 4, 100) > 0)
                lx = x;
        if (lx > 0 && BgPixel(2, 96, 60) < 0 && BgPixel(2, 96, 100) < 0) {
            int r;
            sPanelLayout = 1;
            sPanelLX = lx;
            // a 16-row checker strip in the panel, for its extra height
            sBandY0 = 0;
            for (r = 0; r <= 144; r += 8) {
                int ok = 1, yy;
                for (yy = r; yy < r + 16 && ok; yy++) {
                    int a = BgPixel(2, lx + 8, yy), b = BgPixel(2, lx + 16, yy);
                    if (a <= 0 || b <= 0 || a == b || BgPixel(2, lx + 24, yy) != a)
                        ok = 0;
                }
                if (ok) {
                    sBandY0 = r;
                    break;
                }
            }
            sTallBg3 = (IO16(0x0E) >> 14) == 2; // a 256x512 picture, scrolled up and down
            if (sTallBg3) {
                sTallH = RING_PIC_H;
                for (k = 0; sHouseOn && k < HOUSE_COLORS + 15; k++)
                    if (((u16 *)PLTT)[sHouseSlot[k]] != (k < HOUSE_COLORS ? sHousePal[k] : sCloudPal[k - HOUSE_COLORS])) {
                        sHouseTaken[sHouseSlot[k]] = 1;
                        sHouseOn = 0;
                    }
                if (!sHouseOn)
                    HouseFindSlots();
                if (++sTallFrames == 2 || sTallFrames == 30) // once the picture is in, and again to be sure
                    FindSkyAndStars();
                k = ++sVanillaTick % 200; // a blink every few seconds
                sVanillaFrame = (k >= 189 && k < 195) ? 2 : (k >= 186 && k < 198) ? 1 : 0;
                for (k = 0; k < 15; k++)
                    sCloudPal[k] = ((const u16 *)PLTT)[0x100 + CLOUD_PAL * 16 + 1 + k];
                if (sHouseOn)
                    for (k = 0; k < HOUSE_COLORS + 15; k++)
                        ((u16 *)PLTT)[sHouseSlot[k]] = k < HOUSE_COLORS ? sHousePal[k] : sCloudPal[k - HOUSE_COLORS];
            }
            memset(sRowOnField, 0, sizeof(sRowOnField));
            for (r = 0; r < 2; r++) {
                static u8 sRows[2][160]; // as they were found in the picture sSerial, left of sLX
                static u32 sSerial[2];
                static int sLX[2];
                if (!sPicReady[r])
                    continue;
                if (sSerial[r] != sPicSerial[r] || sLX[r] != lx) {
                    sSerial[r] = sPicSerial[r];
                    sLX[r] = lx;
                    for (y = 0; y < 160; y++) {
                        for (x = 0; x < lx && !sPic[r][y][x]; x += 2)
                            ;
                        sRows[r][y] = x < lx;
                    }
                }
                memcpy(sRowOnField[r], sRows[r], sizeof(sRows[r]));
            }
            FindCenteredBox(lx, MG_PANEL_SX / 2 - MG_FIELD_OX);
        }
    }
    if (sGardenLayout || sPanelLayout) {
        sPatchStale = 1; // not used by these layouts
    } else if (best >= 0) {
        // find the repeating patch again when the bottom background changes (checked every half second)
        u32 key = IO16(0x08 + best * 2) ^ (IO32(0x10 + best * 4) << 3) ^ ((u32)best << 30) ^ ((sFrame / 30) << 20);
        if (key != sPatchKey || sPatchStale) {
            // the pattern the screen's border strips repeat (menus and text sit further in), by majority vote
            static const int sSizes[3] = { 8, 16, 32 };
            static u8 sVote[32][32][4], sVoteN[32][32][4];
            int si, bestRatio = 0;
            static u8 sBestPatch[32][32];
            sPatchKey = key;
            sPatchStale = 0;
            sPatchP = 0;
            for (si = 0; si < 3; si++) {
                int P = sSizes[si], xx, yy, u, v, agree = 0, total = 0;
                memset(sVoteN, 0, sizeof(sVoteN));
                for (yy = 0; yy < 160; yy++)
                    for (xx = 0; xx < 240; xx++) {
                        int c, k;
                        if (yy >= P && yy < 160 - P && xx >= P && xx < 240 - P)
                            continue; // only the border strips
                        c = BgPixel(best, xx, yy);
                        if (c < 0)
                            c = 0;
                        u = xx % P;
                        v = yy % P;
                        for (k = 0; k < 4; k++)
                            if (sVoteN[v][u][k] && sVote[v][u][k] == c) {
                                if (sVoteN[v][u][k] < 255)
                                    sVoteN[v][u][k]++;
                                break;
                            }
                        if (k == 4)
                            for (k = 0; k < 4; k++)
                                if (!sVoteN[v][u][k]) {
                                    sVote[v][u][k] = (u8)c;
                                    sVoteN[v][u][k] = 1;
                                    break;
                                }
                    }
                for (v = 0; v < P; v++)
                    for (u = 0; u < P; u++) {
                        int k, bestK = 0;
                        for (k = 1; k < 4; k++)
                            if (sVoteN[v][u][k] > sVoteN[v][u][bestK])
                                bestK = k;
                        sPatch[v][u] = sVote[v][u][bestK];
                        agree += sVoteN[v][u][bestK];
                        for (k = 0; k < 4; k++)
                            total += sVoteN[v][u][k];
                    }
                // the size the border agrees with best (menus can cover part of it), if it is a clear pattern
                if (total && agree * 100 / total > bestRatio && agree * 100 / total >= 65) {
                    bestRatio = agree * 100 / total;
                    sPatchP = P;
                    memcpy(sBestPatch, sPatch, sizeof(sPatch));
                }
            }
            if (sPatchP)
                memcpy(sPatch, sBestPatch, sizeof(sPatch));
        }
    }
    if (!sTallBg3)
        sHouseOn = sStarsReady = sTallFrames = 0;
    if (sGardenLayout)
        GardenUpdate();
    else
        sGardenOn = 0;
    if (sPanelLayout && !sTallBg3) {
        for (k = 0; sCellOn && k < 3; k++)
            if (((u16 *)PLTT)[sCellSlot[k]] != sCellMint[k]) {
                sHouseTaken[sCellSlot[k]] = 1;
                sCellOn = 0;
            }
        if (!sCellOn)
            sCellOn = FindFreeSlots(sCellSlot, 3, 256, 0);
        for (k = 0; sCellOn && k < 3; k++)
            ((u16 *)PLTT)[sCellSlot[k]] = sCellMint[k];
    } else
        sCellOn = 0;
    if (sGardenLayout) {
        int l, y;
        StudyField();
        for (l = 0; l < 2; l++) {
            if (sPicReady[l])
                FindRowEnds(l, PANEL_LX);
            for (y = 0; y < 160; y++)
                sRowOnField[l][y] = sPicReady[l] && sRowFirst[l][y] >= 0;
        }
        FindSpeechBubble();
        if (!sBubShift)
            FindCenteredBox(PANEL_LX, PANEL_SX / 2);
    }
}

// right: where the field ends in the GBA picture; centre: the middle of the wide play area, in the same terms
static void FindCenteredBox(int right, int centre)
{
    int x, y, l, n = 0, x0 = 999, x1 = -1, y0 = 999, y1 = -1;
    for (l = 0; l < 2; l++) {
        if (sPicReady[l])
            FindRowEnds(l, right);
        for (y = 0; y < 160; y++)
            if (sRowOnField[l][y]) {
                if (sRowFirst[l][y] < x0) x0 = sRowFirst[l][y];
                if (sRowLast[l][y] > x1) x1 = sRowLast[l][y];
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
                sBoxPrio = IO16(0x08 + l * 2) & 3;
            }
    }
    // the box may run on over the panel's place: follow its middle row to its right end
    y = (y0 + y1) / 2;
    while (x1 >= 0 && x1 < 239 && (BgPixel(0, x1 + 1, y) > 0 || BgPixel(1, x1 + 1, y) > 0))
        x1++;
    if (x1 < 0 || x1 - x0 < 80 || x1 - x0 > 200 || ABS(x0 + x1 + 1 - 240) > 16)
        return;
    for (x = x0; x <= x1; x++) // a box, not a speech bubble: its bottom row is as wide as the box
        for (l = 0; l < 2; l++)
            if (BgPixel(l, x, y1) > 0) {
                n++;
                break;
            }
    if (n * 2 < x1 - x0 + 1)
        return;
    sBoxShift = centre - (x0 + x1 + 1) / 2;
    sBoxX0 = x0, sBoxX1 = x1, sBoxY0 = y0, sBoxY1 = y1;
}

static void FindSpeechBubble(void)
{
    int x, y, l, x0 = 999, x1 = -1, y0 = 999, y1 = -1, n = 0, tx = 0, chao, t = (int)tcg_rd32(0x03001510);
    sBubShift = 0;
    if ((t >> 24) != 3)
        return;
    chao = (s16)tcg_rd16((u32)t + 0xA);
    for (l = 0; l < 2; l++)
        for (y = 0; y < 160; y++)
            if (sRowOnField[l][y]) {
                if (sRowFirst[l][y] < x0) x0 = sRowFirst[l][y];
                if (sRowLast[l][y] > x1) x1 = sRowLast[l][y];
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
    if (x1 < 0 || x1 - x0 > 200)
        return;
    for (x = x0; x <= x1; x++) // the tail: the few pixels of the bottom row, under a much wider box
        for (l = 0; l < 2; l++)
            if (BgPixel(l, x, y1) > 0) {
                n++;
                tx += x;
                break;
            }
    if (n == 0 || n * 4 > x1 - x0 + 1)
        return;
    tx /= n;
    if (chao <= tx + 8)
        return;
    sBubShift = chao - tx;
    if (sBubShift > PANEL_SX - 1 - x1)
        sBubShift = PANEL_SX - 1 - x1;
    sBubX0 = x0, sBubX1 = x1, sBubY0 = y0, sBubY1 = y1;
}

static int WideX(int x)
{
    if (sGardenLayout) // the garden works in screen coordinates (see WIDE_IMM in the recompiler)
        return x;
    if (sPanelLayout)
        return x + (x >= sPanelLX ? MG_PANEL_DX : MG_FIELD_OX);
    return x + TCG_OX;
}
static int WideY(int y) { return sGardenLayout ? y : y + TCG_OY; }
// a window's right or bottom edge at the GBA screen's edge goes to the wide screen's
static int WideWinX(int x) { return (sGardenLayout && x >= 240) ? DISPLAY_WIDTH : WideX(x); }
static int WideWinY(int y) { return (sGardenLayout && y >= 160) ? DISPLAY_HEIGHT : WideY(y); }
static int WideSpriteY(int x, int y) { (void)x; return WideY(y); }

#define CHAO_SHADOW_TILE 0x16C
static u8 sOamOrder[OAM_ENTRY_COUNT];

static void SyncToPort(void)
{
    int j, k;
    REG_DISPCNT = IO16(0x00);
    for (k = 0; k < 4; k++) {
        (&REG_BG0CNT)[k] = IO16(0x08 + k * 2);
        (&REG_BG0HOFS)[k * 2] = IO16(0x10 + k * 4);
        (&REG_BG0HOFS)[k * 2 + 1] = IO16(0x12 + k * 4);
    }
    REG_BG2PA = IO16(0x20);
    REG_BG2PB = IO16(0x22);
    REG_BG2PC = IO16(0x24);
    REG_BG2PD = IO16(0x26);
    REG_BG2X = IO32(0x28);
    REG_BG2Y = IO32(0x2C);
    REG_BG3PA = IO16(0x30);
    REG_BG3PB = IO16(0x32);
    REG_BG3PC = IO16(0x34);
    REG_BG3PD = IO16(0x36);
    REG_BG3X = IO32(0x38);
    REG_BG3Y = IO32(0x3C);
    ChooseLayout();
    REG_WIN0H = WIN_RANGE(WideX(IO16(0x40) >> 8), WideWinX(IO16(0x40) & 0xFF));
    REG_WIN1H = WIN_RANGE(WideX(IO16(0x42) >> 8), WideWinX(IO16(0x42) & 0xFF));
    REG_WIN0V = WIN_RANGE(WideY(IO16(0x44) >> 8), WideWinY(IO16(0x44) & 0xFF));
    REG_WIN1V = WIN_RANGE(WideY(IO16(0x46) >> 8), WideWinY(IO16(0x46) & 0xFF));
    REG_WININ = IO16(0x48);
    REG_WINOUT = IO16(0x4A);
    if (sCellOn && !(IO16(0x00) & 0xE000)) {
        // sprites show on the field (window 0) and away from it, but not on the ring around it (window 1)
        int fx = MG_FIELD_OX, fy = TCG_OY;
        REG_DISPCNT |= DISPCNT_WIN0_ON | DISPCNT_WIN1_ON;
        REG_WIN0H = WIN_RANGE(fx, fx + FIELD_COLS * CELL_SZ);
        REG_WIN0V = WIN_RANGE(fy, fy + FIELD_ROWS * CELL_SZ);
        REG_WIN1H = WIN_RANGE(fx - CELL_SZ, fx + (FIELD_COLS + 1) * CELL_SZ);
        REG_WIN1V = WIN_RANGE(fy - CELL_SZ, fy + (FIELD_ROWS + 1) * CELL_SZ);
        REG_WININ = 0x3F | (0x2F << 8);
        REG_WINOUT = 0x3F;
    }
    REG_MOSAIC = IO16(0x4C);
    REG_BLDCNT = IO16(0x50);
    REG_BLDALPHA = IO16(0x52);
    REG_BLDY = IO16(0x54);

    sCloudCount = 0;
    // The garden sorts its sprites by height in a byte, so low on the grown field the chao's shadow sorted in
    // front of the chao and covered its feet. Shadows go behind every other sprite.
    {
        int j = 0, pass;
        for (pass = 0; pass < 2; pass++)
            for (k = 0; k < OAM_ENTRY_COUNT; k++) {
                u16 s0 = *(u16 *)&sOam[k * 8], s2 = *(u16 *)&sOam[k * 8 + 4];
                int shadow = sGardenLayout && ((s0 >> 10) & 3) == 1 && (s2 & 0x3FF) == CHAO_SHADOW_TILE;
                if (shadow == pass)
                    sOamOrder[j++] = (u8)k;
            }
    }
    for (j = 0; j < OAM_ENTRY_COUNT; j++) {
        OamData *o = &((OamData *)OAM)[j];
        u16 a0, a1, a2;
        k = sOamOrder[j];
        a0 = *(u16 *)&sOam[k * 8], a1 = *(u16 *)&sOam[k * 8 + 2], a2 = *(u16 *)&sOam[k * 8 + 4];
        s32 x = a1 & 0x1FF, y = a0 & 0xFF;
        // the coordinates wrap: in the grown garden and below a minigame's field more of the range is on screen
        if (x >= (sGardenLayout ? 448 : 256))
            x -= 512;
        if (y >= (sGardenLayout ? 240 : sPanelLayout ? 160 + TCG_OY : 160))
            y -= 256;
        if (sTallBg3 && sHouseOn && (a2 & 0x3FF) == CLOUD_TILE && (a2 >> 12) == CLOUD_PAL && !(a0 & 0x300) && sCloudCount < MAX_CLOUDS) {
            sCloudOX[sCloudCount] = (s16)WideX(x);
            sCloudX[sCloudCount] = (s16)(WideX(x) - sPanelLX);
            sCloudY[sCloudCount++] = (s16)WideY(y);
            o->split.affineMode = ST_OAM_AFFINE_ERASE;
            continue;
        }
        o->split.affineMode = (a0 >> 8) & 3;
        // The garden parks its unused affine sprites at x 176, behind its panel, which no longer covers them
        // there; an affine sprite with a zero matrix only draws stripes anywhere.
        if (a0 & 0x100) {
            u32 m = ((a1 >> 9) & 31) * 32;
            if ((sGardenLayout && x == PANEL_LX + 2)
                || !(*(u16 *)&sOam[m + 6] | *(u16 *)&sOam[m + 14] | *(u16 *)&sOam[m + 22] | *(u16 *)&sOam[m + 30]))
                o->split.affineMode = ST_OAM_AFFINE_ERASE;
        }
        o->split.x = (s16)WideX(x);
        if (sBoxShift && !(a0 & 0x300)) { // a sprite on the box: inside it and drawn in front of it
            static const u8 sW[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
            static const u8 sH[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };
            int sh = (a0 >> 14) & 3, sz = (a1 >> 14) & 3;
            if (sh < 3 && x >= sBoxX0 && x + sW[sh][sz] <= sBoxX1 + 1 && y >= sBoxY0 && y + sH[sh][sz] <= sBoxY1 + 1
                && ((a2 >> 10) & 3) <= sBoxPrio)
                o->split.x += sBoxShift;
        }
        o->split.y = (s16)WideSpriteY(x, y);
        o->split.objMode = (a0 >> 10) & 3;
        o->split.mosaic = (a0 >> 12) & 1;
        o->split.bpp = (a0 >> 13) & 1;
        o->split.shape = (a0 >> 14) & 3;
        o->split.matrixNum = (a1 >> 9) & 31;
        o->split.size = (a1 >> 14) & 3;
        o->split.tileNum = a2 & 0x3FF;
        o->split.priority = (a2 >> 10) & 3;
        o->split.paletteNum = (a2 >> 12) & 15;
        o->all.affineParam = *(u16 *)&sOam[j * 8 + 6]; // the matrices stay where they are
    }
}

static u32 sFrame;

static void TcgFrame(void)
{
    int ch;
    sFrame++;
    SyncToPort();
    gPortWideScreen = 1; // laid out over the whole wide screen (see TcgBgLine)
    VBlankIntrWait();
    sPolls = 0;
    sVcount = 160;
    for (ch = 0; ch < 4; ch++) {
        u32 ctl = IO16(0xBA + ch * 12);
        if ((ctl & 0x8000) && ((ctl >> 12) & 3) == 1)
            RunDma(ch);
    }
    if (sSaveDirty) {
        sSaveDirty = 0;
        Platform_StoreSaveFile();
    }
    PlaySound();
    Interrupt(1);
}

void tcg_poll(void)
{
    if (++sPolls > 3000000) {
        sPolls = 0;
        TcgFrame();
    }
}

static u32 sScoreLeft;

void Tcg_Run(u32 score, u32 language, u32 seed)
{
    u16 savedDispstat = REG_DISPSTAT;
    int k;

    memset(gTcgEwram, 0, sizeof(gTcgEwram));
    memset(gTcgIwram, 0, sizeof(gTcgIwram));
    memset(sIo, 0, sizeof(sIo));
    memset(sOam, 0, sizeof(sOam));
    memcpy(gTcgEwram, sTcgImage, TCG_IMAGE_SIZE < sizeof(gTcgEwram) ? TCG_IMAGE_SIZE : sizeof(gTcgEwram));
    *(u32 *)&gTcgEwram[0x08] = score;
    *(u32 *)&gTcgEwram[0x0C] = language;
    *(u32 *)&gTcgEwram[0x10] = seed;
    memset(gTcgR, 0, sizeof(gTcgR));
    sCodeCopyCount = 0;
    sFlashState = sFlashCmd = sFlashId = 0;
    IO16(0x130) = 0x3FF;

    // SA2's own DMAs and VBlank handler stay off while the garden runs
    for (k = 0; k < 4; k++)
        (&REG_DMA0CNT_H)[k * 6] = 0;
    REG_DISPSTAT &= ~DISPSTAT_VBLANK_INTR;

    MakeTwoPix();
    gPortTcgBgLine = TcgBgLine;
    if (setjmp(sExit) == 0) {
        BuildTerrain();
        gTcgUnwind = 0;
        sFifoOn[0] = sFifoOn[1] = 0;
        memset(sCh, 0, sizeof(sCh));
        sPsgOn = 1;
        gTcgR[13] = 0x03007F00;
        gTcgR[14] = 0xFFFFFFF0;
        tcg_call(0x02000000); // start_vector (ARM): sets the stacks and calls AgbMain
        if (gTcgUnwind)
            Fail("returned to an unknown caller", gTcgUnwind);
    }
    gPortTcgBgLine = NULL;
    // The garden fades out to white. Leave the screen white for the game's restart, not the garden's
    // pictures read as the game's own.
    memset((void *)VRAM, 0, VRAM_SIZE);
    for (k = 0; k < 0x200; k++)
        ((u16 *)PLTT)[k] = RGB_WHITE;
    sScoreLeft = *(u32 *)&gTcgEwram[0x08];
    REG_DISPSTAT = savedDispstat;
}

// Decompiled code calling into the garden: arguments in r0-r3, result in r0
u32 TcgCall(u32 fn, u32 a0, u32 a1, u32 a2, u32 a3)
{
    gTcgR[0] = a0;
    gTcgR[1] = a1;
    gTcgR[2] = a2;
    gTcgR[3] = a3;
    gTcgR[14] = TCG_RET_TOKEN;
    tcg_call(fn);
    if (gTcgUnwind == TCG_RET_TOKEN)
        gTcgUnwind = 0;
    return gTcgR[0];
}

// The terrain map of the grown garden (see TERRAIN_MAP in the recompiler): the original 22x20 cells, the pond
// carried on downward the way the wide screen draws it, land everywhere else.
#define TERRAIN_MAP  0x03006C00
#define TERRAIN_W    45
#define TERRAIN_H    30
#define TERRAIN_ORIG (0x02021F34 - 0x02000000)
// row, first and last cell. Its top row stays land: a swimming chao is drawn above where it is, and there it
// would show over the grass.
static const u8 sSmallPond[][3] = { { 28, 34, 42 }, { 29, 33, 42 } };

static void BuildTerrain(void)
{
    int cx, cy;
    for (cy = 0; cy < TERRAIN_H; cy++)
        for (cx = 0; cx < TERRAIN_W; cx++) {
            u8 t = 0;
            if (cx < 22 && cy < 20)
                t = sTcgImage[TERRAIN_ORIG + cy * 22 + cx];
            else if (cx < 22 && cy < 40)
                t = sTcgImage[TERRAIN_ORIG + (39 - cy) * 22 + cx];
            gTcgIwram[(TERRAIN_MAP & 0x7FFF) + cy * TERRAIN_W + cx] = t;
        }
    // the small pond drawn in the bottom right corner (tcg_house.h) is water too
    for (cy = 0; cy < (int)(sizeof(sSmallPond) / sizeof(sSmallPond[0])); cy++)
        for (cx = sSmallPond[cy][1]; cx <= sSmallPond[cy][2]; cx++)
            gTcgIwram[(TERRAIN_MAP & 0x7FFF) + sSmallPond[cy][0] * TERRAIN_W + cx] = 1;
}

u32 Tcg_ExitScore(void) { return sScoreLeft; }
