#!/usr/bin/env python3
"""Mirrors the source tree into a Linux folder for the PS Vita build.

The build runs on a copy because it is several times faster on a Linux file system than on /mnt/<drive>, and because the
files extracted from the ROM then never end up in the source folder. Text files are converted to LF on the way: GNU make
does not accept a Makefile with CRLF line endings. Only files that changed are copied, so make rebuilds only what it has to.

usage: sync.py SOURCE BUILD_COPY
"""
import json
import os
import re
import sys

SKIP_DIRS = {".git", "build", "__pycache__", ".vs", ".claude", "_testes"}
SKIP_TOP = re.compile(r"ext|[0-9a-f]{7,40}")  # the PC's SDL2; other versions of the source, in a folder named after their commit
SKIP_EXT = {".exe", ".vpk", ".elf", ".map", ".sav", ".gba", ".zip"}
TEXT_EXT = {".s", ".txt", ".mk", ".c", ".cc", ".cpp", ".h", ".inc", ".sha1", ".sed", ".sh", ".json", ".py", ".pl", ".tmpl", ".csv",
            ".xml", ".md"}


def main():
    src, dst = sys.argv[1], sys.argv[2]
    state_file = os.path.join(dst, ".sync.json")
    try:
        with open(state_file) as f:
            state = json.load(f)
    except (OSError, ValueError):
        state = {}
    new, copied = {}, 0

    for folder, dirs, files in os.walk(src):
        rel_dir = os.path.relpath(folder, src)
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS and not (rel_dir == "." and SKIP_TOP.fullmatch(d)))
        for name in files:
            ext = os.path.splitext(name)[1].lower()
            if ext in SKIP_EXT:
                continue
            rel = os.path.normpath(os.path.join(rel_dir, name))
            path = os.path.join(folder, name)
            st = os.stat(path)
            stamp = [st.st_size, st.st_mtime_ns]
            new[rel] = stamp
            out = os.path.join(dst, rel)
            if state.get(rel) == stamp and os.path.exists(out):
                continue
            with open(path, "rb") as f:
                data = f.read()
            if ext in TEXT_EXT or name == "Makefile":
                data = data.replace(b"\r\n", b"\n")
            os.makedirs(os.path.dirname(out), exist_ok=True)
            with open(out, "wb") as f:
                f.write(data)
            if ext == ".sh":
                os.chmod(out, 0o755)
            copied += 1

    removed = 0
    for rel in state:
        if rel not in new and os.path.exists(os.path.join(dst, rel)):
            os.remove(os.path.join(dst, rel))
            removed += 1
    with open(state_file, "w") as f:
        json.dump(new, f)
    print(f"sync: {copied} files copied, {removed} removed")


main()
