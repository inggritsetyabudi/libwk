#!/usr/bin/env python3
"""CLI tests for --version on every native tool + detailed colored --verbose.

Run by ctest as:
    cli_version_verbose_test.py <wkenc> <wkdec> <wkmetric> <wkmeta-dump> <wkmeta-edit> <wkview>
Generates all fixtures itself (small 8-bit PPM gradients, pure Python) in a
temp dir, so no binary fixture files are needed (snapshot pushes are UTF-8
only). Exit 0 only if every case passes; each case prints PASS/FAIL with
the numbers it measured. #verbose

Scope (honest):
- --version is checked against the single source of truth: the version
  literal in include/wk/wk.hpp (wk::version()), parsed from the repo
  tree next to this script — never a hardcoded string in the test.
- Verbose detail is checked on small 8-bit images (fast: the 12-bit M3
  hotspot makes lossy 12-bit encodes cost tens of seconds per table,
  so verbose depth-12 coverage stays in the manual sweep, not here).
- ANSI colour is checked with --color forced on (the test harness pipes
  stderr, so auto-detection would turn colours off) and --no-color.
"""

import hashlib
import os
import re
import subprocess
import sys
import tempfile

W, H = 128, 96  # verbose fixtures; --tile-size 64 gives a 2x2 tile grid


def repo_version():
    """The version literal from include/wk/wk.hpp (single source of truth)."""
    here = os.path.dirname(os.path.abspath(__file__))
    header = os.path.join(here, "..", "include", "wk", "wk.hpp")
    with open(header, encoding="utf-8") as f:
        text = f.read()
    m = re.search(r'std::string_view version\(\)\s*\{\s*return\s*"([^"]+)"', text)
    assert m, "version literal not found in include/wk/wk.hpp"
    return m.group(1)


def write_ppm8(path, w, h):
    with open(path, "wb") as f:
        f.write(b"P6\n%d %d\n255\n" % (w, h))
        for y in range(h):
            for x in range(w):
                f.write(bytes((x * 255 // max(w - 1, 1),
                               y * 255 // max(h - 1, 1),
                               (x + y) * 255 // max(w + h - 2, 1))))


def run(exe, args):
    p = subprocess.run([exe] + args, capture_output=True, text=True,
                       timeout=900)
    return p.returncode, p.stdout, p.stderr


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()


class Case:
    def __init__(self):
        self.failures = []

    def check(self, name, cond, detail=""):
        print(("PASS " if cond else "FAIL ") + name +
              (f" — {detail}" if detail else ""))
        if not cond:
            self.failures.append(name)


def main():
    if len(sys.argv) < 7:
        print("usage: cli_version_verbose_test.py <wkenc> <wkdec> <wkmetric> "
              "<wkmeta-dump> <wkmeta-edit> <wkview>", file=sys.stderr)
        return 2
    wkenc, wkdec, wkmetric, wkmeta_dump, wkmeta_edit, wkview = sys.argv[1:7]
    version = repo_version()
    c = Case()
    with tempfile.TemporaryDirectory(prefix="wk_version_verbose_") as d:
        ppm8 = os.path.join(d, "in8.ppm")
        write_ppm8(ppm8, W, H)

        # 1. --version on every native tool: rc=0, stdout is the bare
        # version from wk::version(), nothing else.
        tools = (("wkenc", wkenc), ("wkdec", wkdec), ("wkmetric", wkmetric),
                 ("wkmeta-dump", wkmeta_dump), ("wkmeta-edit", wkmeta_edit),
                 ("wkview", wkview))
        for name, exe in tools:
            rc, out, _ = run(exe, ["--version"])
            c.check(f"version_{name}", rc == 0 and out.strip() == version,
                    f"rc={rc} stdout={out.strip()!r} expected={version!r}")

        # 2. Verbose lossy encode: per-tile layout, mode/span symbols,
        # payload split, quant table id, per-stage timing, totals.
        wk = os.path.join(d, "lossy.wk")
        rc, out, err = run(wkenc, ["--quality", "75", "--tile-size", "64",
                                   "-v", "--color", ppm8, wk])
        c.check("verbose_lossy_enc_rc", rc == 0, f"rc={rc}")
        verbose = out + err
        for needle in ("layout", "mode", "span", "quant", "rANS",
                       "ms", "tile"):
            c.check(f"verbose_lossy_has_{needle}",
                    needle in verbose,
                    f"missing {needle!r} in {len(verbose)} chars")
        has_layout_tag = re.search(r"V1[12345]\b", verbose) is not None
        c.check("verbose_lossy_layout_tag", has_layout_tag,
                "no V11-V15 layout tag in verbose output")
        has_counts = re.search(r"mode.*\d+.*symbol|symbols.*\d+", verbose,
                               re.IGNORECASE) is not None
        c.check("verbose_lossy_symbol_counts", has_counts,
                "no mode/span symbol counts in verbose output")
        c.check("verbose_lossy_color", "\x1b[" in verbose,
                "no ANSI colour with --color forced")

        # 3. --no-color: the same detail, zero ANSI escapes.
        wk_nc = os.path.join(d, "lossy_nc.wk")
        rc, out, err = run(wkenc, ["--quality", "75", "--tile-size", "64",
                                   "-v", "--no-color", ppm8, wk_nc])
        c.check("verbose_nocolor_rc", rc == 0, f"rc={rc}")
        c.check("verbose_nocolor_no_ansi", "\x1b[" not in (out + err),
                "ANSI escapes present with --no-color")
        c.check("verbose_nocolor_same_bytes", sha256(wk) == sha256(wk_nc),
                "colour flag changed the .wk bytes")

        # 4. Default output (no -v) is unchanged: no verbose detail
        # lines, and the .wk is byte-identical to the verbose run.
        wk_plain = os.path.join(d, "lossy_plain.wk")
        rc, out, err = run(wkenc, ["--quality", "75", "--tile-size", "64",
                                   ppm8, wk_plain])
        c.check("plain_enc_rc", rc == 0, f"rc={rc}")
        plain = out + err
        c.check("plain_no_verbose_detail",
                "layout V" not in plain and "symbol" not in plain.lower(),
                "verbose detail leaked into default output")
        c.check("verbose_byte_identical", sha256(wk) == sha256(wk_plain),
                "verbose run changed the .wk bytes")

        # 5. Verbose lossless encode: per-tile flags, no layout tag.
        wk_ll = os.path.join(d, "lossless.wk")
        rc, out, err = run(wkenc, ["--lossless", "-v", "--color", ppm8, wk_ll])
        c.check("verbose_lossless_enc_rc", rc == 0, f"rc={rc}")
        ll_verbose = out + err
        c.check("verbose_lossless_has_tile", "tile" in ll_verbose.lower(),
                "no tile detail in lossless verbose output")
        c.check("verbose_lossless_has_flags",
                "flags" in ll_verbose.lower() or "palette" in ll_verbose.lower()
                or "BEST" in ll_verbose,
                "no transform-flags detail in lossless verbose output")

        # 6. Verbose decode: chunk list, per-tile layout, decode timing.
        dec = os.path.join(d, "out.ppm")
        rc, out, err = run(wkdec, ["-v", "--color", wk, dec])
        c.check("verbose_dec_rc", rc == 0, f"rc={rc}")
        dec_verbose = out + err
        for needle in ("FHDR", "TILE", "FEND"):
            c.check(f"verbose_dec_has_{needle}", needle in dec_verbose,
                    f"missing chunk {needle} in decode verbose output")
        c.check("verbose_dec_layout_tag",
                re.search(r"V1[12345]\b", dec_verbose) is not None,
                "no per-tile layout tag in decode verbose output")
        c.check("verbose_dec_timing", "ms" in dec_verbose,
                "no decode timing in verbose output")
        c.check("verbose_dec_color", "\x1b[" in dec_verbose,
                "no ANSI colour in decode verbose output")

        # 7. Default decode: no chunk list leaks into the normal run.
        dec2 = os.path.join(d, "out2.ppm")
        rc, out, err = run(wkdec, [wk, dec2])
        c.check("plain_dec_rc", rc == 0, f"rc={rc}")
        c.check("plain_dec_no_chunk_list",
                "FHDR" not in (out + err) and "chunk" not in (out + err).lower(),
                "chunk list leaked into default decode output")

    if c.failures:
        print(f"FAILED: {len(c.failures)} case(s): {', '.join(c.failures)}")
        return 1
    print("all version+verbose cases passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
