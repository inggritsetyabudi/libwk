# WK Image Format — Bitstream Specification v0.2.17

**MIME type:** `image/x-wk`  
**File extension:** `.wk`  
**Byte order:** Little-endian throughout  
**Format version:** 0x0001

**v0.2 changes:** lossy layout `0x374D4843` (V7) with per-block quant scales and the PLANAR prediction mode (mode 13); quantization-aware rate-distortion mode selection; the V7 seed boost (scale `0.75`) for smooth-ramp tiles below quality 75. The container format (`0x0001`) is unchanged, and V1–V6 files decode identically.

**v0.2.1 changes:** the JPEG base quant table is capped at 40 (see Section 8.2), fixing PSNR non-monotonicity in quality (the q90 < q75 anomaly). Encoder-side only; the container format is unchanged and all older files decode identically.

**v0.2.2 changes:** lossy layout `0x384D4843` (V8) entropy-codes the prediction-mode and coefficient-span streams with rANS (see Section 3.2). The encoder writes V8 whenever the rANS-coded modes+spans are smaller than the packed/adaptive forms, otherwise it writes V6/V7 as before. V8 is identical to V7 in every respect except the mode and span streams are rANS-coded; the quant-scale streams are present (possibly empty) exactly as in V7. Decoded pixels are identical to V7 for the same quant/modes — the re-coding is lossless. The container format (`0x0001`) is unchanged and V1–V7 files decode identically.

**v0.2.3 changes:** lossless frequency tables use the adaptive coefficient-table encoding (transform-flags bit 1, see Section 3.3) instead of raw 256 x uint16. Legacy files (bit 1 clear) still decode. The container format is unchanged.

**v0.2.5 changes:** lossy layout `0x3a4d4843` (V10) adds cross-component linear model (CCLM) chroma prediction (see Section 6). V10 is V9 plus a 15th prediction mode (mode 14, CCLM, chroma-only): a chroma block may be predicted from its co-located reconstructed luma as `a*luma + b`, with `(a, b)` derived from the neighbouring reconstructed luma/chroma by integer least squares (Q8 fixed point), so nothing per block is signalled beyond the mode itself. The encoder writes V10 only when at least one chroma block's RDO picks CCLM; otherwise it writes V9/V8/V7/V6 as before. The container format (`0x0001`) is unchanged and V1–V9 files decode identically.

**v0.2.7 changes:** lossless predictor mode 13 (MED, JPEG-LS median edge detector) added to Section 3.3; the predictor mode byte is now 0..13. The encoder picks the best of SELECT / MED / CLAMP_ADD per image by true coded size (measured 2026-11-15 on the 6 benchmark photos: MED is the best single predictor on every non-palette photo, −1.83% total vs the old hardcoded SELECT; GAP was measured and rejected, +19% worse). (Per image, not per tile: the lossless path encodes the whole image as a single tile holding the full image, so there is one predictor mode byte for the entire image; the decoder requires exactly one tile on the lossless path.) The encoder also compares the palette and predictor paths and keeps the smaller: a palette is not always the better choice (a smooth 256-color gradient is 499 B via predictors vs 7,193 B via palette; a 2-color checkerboard is 14.5% smaller via predictors — measured 2026-11-15). The flags byte tells the decoder which path the payload holds, so the choice is encoder-side only and the format is unchanged. A decoder MUST reject a predictor mode ≥ 14. Files written before 0.2.7 (modes 0..12) decode unchanged.
**v0.2.8 changes:** per-tile lossless. The predictor path is split into tiles of `tile_size` (the encoder default for lossless is now 256 px, `tile_size_log2` 8, down from 512): each tile is encoded independently with its own predictor choice and rANS tables, so a tile's payload is a complete Section 3.3 payload (flags + predictor mode + per-channel data) for that tile's rectangle, and the decoder stitches the tiles into the frame. The palette path stays whole-image: the encoder compares the whole-image palette against the per-tile predictor total (including 18 B of container overhead per tile: 9 B chunk framing + 9 B tile header) and keeps the smaller, so a palette image can never regress. A lossless frame therefore has either exactly one TILE chunk at (0,0) holding the whole frame (the pre-0.2.8 format, still written when the palette wins or the image is a single tile) or exactly `tile_count()` TILE chunks covering the grid once; see Section 9.1 rule 11. Measured 2026-11-15 (exp-h1, true coded sizes): the 5 non-palette benchmark photos shrink −5.6% (tile 512) / −7.3% (tile 256) from local rANS table adaptation, not predictor selection (per-tile predictor oracle: 19 B of 4,489,297). Files written before 0.2.8 (one tile, `tile_size_log2` 9) decode unchanged.

**v0.2.6 changes:** lossy layout `0x3b4d4843` (V11) adds per-tile chroma subsampling: a tile's chroma may be YUV420 or YUV444 independently of the other tiles, signalled by `layer_flags` bit 3 (`TILE_CHROMA_420`, see Section 3.1) in the tile header. V11 is V10 in every other respect (rANS modes with the 15-symbol alphabet, superblock quant map always present, CCLM allowed). The encoder writes V11 for a tile whose chroma is subsampled; the decision is per tile from the source chroma Laplacian `c_lap` (mean |4·C − up − down − left − right| over Cb and Cr, interior pixels of the tile): `c_lap < 2.1` → YUV420, else YUV444. (2.1, not 2.0: the encoder measures c_lap on its int16 chroma planes, and integer rounding adds a small positive bias versus the float reference the 2.0 value was validated on; 2.1 reproduces the same tile selection, still far inside the robust range — the dangerous tile sits at 6.9.) The mean drowns sharp edges, so four second conditions force YUV444 even when `c_lap < 2.1`: the 99.9th percentile of |Laplacian| over the tile (`p999 ≥ 79`, catches long sharp edges — a step edge has p999 79 at mean 0.15) and the same percentile restricted to saturated pixels (`sat_p999 ≥ 100`, saturation = max(|Cb−128|, |Cr−128|) > 40; catches small saturated features — lips have sat_p999 116 at plain p999 34). The saturation threshold and mid scale with bit depth (40/128 at 8-bit, 160/512 at 10-bit, 640/2048 at 12-bit). Two further conditions catch periodic high-frequency chroma texture that the mean also drowns (a synthetic 8 px-period sinusoid at amplitude 3.0 has mean 1.71 yet loses 5.11 dB under 420): the fraction of |Laplacian| values above 2 (`frac_gt2 ≥ 0.28`, cut scales as `2 << (bit_depth − 8)`) and the fraction of the tile's detrended chroma AC energy in DCT coefficients (u,v) in 1..3 over 8x8 blocks, pooled over Cb and Cr (`dct_band ≥ 0.50`; the sinusoid ladder sits at 0.73–0.97 while safe 420 content stays at most 0.302). Measured 2026-11-21 (23 images + 7 amplitude probes, q75, tile 1024): the periodic probes flip to 444 (+1.10 to +5.49 dB) with zero false positives; photos and text byte-identical, total +0.125%. The 10/12-bit spot check holds (dct_band 0.985/0.987 at amplitude 3.0 vs the 0.50 threshold). Note: the encoder's c_lap measurement carries a larger positive bias on periodic texture (+0.3–0.5, measured on synthetic probes) than the +0.05–0.13 documented above for real photos, so a tile near the threshold on periodic content may be decided 444 where the float reference would say 420. Measured 2026-11-14 (6 benchmark photos): q75 files −13.3% at −0.59 dB whole-image PSNR, q85 −13.1% at −1.10 dB; the criterion selects exactly the oracle tile set at the default 1024px tile size. Measured 2026-11-15 (23 images, second conditions on): the three sharp-edge/saturated cases recover to pure-444 quality (d_skin +1.45 dB, e_chart +19.11 dB, c_edges +13.91 dB at q75) with zero false positives on the 6 benchmark photos (byte-identical, total still 1,056,775 B) and a +0.17% total size cost. A V11 tile is rejected by decoders that do not know layout `0x3b4d4843`; V1–V10 files decode unchanged.

**v0.2.8 validation changes:** the decoder now rejects an FHDR whose `cicp_primaries` has no entry in ITU-T H.273 Table 2 (allowed: 0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 22) and an FHDR whose `HDR` flag disagrees with `bit_depth`/`cicp_transfer` (the flag must be set exactly when `bit_depth` > 8 or the transfer is PQ/HLG). The encoder sets the flag by the same rule, so 8-bit PQ/HLG files now carry the flag set, and the encoder also rejects `cicp_primaries` with no Table 2 entry instead of writing a file the decoder would reject. No bitstream change: the container format (`0x0001`) is unchanged, and files that already agree decode identically. Files written by earlier encoders with 8-bit PQ/HLG transfer (flag clear) are now rejected; re-encode them with the current encoder. The encoder can now carry HDR mastering metadata: `EncoderConfig.max_cll`/`max_fall` (nits, 0 = unspecified, the default) are written to FHDR as-is, and `wkenc` gains `--max-cll`/`--max-fall`. When the transfer is PQ (16) and a field is left unset (0), the encoder computes it from the source RGB instead of writing 0: per pixel max(R,G,B) in linear light via the PQ EOTF (CTA-861); MaxCLL is the maximum, MaxFALL the mean over the frame, rounded to the nearest nit. A manually set value always wins, per field. HLG/SDR files are unaffected (still 0 unless set). Note the default VALUE changes for PQ files (computed instead of 0); the FHDR fields themselves are unchanged.

**v0.2.9 changes:** conditional zlib compression of the META chunk payload (see Section 7.7): the writer compresses the serialized WKMETA payload with zlib (level 6) only when the compressed form is strictly smaller, and signals it with chunk flag bit 3 (`CHUNK_FLAG_META_COMPRESSED`); the container version stays `0x0001` and the FHDR is unchanged. A decoder that does not know the flag feeds the raw bytes to the WKMETA parser, which rejects them (a zlib stream starts with 0x78, never the 0x01 wkmeta version), so old decoders fail cleanly on compressed-META files instead of misreading them. Measured 2026-11-22 (probe, real payloads): a 16-entry block with a 1,000-character description saves 602–964 B (42.82–68.56% with realistic text), 10 varied region STRUCTs save 1,216 B (81.61%); small payloads (EXIF import 13 B, one region 18 B) stay raw, and the 15 B quality-score-only baseline stays raw because it grows to 23 B compressed. ICCP and PROV are never compressed.

**v0.2.10 changes:** coefficient-table encoding `7` (ParametricM3, see Section 6): a bank entry may store a fitted magnitude model instead of exact frequencies — 8 B per entry: 1 B tag + `z` u16 + `p1` u16 + `r` u8 + `max_mag` u16, where `z`/`4096` is the zero fraction, `p1`/`4096` the magnitude-1 fraction, `r`/`255` the geometric tail ratio, and `max_mag` the largest observed magnitude. The decoder rebuilds the table deterministically from the quantized parameters (the fitted table is the definition, so no exact-count check applies to it). The encoder writes tag 7 only when the whole payload (bank + streams, true rANS-coded sizes) is strictly smaller — winning-only per bank entry. A decoder that does not know tag 7 rejects the file cleanly ("uses an unknown encoding"). The container format (`0x0001`) is unchanged and files without tag-7 entries decode identically.

**v0.2.11 changes:** inter-frame tile reuse for animation (Section 4.5): a file may carry one required REFR chunk after ANIM listing, per frame, the tiles that reuse canvas pixels from a canvas tile position (u16 src_tx, u16 src_ty); a referenced tile resolves to the canvas pixels at that position as the canvas stands before the frame is composited (frames 0..k-1 composited, disposals applied), bit-exact, so reuse cannot change PSNR. The ANIM layout is unchanged (10 + 16n bytes) and the FHDR gains a marker flag bit 8 (`HAS_INTERFRAME_REF`, Section 2.1); files without REFR decode identically. A decoder that does not know REFR rejects such files cleanly (unknown required chunk, and the old coverage rule as a second path). A frame may own zero TILE chunks when its grid is covered entirely by references (Section 4.1). The encoder does not write REFR yet (Slice 4.2); this version only defines the chunk and its validation.

**v0.2.12 changes:** lossy layout `0x3c4d4843` (V12) merges the coefficient rANS streams: each coefficient payload carries one rANS stream instead of one per coefficient position (see Section 3.2 items 6–7). The per-position tables are unchanged and still serialized in position order, all before the merged stream; the segment boundaries derive from the already-decoded spans and presence maps, so no extra signalling bytes are needed. V12 is V11 in every other respect (flags byte, quant-scale streams, superblock quant map always present, rANS modes and spans, CCLM allowed, per-tile chroma subsampling via `layer_flags` bit 3). The encoder writes V12 only when the whole tile is strictly smaller, measured on true bytes including the sections V12 adds when the tile would otherwise take a lower layout, so no tile can regress. Decoded pixels are identical to V11 for the same quant/modes — the re-coding is lossless. Measured 2026-11-29 (6 benchmark photos, shipped encoder): q75 files −10,623 B (−1.19%), round-trip 6/6, decoded pixels bit-identical to V11. A V12 tile is rejected by decoders that do not know layout `0x3c4d4843` (clean failure, never silent garbage); V1–V11 files decode unchanged.

**v0.2.12 changes:** lossless BEST paths (Section 3.3): transform-flags bit 2 selects the BEST payload — a per-tile winning-only choice among four residual coders (PLAIN, GC1 gradient contexts, COMB2, RLE-zero) over the best-of-3 predictor (SELECT/MED/CLAMP_ADD). The encoder writes bit 2 only when a BEST path is strictly smaller than the legacy payload for that tile, so tiles where PLAIN wins pay no overhead and decode identically to before. A decoder that does not know bit 2 rejects such tiles cleanly (reserved-bits rule, Section 3.3 item 1). The palette path is unchanged and never carries bit 2. Measured 2026-11-29 (true rANS sizes, 19 images): lossless foto6 −7.12% deployable (−374,784 B from 5,260,954 B), out-of-corpus −6.47%, mixed content −13.14%, round-trip bit-exact 19/19, lossy knock-on 0 B. The container format (`0x0001`) is unchanged and files without bit 2 decode identically. Section 5.5 is corrected: the lossless context text was aspirational (no code implemented it); the implemented mechanism is GC1 (Section 3.3 item 5).

**v0.2.13 changes:** lossy layout `0x3d4d4843` (V13) tilts the coefficient magnitude tables by causal prefix energy (see Section 3.2 item 7): each magnitude symbol is coded with a table re-weighted from the position's base table by a spec-baked multiplier indexed by (plane group, coefficient band, prefix-energy bucket, magnitude class), so a textured block's magnitudes cost fewer bits than under the untilted table and a quiet block's cost fewer still — the coefficients themselves do not change, so decoded pixels are identical to V12 for the same quant/modes (ΔPSNR 0 by construction). V13 is V12 in every other respect (flags byte, quant-scale streams, superblock quant map always present, rANS modes and spans, CCLM allowed, per-tile chroma subsampling via `layer_flags` bit 3). The alpha magnitude streams are NOT tilted (the tilt was measured on luma and chroma only). The encoder writes V13 only at 8-bit and only when the whole tile is strictly smaller, measured on true bytes, so no tile can regress. A V13 tile is rejected by decoders that do not know layout `0x3d4d4843` (clean failure, never silent garbage); V1–V12 files decode unchanged. Measured 2026-11-30 (6 benchmark photos + 8 out-of-corpus files, shipped encoder, tilt retrained on main 1873ee1f — the retrain reproduced the probe's multipliers byte-for-byte): q75 files −17,271 B (−1.96% of 882,072 B) on the corpus and −5,583 B (−0.95% of 586,601 B) out-of-corpus; q50 −6,847 B and q85 −22,978 B on the same corpus; round-trip bit-exact, decoded pixels bit-identical to V12 (ΔPSNR 0.00). (Superseded in v0.2.17: the 'only at 8-bit' restriction above no longer holds — V13 is now also written at 10- and 12-bit; see the v0.2.17 changelog.)

**v0.2.14 changes:** formal group structure (Section 11): a file may carry one required GRUP chunk after REFR (when present) and before the first TILE chunk, declaring uniform groups of `group_tiles_x × group_tiles_y` tiles in raster order (edge groups smaller, like edge tiles); the FHDR gains a marker flag bit 9 (`HAS_GROUPS`, Section 2.1). The encoder writes 1×1 groups (one group per tile — the G0 contract in format form); the decoder accepts and validates any uniform size. A decoder that does not know GRUP rejects such files cleanly (unknown required chunk); files without GRUP decode identically. The container format (`0x0001`) is unchanged. Measured 2026-12-01 (6 benchmark photos, 5 configurations): exactly +78 B per configuration (+13 B per file — 9 B framing + 4 B payload), matching the design prediction of 78 B (0.009%) at q75 exactly; decoded pixels bit-identical to the ungrouped files (ΔPSNR 0.00).

**v0.2.15 changes:** lossy layouts `0x3e4d4843` (V14, Haar transform) and `0x3f4d4843` (V15, Haar transform + prefix-energy tilt) for text/UI content (see Section 3.2 items 9–10): each 8x8 block of the tile — luma, chroma, and alpha — is transformed with the orthonormal Haar wavelet instead of the DCT; V14 is V12 in every other respect and V15 is V13 in every other respect (merged rANS streams, rANS modes and spans, tilt rule unchanged on Haar magnitudes for luma and chroma only). The encoder writes V14/V15 only at 8-bit, only for a tile classified TextUI by the I90 rule (any 256x256 sub-tile with a TextUI block fraction of at least 0.17), and only when the whole tile is strictly smaller than the same tile encoded with DCT, measured on true bytes (winning-only), so no tile can regress. The tag alone selects the transform (0 extra bytes of signalling). A V14/V15 tile is rejected by decoders that do not know the layout tag (clean failure, never silent garbage); V1–V13 files decode unchanged. Measured 2026-12-02 (shipped encoder, q75): 4 text/UI files 179,507 B → 151,666 B (−15.51%) at +1.20 to +1.77 dB, byte-identical payloads to the probe except the layout tag; 6 benchmark photos byte-identical to main 4190af7a (864,879 B total). The container format (`0x0001`) is unchanged.

**v0.2.16 changes:** lossless wide samples (Section 3.3 items 6–7): transform-flags bit 3 selects the wide payload for frames whose FHDR `bit_depth` is 10 or 12 — uint16 samples, the item-2 predictors on uint16 neighbours with int32 (or wider) intermediates, residuals `(sample − prediction) mod 2^bd` as uint16 symbols over a `2^bd` alphabet (1024 at 10-bit, 4096 at 12-bit), `subtract_green` modulo `2^bd`, adaptive frequency tables over the wide alphabet (bit 1 mandatory on the wide path), and the BEST paths (PLAIN/GC1/COMB2/RLE) on wide residuals with bit-depth-normalized gradient classes. The palette path is 8-bit only in v1 (Section 3.3 item 8 documents the existing palette payload and its 8-bit-only rule): a palette-path tile in a 10/12-bit file is rejected, as is any bit-3/bit_depth inconsistency (Section 10 rule 17). Decided in the Slice 1 design review (3 Des 2026): wide palette is excluded in v1 because a 12-bit RGBA color needs 48 bits and does not fit the `uint32_t` palette entry, images with at most 256 distinct colors at 10/12-bit are rare, and the predictor path covers them — the exclusion is revisited only on measured evidence of a 10/12-bit ≤256-color image where the predictor path loses badly (see the Slice 1 report). A decoder that does not know bit 3 rejects wide tiles cleanly (reserved-bits rule, Section 3.3 item 1); the container format (`0x0001`) is unchanged and files without bit 3 decode identically. Defined in Slice 1 (SPEC only, 3 Des 2026); the encoder/decoder implementation follows in Slice 2 — no measurements yet, none are claimed here.

**v0.2.17 changes:** lossy layout `0x3d4d4843` (V13, prefix-energy tilt) is now also written at 10- and 12-bit (Section 3.2 items 5 and 7): the tilt rule's alphabets are parameterized by `offset = 1024 << (bit_depth − 8)` (split alphabet `1 + offset` symbols, signed alphabet `2·offset + 1` symbols), so the same multipliers — trained on 8-bit magnitudes — now tilt the 4097/8193-symbol alphabets at 10-bit and the 16385/32769-symbol alphabets at 12-bit. The encoder writes V13 at 8-, 10-, and 12-bit, only when the whole tile is strictly smaller than the best lower layout, measured on true bytes (winning-only, unchanged); the tilt rule itself is unchanged apart from the alphabet size. Haar (V14/V15) stays 8-bit only. No new tag, bit, or chunk; the container format (`0x0001`) is unchanged, and a decoder that does not know V13 rejects such tiles cleanly, as before. Measured 2026-12-04 (probe, 12 files × 2 depths, encoder with the tilt gate lifted): q75 10-bit −1,451 B (−0.65%), 12-bit −2,726 B (−0.86%), ΔPSNR 0.00 dB in all cells; q50/q85 10-bit −0.34%/−0.53%.

---

## 1. File Structure

A WK file consists of a fixed file header followed by a sequence of typed chunks.

### 1.1 File Header

| Offset | Size | Field         | Value           |
|--------|------|---------------|-----------------|
| 0      | 5    | Magic         | `0x57 0x4B 0x49 0x4D 0x47` ("WKIMG") |
| 5      | 2    | Version       | `uint16 LE`, currently `0x0001` |

### 1.2 Chunk Format

Each chunk has the following structure:

| Offset | Size | Field   | Description |
|--------|------|---------|-------------|
| 0      | 4    | Type    | 4 ASCII characters (e.g., "FHDR") |
| 4      | 1    | Flags   | Bit field: bit0=optional, bit1=metadata-only, bit2=repeatable, bit3=compressed (META only, see Section 7.7) |
| 5      | 4    | Size    | `uint32 LE` — payload length in bytes |
| 9      | Size | Payload | Chunk-specific data |

### 1.3 Chunk Order

```
FILE HEADER (magic + version)
├── FHDR  — Frame Header (required, first after file header)
├── META  — WKMETA structured metadata (optional)
├── ICCP  — ICC color profile (optional)
├── PROV  — C2PA manifest (optional)
├── ANIM  — Animation header (present iff animated)
├── REFR  — Inter-frame tile references (present iff the file uses reuse, Section 4.5)
├── GRUP  — Uniform tile groups (present iff the file declares groups, Section 11)
├── TILE  — Tile data (one or more, repeatable)
├── TILE  — ...
└── FEND  — End marker (required, last, zero-byte payload)
```

ICCP and PROV payloads are the raw profile / manifest bytes,
written verbatim. They are set through the encoder configuration
(`EncoderConfig.icc_profile` / `c2pa_manifest`) or the
`--import-icc` / `--import-prov` options of `wkenc` and
`wkmeta-edit`. A PROV chunk requires the FHDR `HAS_C2PA` flag
(see section 10 rule 12). On lossy encodes the encoder also writes
one META entry, `RATING.QUALITY_SCORE` (the mean per-tile quality
score); `EncoderConfig.write_quality_score` (default on) and
`wkenc --no-quality-score` omit it — with no other metadata this
drops the whole 24 B META chunk.

---

## 2. FHDR Chunk — Frame Header (19 bytes)

| Offset | Size | Field          | Type    | Description |
|--------|------|----------------|---------|-------------|
| 0      | 4    | width          | uint32  | Image width in pixels |
| 4      | 4    | height         | uint32  | Image height in pixels |
| 8      | 1    | bit_depth      | uint8   | 8, 10, or 12 |
| 9      | 1    | cicp_primaries | uint8   | ITU-T H.273 Table 2 |
| 10     | 1    | cicp_transfer  | uint8   | ITU-T H.273 Table 3 (1=BT.709, 13=sRGB, 16=PQ, 18=HLG) |
| 11     | 1    | cicp_matrix    | uint8   | ITU-T H.273 Table 4 |
| 12     | 2    | flags          | uint16  | See flag bits below |
| 14     | 1    | tile_size_log2 | uint8   | Tile size = 2^N, range 6..10 (64..1024) |
| 15     | 2    | max_cll        | uint16  | MaxCLL in nits (0=unspecified) |
| 17     | 2    | max_fall       | uint16  | MaxFALL in nits (0=unspecified) |

### 2.1 FHDR Flags

| Bit | Name           | Description |
|-----|----------------|-------------|
| 0   | LOSSLESS       | Image uses lossless coding |
| 1   | ANIMATED       | File contains animation |
| 2   | ALPHA          | Image has alpha channel |
| 3   | HDR            | Set exactly when bit_depth > 8 or cicp_transfer is 16 (PQ) or 18 (HLG) |
| 4   | TILED          | Image uses tile partitioning |
| 5   | HAS_WKMETA     | META chunk present |
| 6   | HAS_C2PA       | PROV chunk present |
| 7   | FULL_RANGE     | Samples use full range (vs limited) |
| 8   | HAS_INTERFRAME_REF | File contains a REFR chunk (inter-frame tile references, Section 4.5); marker only — an old decoder rejects a REFR file through the chunk itself, not the flag |
| 9   | HAS_GROUPS | File contains a GRUP chunk (uniform tile groups, Section 11); marker only — an old decoder rejects a grouped file through the chunk itself, not the flag |

---

## 3. TILE Chunk

### 3.1 Tile Header (9 bytes)

| Offset | Size | Field           | Type   |
|--------|------|-----------------|--------|
| 0      | 2    | tile_x          | uint16 |
| 2      | 2    | tile_y          | uint16 |
| 4      | 1    | layer_flags     | uint8  |
| 5      | 4    | compressed_size | uint32 |

`layer_flags`: bit0 = has base layer, bit1 = has refinement layers, bit2 = has alpha plane, bit3 = this tile's chroma is YUV420 (only meaningful in layouts V11, V12, V13, V14, and V15; see Section 3.2).

### 3.2 Lossy Tile Payload

1. **Quantization tables**: 64 x uint16 (luma) + 64 x uint16 (chroma)
2. **Block dimensions**: blocks_x (uint16), blocks_y (uint16), chroma_blocks_x (uint16), chroma_blocks_y (uint16)
3. **Layout tag**: uint32 identifying the lossy tile syntax variant
4. **Prediction mode streams**:
   - Layout tag `0x324D4843` stores a `uint16` packed-byte length followed by 4-bit prediction modes packed two per byte.
   - Layout tag `0x334D4843` keeps the packed prediction mode streams and additionally stores packed coefficient-span streams.
   - Layout tag `0x344D4843` keeps the packed prediction modes and coefficient spans, and switches coefficient-table metadata to adaptive serialization.
   - Layout tag `0x354D4843` keeps packed modes, coefficient spans, adaptive coefficient tables, and additionally stores per-plane maximum coefficient extents so fully empty high-frequency contexts can be omitted.
   - Layout tag `0x364D4843` stores one `uint8` syntax-flags field after the layout tag. Bit `0` enables adaptive coefficient-span stream encodings, bit `1` enables per-plane maximum coefficient extents, bit `2` enables split magnitude/sign coefficient coding, bit `3` enables shared chroma coefficient tables, bit `4` enables coefficient-table bank signaling, bit `5` enables single-symbol coefficient-stream elision, bit `6` enables coefficient significance maps, and bit `7` enables adaptive coefficient sign modes.
   - Layout tag `0x374D4843` (V7, adaptive quantization) is identical to `0x364D4843` in every respect, except that two per-block quant-scale streams follow immediately after the syntax-flags byte, before the prediction mode streams: one for luma blocks, one for chroma blocks. Each stream is a sparse list: `count: uint16`, then `count` entries of `(block_index: uint16, scale_index: uint8)`. A block not listed uses scale `1.0`. `block_index` counts blocks in raster order within that plane's grid (`blocks_x * blocks_y` for luma, `chroma_blocks_x * chroma_blocks_y` for chroma). `scale_index` selects a step multiplier from this table (all values exactly representable in binary floating point, so encoder and decoder agree bit-for-bit): `0: 0.5, 1: 0.625, 2: 0.75, 3: 0.875, 4: 1.0, 5: 1.25, 6: 1.5, 7: 2.0`. The effective quant step for a block is `table_step * scale` (floating point), applied at quantize time (deadzone included) and at dequantize time, for all 64 coefficients of that block. The alpha plane has no scale stream; it always uses the tile table. The encoder writes V7 only when at least one luma or chroma block has a scale other than `1.0` or uses the PLANAR prediction mode (13); otherwise it writes V6, so plain tiles pay no overhead and no behavior change. The decoder MUST reject a V7 tile when `count` exceeds the plane's block count, when any `block_index` is out of range or not strictly increasing, or when any `scale_index` exceeds `7`. A V7 tile is rejected by decoders that do not know layout `0x374D4843` (clean failure, never silent garbage); V1–V6 files decode unchanged.
   - Layout tag `0x384D4843` (V8, rANS modes/spans) is identical to `0x374D4843` (V7) in every respect, except that the prediction-mode streams and the coefficient-span streams are rANS-coded instead of packed/adaptive. The two quant-scale streams are present exactly as in V7 (possibly empty, `count: uint16 = 0`). Each rANS stream is written as: a coefficient table (`write_coefficient_table`, previous table null) for the symbol alphabet, then `size: uint32` (LE) giving the byte length of the rANS payload, then the payload (symbols encoded in reverse order, decoded forward). The mode stream alphabet is the 14 prediction modes (`0`–`13`); the span stream alphabet is `0`–`255`. A V8 tile is rejected by decoders that do not know layout `0x384D4843`; V1–V7 files decode unchanged. The encoder chooses V8 per tile when the total rANS-coded mode+span size (all planes, including alpha) is smaller than the packed/adaptive size, so small tiles with few blocks may stay on V6/V7 where the rANS table overhead outweighs the saving.
   - Layout tag `0x394D4843` (V9, superblock quant map) is identical to `0x384D4843` (V8) in every respect, except that one superblock quant map follows immediately after the two per-block quant-scale streams, before the prediction mode streams. A superblock is 64x64 pixels (8x8 blocks). The map is a sparse list: `count: uint16`, then `count` entries of `(superblock_index: uint16, scale_index: uint8)`. A superblock not listed uses scale `1.0`. `superblock_index` counts superblocks in raster order over the superblock grid (`superblocks_x = ceil(blocks_x / 8)`, `superblocks_y = ceil(blocks_y / 8)`). `scale_index` selects a step multiplier from the same table as the per-block scales (`0: 0.5, 1: 0.625, 2: 0.75, 3: 0.875, 4: 1.0, 5: 1.25, 6: 1.5, 7: 2.0`). The map is shared by luma and chroma: a chroma block uses its top-left covered luma block's superblock (in YUV420 a chroma block covers luma blocks `(2bx,2by)..(2bx+1,2by+1)`). The effective quant step for a block is `table_step * scale`, where `scale` is the block's per-block scale when it is non-`1.0` (the seed boost or the Skin scale, §8.2), else the block's superblock scale, else `1.0`. The alpha plane has no scale; it always uses the tile table. The encoder writes V9 only when the control field is enabled and at least one superblock has a scale other than `1.0`; otherwise it writes V8/V7/V6 as before, so plain tiles pay no overhead. The decoder MUST reject a V9 tile when `count` exceeds the superblock count, when any `superblock_index` is out of range or not strictly increasing, or when any `scale_index` exceeds `7`. A V9 tile is rejected by decoders that do not know layout `0x394D4843` (clean failure, never silent garbage); V1–V8 files decode unchanged.

Note: no current version of the reference encoder writes a non-trivial V9 map — the map is written empty (count 0) on V10+ layouts and the V9 tag itself is never emitted, because the superblock policy above is DISABLED (see Section 8.2). The V9 layout remains defined so old files decode.
   - Layout tag `0x3a4d4843` (V10, CCLM) is identical to `0x394D4843` (V9) in every respect, except that the chroma prediction mode stream may contain mode 14 (CCLM, see Section 6). The superblock quant map section is always present in V10 (it may be empty, `count` 0), so the decoder always reads it there, keeping the layout fixed. The encoder writes V10 only when at least one chroma block's RDO picks CCLM; otherwise it writes V9/V8/V7/V6 as before. The mode streams are rANS-coded in V10 (as in V8/V9), with a 15-symbol alphabet (modes 0–14). A V10 tile is rejected by decoders that do not know layout `0x3a4d4843` (clean failure, never silent garbage); V1–V9 files decode unchanged.
   - Layout tag `0x3b4d4843` (V11, per-tile chroma subsampling) is identical to `0x3a4d4843` (V10) in every respect, except that the tile's chroma subsampling is determined by `layer_flags` bit 3 in the tile header (Section 3.1): set means the tile's chroma is YUV420, clear means YUV444. The decoder MUST use the flag and MUST reject a V11 tile whose chroma block dimensions do not match the flagged subsampling. Each 420 tile's chroma is upsampled to the tile's full-resolution region with the same clamped Catmull-Rom bicubic filter as `upsample_420` (Section 9.1), with sample coordinates clamped to the tile's own chroma plane (so a V11 tile decodes independently of its neighbours). The encoder writes V11 for a tile whose chroma is subsampled; a tile that is YUV444 is written as V11 only when its chroma block dimensions are ambiguous (tile width and height both ≤ 8px, where the 444 and 420 block counts coincide), so the flag — not the block counts — decides. A V11 tile is rejected by decoders that do not know layout `0x3b4d4843` (clean failure, never silent garbage); V1–V10 files decode unchanged.
   - Layout tag `0x3c4d4843` (V12, merged coefficient rANS streams) is identical to `0x3b4d4843` (V11) in every respect, except that each coefficient payload carries one merged rANS stream instead of one rANS stream per coefficient position (see items 6–7). The flags byte, the two quant-scale streams, the superblock quant map (always present, possibly empty), the rANS-coded mode and span streams, the CCLM mode, and the per-tile chroma subsampling flag are all exactly as in V11. The encoder writes V12 only when the whole tile is strictly smaller, measured on true bytes (see the v0.2.12 changelog); a tile that does not shrink stays on its lower layout. A V12 tile is rejected by decoders that do not know layout `0x3c4d4843` (clean failure, never silent garbage); V1–V11 files decode unchanged.
   - Layout tag `0x3d4d4843` (V13, prefix-energy tilt) is identical to `0x3c4d4843` (V12) in every respect, except that each luma and chroma magnitude symbol in the merged rANS stream is coded with a tilted table derived from that position's base table (see the tilt rule in item 7); the alpha payload's magnitude symbols use the base tables, exactly as in V12. The tilted tables are NOT serialized: the decoder rebuilds them from the position's base table (already in the file) and the spec-baked multipliers, so a V13 tile costs 0 extra bytes of signalling. The encoder writes V13 at 8-, 10-, and 12-bit and only when the whole tile is strictly smaller than the best lower layout, measured on true bytes (the same promotion accounting as V12). A V13 tile is rejected by decoders that do not know layout `0x3d4d4843` (clean failure, never silent garbage); V1–V12 files decode unchanged.
   - Layout tag `0x3e4d4843` (V14, Haar transform) is identical to `0x3c4d4843` (V12) in every respect, except that every 8x8 block of the tile — luma, chroma, and alpha — is transformed with the Haar wavelet (item 9) instead of the DCT. The encoder writes V14 only at 8-bit, only for a tile classified TextUI by the I90 rule (item 10), and only when the whole tile is strictly smaller than the same tile encoded with DCT, measured on true bytes (winning-only, like the V12/V13 promotion). There is no unmerged Haar layout: a Haar tile always carries the merged rANS coefficient streams and the rANS modes and spans, so the V14 tag alone (0 extra bytes of signalling) selects the transform. A V14 tile is rejected by decoders that do not know layout `0x3e4d4843` (clean failure, never silent garbage); V1–V13 files decode unchanged.
   - Layout tag `0x3f4d4843` (V15, Haar transform + prefix-energy tilt) is identical to `0x3d4d4843` (V13) in every respect, except that every 8x8 block of the tile is transformed with the Haar wavelet (item 9) instead of the DCT. The tilt rule (item 7) applies unchanged to the Haar magnitudes (luma and chroma only; the alpha payload's magnitude symbols use the base tables, exactly as in V12/V13). The encoder writes V15 under the same conditions as V14 (8-bit, TextUI tile, whole tile strictly smaller than the DCT tile), when the tilted Haar payload is strictly smaller than the untilted Haar payload. A V15 tile is rejected by decoders that do not know layout `0x3f4d4843` (clean failure, never silent garbage); V1–V14 files decode unchanged.
   - Layout tag `0x314D4843` is the legacy layout and stores one `uint8` prediction mode per block.
   - One stream is stored for luma blocks and one stream is stored for chroma blocks.
5. **Coefficient span streams**:
   - Layout tag `0x334D4843` stores one packed span stream for luma blocks and one packed span stream for chroma blocks.
   - Layout tag `0x344D4843` keeps the same span signaling.
   - Layout tag `0x354D4843` keeps the same span signaling and stores one `uint8` maximum coefficient extent for luma and one `uint8` extent for chroma immediately after the span streams.
   - Layout tag `0x364D4843` uses the syntax-flags field to choose the span signaling:
     - If syntax flag bit `0` is clear, span streams use the legacy `uint16 packed-byte length + raw 7-bit packed spans` format.
     - If syntax flag bit `0` is set, each span stream starts with a tagged `uint16` header:
       - top bits `00`: raw 7-bit packed span payload, lower 14 bits = payload byte count
       - top bits `01`: single span value repeated for every block, lower 7 bits = span value
       - top bits `10`: run-length payload, lower 14 bits = payload byte count, payload = repeated `(run_length:uint16, span_value:uint8)` tuples
   - Each span is a 7-bit value in the range `0..64` and represents how many zigzag-ordered coefficients are present for the block.
   - Coefficients at positions `>= span` are implicitly zero and are not entropy-coded.
6. **Coefficient-table metadata**:
   - Layout tags `0x314D4843` to `0x334D4843` store dense symbol ranges: `first_symbol`, `last_symbol`, then one `uint16` frequency per symbol in that range.
   - Layout tag `0x344D4843` stores one-byte table encoding tags per coefficient context:
     - `0`: single-symbol table, followed by one `uint16` symbol id
     - `1`: dense range, followed by `first_symbol`, `last_symbol`, and dense `uint16` frequencies
     - `2`: sparse pairs, followed by `pair_count` and repeated `(symbol, frequency)` pairs
     - `3`: dense range, followed by `first_symbol`, `last_symbol`, and dense `uint8` frequencies
     - `4`: sparse pairs, followed by `pair_count` and repeated `(symbol:uint16, frequency:uint8)` pairs
     - `5`: reuse the previous inline adaptive table in the same payload stream; no additional table bytes follow
     - `6`: sparse delta pairs against the previous inline adaptive table, followed by `pair_count` and repeated `(symbol:uint16, delta:int8)` pairs
     - `7`: parametric M3 entry, followed by `z` (`uint16`, zero fraction × 4096), `p1` (`uint16`, magnitude-1 fraction × 4096), `r` (`uint8`, geometric tail ratio × 255), and `max_mag` (`uint16`, largest observed magnitude)
   - Layout tag `0x354D4843` uses the same table encodings, but only serializes coefficient contexts below the stored per-plane maximum coefficient extent.
   - Layout tag `0x364D4843` uses the same table encodings and applies the same per-plane extent omission only when syntax flag bit `1` is set.
   - If syntax flag bit `3` is set, each chroma coefficient context stores a single shared table that is reused for both the Cb and Cr entropy streams at that coefficient position.
   - If syntax flag bit `4` is set, each coefficient payload starts with a table-bank mode byte before any coefficient streams:
     - `0`: inline adaptive tables, one table per coefficient context
     - `1`: one shared adaptive table reused for every coefficient context in the payload
     - `2`: adaptive table bank + packed 4-bit per-context bank indices
     - `3`: adaptive table bank + raw 8-bit per-context bank indices
     - `4`: adaptive table bank + packed 1-bit per-context bank indices
     - `5`: adaptive table bank + packed 2-bit per-context bank indices
   - Table-bank signaling is only valid for layout tag `0x364D4843`, which already implies adaptive coefficient-table serialization.
   - Table encoding `5` is only valid for inline adaptive tables and only after a previous table has already been serialized in the same plane or shared-chroma payload.
   - Table encoding `6` is only valid for inline adaptive tables and only after a previous table has already been serialized in the same plane or shared-chroma payload.
   - Table encoding `7` is only valid for lossy coefficient tables in a table bank (inline or banked mode); the lossless path never writes it. The decoder rebuilds the table from the parameters with `limit` the magnitude limit from the FHDR bit depth and `split` the split magnitude/sign flag: the fitted magnitude at `m` is `z` for `m = 0`, `p1` for `m = 1`, and `rest · (1 − r) · r^(m−2)` for `m ≥ 2`, where `rest = 4096 − z − p1` and `r = r_byte / 255`. Counts are `llround` of the fitted magnitude (split coding) or of half of it on each side of the offset (non-split coding), floored to at least 1 for every magnitude up to `max_mag`, stopping once the table holds 4096 nonzero symbols; the counts are then normalized to the rANS table size of 4096 exactly as for an exact table. The reader rejects `z > 4096`, `p1 > 4096`, `z + p1 > 4096`, or `max_mag > limit`. The encoder rule is winning-only (see the v0.2.10 changelog): an entry is replaced only when the measured total payload shrinks.
   - If syntax flag bit `5` is set and a coefficient context resolves to an adaptive single-symbol table, the context omits the `uint32` rANS byte count and rANS payload entirely. This elision does not apply in layouts V12, V13, V14, and V15: a single-symbol context encodes its symbols in the merged stream at ~0 bits, so no per-position stream bytes exist to omit.
   - In layouts V12, V13, V14, and V15 the per-position coefficient tables are still serialized in position order (with the same table-bank, significance-map, and adaptive-sign rules as V11), all before the single merged rANS stream. The merged section layout per payload is: presence bytes per position in order (shared chroma: Cb then Cr per position), then one `uint32` size + the merged rANS stream, then sign bits per position in order (shared chroma: Cb then Cr per position).
   - If syntax flag bit `6` is set, each coefficient context with active blocks writes a presence stream before the entropy stream:
     - `0`: all active coefficients are zero
     - `1`: all active coefficients are non-zero
     - `2`: raw packed 1-bit presence flags in block decode order
   - If syntax flag bit `7` is set and syntax flag bit `2` is also set, each coefficient payload stores packed 2-bit sign-mode flags before any tables:
     - plane payloads store one mode stream for the luma or alpha coefficient contexts
     - shared chroma payloads store one mode stream for Cb contexts and one for Cr contexts
     - `0`: raw packed sign bits follow the magnitude stream
     - `1`: all decoded non-zero magnitudes are positive, so no sign payload bytes are stored
     - `2`: all decoded non-zero magnitudes are negative, so no sign payload bytes are stored
7. **rANS-coded coefficients**:
   - The coefficient symbol range is bit-depth aware: the magnitude
     limit is `1024 << (bit_depth - 8)`, i.e. `+-1024` at 8-bit, `+-4096`
     at 10-bit, `+-16384` at 12-bit. The limit is derived from the FHDR
     bit depth, which both sides already know, so it is not stored in
     the stream. The 8-bit range is the historical one, so 8-bit files
     are unchanged.
   - Legacy signed coding stores symbols in the range `[-limit, limit]`
     mapped to `[0, 2*limit]` (at 8-bit: `[-1024, 1024]` mapped to
     `[0, 2048]`).
   - If layout tag `0x364D4843` sets syntax flag bit `2`, each coefficient context stores magnitude symbols in the range `[0, limit]` (at 8-bit: `[0, 1024]`), then stores packed sign bits for the non-zero magnitudes in block decode order.
   - The packed sign stream has no explicit byte length; its size is derived from the decoded non-zero magnitude count as `ceil(nonzero_count / 8)`.
   - If syntax flag bit `3` is set, each chroma coefficient context serializes `shared_table + cb_stream + cr_stream` instead of two independent table+stream pairs.
   - If syntax flag bit `5` is set and the coefficient table is single-symbol:
     - signed mode reconstructs that symbol for every active block with no explicit rANS stream bytes
     - split magnitude/sign mode reconstructs the shared magnitude for every active block, then reads packed sign bits only when the magnitude is non-zero
   - If syntax flag bit `6` is set, the entropy stream encodes only coefficients whose presence bit is `1`; zero-valued active blocks are reconstructed from the presence stream without consuming rANS symbols.
   - If syntax flag bit `7` is set and syntax flag bit `2` is also set, the sign-mode flags can suppress the packed sign payload entirely for contexts whose non-zero magnitudes are all positive or all negative.
   - In layout V12 each coefficient payload carries one merged rANS stream for all its coefficient positions instead of one stream per position. The encoder writes the segments in reverse position order (`limit − 1` down to `0`), with the symbols reversed within each segment; the decoder reads them forward (`0` up to `limit − 1`), switching tables at the segment boundaries. The boundaries derive from the already-decoded spans and presence maps, so no extra signalling bytes are stored. A segment with zero symbols is skipped on encode and decodes zero symbols. In a shared-chroma payload, one segment per position holds the Cb symbols followed by the Cr symbols, both under that position's shared table. The merged stream is written as one `uint32` size + the rANS payload (exactly as a single per-position stream is written in V6–V11); an empty payload still carries the 4-byte rANS state, so the merged section is never smaller than 4 bytes.

   **Tilt rule (V13 only).** For a magnitude symbol at coefficient position `p` in a block, let `pg` be 0 for the luma payload and 1 for a chroma payload (Cb and Cr tilt independently, each from its own plane's prefix, under the position's shared base table). Let `band(p)` be 0 for `p = 0` (DC), 1 for `p = 1..5` (LF), 2 for `p = 6..15` (MF), 3 for `p = 16..35` (HF1), 4 for `p = 36..63` (HF2). Let the prefix energy `e` be the sum of |q| over the block's positions below `p` (zigzag order, the stream's own order); its bucket is 0 for `e = 0`, 1 for `e = 1`, 2 for `e = 2..3`, 3 for `e = 4..7`, 4 for `e = 8..15`, 5 for `e >= 16`. Let the magnitude class of a magnitude `m` be 0 for `m = 0`, 1 for `m = 1`, 2 for `m = 2..3`, 3 for `m = 4..7`, 4 for `m = 8..15`, 5 for `m >= 16`. Position `p = 0` uses the base table (no prefix exists). For `p > 0` the tilted table is built from the base table's frequencies `f[m]` (12-bit, summing to 4096) as follows. Let `offset = 1024 << (bit_depth − 8)` (1024 at 8-bit, 4096 at 10-bit, 16384 at 12-bit — the same magnitude limit as the coefficient symbol range above). In the split alphabet (`1 + offset` symbols, magnitudes 0..`offset`): `pm[m] = f[m]/4096 · t[pg][band][bucket][class(m)]`, normalized to sum 1, then `counts[m] = max(1, round(pm[m] · 2^24))` for `pm[m] > 0`, else 0. In the signed alphabet (`2·offset + 1` symbols, values -`offset`..`offset` at symbol value + `offset`): first the magnitude distribution `pmag[m] = P(|m|) · t[pg][band][bucket][class(m)]` with `P(0) = f[offset]/4096` and `P(m) = (f[offset+m] + f[offset-m])/4096` for `m > 0`, normalized to sum 1; then `counts[offset] = max(1, round(pmag[0] · 2^24))` and for `m > 0`, `counts[offset+m] = max(1, round(pmag[m] · f[offset+m]/(f[offset+m]+f[offset-m]) · 2^24))` and `counts[offset-m] = max(1, round(pmag[m] · f[offset-m]/(f[offset+m]+f[offset-m]) · 2^24))`, so the conditional sign split of the base table is preserved. The tilted table is then built from `counts` with `RansTable::build_from_counts` (12-bit). The multipliers `t` are all strictly positive, so a tilted table has exactly the same nonzero support as its base table. The decoder computes the bucket from the already-decoded prefix (decode proceeds in position order, so positions below `p` are known when position `p` is decoded); the encoder computes it from the block's own coefficients. The multipliers (Q24 fixed point, stored value = `t · 2^24`; band 0 is all 1, unused because `p = 0` uses the base table) are:

   ```
   pg=0 (luma):
     band 0 bucket 0: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 1: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 2: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 3: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 4: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 5: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 1 bucket 0: 20588336, 20051048, 15412343, 8578097, 5009180, 3014507
     band 1 bucket 1: 19399770, 19608009, 16145350, 10389087, 6350453, 4566597
     band 1 bucket 2: 19106297, 19143781, 16048788, 11891292, 7879448, 5027221
     band 1 bucket 3: 18912438, 18404498, 15663713, 13926854, 10102147, 7029240
     band 1 bucket 4: 15324985, 15656562, 18803946, 19277010, 18472380, 14466783
     band 1 bucket 5: 8595602, 9051779, 18188531, 33031204, 48900519, 63376689
     band 2 bucket 0: 28335438, 4148023, 503121, 508857, 2396802, 37610620
     band 2 bucket 1: 27258561, 6395116, 387603, 168009, 791352, 12417900
     band 2 bucket 2: 23953702, 12368050, 1293115, 124955, 235423, 3694256
     band 2 bucket 3: 21511273, 16285489, 3044812, 303553, 62165, 975488
     band 2 bucket 4: 19400439, 17939829, 8257979, 1670646, 233272, 488066
     band 2 bucket 5: 13443753, 16897397, 26148611, 30320435, 31148793, 31252356
     band 3 bucket 0: 26252673, 2111319, 198362, 822989, 6126140, 251310965
     band 3 bucket 1: 25937050, 3011777, 125353, 346721, 2580913, 105876096
     band 3 bucket 2: 25088201, 4981136, 343544, 167687, 1248223, 51205530
     band 3 bucket 3: 22249623, 11403819, 1144011, 95565, 474245, 19454815
     band 3 bucket 4: 20789488, 14077848, 3136829, 478271, 136928, 5617170
     band 3 bucket 5: 15553471, 17896945, 20378275, 20891561, 20971163, 20971163
     band 4 bucket 0: 25186411, 3099029, 268888, 3518669, 671010123, 3355050615
     band 4 bucket 1: 25137111, 3392112, 120622, 1578458, 301011951, 1505059754
     band 4 bucket 2: 24847499, 4110143, 66040, 864203, 164803534, 824017671
     band 4 bucket 3: 23819661, 6409767, 74617, 976437, 186206591, 931032953
     band 4 bucket 4: 21965246, 10494250, 443443, 552657, 105391602, 526958009
     band 4 bucket 5: 16127016, 17719361, 18345040, 18359019, 18359019, 18359019
   pg=1 (chroma):
     band 0 bucket 0: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 1: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 2: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 3: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 4: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 0 bucket 5: 16777216, 16777216, 16777216, 16777216, 16777216, 16777216
     band 1 bucket 0: 25104945, 13899338, 6970220, 2772244, 1518670, 930099
     band 1 bucket 1: 19784945, 19645169, 10202145, 4607337, 2000419, 1642227
     band 1 bucket 2: 18707256, 18958588, 13769683, 6755650, 3609298, 3076511
     band 1 bucket 3: 14537585, 18589029, 22143143, 16647038, 9844155, 5626909
     band 1 bucket 4: 9667042, 14741820, 31466134, 39152765, 29275519, 21103227
     band 1 bucket 5: 4562363, 7989097, 26751273, 66905746, 108148250, 129499229
     band 2 bucket 0: 25830880, 4065182, 175546, 237572, 778817, 5648769
     band 2 bucket 1: 23912482, 9257917, 475631, 229888, 502418, 3644045
     band 2 bucket 2: 22034412, 14030169, 1395763, 111376, 146046, 1059276
     band 2 bucket 3: 19567304, 19333534, 4170829, 476666, 97664, 472239
     band 2 bucket 4: 17456788, 20670512, 11845723, 2788103, 553145, 382092
     band 2 bucket 5: 12465076, 14465883, 33118089, 41864302, 43703424, 44069449
     band 3 bucket 0: 20458162, 1653438, 582535, 7621592, 199976045, 2799664632
     band 3 bucket 1: 20351457, 3264372, 335444, 4388783, 115153301, 1612146215
     band 3 bucket 2: 19767239, 8455752, 101232, 1324466, 34751462, 486520464
     band 3 bucket 3: 18699426, 16556383, 314320, 391658, 10276356, 143868979
     band 3 bucket 4: 17776253, 23091475, 945621, 153690, 4032525, 56455353
     band 3 bucket 5: 16110600, 15495859, 23994677, 24294610, 24294610, 24294610
     band 4 bucket 0: 16994626, 8220835840, 3004142, 167772160, 8220835840, 8220835840
     band 4 bucket 1: 17927920, 3345029756, 1222375, 68265913, 3345029756, 3345029756
     band 4 bucket 2: 18266690, 1312663909, 959374, 26789059, 1312663909, 1312663909
     band 4 bucket 3: 18375786, 502621051, 1102038, 10257572, 502621051, 502621051
     band 4 bucket 4: 18272192, 135653563, 2627312, 2768440, 135653563, 135653563
     band 4 bucket 5: 16440255, 20357144, 19925675, 20357144, 20357144, 20357144
   ```
8. **Optional alpha extension**: present when `layer_flags & 0x04` is set. The extension stores 64 x uint16 alpha quantization steps, then an alpha prediction mode stream using the same layout-tag-defined signaling (packed for V1–V7, rANS-coded for V8, V9, V10, V11, V12, V13, V14, and V15), then an alpha coefficient-span stream when the layout tag is `0x334D4843`, `0x344D4843`, `0x354D4843`, `0x364D4843`, `0x374D4843`, `0x384D4843`, `0x394D4843`, `0x3a4d4843`, `0x3b4d4843`, `0x3c4d4843`, `0x3d4d4843`, `0x3e4d4843`, or `0x3f4d4843` (adaptive for V3–V7, rANS-coded for V8, V9, V10, V11, V12, V13, V14, and V15), then an alpha maximum coefficient extent when the layout tag is `0x354D4843` or when layout tag `0x364D4843`, `0x374D4843`, `0x384D4843`, `0x394D4843`, `0x3a4d4843`, `0x3b4d4843`, `0x3c4d4843`, `0x3d4d4843`, `0x3e4d4843`, or `0x3f4d4843` has syntax flag bit `1` set, then one rANS-coded coefficient stream per coefficient position on the full-resolution alpha grid (a single merged stream in V12, V13, V14, and V15, see item 7; the alpha stream is never tilted).

9. **Haar transform (layouts V14 and V15 only)**: instead of the DCT, each 8x8 residual block is transformed with the Haar wavelet, applied separably (rows then columns) with the orthonormal basis below (rows: DC, half-difference, quarter-differences, pair-differences; `s = 1/sqrt(8)`, `r = 1/sqrt(2)`). The basis is orthonormal (max|H·Hᵀ−I| ~ 3e-9, Parseval exact), so the transform preserves energy and the quantization tables (DCT-tuned) and coefficient-stream layout (positions, spans, zigzag order) apply unchanged — only the coefficient values differ. The decoder applies the inverse (transpose) in the same separable order. The quantizer/dequantizer, prediction modes, and RDO are identical to the DCT path; the encoder's RDO measures modes under the Haar transform for Haar tiles, so encoder and decoder agree.
   ```
   row 0:  s  s  s  s  s  s  s  s
   row 1:  s  s  s  s -s -s -s -s
   row 2:  0.5  0.5 -0.5 -0.5  0   0   0   0
   row 3:  0   0   0   0  0.5  0.5 -0.5 -0.5
   row 4:  r -r  0   0   0   0   0   0
   row 5:  0   0   r -r  0   0   0   0
   row 6:  0   0   0   0   r -r  0   0
   row 7:  0   0   0   0   0   0   r -r
   ```
10. **TextUI tile classification (I90 rule, encoder-side only)**: whether a tile is a Haar candidate is decided by the encoder from the full-resolution luma and chroma planes, never signalled in the file (the layout tag alone tells the decoder which transform to use). For each 8x8 block of the tile: `max_grad` is the strongest absolute step between adjacent luma samples (horizontal or vertical); `otsu_sep` is the separation |mean(class1) − mean(class0)| at the best Otsu split of the block's 64 luma values (first-max tie-break); `edge_dens` is the fraction of the block's 112 adjacent luma pairs with |diff| > 32. A block is TextUI when `max_grad >= 150` or (`otsu_sep >= 90` and `edge_dens >= 0.05`), except skin blocks, which never count as TextUI (skin: Cb mean 95–130, Cr mean 131–175, hue atan2(Cb−128, Cr−128) −75..−15 degrees, luma mean 50–220, Cb or Cr std > 2). A tile is a Haar candidate when ANY 256x256 sub-tile of it (aligned to the tile origin, edge sub-tiles smaller) has a TextUI block fraction of at least 0.17. The sub-tile rule is required because text is spatially concentrated: the whole-tile fraction of a mostly-blank page dilutes dense text below any threshold that still excludes photos — measured 2026-12-02 on the corpus (6 photos + 6 text/OOC), re-measured 2026-12-07 after the skin-box fix: at 256 px granularity the photo sub-tile maximum is 0.1607 (unchanged) and the text sub-tile minimum-maximum is 0.2090 (was 0.1807), while at 128 px, 512 px, and 1024 px granularities the two overlapped in the 2026-12-02 measurement. The rule was validated on sharp content only and is fragile under blur; the encoder writes Haar tiles only at 8-bit. A decoder MUST NOT reject a V14/V15 tile whose content the I90 rule would not classify as TextUI — classification is an encoder policy, not a bitstream validity condition.

### 3.3 Lossless Tile Payload

1. **Transform flags**: uint8. Bit 0 = palette mode. Bit 1 = adaptive frequency tables (see below); only valid on the non-palette path. Bit 2 = BEST payload (item 4); only valid on the non-palette path. Bit 3 = wide samples (items 6–7); only valid on the non-palette path, only together with bit 1, and only when the frame's FHDR `bit_depth` is 10 or 12. Bits 4–7 are reserved and must be zero; a decoder MUST reject a tile with reserved bits set, or with bit 1, bit 2, or bit 3 set on the palette path. A decoder MUST reject a lossless tile with bit 3 set in a file whose FHDR `bit_depth` is 8, and a lossless tile with bit 3 clear in a file whose FHDR `bit_depth` is 10 or 12. A decoder MUST reject a palette-path tile (bit 0 set) in a file whose FHDR `bit_depth` is 10 or 12: the palette payload (item 8) is defined for 8-bit samples only.
2. **Predictor mode**: uint8 (0..13). Modes 0..12 are the original predictors (NONE, L, T, TR, TL, AVG_LT, AVG_LTR, AVG_LTL, AVG_TTR, AVG_TTL, AVG_LTRTL, SELECT, CLAMP_ADD); mode 13 is MED, the JPEG-LS median edge detector: if `tl >= max(l, t)` predict `min(l, t)`; else if `tl <= min(l, t)` predict `max(l, t)`; else predict `l + t - tl`. A decoder MUST reject a predictor mode ≥ 14.
3. **Per-channel data**: frequency table + rANS bitstream. When transform-flags bit 1 is clear (legacy), the table is raw: 256 x uint16 frequencies (512 B per channel). When bit 1 is set, the table is written with the adaptive coefficient-table encoding (`write_coefficient_table`, 256 symbols: single-symbol / sparse-pairs / dense-range forms, whichever is smallest). The adaptive form is never more than ~5 B larger than raw per channel and is typically far smaller: on photo residuals most tables are sparse (e.g. mira: 2048 B raw -> 834 B adaptive; the alpha channel alone drops from 512 B to 11 B). Small tiles benefit most — a 64x64 photo tile drops from 4770 B to 3178 B (-33%) because the fixed 2048 B table cost dominated it.
4. **BEST payload (transform-flags bit 2 set)**: after the predictor mode byte, one path byte selects the residual coder for this tile: `0` = PLAIN (item 3, identical to the legacy per-channel data), `1` = GC1, `2` = COMB2-G, `3` = COMB2-X, `4` = RLE. A decoder MUST reject a path byte ≥ 5. The predictor mode byte holds the winning predictor for the chosen path (best-of-3 SELECT/MED/CLAMP_ADD, measured per path; GC1/COMB2 use the GC1-winning predictor, PLAIN/RLE the PLAIN-winning predictor). The encoder rule is winning-only per tile: it tries all four paths (each with its best predictor) and writes the smallest total, including the path byte; a tile where PLAIN wins is written as the legacy payload (bit 2 clear, no path byte), so it pays no overhead.
5. **GC1 (path 1)**: gradient contexts over the residual. For each pixel, the class is a deterministic function of the already-reconstructed causal neighbours of the same channel: `g = |l − tl| + |t − tl|`, class 0 for g = 0, 1 for g = 1, 2 for g = 2–3, 3 for g = 4–7, 4 for g = 8–15, 5 for g = 16–31, 6 for g = 32–63, 7 for g ≥ 64 (neighbours outside the tile are 0, exactly as in the predictor). Per channel: one presence bitmap byte (bit c set iff class c occurs in this tile), then for each present class in order 0..7: a frequency table (adaptive encoding, item 3) + `size: uint32` (LE) + rANS payload, holding the class's residuals in raster order within the class (encoded in reverse order, decoded forward, as in item 3). A decoder MUST reject a tile whose class bitmap is inconsistent with the pixel classes it computes (a pixel whose class has no stream) — such a file is corrupt. **COMB2-G (path 2)**: GC1 for all four channels (same layout as path 1). **COMB2-X (path 3)**: GC1 for channels 0, 1, 3; channel 2 (B−G) is conditioned on the signed residual of channel 0 (R−G) at the same pixel: class 0 for residual 0, classes 1–7 for positive residuals with |r| bins 1–8, 9–16, 17–24, 25–32, 33–40, 41–48, 49+, classes 8–14 for the same bins with negative sign. Channel 2 carries a 2-byte presence bitmap (LE, bits 0–14; bit 15 must be zero — a decoder MUST reject a tile with bit 15 set), then per present class the same table + size + payload as GC1. Channel 0's residuals are decoded before channel 2's, so the classes are known when channel 2 is read. **RLE (path 4)**: zero-run coding over the residual. Per channel: a run stream then a value stream, each a frequency table (adaptive encoding) + `size: uint32` (LE) + rANS payload. The run stream holds one token per run: while scanning residuals in raster order, count zeros `rl`; on a non-zero value `v`, emit escape tokens `255` while `rl ≥ 255` (subtracting 255 each time), then the token `rl` (< 255) followed by `v` in the value stream; a trailing run of zeros (if any) is emitted the same way with no following value. The decoder rebuilds residuals by reading run tokens: token `255` adds 255 to the pending run; any other token emits `pending + token` zeros, then (unless the tile is complete) one value from the value stream. A decoder MUST reject a tile whose runs produce more than `width × height` residuals, whose run-token count exceeds `width × height + (width × height) / 255 + 2`, or whose value stream is exhausted before the tile is complete.
6. **Wide samples (transform-flags bit 3 set)**: the lossless payload for a frame whose FHDR `bit_depth` is 10 or 12. Samples are uint16 in `[0, 2^bd − 1]` where `bd` is the FHDR `bit_depth` (1023 at 10-bit, 4095 at 12-bit). The predictor modes of item 2 operate on uint16 neighbours (neighbours outside the tile are 0, exactly as in item 2) with all intermediate arithmetic in int32 or wider: NONE returns 0; L/T/TR/TL return the neighbour; the AVG modes use the item-2 formulas `(l + t + 1) / 2`, `(l + t + tr + 1) / 3`, `(l + tl + 1) / 2`, `(t + tr + 1) / 2`, `(t + tl + 1) / 2`, `(l + t + tr + tl + 2) / 4` with integer division; SELECT picks by `p = l + t − tl` exactly as in item 2; CLAMP_ADD clamps `l + t − tl` to `[0, 2^bd − 1]`; MED is the item-2 median rule on uint16 neighbours. `subtract_green` is modulo `2^bd`: channel 0 holds `(R − G) mod 2^bd`, channel 2 holds `(B − G) mod 2^bd`, channels 1 (G) and 3 (A) are unchanged; the inverse adds modulo `2^bd`. The residual of a pixel is `(sample − prediction) mod 2^bd`, a uint16 symbol in `[0, 2^bd − 1]`; reconstruction is `sample = (prediction + residual) mod 2^bd`. Per-channel data (item 3) uses the same layout with the alphabet widened: each frequency table uses the adaptive coefficient-table encoding with `num_symbols = 2^bd` (1024 at 10-bit, 4096 at 12-bit); the raw legacy form (bit 1 clear) is not defined for wide samples, so bit 1 MUST be set (item 1). The encoder MUST NOT write encoding 7 (ParametricM3) in a lossless frequency table. The rANS stream format is unchanged (table + `size: uint32` (LE) + payload, symbols encoded in reverse order, decoded forward).
7. **Wide BEST payload (transform-flags bits 2 and 3 set)**: after the predictor mode byte, one path byte selects the residual coder for this tile, exactly as in item 4: `0` = PLAIN (item 6, identical to the per-channel data), `1` = GC1, `2` = COMB2-G, `3` = COMB2-X, `4` = RLE. A decoder MUST reject a path byte ≥ 5. The predictor mode byte holds the winning predictor for the chosen path (best-of-3 SELECT/MED/CLAMP_ADD, measured per path). GC1 classes are computed from the reconstructed uint16 neighbours with bit-depth-normalized gradients: let `g = |l − tl| + |t − tl|` and `s = g >> (bd − 8)`; class 0 for `s = 0`, 1 for `s = 1`, 2 for `s = 2–3`, 3 for `s = 4–7`, 4 for `s = 8–15`, 5 for `s = 16–31`, 6 for `s = 32–63`, 7 for `s ≥ 64` (the item-5 class table applied to the normalized gradient, so the same physical content falls in the same class at every bit depth). The presence bitmap and per-class streams are exactly as in item 5, and a decoder MUST reject a tile whose class bitmap is inconsistent with the classes it computes. COMB2-G is GC1 for all four channels. COMB2-X is GC1 for channels 0, 1, 3; channel 2 is conditioned on the signed residual of channel 0 at the same pixel: `sr = r` if `r < 2^(bd−1)`, else `r − 2^bd`; let `a = |sr| >> (bd − 8)`; class 0 for `sr = 0`; classes 1–7 for positive `sr` with bin `0` if `a = 0`, else `min((a − 1) / 8, 6)`; classes 8–14 for negative `sr` with the same bin. Channel 2 carries a 2-byte presence bitmap (LE, bits 0–14; bit 15 must be zero — a decoder MUST reject a tile with bit 15 set), then per present class the same table + size + payload as GC1. Channel 0's residuals are decoded before channel 2's. RLE is exactly as in item 5: the run stream holds byte tokens (escape `255`) unchanged; the value stream holds non-zero residual symbols over the wide alphabet (frequency table with `num_symbols = 2^bd`). The item-5 rejection rules for RLE apply unchanged. The encoder rule is winning-only per tile, exactly as in item 4: it tries all four paths (each with its best predictor) and writes the smallest total, including the path byte; a tile where PLAIN wins is written with bit 2 clear (no path byte), so it pays no overhead beyond the wide payload itself.
8. **Palette payload (transform-flags bit 0 set, 8-bit only)**: after the transform-flags byte and the predictor mode byte (present but ignored on the palette path), the payload is: `count: uint16` (1..256; a decoder MUST reject 0 or > 256), then `count` × `uint32` colors, each color stored as 4 bytes in R, G, B, A order, then `token_count: uint32`, then that many LZ tokens. Each token starts with a 1-byte type: `0` = LITERAL, followed by 1 literal byte (an index into the palette); `1` = BACKREFERENCE, followed by `distance: uint16` + `length: uint16`; any other type value is rejected. A decoder MUST reject a token count larger than the remaining payload, a backreference reaching before the start of the output, a token stream producing fewer or more than `width × height` indices, and any index ≥ `count` (the entries of the 256-entry palette beyond `count` were never read from the file and must never be used). This payload is defined for 8-bit samples only (v1: no wide palette — see the v0.2.16 changelog); a decoder MUST reject a palette-path tile in a file whose FHDR `bit_depth` is 10 or 12 (item 1).

---

## 4. ANIM Chunk — Animation

| Offset | Size | Field           | Type   |
|--------|------|-----------------|--------|
| 0      | 4    | frame_count     | uint32 |
| 4      | 2    | loop_count      | uint16 (0=infinite) |
| 6      | 4    | background_rgba | uint32 |

Followed by `frame_count` frame entries (16 bytes each):

| Offset | Size | Field      | Type   |
|--------|------|------------|--------|
| 0      | 2    | delay_ms   | uint16 |
| 2      | 1    | blend_mode | uint8 (0=OVER, 1=SOURCE) |
| 3      | 1    | disposal   | uint8 (0=keep, 1=restore-bg) |
| 4      | 2    | rect_x     | uint16 |
| 6      | 2    | rect_y     | uint16 |
| 8      | 2    | rect_w     | uint16 |
| 10     | 2    | rect_h     | uint16 |
| 12     | 4    | tile_offset| uint32 |

### 4.1 Frame-to-tile mapping

Each frame owns a consecutive run of TILE chunks, in file order.
`tile_offset` is the index of the first TILE chunk owned by the frame
in the file's TILE chunk list (not a byte offset). The number of TILE
chunks owned by frame k is the difference between its `tile_offset`
and the next frame's `tile_offset`; the last frame owns the TILE
chunks from its `tile_offset` to the end of the TILE list. The first
frame's `tile_offset` MUST be 0, offsets MUST be non-decreasing, and
every offset MUST NOT exceed the number of TILE chunks in the file.
A frame MAY own zero TILE chunks: its `tile_offset` then equals the
next frame's `tile_offset` (or the number of TILE chunks, for the
last frame), and its rectangle's tile grid is covered entirely by
references (Section 4.5). Every TILE chunk belongs to exactly one
frame (the offset ranges partition the TILE list), and no TILE chunk
belongs to no frame. A decoder MUST reject a file whose offsets
violate any of these rules.

A frame's tiles are its owned TILE chunks plus its referenced
positions (Section 4.5): the tile coordinates of a frame's owned
chunks and references MUST cover the tile grid of its rectangle
exactly once. A TILE chunk is never shared between frames: a
reference does not point at a chunk, it points at a canvas tile
position (Section 4.5), and the referenced tile resolves to the
canvas pixels at that position as the canvas stands before the
frame is composited. In version 1 (files without REFR) there is no
inter-frame reference: frames are independent.

### 4.2 Frame rectangles

A frame's rectangle (`rect_x`, `rect_y`, `rect_w`, `rect_h`) MAY be
smaller than the canvas (a sub-frame); it MUST lie inside the canvas
(`rect_x + rect_w <= width`, `rect_y + rect_h <= height`) and have
non-zero width and height. The rectangle MUST be aligned to the tile
grid: `rect_x` and `rect_y` MUST be multiples of the tile size, and
`rect_w` and `rect_h` MUST be multiples of the tile size, except where
the rectangle reaches the canvas edge — there the width or height MAY
be the smaller remainder (`rect_x + rect_w == width` or
`rect_y + rect_h == height`). A decoder MUST reject a rectangle that
violates any of these rules.

### 4.3 Compositing

The canvas starts filled with `background_rgba`. `background_rgba` is
0xRRGGBBAA: red in the most significant byte, alpha in the least
significant byte. For each frame in
order, the frame's rectangle is composited onto the canvas according
to its `blend_mode`: OVER (0) alpha-blends the frame's pixels over
the canvas; SOURCE (1) replaces the canvas pixels in the rectangle
with the frame's pixels. After the frame's `delay_ms` has elapsed,
its `disposal` applies: keep (0) leaves the frame's pixels on the
canvas for the next frame; restore-bg (1) restores the rectangle to
`background_rgba`.

### 4.4 Validity

An ANIM payload MUST have `frame_count >= 1`, and every frame entry
MUST have `blend_mode` and `disposal` in {0, 1}. A decoder MUST
reject an ANIM payload that violates either rule. A valid animated
file is one whose ANIM payload satisfies this section, whose
`tile_offset` values satisfy Section 4.1, and whose every frame's
TILE chunks plus REFR references cover its rectangle's tile grid
exactly once — except for a lossless frame, which MAY instead have
exactly one TILE chunk at (0, 0) holding the whole frame and no
references, in which case its rectangle MUST be the full canvas.

### 4.5 REFR Chunk — Inter-Frame Tile References (v0.2.11)

A file that uses inter-frame tile reuse carries exactly one REFR
chunk, required (chunk flags 0), placed after ANIM and before the
first TILE chunk. A file without a REFR chunk is a version-1
animated file and remains valid.

Payload: for each frame k = 1..frame_count-1, in order, one section:

| Offset | Size | Field | Type |
|--------|------|-------|------|
| 0      | 2    | count | uint16 — number of references in frame k |

followed by `count` entries, each 6 bytes:

| Offset | Size | Field         | Type   |
|--------|------|---------------|--------|
| 0      | 2    | tile_index    | uint16 — target tile index in the frame's rect grid, row-major |
| 2      | 2    | src_tx        | uint16 — source canvas tile-grid x (tile units, as TileHeader.tile_x) |
| 4      | 2    | src_ty        | uint16 — source canvas tile-grid y (tile units, as TileHeader.tile_y) |

After the last frame's entries the payload MUST end: trailing bytes
are rejected. `count` is a uint16, so a frame may reference at most
65535 tiles; a larger grid writes the remaining tiles as owned
chunks. Frame 0 has no section (it has no earlier frame to refer
to — the canvas before frame 0 is only the background fill, and
frame 0 must be written in full).

Semantics: a reference (`tile_index`, `src_tx`, `src_ty`) says the
tile at that position in frame k's rectangle is the canvas pixels
at the canvas tile position (`src_tx`, `src_ty`), as the canvas
stands before frame k is composited — that is, after frames 0..k-1
have been composited onto it in order, with the disposal of each
of those frames already applied (Section 4.3). The referenced
pixels are pasted as the frame's own pixels at the target position,
and the frame's `blend_mode` and `disposal` then apply to them
exactly as to any other tile of the frame. Resolution reads only
the canvas before frame k: it never reads a TILE chunk, never
depends on which frame painted a pixel, and never depends on any
disposal that has not yet applied — disposal is already reflected
in the canvas by definition.

Why this definition is correct. Blending is a function of
(`src`, `dst`) with `dst` fixed to the canvas pixel at the target
position: OVER blends `src` over `dst`, SOURCE replaces `dst`
with `src`. If the substituted `src` (the canvas pixel at the
source position) is RGBA-identical to the true `src` (the tile's
decoded pixels), the compositing result is identical — for OVER
with any alpha, and for SOURCE. The canvas is defined
post-disposal, so a disposal can never change what a reference
means: the reference always sees the canvas its frame will be
composited onto.

An encoder MUST only emit a reference when the tile's DECODED
pixels (the reconstruction obtained by decoding the tile's own
intra payload) are RGBA bit-identical to the canvas pixels at the
source position. Source-pixel equality alone is NOT the predicate:
with lossy encoding the canvas holds reconstructions of earlier
frames, so a source pixel almost never equals the canvas pixel
(quantization error), and emitting on source equality would change
the decoded frame against the version-1 baseline. The decoded
pixels of a reused tile are exactly the canvas pixels by the
predicate, so a reference is bit-exact against the version-1
baseline: it cannot change PSNR. For lossless frames the decoded
pixels equal the source pixels, so the distinction vanishes. (An
encoder MAY additionally emit a reference when the SOURCE pixels
equal the canvas pixels — the decoded frame would then hold exact
source pixels instead of the lossy reconstruction, improving PSNR
— but that breaks bit-exactness against the baseline and is NOT
part of this version; it needs its own decision.)

A decoder MUST reject a file that violates any of these rules
(all failures are hard failures, never wrong pixels):
1. The source canvas tile position is outside the canvas tile
   grid (`src_tx` >= ceil(width / tile_size) or `src_ty` >=
   ceil(height / tile_size)).
2. The source tile's dimensions differ from the target tile's
   dimensions (edge tiles are narrower/shorter; the source
   dimensions come from the canvas geometry at (`src_tx`,
   `src_ty`) and must equal the target position's width and
   height exactly).
3. The target `tile_index` is outside the frame's rect grid, or a
   position is covered twice (by two references, or by an owned
   chunk and a reference).
4. A frame owns zero TILE chunks and has zero references while
   its rectangle is non-empty.
5. The REFR chunk itself is malformed: more than one REFR chunk;
   REFR not placed after ANIM and before the first TILE chunk;
   a per-frame count larger than the frame's rect grid; or a
   REFR chunk in a file with `frame_count == 1`.
6. Flag inconsistency: `HAS_INTERFRAME_REF` (Section 2.1, bit 8)
   set without a REFR chunk, or a REFR chunk without the flag.

Rules that do NOT exist under the canvas definition, and why:
there is no frame-order rule (a reference cannot point at the
same frame, a later frame, or itself — the source is always the
canvas before the frame, so a cycle is inexpressible); no
transitivity rule (each entry is an independent canvas position,
never a pointer to another reference); and no whole-frame-chunk
rule (the source is canvas pixels, not a chunk — a lossless
single-tile whole-frame chunk still paints the canvas, and its
positions are valid sources like any other).

A decoder that does not know REFR rejects a file that uses it
cleanly, through two independent paths: the REFR chunk is required,
so the unknown-required-chunk rule (Section 10 rule 4) rejects it;
and even if it were skipped, the old coverage rule would reject the
file, because a frame that relies on references owns fewer TILE
chunks than its grid. A file without REFR is unaffected: it decodes
exactly as before.

---

## 5. rANS Entropy Coding

### 5.1 Parameters

- State: 32-bit unsigned integer
- Lower bound (L): 2^23 = 8388608
- Byte emit/consume (b): 2^8 = 256
- Upper bound: L × b = 2147483648
- Precision: 12 bits (frequency table sums to 4096)

### 5.2 Encoding

```
encode(state, freq, cum_freq):
    upper_bound = (L * b / M) * freq
    while state >= upper_bound:
        emit(state & 0xFF)
        state >>= 8
    state = (state / freq) * M + (state % freq) + cum_freq
```

### 5.3 Decoding

```
decode(state, table):
    cum_freq = state % M
    symbol = lookup(cum_freq)  // binary search or table lookup
    state = freq * (state / M) + (state % M) - sym.cum_freq
    while state < L:
        state = (state << 8) | read_byte()
    return symbol
```

### 5.4 Frequency Normalization

Frequencies are normalized to sum to M = 2^12 = 4096 using the FSE "spread" algorithm:
1. Scale all counts proportionally
2. Ensure every non-zero symbol gets freq ≥ 1
3. Adjust the most frequent symbol to make the total exact

### 5.5 Context Usage

- **Lossy mode**: 64 separate rANS tables per plane (one per DCT coefficient position in zigzag order). 3 planes (Y, Cb, Cr) = 192 total contexts.
- **Lossless mode**: GC1 gradient contexts (Section 3.3 item 5): 8 classes from `|l − tl| + |t − tl|` over the causal reconstructed neighbours, one rANS table+stream per class per channel per tile. (Corrected in v0.2.12: the earlier text described a 3×3 context hash with up to 12 context sets via an entropy image, which no code ever implemented.)

---

## 6. Intra Prediction Modes

| Mode | Name    | Description |
|------|---------|-------------|
| 0    | DC      | Mean of 8 above + 8 left pixels |
| 1    | V       | Copy above row |
| 2    | H       | Copy left column |
| 3    | TM      | left[r] + above[c] - above_left |
| 4    | DC_LEFT | Mean of left column only |
| 5    | DC_TOP  | Mean of above row only |
| 6    | DC_128  | Mid-value constant (128/512/2048) |
| 7    | D45     | 45° diagonal |
| 8    | D135    | 135° diagonal |
| 9    | D117    | ~117° vertical-right |
| 10   | D153    | ~153° horizontal-down |
| 11   | D207    | ~207° horizontal-up |
| 12   | D63     | ~63° vertical-left |
| 13   | PLANAR  | HEVC-style planar: `pred[r][c] = ((7-c)*left[r] + (c+1)*above[7] + (7-r)*above[c] + (r+1)*left[7] + 8) >> 4` (integer arithmetic, exact). A smooth 2D ramp is predicted as a ramp, so the slope survives even when the residual quantizes to zero. Only valid in layout V7 or later (`0x374D4843` (V7) through `0x3f4d4843` (V15)); a decoder MUST reject mode 13 in any earlier layout. (Corrected in v0.2.17: the text previously listed V7–V11 only, but the decoder accepts PLANAR in V12–V15 as well — `src/core/lossy_tile_decode.cpp:94-96,308-309` — and the v0.2.12/v0.2.13 changelogs state V12/V13 are V11 'in every other respect'.) The encoder selects it through the quantization-aware RDO (section 8.2), which measures each mode's cost after quantization; under the old unquantized RDO it was disabled because it regressed photos.
| 14   | CCLM    | Cross-component linear model (chroma only): `pred[i] = clamp((a * luma_recon[i] + b) >> 8, 0, max_val)`, where `luma_recon` is the co-located reconstructed luma block (8x8; in YUV420 the 16x16 luma region downsampled to 8x8 by averaging each 2x2, rounded to nearest) and `(a, b)` are Q8 fixed-point parameters derived from the neighbouring reconstructed luma/chroma samples (the 8 above + 8 left + corner pairs) by integer least squares: `a = clamp(cov*256/var, -512, 512)`, `b = (sum_c*256 - a*sum_l)/n`, with `var = n*sum_ll - sum_l^2` and `cov = n*sum_lc - sum_l*sum_c` over the neighbour pairs; when the neighbour luma variance is ~0 the slope is 0 and `b` is the neighbour chroma mean. Neighbour luma samples are downsampled the same way in YUV420 (the above chroma row corresponds to luma rows `2*by0-2..2*by0-1` averaged; the left chroma column to luma cols `2*bx0-2..2*bx0-1` averaged). A block with no neighbours at all (top-left corner) predicts flat mid-grey (128). Only valid for chroma blocks in layout V10 or later (`0x3a4d4843` (V10) through `0x3f4d4843` (V15)); a decoder MUST reject mode 14 in a luma mode stream or in any layout below V10. (Corrected in v0.2.17: the text previously listed V10/V11 only, but the decoder accepts CCLM in V12–V15 as well — `src/core/lossy_tile_decode.cpp:93-94,303` — and the v0.2.12/v0.2.13 changelogs state 'CCLM allowed' in V12/V13.) The encoder selects it through the quantization-aware RDO (section 8.2), with a ~6-bit mode-signalling charge so it only wins when its coefficient saving exceeds the mode-stream cost. Measured 2026-11-14 (6 benchmark photos): q75 files -1.87%, q85 -1.30%, PSNR within 0.01 dB everywhere; the largest win is horizon (-7.9% q75, -4.5% q85, sky/sea gradients with strong luma-chroma correlation). The chroma residual energy falls 41–59% under a per-block optimal fit (upper bound; the neighbour-derived fit achieves less), and chroma coefficient data is ~34% of a tile.

---

## 7. WKMETA Chunk — Structured Metadata

### 7.1 Envelope

| Offset | Size | Field        | Type   |
|--------|------|--------------|--------|
| 0      | 1    | wkmeta_version | uint8 (= 0x01) |
| 1      | 2    | entry_count  | uint16 |

### 7.2 Entry Format

| Offset | Size | Field        | Type   |
|--------|------|--------------|--------|
| 0      | 1    | namespace_id | uint8  |
| 1      | 2    | tag_id       | uint16 |
| 3      | 1    | type_id      | uint8  |
| 4      | 4    | value_size   | uint32 |
| 8      | N    | value        | value_size bytes |

`value_size` is authoritative for framing: an entry occupies exactly
8 header + `value_size` bytes. A decoder MUST reject a chunk whose
entry claims bytes past the chunk end, and MUST reject an entry whose
value does not consume exactly `value_size` bytes (fixed-size types
must match their section 7.4 size exactly). An ARRAY of
variable-length elements may leave padding at the end of its declared
value. An entry whose type is unknown, or whose value is malformed
for its type, MUST be preserved verbatim (header + declared value
bytes) so a later serialize writes back exactly the same bytes
(conformance rule 7).

### 7.3 Namespace Table

| ID   | Name     | Description |
|------|----------|-------------|
| 0x01 | CAPTURE  | Camera/capture device parameters |
| 0x02 | GEO      | Geographic location and motion |
| 0x03 | TIME     | Temporal metadata |
| 0x04 | RIGHTS   | Copyright, licensing, attribution |
| 0x05 | CONTENT  | Semantic content description |
| 0x06 | ANIM     | Animation-level metadata |
| 0x07 | REGION   | Spatial regions of interest |
| 0x08 | DEVICE   | Device and software environment |
| 0x09 | RATING   | Quality, audience, content ratings |
| 0x0A | CUSTOM   | Application-defined |
| 0x0B | PROV_REF | Reference into PROV chunk |

### 7.4 Type Table

| ID   | Name     | Size | Description |
|------|----------|------|-------------|
| 0x01 | UINT8    | 1    | Unsigned 8-bit |
| 0x02 | UINT16   | 2    | Unsigned 16-bit LE |
| 0x03 | UINT32   | 4    | Unsigned 32-bit LE |
| 0x04 | UINT64   | 8    | Unsigned 64-bit LE |
| 0x05 | INT32    | 4    | Signed 32-bit LE |
| 0x06 | FLOAT32  | 4    | IEEE 754 single |
| 0x07 | FLOAT64  | 8    | IEEE 754 double |
| 0x08 | RATIONAL | 8    | 2× INT32 (num, den) |
| 0x09 | LSTR     | var  | BCP-47 tag (uint8 len + bytes) + UTF-8 text |
| 0x0A | STR      | var  | UTF-8 string, no null terminator |
| 0x0B | BYTES    | var  | Raw byte array |
| 0x0C | ARRAY    | var  | uint16 count + uint8 element_type + elements |
| 0x0D | STRUCT   | var  | uint16 field_count + nested entries |
| 0x0E | TS64     | 8    | Unix timestamp, microseconds, uint64 |
| 0x0F | UUID     | 16   | RFC 4122 UUID |

### 7.5 GEO Namespace Tags

| Tag    | Name          | Type    | Description |
|--------|---------------|---------|-------------|
| 0x0001 | GEO_LAT       | FLOAT64 | WGS-84 latitude (+N, decimal degrees) |
| 0x0002 | GEO_LON       | FLOAT64 | WGS-84 longitude (+E, decimal degrees) |
| 0x0003 | GEO_ALT       | FLOAT32 | Altitude metres above WGS-84 ellipsoid |
| 0x0004 | GEO_HPOS_ERR  | FLOAT32 | Horizontal positioning error 1σ metres |
| 0x0005 | GEO_VPOS_ERR  | FLOAT32 | Vertical positioning error 1σ metres |
| 0x0006 | GEO_SPEED     | FLOAT32 | Ground speed m/s |
| 0x0007 | GEO_HEADING   | FLOAT32 | True heading 0..360° |
| 0x0008 | GEO_PITCH     | FLOAT32 | Device pitch -90..+90° |
| 0x0009 | GEO_ROLL      | FLOAT32 | Device roll -180..+180° |
| 0x000A | GEO_COUNTRY   | STR     | ISO 3166-1 alpha-2 |
| 0x000B | GEO_REGION    | STR     | ISO 3166-2 code |
| 0x000C | GEO_CITY      | LSTR    | City name (localized) |
| 0x000D | GEO_SUBLOC    | LSTR    | Sub-location |
| 0x000E | GEO_PLACE_NAME| LSTR    | Human-readable place name |
| 0x000F | GEO_WHAT3WORDS| STR     | what3words address |
| 0x0010 | GEO_PLUS_CODE | STR     | Open Location Code |
| 0x0011 | GEO_CAPTURE_TS| TS64    | UTC capture timestamp |
| 0x0012 | GEO_DEST_LAT  | FLOAT64 | Destination latitude |
| 0x0013 | GEO_DEST_LON  | FLOAT64 | Destination longitude |

*(Complete tag listings for all namespaces follow the same pattern as documented in wkmeta.hpp)*

### 7.6 REGION Namespace Tags

Region annotations are stored as a STRUCT value (one STRUCT per
region, under namespace REGION). String fields accept STR or LSTR on
read.

| Tag    | Name          | Type             | Description |
|--------|---------------|------------------|-------------|
| 0x0001 | NAME          | LSTR             | Region name |
| 0x0002 | TYPE          | UINT8            | Application-defined region type |
| 0x0003 | ROLE          | STR              | Role of the region (e.g. `subject`) |
| 0x0004 | RECT_NORM     | ARRAY of 4 FLOAT32 | Normalized rect (x, y, w, h), 0..1 |
| 0x0005 | CONFIDENCE    | FLOAT32          | Detection confidence, 0..1 |
| 0x0006 | PERSON_NAME   | LSTR             | Name of the person in the region |
| 0x0007 | PERSON_ID     | UUID             | Identity of the person |
| 0x0008 | OBJECT_CLASS  | STR              | Object class label |
| 0x0009 | CREATOR       | STR              | Who created the annotation |

Region annotations are written as STRUCT values, never as flat
REGION entries: a flat entry (e.g. `REGION.CONFIDENCE` on its own)
is not a region and is not read by `get_regions()`. The command-line
tools build the STRUCT from individual `--set REGION.*` options,
merging each field into the first STRUCT entry (creating it, with
tag 0x0001, when the file has none) and leaving any other STRUCT
entries untouched. Value formats on the command line: `RECT_NORM`
as `x,y,w,h` (each 0..1), `CONFIDENCE` as a decimal 0..1, `TYPE` as
an integer 0..255, `PERSON_ID` as an 8-4-4-4-12 hex UUID.

### 7.7 Compressed META payloads

A META chunk whose chunk flags byte has bit 3 set (`CHUNK_FLAG_META_COMPRESSED`) holds a zlib-compressed (RFC 1950, DEFLATE) form of the Section 7.1 envelope, not the envelope itself. The writer MUST compress only when the compressed form is strictly smaller than the raw payload; otherwise it writes the raw payload with the bit clear. The bit costs no bytes of its own (it lives in the existing flags byte), so any strict saving is a net win, and small payloads stay raw.

A decoder MUST decompress the payload before parsing when the bit is set, and MUST reject the file when the payload is not a valid zlib stream, has trailing bytes after the stream, or would expand past 16 MiB (a decompression bomb bound; real META payloads are kilobytes). A decoder that does not know the bit rejects the file cleanly anyway: it feeds the compressed bytes to the Section 7.2 parser, whose first check (wkmeta_version must be 0x01) fails on any zlib stream (first byte 0x78 for the usual window sizes, never 0x01).

ICCP and PROV chunks are never compressed. The container version is unchanged (0x0001).

---

## 8. DCT and Quantization

### 8.1 Transform

8×8 block DCT-II computed directly from a precomputed 8×8 cosine
table (`cos(pi * (2n+1) * k / 16)`, orthonormal scaling
α(0) = 1/√8, α(k) = 1/2), applied as a dense 8-point dot product
per coefficient. 2D separable: rows then columns (forward), columns
then rows (inverse). This is intentionally the straightforward
direct form, not the AAN fast algorithm: the transform is not the
bottleneck, and the direct form keeps forward and inverse exact
inverses of each other.

### 8.2 Quantization

64-element per-frequency tables derived from JPEG base tables with quality scaling:
- Quality < 50: scale = 5000 / quality
- Quality ≥ 50: scale = 200 - 2 × quality
- Bit depth scaling: Q10 = Q8 × 4, Q12 = Q8 × 16
- Base-table cap: the JPEG base value is capped at 40 before quality scaling (both luma and chroma). Without the cap, the large high-frequency base values (up to 121) resonate with the near-integer DCT coefficients of photo blocks, so the rounding error is not monotonic in the step size and PSNR falls as quality rises (measured 2026-11-13: mira q75 55.15 dB -> q80 44.77 dB; a single 8x8 block's luma SSE went 5.4 -> 834.8 because q75's steps divide its coefficients almost exactly while q80's do not). The cap keeps PSNR and file size monotonic in quality (verified q50..q100 on mira/ember/horizon). Encoder-side only: the capped tables are what get written into the file, so old files decode unchanged.
- Luma and chroma table shape: after the nominal step is computed, the luma table is reshaped per position by `new[i] = lround(pass2[i] * built[i] / nominal75[i])`, where `pass2` is the measured q50 size table `[8, 5, 6, 8, 10, 8, 12, 11, 10, 11, 14, 12, 12, 14, 19, 31, 10, 10, 9, 9, 10, 16, 14, 14, 11, 16, ...]` (7 entries of 16, then 32 entries of 14), `nominal75` is the nominal q75 luma table, and `built[i]` is the unshaped step at the tile's (possibly quality-adapted) quality. The chroma table is reshaped by `new[i] = lround(built[i] * pass2c[i] / nominalC75[i])`, where `pass2c` is the measured q50 size chroma table `[6, 6, 6, 8, 6, 6, 8, 7, 8, 10, 14, 11, 10, 11, 14, 15, 15, 14, 14, 15, 15, 15, 15, 15, 19, ...]` (8 entries of 19, then 32 entries of 15) and `nominalC75` is the nominal q75 8-bit chroma table. The two formulas must not be unified: the nominal chroma table does not scale by exactly 4/16 with bit depth (truncation), so scaling the chroma fit by the bit-depth multiplier would silently smooth chroma by up to 20% at 12-bit. The luma shape is equivalent to band multipliers x1.25 on zigzag 4-15; the chroma shape to x1.25 on DC and zigzag 8-63. Both are applied as ratios/multipliers against the nominal table so that quality-adapted tiles reproduce the measured table exactly: plain multipliers round differently there (ember's tile at q~77.7: luma zigzag 4/8 give 6 instead of 8; at q~81.8: chroma zigzag 1/2 give 3 instead of 4). The alpha plane keeps the unshaped luma table. Measured 2026-11-26 (encoder-side coordinate descent, 6 benchmark photos + 3 out-of-corpus images, q50, 8-bit, size criterion with ramp constraints; replaces the q75 pass-2 table of 2026-11-25): q50 files 497,014 B vs 531,411 B (-6.47%) at mean dPSNR vs the quality knob +0.02 dB, wins 4/6 corpus; q75 923,865 B vs 981,427 B (-5.87%), dPSNR +0.07 dB, wins 4/6; q85 1,566,934 B vs 1,693,082 B (-7.45%), dPSNR +0.02 dB, wins 3/6; out-of-corpus q50 dPSNR +0.01 / -0.01 / +0.31 dB (forest / woman / textui_doc_large). The table passes all three smooth-ramp gates (8-bit max_step 2, 10-bit ramp 61.68 dB, 12-bit gradient SSIM 0.99052) and ctest 40/40. Encoder-side only: the shaped tables are what get written into the file, so old files decode unchanged.
- Deadzone: |coefficient| < 0.5 × step → 0
- Chroma high-frequency deadzone: after quantization rounding, a chroma coefficient with zigzag index >= 24 and quantized value |q| <= 1 is set to 0 (8-bit only; see below). Luma is untouched, and so are chroma coefficients with zigzag index < 24 or |q| >= 2. Because the zeroing happens inside quantization, the quantization-aware RDO and the reconstruction used for prediction both see the zeroed coefficients. Encoder-side only: the stored tables and streams are unchanged, so old decoders decode new files identically. Measured 2026-11-22 (6 benchmark photos, q75, 8-bit): files -5.38% at -0.15 dB mean PSNR (worst image horizon -0.88 dB; meadow +0.05 dB). The rule does not apply at 10/12-bit: there the |q| = 1 chroma HF coefficients are signal, and zeroing them costs ~2.2 dB on gradient textures (measured on the 10/12-bit round-trip floors).
- Adaptive quantization (layout `0x374D4843` and later): a block's effective step is `table_step * scale`, where `scale` comes from that block's entry in the tile's per-block quant-scale stream (default `1.0`), or, in layout `0x394D4843` (V9), from its superblock's entry in the superblock quant map when the per-block scale is `1.0`. The scaled step applies to the deadzone test, the quantize rounding, and the dequantize multiplication alike, so encoder and decoder reconstruct the same values. The encoder's first scale policy is the seed boost: on a tile that is unambiguously a smooth chroma ramp (see section 8.2, mode selection) at quality below 75, the seed blocks -- the first row and first column, which have no above/left reference -- use scale `0.75` (index 2). The seed's block means otherwise sit on a 2-level grid (luma DC step 16 at q50) and every interior block copies the row above, extruding the seed's staircase down the tile; `0.75` puts the seed's means on a finer grid. Scale `0.5` was measured and rejected (worst step got worse, 4 -> 5) and scale `1.0` leaves the q50 ramp banded (80 distinct, worst step 4); `0.75` reaches 93 distinct (the colorspace floor) with worst step 3 at essentially the same file size. The mode decision uses the same scale as the quantize, so the two agree. The second scale policy was the Phase 2/3 control field via the V9 superblock map: a superblock whose blocks were at least 75% Textured used scale `1.25` (index 5); all other superblocks stayed at `1.0`. Measured 2026-11-14 (6 benchmark photos): q75 files -0.47%, q85 -0.25%, PSNR -0.09 dB / -0.05 dB, SSIM essentially unchanged. A lower threshold (0.5) was tried and rejected: meadow lost 1.27 dB PSNR at q75 for only 3.6% saving, because grass detail is real signal, not masking-friendly noise. The per-block V7 application of the same field was rejected earlier (files +24% to +39%) because the sparse per-block scale list costs 3 B per non-identity block; the superblock map is what makes the field cheap to signal.

**DISABLED since 14 Nov 2026:** the reference encoder never applies this policy — `aggregate_superblock_scales()` returns identity for every superblock (`src/core/superblock_quant.cpp`), and the control field itself defaults off (`use_control_field = false`). The thresholds were tuned and all failed: at 0.75 meadow lost 0.97 dB PSNR at q75 (40.45 → 39.48 dB); at 0.85/0.90/1.0 meadow recovered only to 39.59/39.62/39.91 dB — still −0.54 dB at 1.0; the maximum "safe" saving (ember + noctis only) is ~0.14% of total size at q75. See `superblock_quant.cpp:8-35` and `avifgap_5` §5. The map format itself is unchanged: old V9/V10 files with a non-trivial map still decode; the encoder just never emits one from the field. An independent implementation MUST NOT apply this policy and expect reference-encoder-equivalent output.

**Skin quant scale 0.5 (luma only):** when the control field is enabled, a luma block the field classifies as Skin is quantized with scale `0.5` (index 0) — skin protection against the coarser steps that would band skin tones. The rule is live code, not a proposal: `src/core/lossy_tile_encode.cpp:600-624` (a Skin block gets quant scale 0.5, index 0, luma-only; a block that is both skin and seed takes the finer skin scale), with the scale table at `src/core/quantize.h:224-226` (index 0 = `0.5`, identity index 4 = `1.0`). Two limits. First, the rule only runs when the control field is enabled (`use_control_field`, `src/core/lossy_tile_encode.cpp:620-622`), and the reference encoder defaults it off (`use_control_field = false`, `include/wk/wk.hpp:226`) — so with default settings no block ever receives the Skin scale. Second, the W+C3 false-positive mask refines it: a Skin block the mask flags as a false positive (wide flat component, or high chroma gradient) keeps the identity scale instead (`lossy_tile_encode.cpp:609-619`). Chroma blocks never receive the Skin scale: the chroma per-block scale is the seed boost or identity only (`lossy_tile_encode.cpp:919-921`). The scale travels in the tile's per-block quant-scale stream (§3.2, V7), so a decoder applies whatever index the file carries and needs no Skin knowledge; an independent encoder that does not implement this rule simply never emits index 0 for Skin blocks. This rule is independent of the disabled superblock policy above: disabling that policy does not disable the Skin scale, and enabling the control field does not re-enable the superblock policy.
- Mode selection (rate-distortion) is quantization-aware: for each candidate prediction mode, the residual is transformed, quantized (with the plane's table and the block's scale), clamped to the stream's symbol range, dequantized, and added back to the prediction. The cost is the SSD of that reconstructed block plus lambda times a bit estimate of the quantized coefficients. Measuring the cost before quantization (on the raw prediction and the unquantized residual) picks modes whose residuals look cheap but quantize badly -- it regressed photos by 5-7 dB and made quality non-monotonic in the quality setting. Chroma mode selection is joint (one mode for Cb and Cr) and, in layout V10 and later, tries CCLM (mode 14) alongside the 14 intra modes; CCLM is charged ~6 extra bits in the RDO to account for its mode-stream signalling cost, which the coefficient-bit estimate does not include -- without the charge, marginal CCLM picks grew people photos by 0.6–0.8% at q85. Luma mode selection never tries CCLM (it is chroma-only).

### 8.3 Zigzag Scan

Standard JPEG 8×8 zigzag order for coefficient serialization.

---

## 9. Color Space

### 9.1 RGB ↔ YCbCr

Matrix selection via CICP matrix coefficient (H.273 Table 4):
- 1: BT.709
- 5/6: BT.601
- 9: BT.2020

Chroma subsampling: YUV420 stores chroma at half resolution in each dimension (a chroma sample covers a 2x2 luma block, averaged with rounding as `(sum + 2) / 4`, clamped at the image edge). Upsampling reconstructs full-resolution chroma with a clamped Catmull-Rom bicubic filter: output pixel `(r, c)` samples the chroma plane at `(r*0.5 - 0.25, c*0.5 - 0.25)` with Catmull-Rom interpolation over the 4x4 neighbourhood, sample coordinates clamped to the plane bounds, the result clamped to the input plane's [min, max] (Catmull-Rom's negative lobes can overshoot), rounded to nearest. In layout V11 each 420 tile is upsampled independently to the tile's full-resolution region, with coordinates clamped to the tile's own chroma plane.

### 9.2 Transfer Functions

- PQ (CICP 16): exact ST 2084 EOTF/OETF
- HLG (CICP 18): exact BT.2100 HLG OETF/inverse OETF
- BT.709 (CICP 1): standard gamma
- sRGB (CICP 13): piecewise linear/power

### 9.3 HDR Pipeline

All HDR data stored as uint16_t. The codec works in the
nonlinear (PQ/HLG code-value) domain: YCbCr is computed from the
PQ/HLG-encoded code values directly, and the transfer function is
only signalled (CICP), never applied inside the codec — the EOTF /
OETF live at the display, not in the bitstream. This is what every
production HDR codec does (HEVC, VVC, AV1, AVIF, JPEG XL).

A linearise-first pipeline was measured and rejected (slice 0,
2026-11-17): quantising linear light uniformly at 10 bits alone
already costs PSNR 21–28 dB (max error up to 251 codes) before the
codec runs, and the full pipeline scores PSNR 14–19 dB vs 35–63 dB
for the nonlinear pipeline, with worse banding. The EOTF / OETF
functions (Section 9.2) stay in the codebase for the tone-mapping preview
and conversion tools, not for the codec core. Since slice 3 (2026-11-19)
the preview is real: wkview tone-maps PQ/HLG frames with Reinhard
(geometric-mean key value, `tools/tonemap.h`); this is viewer behaviour
only, never a bitstream change.

No bitstream change: the transfer is only signalled either way, so
files written before and after this amendment decode identically.

**Viewer-only change (slice 3, 2026-11-19):** wkview tone-maps HDR (PQ/HLG) 16-bit frames for display — PQ/HLG EOTF to linear light, Reinhard with a geometric-mean key value, sRGB OETF to 8-bit (`tools/tonemap.h`, `--linear` falls back to the old linear downscale); SDR 8-bit pixels are unchanged. Not a bitstream/format change: no file decodes differently.

---

## 10. Conformance

A conforming decoder MUST:
1. Validate the magic number and version
2. Parse FHDR before any other chunks
3. Ignore unknown optional chunks (flag bit0 set)
4. Reject unknown required chunks
5. Support all 13 prediction modes
6. Implement rANS decoding with the specified parameters
7. Preserve unknown WKMETA entries on round-trip
8. Never crash or invoke UB on malformed input
9. Reject an FHDR payload that is not exactly 19 bytes, and an ANIM
   payload whose size is not exactly `10 + frame_count * 16` bytes,
   whose `frame_count` is 0, or whose `blend_mode` or `disposal` is
   outside {0, 1}
10. Reject duplicate META, ICCP, PROV, and ANIM chunks (TILE is the only
    repeatable chunk), and reject a META chunk that fails to parse
    instead of silently dropping it
11. For a non-animated frame, reject TILE chunks that do not cover the
    frame grid exactly once: the chunk count must equal `tile_count()`
    and every `(tile_x, tile_y)` must appear exactly once; a lossless
    frame is the exception: it has either exactly one TILE chunk at
    (0,0) holding the whole frame (the pre-0.2.8 format) or exactly
    `tile_count()` TILE chunks covering the grid once (v0.2.8 per-tile
    lossless). A single tile at (0,0) on a multi-tile grid is read as
    the whole frame; a truncated per-tile payload decoded that way
    must fail in its rANS/LZ stream, never as wrong pixels
12. Reject an FHDR whose `cicp_matrix` is not one of 1, 5, 6, 9 or
    whose `cicp_transfer` is not one of 1, 13, 16, 18 (the only values
    the converter implements; anything else must not silently fall
    back to BT.709 / sRGB), whose `cicp_primaries` has no entry in
    ITU-T H.273 Table 2 (0, 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 22),
    or whose `HDR` flag disagrees with `bit_depth`/`cicp_transfer`
    (the flag must be set exactly when `bit_depth` > 8 or
    `cicp_transfer` is 16 or 18); and reject a file whose FHDR flags
    disagree with the chunks present: `HAS_WKMETA` must match the
    presence of a META chunk, `ANIMATED` the presence of an ANIM
    chunk, `HAS_C2PA` the presence of a PROV chunk,
    `HAS_INTERFRAME_REF` the presence of a REFR chunk, and
    `HAS_GROUPS` the presence of a GRUP chunk
13. For an animated file, reject TILE chunks that do not belong to
    exactly one frame: the first frame's `tile_offset` must be 0,
    offsets must be non-decreasing and not exceed the number of
    TILE chunks, every frame's rectangle must lie inside the canvas
    with non-zero width and height and be aligned to the tile grid
    (Section 4.2), and every frame's owned TILE chunks plus REFR
    references must cover its rectangle's tile grid exactly once —
    except for a lossless frame, which may instead have exactly
    one TILE chunk at (0, 0) holding the whole frame and no
    references, in which case its rectangle must be the full
    canvas (Section 4.4)
14. Reject a REFR chunk that violates Section 4.5: more than one
    REFR chunk, REFR not placed after ANIM and before the first
    TILE chunk, a REFR payload with trailing bytes, a per-frame
    reference count larger than the frame's rect grid, a REFR
    chunk in a file with `frame_count == 1`, or any reference that
    violates the six rules of Section 4.5 (source canvas tile
    position outside the grid, source/target dimension mismatch,
    target outside the grid, double coverage, a frame with neither
    owned chunks nor references, or a flag mismatch)
15. Reject a GRUP chunk that violates Section 11: more than one
    GRUP chunk, GRUP not placed after REFR (when present) and
    before the first TILE chunk, GRUP placed before ANIM, a GRUP
    payload whose size is not exactly 4 bytes per section (one
    section for a still image, `frame_count` sections for an
    animation), or a section with `group_tiles_x` or
    `group_tiles_y` equal to 0
16. ROI decode semantics: decoding a sub-rectangle of a still
    image or of one animation frame and cropping to the rect
    must give pixels identical to decoding the whole frame and
    cropping — for files whose tiles are V11/V12/V13/V14/V15 or 444
    (per-tile chroma path), by decoding only the tiles the rect
    touches; for legacy-420 files (image-wide 420 subsampling,
    no V11/V12/V13/V14/V15 tile) by decoding the whole frame and
    cropping, because the image-wide chroma upsample clamps to
    the decoded region; for a lossless single-tile frame by
    decoding the whole frame and cropping
17. Wide lossless validation (Section 3.3 items 1, 6–8): reject a
    lossless tile with transform-flags bit 3 set in a file whose
    FHDR `bit_depth` is 8; reject a lossless tile with bit 3 clear
    in a file whose FHDR `bit_depth` is 10 or 12; reject a
    lossless tile with bit 3 set and bit 1 clear; reject a
    palette-path tile (bit 0 set) in a file whose FHDR `bit_depth`
    is 10 or 12, and reject a tile with bit 3 set together with
    bit 0 set. A malformed wide payload (truncated table or
    stream, out-of-range predictor mode or path byte, class
    bitmap inconsistent with the classes the decoder computes,
    runs exceeding the tile) must be rejected, never decoded to
    wrong pixels and never crash (rule 8)

## 11. Groups

A group is a rectangle of whole tiles, aligned to the tile grid: a
unit of decode work coarser than a tile. Groups partition the tile
grid — every tile belongs to exactly one group. Groups do NOT
create parallelism; tile size does (a single-tile image has one
group no matter how it is grouped).

A file that declares groups carries exactly one GRUP chunk, required
(chunk flags 0), placed after REFR (when present) and before the
first TILE chunk. A file without a GRUP chunk is valid and decodes
identically; the chunk only declares structure the decoder may use.

Payload: one section per frame, in frame order — a single section
for a still image, `frame_count` sections for an animation. Each
section is 4 bytes:

| Offset | Size | Field | Type |
|--------|------|-------|------|
| 0      | 2    | group_tiles_x | uint16 — group width in tiles, >= 1 |
| 2      | 2    | group_tiles_y | uint16 — group height in tiles, >= 1 |

Groups are UNIFORM: the tile grid is divided into groups of
`group_tiles_x × group_tiles_y` tiles in raster order; a group at
the right or bottom edge is smaller when the grid does not divide
evenly, exactly like an edge tile. The number of groups is
`ceil(tiles_x / group_tiles_x) × ceil(tiles_y / group_tiles_y)`.
For an animation, section k applies to frame k's rectangle grid
(owned + referenced tiles); a group never spans frames.

Semantics: a group is a decode-work unit only. It changes no pixel:
tiles decode exactly as without GRUP, in any order — a decoder may
decode groups in parallel or one at a time, and may skip groups
entirely for ROI decode (Section 10 rule 16). A decoder MUST
ignore the grouping for pixel purposes and MUST validate it per
Section 10 rule 15. The FHDR `HAS_GROUPS` flag (bit 9,
Section 2.1) is a marker only: an old decoder rejects a grouped
file through the chunk itself (unknown required chunk,
Section 10 rule 4), not the flag.
