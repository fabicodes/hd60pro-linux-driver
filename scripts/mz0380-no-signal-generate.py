#!/usr/bin/env python3
"""Make the NO SIGNAL pictures: the built-in ones, or custom ones.

Built-in (the default): the card's own vendor splash, NOSG_LOGO_Y, a 320x240
luma asset in the card's encoder binary (tinyvenc5 on the HD60 Pro's demo
firmware, tinyvenc7 on the MZ0381 - the same bytes). It is not copied into
this script: extraction is accepted only when its SHA-256 matches the asset
identified byte-for-byte in hardware capture M127b. The canvas matches that
capture exactly (Y=0x11, U=V=0x80), the logo is centred, and ffmpeg encodes
one self-contained High-profile Annex-B access unit (AUD/SPS/PPS/IDR) for
every capture size the driver supports. The result is a C header compiled
into the driver:

    scripts/mz0380-no-signal-generate.py --firmware path/to/tinyvenc7

Custom (M280): any picture ffmpeg can read, scaled to fit each size (aspect
kept, black borders), written as the files the driver loads at runtime from
/lib/firmware/mz0380/ - see docs/custom-no-signal.md:

    scripts/mz0380-no-signal-generate.py --image offline.png --custom-dir out/

Every access unit is decoded again with ffprobe to check its size.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import tempfile
from pathlib import Path

# The capture sizes the driver supports (mz0380_modes[] in mz0380-video.c).
SIZES = [(1920, 1080), (1280, 720), (720, 480), (720, 576)]

LOGO_WIDTH, LOGO_HEIGHT = 320, 240
LOGO_LENGTH = LOGO_WIDTH * LOGO_HEIGHT
LOGO_SHA256 = "dfce4efd5139298f544d23473f85a42fb7115a3c5e4ba65b71c070d59883a30b"
# File offsets of NOSG_LOGO_Y in the encoder binaries it has been found in.
LOGO_FILE_OFFSETS = {
    "tinyvenc5 (HD60 Pro demo firmware)": 0x5B10C,
    "tinyvenc7 (MZ0381 firmware 11.11)": 0x35570,
}
CANVAS_Y, CANVAS_UV = 0x11, 0x80

# H.264 encode settings shared by every picture. The 1080p built-in one also
# keeps the level it always had, so its bytes do not change.
X264_PARAMS = "keyint=1:min-keyint=1:scenecut=0:bframes=0:aud=1:repeat-headers=1"
BUILTIN_LEVEL = {(1920, 1080): "4.2"}


def extract_logo(path: Path) -> bytes:
    image = path.read_bytes()
    for name, offset in LOGO_FILE_OFFSETS.items():
        logo = image[offset:offset + LOGO_LENGTH]
        if len(logo) == LOGO_LENGTH and hashlib.sha256(logo).hexdigest() == LOGO_SHA256:
            print(f"NOSG_LOGO_Y found at 0x{offset:x} ({name})")
            return logo
    raise SystemExit(
        f"{path}: no NOSG_LOGO_Y with sha256 {LOGO_SHA256} at any known offset "
        f"({', '.join(hex(o) for o in LOGO_FILE_OFFSETS.values())})"
    )


def logo_frame(logo: bytes, width: int, height: int) -> bytes:
    """I420 frame: the logo centred on the vendor canvas."""
    x0, y0 = (width - LOGO_WIDTH) // 2, (height - LOGO_HEIGHT) // 2
    y = bytearray([CANVAS_Y]) * (width * height)
    for row in range(LOGO_HEIGHT):
        dst = (y0 + row) * width + x0
        y[dst:dst + LOGO_WIDTH] = logo[row * LOGO_WIDTH:(row + 1) * LOGO_WIDTH]
    return bytes(y) + bytes([CANVAS_UV]) * (width * height // 2)


def image_frame(image: Path, width: int, height: int) -> bytes:
    """I420 frame: the image scaled to fit, centred on black, limited range."""
    matrix = "bt709" if height >= 720 else "bt601"
    vf = (
        f"scale={width}:{height}:force_original_aspect_ratio=decrease"
        f":out_color_matrix={matrix}:out_range=tv,"
        f"pad={width}:{height}:(ow-iw)/2:(oh-ih)/2:black,format=yuv420p"
    )
    out = subprocess.run(
        ["ffmpeg", "-hide_banner", "-loglevel", "error", "-i", str(image),
         "-frames:v", "1", "-vf", vf, "-f", "rawvideo", "-pix_fmt", "yuv420p", "-"],
        check=True, capture_output=True,
    ).stdout
    if len(out) != width * height * 3 // 2:
        raise SystemExit(f"{image}: ffmpeg gave {len(out)} bytes for {width}x{height}")
    return out


def nal_types(data: bytes) -> list[int]:
    types: list[int] = []
    i = 0
    while i + 4 < len(data):
        if data[i:i + 4] == b"\x00\x00\x00\x01":
            start = i + 4
        elif data[i:i + 3] == b"\x00\x00\x01":
            start = i + 3
        else:
            i += 1
            continue
        types.append(data[start] & 0x1F)
        i = start + 1
    return types


def encode(frame: bytes, width: int, height: int, level: str | None) -> bytes:
    with tempfile.TemporaryDirectory(prefix="mz0380-nosg-") as directory:
        raw = Path(directory) / "no-signal.i420"
        encoded = Path(directory) / "no-signal.h264"
        raw.write_bytes(frame)
        cmd = [
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
            "-f", "rawvideo", "-pixel_format", "yuv420p",
            "-video_size", f"{width}x{height}", "-framerate", "2",
            "-i", str(raw), "-frames:v", "1", "-an",
            "-c:v", "libx264", "-preset", "slow", "-tune", "stillimage",
            "-profile:v", "high",
        ]
        if level:
            cmd += ["-level:v", level]
        cmd += [
            "-qp", "12", "-x264-params", X264_PARAMS,
            "-pix_fmt", "yuv420p", "-f", "h264", str(encoded),
        ]
        subprocess.run(cmd, check=True)
        data = encoded.read_bytes()
        check(encoded, data, width, height)
    return data


def check(path: Path, data: bytes, width: int, height: int) -> None:
    """The driver's own checks, plus a decode of the size."""
    types = nal_types(data)
    if not {7, 8, 5}.issubset(types):  # SPS, PPS, IDR
        raise SystemExit(f"access unit has NAL types {types}, needs SPS, PPS and IDR")
    probe = json.loads(subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0",
         "-show_entries", "stream=width,height", "-of", "json", str(path)],
        check=True, capture_output=True, text=True,
    ).stdout)
    got = probe["streams"][0]
    if (got["width"], got["height"]) != (width, height):
        raise SystemExit(f"access unit decodes as {got['width']}x{got['height']}, "
                         f"not {width}x{height}")


def c_array(name: str, data: bytes) -> list[str]:
    lines = [f"static const unsigned char {name}[] = {{"]
    for offset in range(0, len(data), 12):
        chunk = data[offset:offset + 12]
        lines.append("  " + ", ".join(f"0x{byte:02x}" for byte in chunk) + ",")
    lines.append("};")
    return lines


def write_header(path: Path, units: dict[tuple[int, int], bytes]) -> None:
    lines = [
        "/* SPDX-License-Identifier: GPL-2.0-or-later */",
        "/* Generated from the card's NOSG_LOGO_Y; see mz0380-no-signal-generate.py. */",
        "",
    ]
    for (w, h), data in units.items():
        lines += c_array(f"mz0380_no_signal_h264_{w}x{h}", data) + [""]
    lines.append("static const struct mz0380_no_signal_builtin {")
    lines.append("\tu32 width, height;")
    lines.append("\tconst unsigned char *data;")
    lines.append("\tsize_t len;")
    lines.append("} mz0380_no_signal_builtin[] = {")
    for (w, h) in units:
        name = f"mz0380_no_signal_h264_{w}x{h}"
        lines.append(f"\t{{ {w}, {h}, {name}, sizeof({name}) }},")
    lines += ["};", ""]
    path.write_text("\n".join(lines))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--firmware", "--tinyvenc5", type=Path,
                        default=Path("re-dump/fw/yuan_demo_sdi/tinyvenc5"),
                        help="tinyvenc5 or tinyvenc7 to take NOSG_LOGO_Y from (built-in pictures)")
    source.add_argument("--image", type=Path,
                        help="a picture of your own (custom pictures; needs --custom-dir)")
    parser.add_argument("--output", type=Path, default=Path("src/mz0380-no-signal-data.h"),
                        help="built-in: the C header to write")
    parser.add_argument("--custom-dir", type=Path,
                        help="custom: write no-signal-WxH.h264/.yuv here")
    parser.add_argument("--sizes", default=",".join(f"{w}x{h}" for w, h in SIZES),
                        help="comma-separated sizes (default: all four)")
    args = parser.parse_args()

    sizes = []
    for item in args.sizes.split(","):
        w, h = (int(v) for v in item.lower().split("x"))
        if (w, h) not in SIZES:
            raise SystemExit(f"{item}: the driver captures only "
                             f"{', '.join(f'{a}x{b}' for a, b in SIZES)}")
        sizes.append((w, h))

    if args.image:
        if not args.custom_dir:
            raise SystemExit("--image needs --custom-dir (where to put the files)")
        args.custom_dir.mkdir(parents=True, exist_ok=True)
        for w, h in sizes:
            frame = image_frame(args.image, w, h)
            unit = encode(frame, w, h, None)
            (args.custom_dir / f"no-signal-{w}x{h}.yuv").write_bytes(frame)
            (args.custom_dir / f"no-signal-{w}x{h}.h264").write_bytes(unit)
            print(f"{w}x{h}: no-signal-{w}x{h}.h264 ({len(unit)} bytes), "
                  f"no-signal-{w}x{h}.yuv ({len(frame)} bytes)")
        print(f"install: sudo install -Dm644 -t /lib/firmware/mz0380 {args.custom_dir}/no-signal-*")
        return

    logo = extract_logo(args.firmware)
    units = {}
    for w, h in sizes:
        units[(w, h)] = encode(logo_frame(logo, w, h), w, h, BUILTIN_LEVEL.get((w, h)))
        print(f"{w}x{h}: {len(units[(w, h)])}-byte AUD/SPS/PPS/IDR")
    write_header(args.output, units)
    print(f"vendor logo sha256={LOGO_SHA256}; wrote {args.output}")


if __name__ == "__main__":
    main()
