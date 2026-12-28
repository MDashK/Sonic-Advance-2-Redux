// PS Vita: the version of the game without ROM data gets it from the player's own ROM each time it starts.
// app0:romdata.bin (made by vita/norom.py) says which bytes of the program come from where in the ROM. It only has
// positions and lengths. When the file isn't there, this is a build with the data inside and there is nothing to do.
#if defined(__vita__) || defined(ROMDATA_TEST)

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define ROM_SIZE   (16u * 1024 * 1024)
#define ROM_SHA1   "7bcd6a07af7c894746fa28073fe0c0e34408022d" // Sonic Advance 2 (USA)
#define LIST_MAGIC "SA2ROM1"
#define MAX_BLOBS  8

/* ------------------------------------------------------------------------- */
/* Filling in the data                                                       */
/* ------------------------------------------------------------------------- */

typedef struct {
    const uint8_t *p, *end;
    bool bad;
} Reader;

static uint32_t Read32(Reader *r)
{
    uint32_t v;
    if (r->end - r->p < 4) {
        r->bad = true;
        return 0;
    }
    v = r->p[0] | (r->p[1] << 8) | (r->p[2] << 16) | ((uint32_t)r->p[3] << 24);
    r->p += 4;
    return v;
}

// 7 bits per byte, the lowest first; the top bit says that there are more
static uint32_t ReadNumber(Reader *r)
{
    uint32_t v = 0;
    int shift;
    for (shift = 0; shift < 32; shift += 7) {
        uint8_t b;
        if (r->p >= r->end)
            break;
        b = *r->p++;
        v |= (uint32_t)(b & 0x7F) << shift;
        if (!(b & 0x80))
            return v;
    }
    r->bad = true;
    return 0;
}

// the GBA's own LZ77 format
static bool Unpack(uint8_t *out, uint32_t size, const uint8_t *src, uint32_t avail)
{
    uint32_t o = 0, i = 4;
    if (avail < 4 || src[0] != 0x10 || (src[1] | (src[2] << 8) | ((uint32_t)src[3] << 16)) != size)
        return false;
    while (o < size) {
        uint8_t flags;
        int b;
        if (i >= avail)
            return false;
        flags = src[i++];
        for (b = 0; b < 8 && o < size; b++) {
            if (flags & (0x80 >> b)) {
                uint32_t v, n, back;
                if (i + 1 >= avail)
                    return false;
                v = (src[i] << 8) | src[i + 1];
                i += 2;
                n = (v >> 12) + 3;
                back = (v & 0xFFF) + 1;
                if (back > o)
                    return false;
                while (n-- && o < size) {
                    out[o] = out[o - back];
                    o++;
                }
            } else {
                if (i >= avail)
                    return false;
                out[o++] = src[i++];
            }
        }
    }
    return true;
}

// The sprites' parts: the GBA's 6 bytes each become the port's 10 (OamDataShort with EXTENDED_OAM)
static void FillSpriteParts(uint8_t *dst, const uint8_t *src, uint32_t count)
{
    while (count--) {
        dst[0] = src[2];
        dst[1] = src[3] & 1; // x, 9 bits
        dst[2] = src[0];
        dst[3] = 0; // y
        dst[4] = src[1];
        dst[5] = src[3] >> 1;
        dst[6] = dst[7] = 0;
        dst[8] = src[4];
        dst[9] = src[5];
        dst += 10;
        src += 6;
    }
}

// Returns NULL when all is well, else what is wrong
const char *RomData_Fill(uint8_t *data, uint32_t dataSize, const uint8_t *rom, const uint8_t *list, uint32_t listSize)
{
    Reader r = { list + 8, list + listSize, false };
    uint8_t *blobs[MAX_BLOBS] = { 0 };
    uint32_t blobSize[MAX_BLOBS], numBlobs, n, i, dst = 0, src = 0;
    const char *error = "the list is damaged";

    if (listSize < 8 || memcmp(list, LIST_MAGIC, 8) != 0)
        return "the list has another format";
    if (Read32(&r) != dataSize)
        return "the list belongs to another build";
    // programs the ROM has packed: they count as being behind the ROM, one after the other
    numBlobs = Read32(&r);
    if (numBlobs > MAX_BLOBS)
        return error;
    for (i = 0; i < numBlobs; i++) {
        uint32_t at = Read32(&r);
        blobSize[i] = Read32(&r);
        if (r.bad || at >= ROM_SIZE || blobSize[i] > ROM_SIZE || (blobs[i] = malloc(blobSize[i] + 1)) == NULL
            || !Unpack(blobs[i], blobSize[i], rom + at, ROM_SIZE - at))
            goto out;
    }
    for (n = Read32(&r); n > 0 && !r.bad; n--) {
        uint32_t to = Read32(&r), from = Read32(&r), count = Read32(&r);
        if (r.bad || count > dataSize / 10 || to > dataSize - count * 10 || from > ROM_SIZE - count * 6)
            goto out;
        FillSpriteParts(data + to, rom + from, count);
    }
    for (n = Read32(&r); n > 0 && !r.bad; n--) {
        uint32_t len, step, at, size = ROM_SIZE;
        const uint8_t *from = rom;
        dst += ReadNumber(&r);
        len = ReadNumber(&r);
        step = ReadNumber(&r);
        src += (step >> 1) ^ -(step & 1);
        at = src;
        for (i = 0; at >= size && i < numBlobs; i++) {
            at -= size;
            size = blobSize[i];
            from = blobs[i];
        }
        if (r.bad || at > size || len > size - at || dst > dataSize || len > dataSize - dst)
            goto out;
        memcpy(data + dst, from + at, len);
        dst += len;
        src += len;
    }
    if (!r.bad && r.p == r.end)
        error = NULL;
out:
    for (i = 0; i < numBlobs; i++)
        free(blobs[i]);
    return error;
}

/* ------------------------------------------------------------------------- */
/* SHA-1, to know that it is the right ROM                                   */
/* ------------------------------------------------------------------------- */

static void Sha1Block(uint32_t h[5], const uint8_t *p)
{
    uint32_t w[16], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    int i;
    memcpy(w, p, 64);
    for (i = 0; i < 16; i++)
        w[i] = __builtin_bswap32(w[i]);
#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define W(i)      (w[(i) & 15] = ROL(w[((i) + 13) & 15] ^ w[((i) + 8) & 15] ^ w[((i) + 2) & 15] ^ w[(i) & 15], 1))
#define STEP(f, k, v)                         \
    {                                         \
        uint32_t t = ROL(a, 5) + (f) + e + (k) + (v); \
        e = d, d = c, c = ROL(b, 30), b = a, a = t;   \
    }
    for (i = 0; i < 16; i++)
        STEP(d ^ (b & (c ^ d)), 0x5A827999, w[i])
    for (; i < 20; i++)
        STEP(d ^ (b & (c ^ d)), 0x5A827999, W(i))
    for (; i < 40; i++)
        STEP(b ^ c ^ d, 0x6ED9EBA1, W(i))
    for (; i < 60; i++)
        STEP((b & c) | (d & (b | c)), 0x8F1BBCDC, W(i))
    for (; i < 80; i++)
        STEP(b ^ c ^ d, 0xCA62C1D6, W(i))
#undef STEP
#undef W
#undef ROL
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}

// size: a multiple of 64
bool RomData_IsRightRom(const uint8_t *rom, uint32_t size)
{
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 }, i;
    uint8_t last[64] = { 0x80 };
    static const char digits[] = "0123456789abcdef";
    if (size != ROM_SIZE)
        return false;
    for (i = 0; i < size; i += 64)
        Sha1Block(h, rom + i);
    for (i = 0; i < 4; i++)
        last[60 + i] = (uint8_t)((size * 8) >> (24 - 8 * i));
    Sha1Block(h, last);
    for (i = 0; i < 40; i++)
        if (ROM_SHA1[i] != digits[(h[i / 8] >> (28 - 4 * (i % 8))) & 15])
            return false;
    return true;
}

#endif

#ifdef __vita__

#include <stdio.h>
#include <strings.h>
#include <SDL.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/message_dialog.h>

#include "platform/port_vita.h"

extern uint8_t __romdata_start[], __romdata_end[]; // vita/romdata.ld

// a whole file into memory; size: what it must have, or 0 for any
static uint8_t *ReadWhole(const char *path, uint32_t *size)
{
    SceUID f = sceIoOpen(path, SCE_O_RDONLY, 0);
    SceOff n;
    uint8_t *buf = NULL;
    uint32_t got = 0;
    if (f < 0)
        return NULL;
    n = sceIoLseek(f, 0, SCE_SEEK_END);
    sceIoLseek(f, 0, SCE_SEEK_SET);
    if (n > 0 && n <= ROM_SIZE && (*size == 0 || (SceOff)*size == n) && (buf = malloc((size_t)n)) != NULL) {
        while (got < n) {
            int r = sceIoRead(f, buf + got, (SceSize)n - got < 0x100000 ? (SceSize)n - got : 0x100000);
            if (r <= 0)
                break;
            got += (uint32_t)r;
        }
        if (got != n) {
            free(buf);
            buf = NULL;
        }
        *size = got;
    }
    sceIoClose(f);
    return buf;
}

// SDL's message box can get stuck while it cleans up behind itself (it does in Vita3K): leave as soon as the player has closed it
static int LeaveWhenClosed(void *unused)
{
    (void)unused;
    while (sceMsgDialogGetStatus() != SCE_COMMON_DIALOG_STATUS_RUNNING)
        SDL_Delay(20);
    while (sceMsgDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_RUNNING)
        SDL_Delay(20);
    Vita_Exit();
    return 0;
}

static void Stop(const char *title, const char *text)
{
    Vita_Log("%s", text);
    SDL_CreateThread(LeaveWhenClosed, "LeaveWhenClosed", NULL);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, text, NULL);
    Vita_Exit();
}

// Called before anything else of the game runs
void Vita_LoadRomData(void)
{
    char path[512], wrong[300] = "", text[256];
    uint32_t listSize = 0, romSize;
    uint8_t *list = ReadWhole("app0:romdata.bin", &listSize), *rom = NULL;
    const char *error;
    SceIoDirent entry;
    SceUID dir;
    SceUInt64 t0 = sceKernelGetProcessTimeWide(), t1, t2, t3;

    if (list == NULL)
        return;
    dir = sceIoDopen("ux0:data/SonicAdvance2Redux");
    memset(&entry, 0, sizeof(entry));
    while (rom == NULL && dir >= 0 && sceIoDread(dir, &entry) > 0) {
        const char *dot = strrchr(entry.d_name, '.');
        if (dot != NULL && strcasecmp(dot, ".gba") == 0 && entry.d_name[0] != '.') {
            snprintf(path, sizeof(path), VITA_DATA_DIR "%s", entry.d_name);
            romSize = ROM_SIZE;
            rom = ReadWhole(path, &romSize);
            t1 = sceKernelGetProcessTimeWide();
            if (rom == NULL || !RomData_IsRightRom(rom, romSize)) {
                Vita_Log("%s: not the right ROM", entry.d_name);
                snprintf(wrong, sizeof(wrong), "%.250s", entry.d_name);
                free(rom);
                rom = NULL;
            }
        }
        memset(&entry, 0, sizeof(entry));
    }
    if (dir >= 0)
        sceIoDclose(dir);
    if (rom == NULL) {
        // short: more than about five lines run into the button
        if (wrong[0] != 0) {
            snprintf(text, sizeof(text), "%.60s is not Sonic Advance 2 (USA), or it was modified. Copy your own .gba file to\n" VITA_DATA_DIR, wrong);
            Stop("This ROM can't be used", text);
        } else {
            Stop("Sonic Advance 2 (USA) ROM needed", "Copy your own .gba file to\n" VITA_DATA_DIR "\nand start the game again.");
        }
        return;
    }
    t2 = sceKernelGetProcessTimeWide();
    error = RomData_Fill(__romdata_start, (uint32_t)(__romdata_end - __romdata_start), rom, list, listSize);
    t3 = sceKernelGetProcessTimeWide();
    free(rom);
    free(list);
    if (error != NULL) {
        snprintf(text, sizeof(text), "%s. Install the VPK again.", error);
        Stop("The game's data can't be prepared", text);
        return;
    }
    Vita_Log("data from %s: read %u ms, checked %u ms, filled in %u ms", path, (unsigned)(t1 - t0) / 1000, (unsigned)(t2 - t1) / 1000,
             (unsigned)(t3 - t2) / 1000);
}

#endif // __vita__
