#!/usr/bin/env python3
"""CLI end-to-end tests for the P2 saturated-tile drop (q85, default ON
since 2026-12-11; --no-saturated-tile-drop for explicit OFF).

Run by ctest as: cli_p2_test.py <wkenc> <wkdec>
Generates all fixtures itself (PPM8 + PNG16, pure Python) in a temp dir,
so no binary fixture files are needed.
Exit 0 only if every case passes; each case prints PASS/FAIL.
"""
import os
import struct
import subprocess
import sys
import tempfile
import zlib

SUBPROCESS_TIMEOUT = 300


def write_ppm8(path, w, h, v=200):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        f.write(bytes([v, v, v]) * (w * h))


def write_png16(path, w, h, v=512):
    raw = bytearray()
    for _y in range(h):
        raw.append(0)
        for _x in range(w):
            for _c in range(3):
                raw += struct.pack(">H", v << 6)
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


def run(exe, args):
    return subprocess.run([exe] + args, capture_output=True, text=True,
                          timeout=SUBPROCESS_TIMEOUT)


class Checker:
    def __init__(self):
        self.failures = 0

    def check(self, name, cond, detail=""):
        print(("PASS " if cond else "FAIL ") + name +
              ("" if cond else " -- " + detail))
        if not cond:
            self.failures += 1


def main():
    if len(sys.argv) < 3:
        print("usage: cli_p2_test.py <wkenc> <wkdec>")
        return 2
    wkenc, wkdec = sys.argv[1], sys.argv[2]
    c = Checker()
    with tempfile.TemporaryDirectory(prefix="cli_p2_") as d:
        src = os.path.join(d, "flat.ppm")
        write_ppm8(src, 64, 64)
        src16 = os.path.join(d, "flat16.png")
        write_png16(src16, 64, 64)

        # Valid: flag + explicit --quality 85 encodes, drops the flat
        # tile, and the verbose report names the drop.
        out = os.path.join(d, "flat_p2.wk")
        r = run(wkenc, ["--saturated-tile-drop", "--quality", "85",
                        "--verbose", src, out])
        c.check("valid_flag_q85_rc0", r.returncode == 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))
        c.check("valid_flag_q85_output_exists",
                os.path.exists(out) and os.path.getsize(out) > 0)
        c.check("valid_flag_q85_verbose_p2_line",
                "P2:" in r.stderr and "dijatuhkan ke q75" in r.stderr,
                "stderr tail: %s" % r.stderr[-300:])
        # The dropped file decodes and equals a standalone q75 encode.
        q75 = os.path.join(d, "flat_q75.wk")
        r75 = run(wkenc, ["--quality", "75", src, q75])
        c.check("q75_baseline_rc0", r75.returncode == 0)
        if os.path.exists(out) and os.path.exists(q75):
            c.check("dropped_file_matches_q75_standalone",
                    open(out, "rb").read() == open(q75, "rb").read(),
                    "sizes %d vs %d" % (os.path.getsize(out),
                                        os.path.getsize(q75)))

        # Explicit OFF with q85 is fine.
        out_off = os.path.join(d, "flat_off.wk")
        r = run(wkenc, ["--no-saturated-tile-drop", "--quality", "85",
                        src, out_off])
        c.check("explicit_off_q85_rc0", r.returncode == 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))

        # Default ON: plain --quality 85 (no flag) drops the flat tile
        # and equals the explicit-flag file.
        out_def = os.path.join(d, "flat_default.wk")
        r = run(wkenc, ["--quality", "85", "--verbose", src, out_def])
        c.check("default_q85_rc0", r.returncode == 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))
        c.check("default_q85_verbose_p2_line",
                "P2:" in r.stderr and "dijatuhkan ke q75" in r.stderr,
                "stderr tail: %s" % r.stderr[-300:])
        if os.path.exists(out) and os.path.exists(out_def):
            c.check("default_q85_equals_explicit_flag",
                    open(out, "rb").read() == open(out_def, "rb").read(),
                    "sizes %d vs %d" % (os.path.getsize(out),
                                        os.path.getsize(out_def)))
        if os.path.exists(out_def) and os.path.exists(out_off):
            c.check("default_q85_differs_from_explicit_off",
                    open(out_def, "rb").read() != open(out_off, "rb").read())

        # Default ON must never fail-fast on regimes where P2 is inert:
        # plain q75, lossless, and 10-bit all encode fine with no flag.
        r = run(wkenc, [src, os.path.join(d, "flat_q75def.wk")])
        c.check("default_plain_q75_rc0", r.returncode == 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))
        r = run(wkenc, ["--lossless", src,
                        os.path.join(d, "flat_lossless.wk")])
        c.check("default_lossless_rc0", r.returncode == 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))
        r = run(wkenc, ["--quality", "85", src16,
                        os.path.join(d, "flat10.wk")])
        c.check("default_q85_10bit_rc0", r.returncode == 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))

        # Error: flag without an explicit --quality 85.
        r = run(wkenc, ["--saturated-tile-drop", src,
                        os.path.join(d, "x.wk")])
        c.check("error_flag_without_quality85", r.returncode != 0,
                "rc=%d" % r.returncode)
        c.check("error_flag_without_quality85_mentions_q85",
                "--quality 85" in (r.stderr + r.stdout),
                "out: %s" % (r.stderr + r.stdout)[-300:])

        # Error: flag + --quality 75.
        r = run(wkenc, ["--saturated-tile-drop", "--quality", "75", src,
                        os.path.join(d, "x.wk")])
        c.check("error_flag_q75", r.returncode != 0, "rc=%d" % r.returncode)

        # Error: flag + --lossless.
        r = run(wkenc, ["--saturated-tile-drop", "--quality", "85",
                        "--lossless", src, os.path.join(d, "x.wk")])
        c.check("error_flag_lossless", r.returncode != 0,
                "rc=%d" % r.returncode)

        # Error: flag + 10-bit input.
        r = run(wkenc, ["--saturated-tile-drop", "--quality", "85",
                        "--bit-depth", "10", src16,
                        os.path.join(d, "x.wk")])
        c.check("error_flag_10bit", r.returncode != 0,
                "rc=%d err=%s" % (r.returncode, r.stderr[-300:]))

    print("cli_p2_test: %d failure(s)" % c.failures)
    return 1 if c.failures else 0


if __name__ == "__main__":
    sys.exit(main())
