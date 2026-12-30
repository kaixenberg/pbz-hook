#!/usr/bin/env python3
"""Turns a PBZ Hook frame capture into a PNG (standard library only).

A capture is two files: PBZHook/captures/frame-*.raw and .txt, written by the engine's "capture"
command (put the word capture in PBZHook/command.txt while the game runs), or by
tests/overlay_composite_test.exe. HDR captures (HDR10 or scRGB) are shown the way an SDR screen
would show them: the paper white recorded in the .txt becomes white, brighter parts clip.

usage: capture_to_png.py CAPTURE.txt [OUT.png] [--crop X,Y,W,H] [--zoom N] [--diff OTHER.txt]
  --diff  also compares with another capture (after conversion) and prints how far apart they are
"""
import argparse
import math
import struct
import sys
import zlib
from pathlib import Path

DXGI_R16G16B16A16_FLOAT = 10
DXGI_R10G10B10A2_UNORM = 24
DXGI_R8G8B8A8_UNORM = 28
DXGI_B8G8R8A8_UNORM = 87

BT2020_TO_709 = ((1.6604910, -0.5876411, -0.0728499),
                 (-0.1245505, 1.1328999, -0.0083494),
                 (-0.0181508, -0.1005789, 1.1187297))


def read_header(txt_path):
    header = {}
    for line in Path(txt_path).read_text().splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            header[key.strip()] = value.strip()
    return header


def srgb8(linear):
    linear = min(max(linear, 0.0), 1.0)
    v = linear * 12.92 if linear <= 0.0031308 else 1.055 * linear ** (1 / 2.4) - 0.055
    return int(round(v * 255))


def pq_to_nits(e):
    m1, m2, c1, c2, c3 = 0.1593017578125, 78.84375, 0.8359375, 18.8515625, 18.6875
    p = e ** (1 / m2)
    return 10000.0 * (max(p - c1, 0.0) / (c2 - c3 * p)) ** (1 / m1)


def load(txt_path):
    """Returns (width, height, bytearray of RGB8) as an SDR screen would show the capture."""
    h = read_header(txt_path)
    width, height, pitch = int(h["width"]), int(h["height"]), int(h["rowpitch"])
    fmt, mode = int(h["format"]), h.get("mode", "sdr")
    paper_white = float(h.get("paperwhite", "200"))
    raw = Path(txt_path).with_suffix(".raw").read_bytes()
    out = bytearray(width * height * 3)
    o = 0

    def emit_linear_2020(r, g, b):
        nonlocal o
        m = BT2020_TO_709
        out[o] = srgb8(m[0][0] * r + m[0][1] * g + m[0][2] * b)
        out[o + 1] = srgb8(m[1][0] * r + m[1][1] * g + m[1][2] * b)
        out[o + 2] = srgb8(m[2][0] * r + m[2][1] * g + m[2][2] * b)
        o += 3

    if fmt in (DXGI_R8G8B8A8_UNORM, DXGI_B8G8R8A8_UNORM):
        for y in range(height):
            row = raw[y * pitch:y * pitch + width * 4]
            for x in range(width):
                px = row[x * 4:x * 4 + 3]
                out[o:o + 3] = px if fmt == DXGI_R8G8B8A8_UNORM else px[::-1]
                o += 3
    elif fmt == DXGI_R10G10B10A2_UNORM:
        if mode == "hdr10":
            lut = [pq_to_nits(i / 1023) / paper_white for i in range(1024)]
            for y in range(height):
                for (v,) in struct.iter_unpack("<I", raw[y * pitch:y * pitch + width * 4]):
                    emit_linear_2020(lut[v & 1023], lut[(v >> 10) & 1023], lut[(v >> 20) & 1023])
        else:  # 10-bit SDR: already sRGB-encoded
            for y in range(height):
                for (v,) in struct.iter_unpack("<I", raw[y * pitch:y * pitch + width * 4]):
                    for shift in (0, 10, 20):
                        out[o] = int(round(((v >> shift) & 1023) * 255 / 1023))
                        o += 1
    elif fmt == DXGI_R16G16B16A16_FLOAT:  # scRGB: linear BT.709, 1.0 = 80 nits
        scale = 80.0 / paper_white
        for y in range(height):
            for r, g, b, _a in struct.iter_unpack("<4e", raw[y * pitch:y * pitch + width * 8]):
                out[o], out[o + 1], out[o + 2] = srgb8(r * scale), srgb8(g * scale), srgb8(b * scale)
                o += 3
    else:
        sys.exit(f"unsupported back buffer format {fmt}")
    return width, height, out


def crop(width, height, rgb, box):
    x0, y0, w, h = box
    w, h = min(w, width - x0), min(h, height - y0)
    out = bytearray()
    for y in range(y0, y0 + h):
        out += rgb[(y * width + x0) * 3:(y * width + x0 + w) * 3]
    return w, h, out


def zoom(width, height, rgb, n):
    out = bytearray()
    for y in range(height):
        row = bytearray()
        for x in range(width):
            row += rgb[(y * width + x) * 3:(y * width + x) * 3 + 3] * n
        out += row * n
    return width * n, height * n, out


def write_png(path, width, height, rgb):
    def chunk(tag, data):
        c = tag + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c) & 0xFFFFFFFF)
    rows = b"".join(b"\0" + bytes(rgb[y * width * 3:(y + 1) * width * 3]) for y in range(height))
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
           chunk(b"IDAT", zlib.compress(rows, 9)) + chunk(b"IEND", b""))
    Path(path).write_bytes(png)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("out", nargs="?")
    ap.add_argument("--crop", help="X,Y,W,H")
    ap.add_argument("--zoom", type=int, default=1)
    ap.add_argument("--diff", help="another capture to compare with")
    args = ap.parse_args()

    w, h, rgb = load(args.capture)
    box = tuple(int(v) for v in args.crop.split(",")) if args.crop else None
    if box:
        w, h, rgb = crop(w, h, rgb, box)
    if args.diff:
        w2, h2, rgb2 = load(args.diff)
        if box:
            w2, h2, rgb2 = crop(w2, h2, rgb2, box)
        if (w, h) != (w2, h2):
            sys.exit("captures differ in size")
        d = [abs(a - b) for a, b in zip(rgb, rgb2)]
        over2 = sum(1 for i in range(0, len(d), 3) if max(d[i:i + 3]) > 2)
        print(f"compared {w}x{h}: mean |diff| {sum(d) / len(d):.3f}, max {max(d)}, "
              f"pixels off by more than 2/255: {over2} ({100.0 * over2 / (w * h):.2f}%)")
    if args.zoom > 1:
        w, h, rgb = zoom(w, h, rgb, args.zoom)
    out = args.out or str(Path(args.capture).with_suffix(".png"))
    write_png(out, w, h, rgb)
    print(f"wrote {out} ({w}x{h})")


if __name__ == "__main__":
    main()
