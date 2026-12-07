#!/usr/bin/env python3
"""CLI end-to-end tests for bit-depth Slice 5 (12-bit CLI + PNG 16-bit input).

Run by ctest as: cli_bitdepth_test.py <wkenc> <wkdec>
Generates all fixtures itself (PPM12 + PNG16, pure Python) in a temp dir,
so no binary fixture files are needed (snapshot pushes are UTF-8 only).
Exit 0 only if every case passes; each case prints PASS/FAIL with the
numbers it measured. #bitdepth

Notes on scope (honest):
- The lossy case uses a 16x16 image: the 12-bit M3-table hotspot
  (Slice 0) makes every lossy 12-bit encode cost ~20-40 s in Release
  regardless of image size, and far more under ASan. Measured here:
  the 16x16 lossy q75 encode takes ~138 s in Release (the synthetic
  gradient is coefficient-rich, so M3 is evaluated at many positions)
  — the cost is per table reconstruction, not per pixel. One lossy
  case is kept (the gate wants a recorded PSNR); the bulk of the
  lossy 12-bit coverage stays in the Slice 5 sweep harness (Release).
- 8-bit CLI behaviour is guarded by the lossless_ppm8_flag case plus
  the byte-identical baseline comparison in the Slice 5 sweep.
"""

import os
import re
import struct
import subprocess
import sys
import tempfile
import zlib

W, H = 48, 32  # still fixtures; lossy case uses 16x16 (see note above)

# Subprocess timeout (seconds). Release keeps the original 900 s budget.
# An ASan-instrumented binary (-O0 + instrumentation) runs the 12-bit M3
# fit far slower: the same 16x16 lossy encode that takes ~413 s wall in
# Release had not finished at 1.115 s CPU under ASan, so the Release budget
# cannot apply there. The ASan budget (10.800 s = 3 h) is ~12x Release:
# sibling tests slow down ~10x under ASan here (animation_encoder_reuse:
# 600 s Release -> 5.888 s ASan), plus margin for host contention.
# The timeout depends only on the binary actually run, so a Release build
# never gets the loose budget and an ASan build never gets the tight one.
SUBPROCESS_TIMEOUT = 900
ASAN_SUBPROCESS_TIMEOUT = 10800

_asan_cache = {}


def _is_asan_binary(exe):
    """True if exe is an AddressSanitizer-instrumented binary.

    Detected from the binary itself (DT_NEEDED libasan), not from the
    build directory or an env var, so it works wherever the binary lives.
    A statically-linked ASan binary would not show libasan in ldd and
    falls back to the Release budget (safe: it fails loudly, never loose).
    """
    if exe in _asan_cache:
        return _asan_cache[exe]
    try:
        out = subprocess.run(["ldd", exe], capture_output=True, text=True,
                             timeout=30).stdout
        is_asan = "libasan" in out
    except Exception:
        is_asan = False
    _asan_cache[exe] = is_asan
    return is_asan


def ppm12_values(w, h, seed=0):
    """Deterministic 12-bit RGB values: gradient + edges + extremes."""
    vals = []
    for y in range(h):
        for x in range(w):
            r = (x * 4095 // max(w - 1, 1) + seed) % 4096
            g = (y * 4095 // max(h - 1, 1) + seed * 7) % 4096
            b = ((x + y) * 4095 // max(w + h - 2, 1) + seed * 13) % 4096
            vals.append((r, g, b))
    # Pin the extremes so bit-exactness is meaningful, not just smooth.
    vals[0] = (0, 0, 0)
    vals[1] = (4095, 4095, 4095)
    vals[2] = (1, 4095, 0)
    vals[3] = (4095, 1, 2048)
    return vals


def write_ppm12(path, w, h, vals):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n4095\n" % (w, h))
        for (r, g, b) in vals:
            f.write(struct.pack(">HHH", r, g, b))


def write_ppm8(path, w, h):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        for y in range(h):
            for x in range(w):
                f.write(bytes((x * 255 // max(w - 1, 1),
                               y * 255 // max(h - 1, 1),
                               (x + y) * 255 // max(w + h - 2, 1))))


def write_png16(path, w, h, vals, scaled=False):
    """16-bit RGB PNG, filter 0. Left-aligned (v<<4) unless scaled
    (round(v*65535/4095), the way ffmpeg writes 12-bit sources)."""
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            r, g, b = vals[y * w + x]
            for v in (r, g, b):
                s = (v * 65535 + 2047) // 4095 if scaled else (v << 4)
                raw += struct.pack(">H", s)
    ihdr = struct.pack(">IIBBBBB", w, h, 16, 2, 0, 0, 0)

    def chunk(typ, payload):
        c = struct.pack(">I", len(payload)) + typ + payload
        return c + struct.pack(">I", zlib.crc32(typ + payload) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", ihdr)
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 1))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def read_ppm12(path):
    """Returns (w, h, maxval, flat list of RGB triples)."""
    with open(path, "rb") as f:
        data = f.read()
    assert data[:2] == b"P6", "not a P6 PPM"
    # Header: P6, w h, maxval, each followed by one whitespace byte.
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    maxval = int(parts[2])
    raster = parts[3]
    vals = []
    for i in range(0, len(raster), 6):
        vals.append(struct.unpack(">HHH", raster[i:i + 6]))
    assert len(vals) == w * h, f"raster size {len(vals)} != {w}x{h}"
    return w, h, maxval, vals


def run(exe, args):
    timeout = (ASAN_SUBPROCESS_TIMEOUT if _is_asan_binary(exe)
               else SUBPROCESS_TIMEOUT)
    p = subprocess.run([exe] + args, capture_output=True, text=True,
                       timeout=timeout)
    return p.returncode, p.stdout + p.stderr


class Case:
    def __init__(self):
        self.failures = []

    def check(self, name, cond, detail=""):
        print(("PASS " if cond else "FAIL ") + name +
              (f" — {detail}" if detail else ""))
        if not cond:
            self.failures.append(name)


def main():
    if len(sys.argv) < 3:
        print("usage: cli_bitdepth_test.py <wkenc> <wkdec>", file=sys.stderr)
        return 2
    wkenc, wkdec = sys.argv[1], sys.argv[2]
    c = Case()
    with tempfile.TemporaryDirectory(prefix="wk_slice5_cli_") as d:
        vals = ppm12_values(W, H)
        ppm12 = os.path.join(d, "in12.ppm")
        write_ppm12(ppm12, W, H, vals)
        png16 = os.path.join(d, "in12.png")
        write_png16(png16, W, H, vals)
        png16s = os.path.join(d, "in12s.png")
        write_png16(png16s, W, H, vals, scaled=True)
        ppm8 = os.path.join(d, "in8.ppm")
        write_ppm8(ppm8, W, H)

        def encode_lossless(src, wk, extra=None):
            args = ["--lossless", "--bit-depth", "12"] if extra == "flag" \
                else ["--lossless"]
            rc, out = run(wkenc, args + [src, wk])
            return rc, out

        def decode_to_ppm(wk, ppm):
            return run(wkdec, [wk, ppm])

        # 1. Lossless PPM12 with explicit --bit-depth 12: bit-exact.
        wk = os.path.join(d, "s1.wk")
        rc, out = encode_lossless(ppm12, wk, "flag")
        c.check("lossless_ppm12_flag_enc", rc == 0, out.strip().splitlines()[-1] if out.strip() else f"rc={rc}")
        dec = os.path.join(d, "s1.ppm")
        rc, out = decode_to_ppm(wk, dec)
        c.check("lossless_ppm12_flag_dec", rc == 0, f"rc={rc}")
        if rc == 0:
            _, _, mv, got = read_ppm12(dec)
            c.check("lossless_ppm12_flag_exact", mv == 4095 and got == vals,
                    f"maxval={mv} pixels_match={got == vals}")

        # 2. Lossless PPM12 with no flag (depth defaults from input).
        wk = os.path.join(d, "s2.wk")
        rc, out = encode_lossless(ppm12, wk)
        c.check("lossless_ppm12_default_enc", rc == 0, f"rc={rc}")
        dec = os.path.join(d, "s2.ppm")
        rc, _ = decode_to_ppm(wk, dec)
        if rc == 0:
            _, _, mv, got = read_ppm12(dec)
            c.check("lossless_ppm12_default_exact", mv == 4095 and got == vals,
                    f"maxval={mv} pixels_match={got == vals}")
        else:
            c.check("lossless_ppm12_default_exact", False, f"decode rc={rc}")

        # 3. Lossless PNG16 (left-aligned and ffmpeg-scaled) via --bit-depth 12.
        for tag, src in (("png16", png16), ("png16_scaled", png16s)):
            wk = os.path.join(d, f"s3_{tag}.wk")
            rc, out = encode_lossless(src, wk, "flag")
            c.check(f"lossless_{tag}_enc", rc == 0, f"rc={rc}")
            dec = os.path.join(d, f"s3_{tag}.ppm")
            rc, _ = decode_to_ppm(wk, dec)
            if rc == 0:
                _, _, mv, got = read_ppm12(dec)
                c.check(f"lossless_{tag}_exact", mv == 4095 and got == vals,
                        f"maxval={mv} pixels_match={got == vals}")
            else:
                c.check(f"lossless_{tag}_exact", False, f"decode rc={rc}")

        # 4. Lossy q75 PPM12: decode works, PSNR recorded (gate wants a
        # number, not just a pass). 16x16: the M3 hotspot cost is per
        # table, not per pixel, so a small image keeps this case fast
        # without changing what it exercises.
        vals16 = ppm12_values(16, 16, seed=3)
        ppm16 = os.path.join(d, "lossy12.ppm")
        write_ppm12(ppm16, 16, 16, vals16)
        wk = os.path.join(d, "s4.wk")
        rc, out = run(wkenc, ["--quality", "75", "--bit-depth", "12",
                              ppm16, wk])
        c.check("lossy_ppm12_enc", rc == 0, f"rc={rc}")
        dec = os.path.join(d, "s4.ppm")
        rc, out = run(wkdec, ["--metrics", ppm16, wk, dec])
        m = re.search(r"PSNR ([0-9.]+) dB", out)
        psnr = float(m.group(1)) if m else -1.0
        c.check("lossy_ppm12_psnr", rc == 0 and psnr > 30.0,
                f"rc={rc} PSNR={psnr:.2f} dB")

        # 5. Lossless 12-bit animation (2 frames), flag and no-flag.
        f1 = os.path.join(d, "anim1.ppm")
        f2 = os.path.join(d, "anim2.ppm")
        write_ppm12(f1, W, H, ppm12_values(W, H, seed=1))
        write_ppm12(f2, W, H, ppm12_values(W, H, seed=2))
        for tag, extra in (("noflag", []), ("flag", ["--bit-depth", "12"])):
            wk = os.path.join(d, f"anim_{tag}.wk")
            rc, out = run(wkenc, ["--lossless"] + extra + [f1, f2, wk])
            c.check(f"anim12_{tag}_enc", rc == 0, f"rc={rc}")
            for frame, src in ((0, f1), (1, f2)):
                dec = os.path.join(d, f"anim_{tag}_f{frame}.ppm")
                rc, _ = run(wkdec, ["--frame", str(frame), wk, dec])
                if rc == 0:
                    _, _, mv, got = read_ppm12(dec)
                    _, _, _, want = read_ppm12(src)
                    c.check(f"anim12_{tag}_frame{frame}_exact",
                            mv == 4095 and got == want,
                            f"maxval={mv} pixels_match={got == want}")
                else:
                    c.check(f"anim12_{tag}_frame{frame}_exact", False,
                            f"decode rc={rc}")

        # 6. Rejections: invalid depths and flag/input mismatches.
        for tag, args in (
                ("bitdepth_16", ["--bit-depth", "16", ppm12, os.path.join(d, "r.wk")]),
                ("bitdepth_9", ["--bit-depth", "9", ppm12, os.path.join(d, "r.wk")]),
                ("bitdepth_0", ["--bit-depth", "0", ppm12, os.path.join(d, "r.wk")]),
                ("flag12_on_8bit", ["--lossless", "--bit-depth", "12", ppm8, os.path.join(d, "r.wk")]),
                ("flag8_on_12bit", ["--lossless", "--bit-depth", "8", ppm12, os.path.join(d, "r.wk")]),
        ):
            rc, out = run(wkenc, args)
            c.check(f"reject_{tag}", rc != 0, f"rc={rc}")

        # 7. wkdec PNG output stays 8-bit-only (documented limitation):
        # a 12-bit .wk must fail cleanly when asked for .png.
        wk = os.path.join(d, "s1.wk")
        rc, out = run(wkdec, [wk, os.path.join(d, "s1.png")])
        c.check("wkdec_png_rejected_12", rc != 0, f"rc={rc}")

        # 8. 8-bit flag mapping untouched: lossless PPM8 + --bit-depth 8.
        wk = os.path.join(d, "s8.wk")
        rc, _ = run(wkenc, ["--lossless", "--bit-depth", "8", ppm8, wk])
        c.check("lossless_ppm8_flag_enc", rc == 0, f"rc={rc}")
        dec = os.path.join(d, "s8.ppm")
        rc, _ = decode_to_ppm(wk, dec)
        c.check("lossless_ppm8_flag_dec", rc == 0, f"rc={rc}")

    if c.failures:
        print(f"\nFAILED: {len(c.failures)} case(s): {', '.join(c.failures)}")
        return 1
    print("\nAll CLI bit-depth cases passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
