#!/usr/bin/env python3
# Writes the launcher's icon (launcher.ico, committed beside this script) from
# the committed images in icon/: "The Legend Of Zelda The Wind Waker Dock Icon"
# by LexiLoo826, used with the artist's permission and credited
# (icon/CREDITS.md, THIRD-PARTY-NOTICES.md). icon/source.png is the artist's
# 900-pixel original; icon/icon-<n>.png are it resized (Lanczos) to each size
# packed here and in make_icns.py, and icon/ios-1024.png is it on an opaque
# square for iOS. Only the standard library is needed: run this again after
# changing those images.
#   python3 tools/player-kit/launcher/make_icon.py
# With --png <file>, it writes only that: the 256-pixel image as a PNG (the
# Linux download's kit/icon.png, for its applications-menu entry), and
# leaves launcher.ico as it is.
import os
import struct
import sys

SIZES = (16, 24, 32, 48, 64, 256)
HERE = os.path.dirname(os.path.abspath(__file__))
ICON_DIR = os.path.join(HERE, "icon")


def png(size):
    # The committed PNG of the icon at this size, as bytes.
    path = os.path.join(ICON_DIR, f"icon-{size}.png")
    try:
        with open(path, "rb") as f:
            data = f.read()
    except FileNotFoundError:
        sys.exit(f"make_icon.py: no {path} (the icon at {size} pixels)")
    if data[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack(">II", data[16:24]) != (size, size):
        sys.exit(f"make_icon.py: {path} is not a {size}x{size} PNG")
    return data


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--png":
        data = png(256)
        with open(sys.argv[2], "wb") as f:
            f.write(data)
        print(f"{sys.argv[2]}: {len(data)} bytes")
        return
    if len(sys.argv) != 1:
        sys.exit("usage: make_icon.py [--png <file>]")
    images = [png(s) for s in SIZES]
    out = struct.pack("<HHH", 0, 1, len(images))
    offset = 6 + 16 * len(images)
    for size, data in zip(SIZES, images):
        out += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(data), offset)
        offset += len(data)
    out += b"".join(images)
    path = os.path.join(HERE, "launcher.ico")
    with open(path, "wb") as f:
        f.write(out)
    print(f"{path}: {len(out)} bytes")


if __name__ == "__main__":
    main()
