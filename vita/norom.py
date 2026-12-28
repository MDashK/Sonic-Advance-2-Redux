#!/usr/bin/env python3
"""Takes the ROM's data out of the finished PS Vita program, and writes the list that puts it back on the console.

The game is built three times (norom.sh): from the ROM, and from two scrambled versions of it. In the first one every bit
is the opposite, so the bytes of the program that change are exactly the ones that depend on the ROM. The second is
scrambled differently at each position, which tells where in the ROM each of those bytes was taken from.
At the end the three programs, without those bytes, have to be identical: that is the proof that nothing of the ROM is
left. If they are not, no program is written.

usage: norom.py scrambler EXTRACTOR.c OUT.c
       norom.py strip REAL.elf FLIPPED.elf SCRAMBLED.elf ROM MANIFEST FIELDS OUT.elf OUT_LIST
"""
import bisect
import collections
import struct
import sys

# ---------------------------------------------------------------------------------------------------------------------
# scrambler: the asset extractor, changed to read a scrambled ROM (SCRAMBLE=1: flipped, 2: by position)

SCRAMBLE_C = """
static uint8_t *sTrueRom;
static void Scramble(uint8_t *p, size_t n, int packed)
{
    int mode = atoi(getenv("SCRAMBLE"));
    size_t i;
    for (i = 0; i < n; i++) {
        uint32_t x = (uint32_t)i * 2654435761u;
        x ^= x >> 15, x *= 2246822519u, x ^= x >> 13;
        if (!packed)
            p[i] ^= mode == 1 ? 0xFF : (uint8_t)(1 + x % 255);
        else if (p[i] != 0) // zeros stay: the compiler treats an array without them differently
            p[i] = mode == 1 ? (p[i] == 255 ? 1 : 255 - p[i]) : (uint8_t)(1 + (p[i] + x % 254) % 255);
    }
}
"""


def scrambler(src, out):
    s = open(src, newline="").read().replace("\r\n", "\n")

    def replace(old, new):
        nonlocal s
        if s.count(old) != 1:
            sys.exit(f"norom.py: the extractor has changed, look at scrambler(): {old!r}")
        s = s.replace(old, new)

    replace("static int sNumBlobs;\n", "static int sNumBlobs;\n" + SCRAMBLE_C)
    replace("lz77_decompress(rom->p + space,", "lz77_decompress(sTrueRom + space,")
    replace("    out->p = sBlobs[sNumBlobs].data;\n",
            "    Scramble(sBlobs[sNumBlobs].data, sBlobs[sNumBlobs].size, 1);\n    out->p = sBlobs[sNumBlobs].data;\n")
    replace("    rom.p = romBuf;\n",
            "    sTrueRom = malloc(romSize);\n    memcpy(sTrueRom, romBuf, romSize);\n    Scramble(romBuf, romSize, 0);\n    rom.p = romBuf;\n")
    open(out, "w").write(s)


# the same in numpy
def scramble(np, data, packed):
    i = np.arange(len(data), dtype=np.uint64)
    x = (i * 2654435761) & 0xFFFFFFFF
    x ^= x >> 15
    x = (x * 2246822519) & 0xFFFFFFFF
    x ^= x >> 13
    if not packed:
        return data ^ (1 + x % 255).astype(np.uint8)
    return np.where(data == 0, 0, 1 + (data.astype(np.uint64) + x % 254) % 255).astype(np.uint8)


# ---------------------------------------------------------------------------------------------------------------------


def unpack(src):
    """the GBA's LZ77 format"""
    if src[0] != 0x10:
        sys.exit("norom.py: this is not packed data")
    size, out, i = src[1] | src[2] << 8 | src[3] << 16, bytearray(), 4
    while len(out) < size:
        flags = src[i]
        i += 1
        for b in range(8):
            if len(out) >= size:
                break
            if flags & (0x80 >> b):
                v = src[i] << 8 | src[i + 1]
                i += 2
                for _ in range((v >> 12) + 3):
                    out.append(out[-(v & 0xFFF) - 1])
            else:
                out.append(src[i])
                i += 1
    return bytes(out[:size])


class Elf:
    def __init__(self, path):
        self.b = b = open(path, "rb").read()
        shoff, = struct.unpack_from("<I", b, 32)
        n, names = struct.unpack_from("<HH", b, 48)
        raw = [struct.unpack_from("<10I", b, shoff + 40 * i) for i in range(n)]
        self.sections = {self.text(raw[names][4] + s[0]): s for s in raw}  # name type flags addr off size link info align entry
        self.raw = raw

    def text(self, at):
        return self.b[at:self.b.index(0, at)].decode()


def number(v):
    out = bytearray()
    while v > 127:
        out.append(v & 127 | 128)
        v >>= 7
    out.append(v)
    return bytes(out)


def search(np, rest, rom, blobs, manifest, symbols):
    def keys(x):
        x = x.astype(np.uint64)
        lo = sum(x[k:len(x) - 15 + k] << np.uint64(8 * k) for k in range(8))
        hi = sum(x[k + 8:len(x) - 7 + k] << np.uint64(8 * k) for k in range(8))
        return lo * np.uint64(0x9E3779B97F4A7C15) ^ hi * np.uint64(0xC2B2AE3D27D4EB4F)

    def plain(x):  # runs with hardly any change in them (blank tiles, zeros) say nothing about where they are from
        c = np.concatenate([[0], np.cumsum(x[1:] != x[:-1])])
        return c[15:] - c[:len(x) - 15] < 6

    wanted = []
    for line in open(manifest):
        t = line.split()
        if t and t[0] == "R" and int(t[4]) >= 16:
            at, n = int(t[3]), int(t[4])
            x = (blobs[int(t[2])] if int(t[2]) else rom)[at:at + n]
            wanted.append(keys(x)[~plain(x)])
    wanted = np.unique(np.concatenate(wanted))
    k = keys(rest)
    i = np.searchsorted(wanted, k)
    i[i == len(wanted)] = 0
    hits = np.nonzero((wanted[i] == k) & ~plain(rest))[0]
    found = collections.Counter(symbols[bisect.bisect_right(symbols, (int(v), "\x7f")) - 1][1] for v in hits)
    return found


def strip(real, flipped, scrambled, rom_path, manifest, fields, out_elf, out_list):
    import numpy as np

    elfs = [Elf(p) for p in (real, flipped, scrambled)]
    sec = elfs[0].sections[".romdata"]
    base, off, size = sec[3], sec[4], sec[5]
    if len({len(e.b) for e in elfs}) != 1:
        sys.exit("norom.py: the three programs have different sizes")
    for e in elfs[1:]:
        if e.b[:off] != elfs[0].b[:off] or e.b[off + size:] != elfs[0].b[off + size:]:
            sys.exit("norom.py: the ROM also changes something outside of the constant data")
    data, flip, scr = (np.frombuffer(e.b, np.uint8, size, off) for e in elfs)
    dep = (data != flip) | (data != scr)
    where = np.arange(size)

    # the ROM, and behind it the programs that are packed in it
    rom = np.fromfile(rom_path, np.uint8)
    packed = []
    for line in open(manifest):
        t = line.split()
        if t and t[0] in "RS" and int(t[2 if t[0] == "R" else 3]):
            at = int(t[2 if t[0] == "R" else 3])
            if at not in packed:
                packed.append(at)
    blobs = [np.frombuffer(unpack(rom[at:].tobytes()), np.uint8) for at in packed]
    all_true = np.concatenate([rom] + blobs)
    all_scr = np.concatenate([scramble(np, rom, False)] + [scramble(np, b, True) for b in blobs])

    # what the linker has filled in (pointers): the console changes those when it loads the program
    relocated = np.zeros(size + 4, bool)
    r = elfs[0].sections[".rel.romdata"]
    at = np.frombuffer(elfs[0].b, np.uint32, r[5] // 4, r[4])[::2].astype(np.int64) - base
    for k in range(4):
        relocated[at + k] = True
    if (relocated[:size] & dep).any():
        sys.exit("norom.py: a pointer depends on the ROM")

    symbols = []
    for s in elfs[0].raw:
        if s[1] == 2:
            for i in range(s[5] // 16):
                name, v, sz = struct.unpack_from("<III", elfs[0].b, s[4] + 16 * i)
                if name and base <= v < base + size:
                    symbols.append((v - base, elfs[0].text(elfs[0].raw[s[6]][4] + name), sz))
    symbols.sort()

    # 1. the table of the sprites' parts has another layout here than in the ROM (FillSpriteParts() in vita_rom.c)
    to, _, sz = next(s for s in symbols if s[1] == "spriteOamData_Data")
    count, frm = sz // 10, struct.unpack_from("<I", open(fields, "rb").read(4))[0]  # its first number is the first field
    a = rom[frm:frm + 6 * count].reshape(-1, 6)
    zero = np.zeros(count, np.uint8)
    conv = np.stack([a[:, 2], a[:, 3] & 1, a[:, 0], zero, a[:, 1], a[:, 3] >> 1, zero, zero, a[:, 4], a[:, 5]], 1)
    if not (conv.reshape(-1) == data[to:to + 10 * count]).all():
        sys.exit("norom.py: the sprite table is not what FillSpriteParts() makes")
    parts = np.zeros(size, bool)
    parts[to:to + 10 * count] = True

    # 2. all the rest is copied. Look for four bytes in a row that have the same value in both the real and the scrambled one
    def windows(x, y):
        s = x.astype(np.uint64) | y.astype(np.uint64) << np.uint64(8)
        return s[:-3] | s[1:-2] << np.uint64(16) | s[2:-1] << np.uint64(32) | s[3:] << np.uint64(48)

    todo = dep & ~parts
    known = windows(all_true, all_scr)
    order = np.argsort(known, kind="stable")
    known = known[order]
    d = todo.astype(np.int8)
    p = np.nonzero((d[:-3] + d[1:-2] + d[2:-1] + d[3:]) >= 3)[0]
    w = windows(data, scr)[p]
    i = np.searchsorted(known, w)
    i[i == len(known)] = 0
    hit = known[i] == w
    p, found = p[hit], order[i[hit]]
    src = np.full(size, -1, np.int64)
    for k in range(4):
        free = src[p + k] < 0
        src[(p + k)[free]] = found[free] + k
    src[~todo] = -1

    # 3. what is left are single bytes between pointers, or numbers of which only some bits are used: they are at the same
    # distance as the rest of their table or song
    starts = np.array(sorted({s[0] for s in symbols}))
    group = np.searchsorted(starts, where, "right") - 1
    located = np.nonzero(src >= 0)[0]
    dist, dist_group = src[located] - located, group[located]
    left = np.nonzero(todo & (src < 0))[0]
    for g in np.unique(group[left]):
        q = left[group[left] == g]
        for reach in (0, 3, 40):
            lo, hi = np.searchsorted(dist_group, [g - reach, g + reach + 1])
            for d0, _ in collections.Counter(dist[lo:hi].tolist()).most_common(8):
                c = q + d0
                ok = (c >= 0) & (c < len(all_true))
                ok[ok] = all_true[c[ok]] == data[q[ok]]
                src[q[ok]] = c[ok]
                q = q[~ok]
                if not len(q):
                    break
            if not len(q):
                break
        for v in q:  # a lone byte
            src[v] = np.nonzero(rom == data[v])[0][0]
            print("norom.py: single byte in", symbols[bisect.bisect_right(symbols, (int(v), "\x7f")) - 1][1])

    # 4. in runs. One goes on over bytes that don't depend on the ROM while the ROM has the same there
    p = np.nonzero(todo)[0]
    first = np.nonzero(np.concatenate([[True], (np.diff(p) != 1) | (np.diff(src[p]) != 1)]))[0]
    runs = []
    for a, b in zip(first, np.append(first[1:], len(p))):
        d0, s0, n = int(p[a]), int(src[p[a]]), int(b - a)
        if runs:
            pd, ps, pn = runs[-1]
            if d0 - pd - pn <= 64 and s0 - d0 == ps - pd and not relocated[pd + pn:d0].any() \
                    and (data[pd + pn:d0] == all_true[ps + pn:s0]).all():
                runs[-1][2] = d0 + n - pd
                continue
        runs.append([d0, s0, n])

    taken = parts.copy()
    for d0, s0, n in runs:
        if not (all_true[s0:s0 + n] == data[d0:d0 + n]).all() or relocated[d0:d0 + n].any():
            sys.exit("norom.py: wrong run")
        taken[d0:d0 + n] = True

    # 5. the proof: without those bytes it doesn't matter which ROM it was built from
    results = {np.where(taken, 0, x).astype(np.uint8).tobytes() for x in (data, flip, scr)}
    if len(results) != 1:
        sys.exit("norom.py: something of the ROM would be left")
    # and looked at from the other side, in case the scrambled builds were not complete: nothing that the extractor took out
    # of the ROM may still be found in the program
    extracted = sum(int(t[4]) for t in map(str.split, open(manifest)) if t and t[0] == "R")
    if dep.sum() < extracted * 0.9:
        sys.exit(f"norom.py: only {int(dep.sum())} bytes changed with the ROM, of {extracted}: the scrambled builds are not complete")
    found = search(np, np.where(taken, 0, data).astype(np.uint8), rom, dict(zip(packed, blobs)), manifest, symbols)
    names = [s[1] for s in symbols]
    from_rom = {names[bisect.bisect_right(symbols, (int(v), "\x7f")) - 1] for v in np.nonzero(np.diff(dep.astype(np.int8)) > 0)[0]}
    bad = [s for s, n in found.items() if n >= 1000 and s in from_rom]
    if bad:
        sys.exit("norom.py: still in the program: " + ", ".join(bad))
    # these are in Redux's own source, drawn by its authors with pieces of the original's pictures
    print("norom.py: art of Redux itself with parts that are also in the ROM:", ", ".join(s for s, n in found.most_common() if n >= 1000))

    new = bytearray(elfs[0].b)
    new[off:off + size] = results.pop()

    body = bytearray(b"SA2ROM1\0" + struct.pack("<II", size, len(blobs)))
    for at, b in zip(packed, blobs):
        body += struct.pack("<II", at, len(b))
    body += struct.pack("<IIII", 1, to, frm, count)
    body += struct.pack("<I", len(runs))
    pd = ps = 0
    for d0, s0, n in runs:
        step = s0 - ps
        body += number(d0 - pd) + number(n) + number(step * 2 if step >= 0 else -step * 2 - 1)
        pd, ps = d0 + n, s0 + n
    open(out_list, "wb").write(body)
    open(out_elf, "wb").write(new)
    print(f"norom.py: {int(dep.sum())} bytes depend on the ROM; {int(taken.sum())} taken out, in {len(runs)} runs; "
          f"list {len(body)} bytes. Nothing the build takes from the ROM is left.")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "scrambler":
        scrambler(*sys.argv[2:])
    elif len(sys.argv) == 10 and sys.argv[1] == "strip":
        strip(*sys.argv[2:])
    else:
        sys.exit(__doc__)
