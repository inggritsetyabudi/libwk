#!/usr/bin/env python3
"""Fase 12 S0 harness — G1/G2/G4 for the dispatch infra + K6 AVX2 kernel.

Compares a scalar baseline build (pristine main c8ac43f) against the S0
SIMD build: encode sha256 (G1), decode pixels + PSNR/SSIM strings (G2),
micro-benchmark + end-to-end timing (G4). All logs go to
~/workspace/fase12_s0_logs/ (never into the worktree).

Usage:
  fase12_s0_harness.py --scalar-bin DIR --simd-bin DIR [--jobs N] [--reps N]
  DIR is a CMake build dir containing wkenc/wkdec/wkmetric (+ lib/libwk.a
  for the micro-benchmark; the S0 build dir).

Corpora (paths match the Fase 12 profiling harness):
  internet-17 : ~/workspace/libwk-exp-n1/corpus-internet/ (jpg/png, no contact sheet)
  foto6       : ~/workspace/libwk-fase12-design/photos/*/*.jpg
  bitdepth    : ~/workspace/libwk-exp-n1/bitdepth-s0/corpus/*.ppm (10/12-bit)
  synthetic   : generated PPM ramps/gradients (incl. odd sizes)
  animation   : 3 Kodak frames, same dimensions
Old .wk files for G2: ~/workspace/fase12_profiling_logs/enc_out/*.wk
"""
import argparse, concurrent.futures, csv, hashlib, os, subprocess, sys, time

HOME = os.path.expanduser("~")
LOGD = os.path.join(HOME, "workspace", "fase12_s0_logs")
INTERNET = os.path.join(HOME, "workspace", "libwk-exp-n1", "corpus-internet")
FOTO6D = os.path.join(HOME, "workspace", "libwk-fase12-design", "photos")
BDD = os.path.join(HOME, "workspace", "libwk-exp-n1", "bitdepth-s0", "corpus")
OLDWK = os.path.join(HOME, "workspace", "fase12_profiling_logs", "enc_out")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def run(cmd, timeout=3600):
    t0 = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return time.perf_counter() - t0, r.returncode, (r.stderr or r.stdout)[-400:]


def internet_files():
    out = []
    for n in sorted(os.listdir(INTERNET)):
        if n == "contact_sheet.jpg":
            continue
        if os.path.splitext(n)[1].lower() in (".jpg", ".jpeg", ".png"):
            out.append(os.path.join(INTERNET, n))
    return out


def foto6_files():
    out = []
    for root, _, files in os.walk(FOTO6D):
        for n in sorted(files):
            if n.endswith(".jpg") and not n.startswith("decoded_"):
                out.append(os.path.join(root, n))
    return sorted(out)


def bitdepth_files():
    names = ("scene_ramp10.ppm", "scene_ramp12.ppm", "memorial_pq10.ppm",
             "chart_pq10.ppm", "groveC12.ppm", "scene_skin10.ppm")
    return [os.path.join(BDD, n) for n in names]


def write_ppm(path, w, h, maxval, gen):
    # Binary PPM (P6 8-bit / P5 16-bit big-endian).
    if maxval <= 255:
        with open(path, "wb") as f:
            f.write(f"P6\n{w} {h}\n{maxval}\n".encode())
            f.write(bytes(gen(w, h, maxval)))
    else:
        import struct
        with open(path, "wb") as f:
            f.write(f"P6\n{w} {h}\n{maxval}\n".encode())
            raw = bytearray()
            for v in gen(w, h, maxval):
                raw += struct.pack(">H", v)
            f.write(raw)


def gen_gradient(w, h, mx):
    for y in range(h):
        for x in range(w):
            r = (x * mx) // max(w - 1, 1)
            g = (y * mx) // max(h - 1, 1)
            b = ((x + y) * mx) // max(w + h - 2, 1)
            yield r
            yield g
            yield b


def gen_ramp(w, h, mx):
    for y in range(h):
        for x in range(w):
            v = ((x * 7 + y * 13) % (mx + 1))
            yield v
            yield (mx - v)
            yield (v // 2)


def synthetic_files(outdir):
    os.makedirs(outdir, exist_ok=True)
    specs = [
        ("syn_grad_512x384_8.ppm", 512, 384, 255, gen_gradient),
        ("syn_ramp_256x256_10.ppm", 256, 256, 1023, gen_ramp),
        ("syn_odd_333x211_8.ppm", 333, 211, 255, gen_gradient),
    ]
    paths = []
    for name, w, h, mx, gen in specs:
        p = os.path.join(outdir, name)
        if not os.path.exists(p):
            write_ppm(p, w, h, mx, gen)
        paths.append(p)
    return paths


def encode_one(job):
    bindir, src, out, q, subs, threads = job
    cmd = [os.path.join(bindir, "wkenc"), "--quality", str(q),
           "--threads", str(threads)]
    cmd.append("--yuv420" if subs == "420" else "--yuv444")
    cmd += [src, out]
    dt, rc, err = run(cmd)
    if rc != 0:
        return (src, q, subs, "FAIL", dt, 0, err)
    return (src, q, subs, "OK", dt, os.path.getsize(out), "")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--scalar-bin", required=True)
    ap.add_argument("--simd-bin", required=True)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--reps", type=int, default=200, help="micro-bench reps")
    ap.add_argument("--out-dir", default=os.path.join(LOGD, "g1_g2"))
    args = ap.parse_args()
    os.makedirs(args.out_dir, exist_ok=True)
    scalar_out = os.path.join(args.out_dir, "scalar")
    simd_out = os.path.join(args.out_dir, "simd")
    os.makedirs(scalar_out, exist_ok=True)
    os.makedirs(simd_out, exist_ok=True)

    for name, b in (("scalar", args.scalar_bin), ("simd", args.simd_bin)):
        for tool in ("wkenc", "wkdec"):
            p = os.path.join(b, tool)
            assert os.path.isfile(p), f"missing {p}"
        print(f"{name} wkenc: {subprocess.run([os.path.join(b,'wkenc'),'--version'], capture_output=True, text=True).stdout.strip()}")

    # ---- G1 encode matrix ----
    # (tag, files, qualities, subsamplings)
    syn = synthetic_files(os.path.join(args.out_dir, "synthetic"))
    kodak = [f for f in internet_files()
             if os.path.basename(f).startswith("kodak_kodim")]
    matrix = [
        ("internet", internet_files(), (50, 75, 85), ("420", "444")),
        ("foto6", foto6_files(), (75, 85), ("420",)),
        ("foto6", foto6_files(), (75,), ("444",)),
        ("bitdepth", bitdepth_files(), (75, 85), ("420",)),
        ("bitdepth", bitdepth_files(), (75,), ("444",)),
        ("synthetic", syn, (75,), ("420",)),
        ("synthetic", syn, (85,), ("444",)),
    ]
    jobs = []
    for tag, files, qs, subs in matrix:
        for src in files:
            base = os.path.splitext(os.path.basename(src))[0]
            for q in qs:
                for s in subs:
                    outname = f"{tag}_{base}_q{q}_{s}.wk"
                    jobs.append((tag, src, outname, q, s))
    print(f"G1 encode jobs per build: {len(jobs)}")

    def run_build(bindir, outdir):
        enc_jobs = [(bindir, src, os.path.join(outdir, outname), q, s, 1)
                    for (_, src, outname, q, s) in jobs]
        results = {}
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            for (src, q, s, status, dt, size, err) in ex.map(encode_one, enc_jobs):
                key = (os.path.basename(src), q, s)
                results[key] = (status, dt, size, err)
                if status != "OK":
                    print(f"  ENC FAIL {key}: {err}", flush=True)
        return results

    t0 = time.perf_counter()
    scalar_res = run_build(args.scalar_bin, scalar_out)
    print(f"scalar encodes done in {time.perf_counter()-t0:.1f}s", flush=True)
    t0 = time.perf_counter()
    simd_res = run_build(args.simd_bin, simd_out)
    print(f"simd encodes done in {time.perf_counter()-t0:.1f}s", flush=True)

    # Animation (3 Kodak frames, same 768x512): q75 420 + q75 444.
    anim_rows = []
    for s in ("420", "444"):
        outs = {}
        for bindir, outdir, tag in ((args.scalar_bin, scalar_out, "scalar"),
                                    (args.simd_bin, simd_out, "simd")):
            out = os.path.join(outdir, f"anim_kodak_q75_{s}.wk")
            cmd = [os.path.join(bindir, "wkenc"), "--quality", "75",
                   "--threads", "1",
                   "--yuv420" if s == "420" else "--yuv444"] + kodak[:3] + [out]
            dt, rc, err = run(cmd)
            outs[tag] = (rc, out, dt, err)
        anim_rows.append((s, outs))

    # ---- G1 compare ----
    g1_tsv = os.path.join(LOGD, "g1_compare.tsv")
    n_ok = n_diff = n_fail = 0
    with open(g1_tsv, "w", newline="") as f:
        w = csv.writer(f, delimiter="\t")
        w.writerow(["file", "q", "subsampling", "scalar_bytes", "simd_bytes",
                    "sha_match", "scalar_s", "simd_s"])
        for (tag, src, outname, q, s) in jobs:
            sp = os.path.join(scalar_out, outname)
            mp = os.path.join(simd_out, outname)
            sst, sdt, ssize, _ = scalar_res[(os.path.basename(src), q, s)]
            mst, mdt, msize, _ = simd_res[(os.path.basename(src), q, s)]
            if sst != "OK" or mst != "OK":
                n_fail += 1
                w.writerow([outname, q, s, ssize, msize, "ENCODE_FAIL", sdt, mdt])
                continue
            match = sha256(sp) == sha256(mp)
            n_ok += int(match)
            n_diff += int(not match)
            w.writerow([outname, q, s, ssize, msize, match, f"{sdt:.2f}", f"{mdt:.2f}"])
        for s, outs in anim_rows:
            (src_rc, sp, sdt, serr), (mrc, mp, mdt, merr) = outs["scalar"], outs["simd"]
            if src_rc != 0 or mrc != 0:
                n_fail += 1
                w.writerow([f"anim_kodak_q75_{s}.wk", 75, s, 0, 0, "ENCODE_FAIL", sdt, mdt])
                print(f"  ANIM ENC FAIL {s}: scalar={serr} simd={merr}")
                continue
            match = sha256(sp) == sha256(mp)
            n_ok += int(match)
            n_diff += int(not match)
            w.writerow([f"anim_kodak_q75_{s}.wk", 75, s,
                        os.path.getsize(sp), os.path.getsize(mp), match,
                        f"{sdt:.2f}", f"{mdt:.2f}"])
    print(f"G1: identical={n_ok} different={n_diff} encode_fail={n_fail} "
          f"(detail: {g1_tsv})")

    # ---- G2 decode compare ----
    g2_tsv = os.path.join(LOGD, "g2_compare.tsv")
    n_dec_ok = n_dec_diff = n_dec_fail = 0
    dec_rows = []
    # (a) .wk files produced in G1 (SIMD build's outputs).
    for (tag, src, outname, q, s) in jobs:
        mp = os.path.join(simd_out, outname)
        if not os.path.isfile(mp):
            continue
        dec_rows.append((outname, mp, src))
    for s, outs in anim_rows:
        (src_rc, sp, sdt, serr), (mrc, mp, mdt, merr) = outs["scalar"], outs["simd"]
        if mrc == 0:
            dec_rows.append((f"anim_kodak_q75_{s}.wk", mp, kodak[0]))
    # (b) old pre-Fase-12 .wk files.
    for n in sorted(os.listdir(OLDWK)):
        if n.endswith(".wk"):
            dec_rows.append((f"old_{n}", os.path.join(OLDWK, n), None))

    def decode_cmp(row):
        name, wkpath, ref = row
        outs = {}
        for bindir, tag in ((args.scalar_bin, "scalar"), (args.simd_bin, "simd")):
            dec = os.path.join(args.out_dir, "dec_tmp", tag,
                               name + ".ppm")
            os.makedirs(os.path.dirname(dec), exist_ok=True)
            cmd = [os.path.join(bindir, "wkdec"), wkpath, dec]
            if ref:
                cmd = [os.path.join(bindir, "wkdec"), "--metrics", ref,
                       wkpath, dec]
            dt, rc, err = run(cmd, timeout=600)
            outs[tag] = (rc, dec, dt, err)
        return name, wkpath, ref, outs

    with open(g2_tsv, "w", newline="") as f:
        w = csv.writer(f, delimiter="\t")
        w.writerow(["file", "pixel_match", "scalar_s", "simd_s"])
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            for (name, wkpath, ref, outs) in ex.map(decode_cmp, dec_rows):
                (src_rc, sdec, sdt, serr), (mrc, mdec, mdt, merr) = \
                    outs["scalar"], outs["simd"]
                if src_rc != 0 or mrc != 0:
                    n_dec_fail += 1
                    w.writerow([name, "DECODE_FAIL", f"{sdt:.2f}", f"{mdt:.2f}"])
                    print(f"  DEC FAIL {name}: scalar_rc={src_rc} simd_rc={mrc} "
                          f"{serr or merr}", flush=True)
                    continue
                match = sha256(sdec) == sha256(mdec)
                n_dec_ok += int(match)
                n_dec_diff += int(not match)
                w.writerow([name, match, f"{sdt:.2f}", f"{mdt:.2f}"])
    print(f"G2 pixels: identical={n_dec_ok} different={n_dec_diff} "
          f"decode_fail={n_dec_fail} (detail: {g2_tsv})")

    # ---- G2 PSNR/SSIM strings (wkdec --metrics, 8-bit refs only) ----
    psnr_tsv = os.path.join(LOGD, "g2_psnr.tsv")
    n_ps = n_ps_diff = 0
    with open(psnr_tsv, "w", newline="") as f:
        w = csv.writer(f, delimiter="\t")
        w.writerow(["file", "q", "subsampling", "psnr_ssim_match",
                    "scalar_line", "simd_line"])
        for (tag, src, outname, q, s) in jobs:
            if tag == "bitdepth":
                continue  # 10/12-bit refs: PPM compare above covers pixels
            mp = os.path.join(simd_out, outname)
            if not os.path.isfile(mp):
                continue
            lines = {}
            for bindir, btag in ((args.scalar_bin, "scalar"),
                                 (args.simd_bin, "simd")):
                # Decode the SIMD-produced .wk with each build's wkdec.
                r = subprocess.run(
                    [os.path.join(bindir, "wkdec"), "--metrics", src, mp,
                     os.path.join(args.out_dir, "dec_tmp", btag, "m.ppm")],
                    capture_output=True, text=True, timeout=600)
                lines[btag] = (r.stdout + r.stderr).strip().splitlines()
            # Compare the PSNR/SSIM-bearing line(s) exactly, ignoring
            # the [elapsed s] prefix the logger prepends (wall time,
            # not a metric value).
            def metric_lines(ls):
                import re
                out = []
                for ln in ls:
                    if "PSNR" in ln or "SSIM" in ln or "psnr" in ln.lower():
                        out.append(re.sub(r"\[\d+\.\d+s\] ", "", ln.strip()))
                return out
            a, b = metric_lines(lines["scalar"]), metric_lines(lines["simd"])
            match = (a == b) and len(a) > 0
            n_ps += 1
            n_ps_diff += int(not match)
            w.writerow([outname, q, s, match, " | ".join(a), " | ".join(b)])
    print(f"G2 PSNR/SSIM strings: checked={n_ps} different={n_ps_diff} "
          f"(detail: {psnr_tsv})")

    # ---- G4 micro-benchmark ----
    bench_src = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                             "bench_subsample420.cpp")
    lib = os.path.join(args.simd_bin, "lib", "libwk.a")
    if not os.path.isfile(lib):
        lib = os.path.join(args.simd_bin, "libwk.a")
    bench_bin = os.path.join(LOGD, "bench_subsample420")
    root = os.path.dirname(os.path.abspath(__file__))
    cc = ["g++-13", "-O3", "-std=c++23", "-I",
          os.path.join(root, "..", "src"),
          "-I", os.path.join(root, "..", "include"),
          bench_src, lib, "-lz", "-o", bench_bin]
    r = subprocess.run(cc, capture_output=True, text=True)
    if r.returncode != 0:
        print(f"bench build FAILED:\n{r.stderr[-2000:]}")
    else:
        out = subprocess.run([bench_bin, str(args.reps)], capture_output=True,
                             text=True, timeout=1200)
        with open(os.path.join(LOGD, "g4_microbench.csv"), "w") as f:
            f.write(out.stdout)
        print("G4 micro-benchmark (median us):")
        print(out.stdout)
        if out.stderr:
            print("bench stderr:", out.stderr[-500:])


if __name__ == "__main__":
    main()
