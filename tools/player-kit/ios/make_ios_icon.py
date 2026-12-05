#!/usr/bin/env python3
# Writes the iPadOS and iOS app's icon (the iOS kit's
# xcode/Assets.xcassets/AppIcon.appiconset/AppIcon.png): the launcher's icon
# (launcher/icon/: "The Legend Of Zelda The Wind Waker Dock Icon" by
# LexiLoo826, credited in launcher/icon/CREDITS.md) on an opaque deep blue
# 1024-pixel square, which the system rounds itself. The image is committed
# as launcher/icon/ios-1024.png; this copies it after checking it.
#   python3 tools/player-kit/ios/make_ios_icon.py <out.png>
import os
import struct
import sys

SIZE = 1024
SOURCE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "launcher", "icon", "ios-1024.png")


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: make_ios_icon.py <out.png>")
    with open(SOURCE, "rb") as f:
        data = f.read()
    # A PNG, SIZE pixels square, 8-bit RGB: iOS wants no alpha in the icon.
    if data[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack(">IIBB", data[16:26]) != (SIZE, SIZE, 8, 2):
        sys.exit(f"make_ios_icon.py: {SOURCE} is not a {SIZE}x{SIZE} 8-bit RGB PNG")
    with open(sys.argv[1], "wb") as f:
        f.write(data)
    print(f"{sys.argv[1]}: {len(data)} bytes")


if __name__ == "__main__":
    main()
