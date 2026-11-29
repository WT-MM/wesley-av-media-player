# WSC: WAM Screen Codec (research), design

Status: research prototype. Not wired into the player or the recorder. Bitstream version 1.

## 0. Implementations

* **Rust (`rust/`) is the implementation going forward.** It is a workspace with two crates.
  `wsc` (library + `wsc` CLI) is std-only and `#![forbid(unsafe_code)]`. `wsc-ffi` is the
  C ABI (`cdylib` + `staticlib`, header `rust/wsc-ffi/include/wsc.h`) and is the only crate
  that contains `unsafe`, confined to turning C pointers into slices. Keeping the FFI in its
  own crate means the codec crate's `forbid` is real: it cannot be overridden by an `allow`.
  There are no dependencies. rayon would have been acceptable for the threaded encoder, but it
  is not in the offline cargo cache and nothing could be installed. `std::thread::scope` with a
  shared work queue gives dynamic slice scheduling in about 30 lines.
* **C++ (`src/`, `tools/`, `tests/`) is kept only as the cross-check reference.** The Rust
  encoder is byte-identical to the C++ encoder, and each decoder decodes the other's streams.
  This is checked over the real benchmark clips and over the seeded property corpus
  (`rust/wsc/tests/cross_cpp.rs` with `WSC_CPP_CLI` set; 150 random sequences covering tile
  sizes 16/32/64, 3/4 channels, 1-9 slices, keyint 0-6, palette limits 2-254 and search on/off).
  New format work should land in Rust first. The C++ decoder is v1-only.
* **Why the bitstream stayed at v1 during the port.** The results suggested improvements
  (intra block copy for repeated glyphs, a long-term reference, a cheaper encoder path for video
  tiles; see §3.4 and §6). None of them is small, and none "clearly helps" without its own
  measurement campaign. Changing the format while porting would also have thrown away the most
  valuable check of the port, byte-identity with an independent implementation. So the port is
  a faithful v1. A v2 is described as future work rather than shipped half-measured.

Build and test (build directories live outside the repo, e.g. `../wsc-codec-build`):

```sh
# Rust (primary)
cd research/wsc/rust
CARGO_TARGET_DIR=$BUILD/cargo cargo build --release            # wsc CLI, libwsc_ffi.{a,dylib}
CARGO_TARGET_DIR=$BUILD/cargo cargo clippy --all-targets --workspace -- -D warnings && cargo fmt --all --check
WSC_CPP_CLI=$BUILD/rel/wsc CARGO_TARGET_DIR=$BUILD/cargo cargo test --release --workspace   # incl. C++ cross-check
# C++ reference (cross-check only)
cmake -S research/wsc -B $BUILD/asan -G Ninja -DWSC_SANITIZE=ON && ninja -C $BUILD/asan && $BUILD/asan/wsc_test
# Benchmark (generates sequences into $BUILD/bench-work, deletes them afterwards)
python3 research/wsc/bench/run_bench.py --build $BUILD --out $BUILD/results.jsonl
```

The code is the normative definition of version 1 (both implementations agree byte for byte);
this document describes it.

## 1. Goal and non-goals

Goal: lossless, fast compression of **screen content** (text, UI, flat colour, scrolling,
window drags, a moving cursor, mostly static frames) as captured by a screen recorder, in
8-bit RGB/RGBA.

Non-goals: competing with H.264/HEVC/AV1 on natural video, lossy coding, rate control.
A video playing inside the captured screen is expected to compress about as well as a generic
lossless intra codec and no better (measured in RESULTS.md: it does slightly worse).

The design question was not "can we invent a better codec" but "do the cheap screen-content
tricks (skip, copy, palette) and a decent entropy coder, in a few thousand lines with no
dependencies, beat the general lossless codecs that ship with ffmpeg?"

## 2. Overview

Each frame is split into **16x16 tiles** (32 and 64 are also allowed), and tiles into **slices**
(horizontal bands of tile rows, 16 by default). For every tile the encoder picks one of six
modes:

| mode | id | what is coded | used for |
|---|---|---|---|
| SKIP | 0 | nothing; tile = previous frame at the same place | static screen (most tiles) |
| MOVE | 1 | vector index; tile = previous frame displaced by (dx, dy) | scrolling, window drags |
| SOLID | 2 | one colour | flat backgrounds |
| PAL | 3 | palette (2..254 colours) + index map | text, UI, icons |
| INTRA | 4 | MED-predicted residuals in a colour-decorrelated space | new or photographic content |
| MIX | 5 | vector index + residuals with a per-pixel switched predictor | partially changed or moved tiles |

(MIX residual contexts are named `C_INTER` in the source.)

All symbols of a slice go into one rANS stream. Probability tables are per context. By default
they are **backward-adaptive** (built from symbols already decoded, so they cost no bits), and
the encoder sends an explicit table only for a context where that is cheaper.

Keyframes allow only SOLID/PAL/INTRA. They reset all inter-frame state (reference frame and
table history), so decoding can start at any keyframe.

## 3. Techniques evaluated

Sizes are total bytes for 60-frame 1080p60 synthetic clips (the same generator as RESULTS.md,
first 60 frames), measured during development in the order shown. Each row includes the rows
above it. This is a development log, not a controlled ablation. Timing columns are omitted
because the machine was shared.

| step | scroll | terminal | drag | slides | idle | kept? |
|---|---:|---:|---:|---:|---:|---|
| first working version: 32px tiles, skip/move/solid/palette(64)/intra/inter, static per-frame rANS tables | 808 K | 249 K | 620 K | 46 K | 225 K | baseline |
| hash block-matching turned **off** (for reference) | 9022 K | 260 K | 1761 K | 46 K | 225 K | search is essential |
| INTER becomes MIX (per-pixel causal predictor switching) | 615 K | n/m | 493 K | n/m | n/m | yes (-24% / -20%) |
| tables retained across frames | 602 K | n/m | 485 K | | | superseded |
| backward-adaptive tables (history-built defaults) | 543 K | 235 K | 466 K | | | yes |
| floor for unseen symbols in adaptive tables | 508 K | 235 K | 450 K | 44 K | 225 K | yes (-6%) |
| palette limit 64 → 254 | 482 K | 237 K | 442 K | 44 K | 217 K | yes |
| tiles 32 → 64 (for reference) | 563 K | 245 K | 781 K | 46 K | 215 K | no |
| tiles 32 → 16 | 456 K | 174 K | 397 K | 43 K | 245 K | yes (also wins at 4K: -2% scroll, -9% drag, -24% terminal) |
| third gradient (up-right) in intra context | 456 K | 177 K | 385 K | 44 K | 232 K | yes (mixed, net -2%) |
| content-defined hash anchors (speed) | 458 K | 179 K | 388 K | 44 K | 232 K | yes (same size, faster) |
| vector propagation from left/up tile | 393 K | 175 K | 351 K | 44 K | 232 K | yes (-14% / -10%, faster) |
| 16 slices, varint slice sizes, empty zero-entropy slices | 394 K | 174 K | 352 K | 43 K | 229 K | yes |

n/m = not measured at that step.

### 3.1 Tile change detection (SKIP)
An exact `memcmp` of each tile against the co-located tile of the previous frame. It is the
single largest win on screen content, and it costs about one frame-sized compare per frame. In
the synthetic 1080p clips, 78-98% of tiles are SKIP (scroll 78% + 19% MOVE, drag 92% + 6% MOVE,
terminal/slides/idle 98%, video-in-window 73%). Generic intra codecs (FFV1, PNG, UtVideo,
MagicYUV, HuffYUV) cannot do this. x264/x265 do it implicitly via P-skip.

### 3.2 Block matching for scroll/translation (MOVE, MIX vector)
Screen motion is integer translation of large regions, often by a long distance (scrolling a
page by 30 px, dragging a window by hundreds of pixels). Small-window motion search like video
codecs use is the wrong tool. WSC uses **hash-based matching** instead:

* In the previous frame, every 8th row is scanned with a rolling hash over 32-pixel windows.
  A window is an **anchor** if its hash falls in a 1/8 class (content-defined sampling). Flat
  windows (all one colour) are skipped because they match everywhere. Anchors go into an
  open-addressing table, first occurrence wins.
* For each changed tile, the encoder scans every window start in the tile's first 8 rows with
  the same rolling hash. Matching content lands on the same anchors whatever the displacement,
  so any (dx, dy) can be found, and the lookup yields up to 2 candidate vectors.
* **Propagation**: before hashing, the tile tries the left/up neighbour's vector with an exact
  compare. A scrolled pane moves as one, so this gives the correct vector for most tiles. It
  turned out to improve size as well as speed (hash hits on repeated text can be ambiguous).
* Vectors are voted on, and the frame carries a list of up to 255 vectors sorted by votes.
  Tiles refer to them by index. A MOVE tile must match exactly. MIX uses the vector as one of
  its predictors.
* Below 4 changed tiles (a cursor or caret blink) the search is skipped.

Ceiling: a deliberate simplification. Vectors are whole-tile and integer-only. Sub-tile motion
boundaries are handled by MIX, not by splitting tiles. Zoom, non-integer scaling (e.g. smooth
scrolling at a non-integer backing scale) and rotation fall through to MIX/INTRA.

### 3.3 Palette / index coding (SOLID, PAL)
Colours are counted per tile (up to 254). A tile with one colour is SOLID. Otherwise the encoder
estimates the cost of PAL against INTRA/MIX from per-candidate symbol histograms (order-0
entropy, integer fixed-point log2) and picks the cheapest. Palette entries are ordered by
frequency. The index map is coded per pixel as symbol `0` = same as left, `1` = same as above,
or `2+i` = explicit index, under 4 contexts: edge, left≠up, left=up=up-right, left=up≠up-right.
This is a context-modelled form of the "copy-left/copy-above run" idea in HEVC SCC palette mode,
without explicit run lengths. On grayscale anti-aliased text a 16x16 tile usually has fewer than
254 colours, so raising the limit from 64 to 254 helped (-5%).

### 3.4 Run-length and LZ matching (evaluated, not implemented)
* Runs within a row are already almost free: in a flat region, palette symbol `0` and MED
  residual `0` both cost about 0.01-0.1 bit under the adaptive contexts. An explicit RLE layer
  would save little and add a second code path.
* LZ / intra-block-copy matching (repeated glyphs within the frame) is the most promising
  technique left out. Glyph repetition happens at sub-tile, non-tile-aligned positions, so it
  would need IBC on small blocks (4x4/8x8) with its own hash search. That is about the
  complexity of the whole current motion search. Scroll/terminal content would gain most,
  natural content not at all. Listed as future work. The current numbers do **not** include it.

### 3.5 Predictors for photographic/new content (INTRA)
* Reversible colour transform (mod 256, exactly invertible): `Y = G`, `U = R − G + 128`,
  `V = B − G + 128`, `A = A`. Any channel order with green in the middle (RGB, BGR, RGBA, BGRA)
  works unchanged, so ScreenCaptureKit BGRA needs no swizzle.
* **MED** (LOCO-I median edge detector) within the tile. Neighbours outside the tile are treated
  as missing (left falls back to up and vice versa; the first pixel uses a per-plane default).
  Keeping prediction inside the tile is a deliberate simplification. Per the ablation, cross-tile
  context would gain a few percent on INTRA-heavy content.
* Residuals are zigzag-folded 8-bit values. The context is the plane, an 8-level bucket of local
  activity `|a−c| + |b−c| + |d−b|`, and for U/V whether the earlier planes of the same pixel had
  a non-zero residual (a cheap cross-channel context: grey text has zero chroma residual
  whenever Y is predicted exactly).
* Left/up/Paeth as separate selectable predictors were not implemented. MED subsumes left/up on
  edges, and MIX already does predictor switching where it matters most.

### 3.6 MIX: per-pixel causal predictor switching
Real UIs are not tile-aligned. A tile can straddle a static sidebar and a scrolling editor, a
dragged window's edge and the wallpaper, or old and newly exposed content. A single
"copy-from-vector + residual" mode is then badly wrong on part of the tile.

MIX keeps one vector per tile but chooses the predictor **per pixel** among `ref(v)`, `ref(0)`
(when v ≠ 0) and `MED(current)`. The choice is the candidate with the smallest sum of absolute
errors at the left and up neighbours (all planes), which the decoder can compute, so no
per-pixel side information is sent. The residual context is the chosen candidate's neighbour
error. This one change cut scroll by 24% and drag by 20%.

### 3.7 Entropy coding
* **rANS**: byte-wise renormalisation, 32-bit state, `L = 2^23`, 12-bit probabilities, a 4096-entry
  decode LUT per context. Implemented from scratch (about 100 lines). tANS would be equally fast
  but needs table construction per context per frame. Adaptive Golomb-Rice is simpler but cannot
  go below 1 bit/symbol without an escape/run layer, and screen residuals are mostly far below
  1 bit, so it was rejected without implementing.
* **116 contexts**: modes (6, by previous tile mode), vector index (1), solid colour (4), palette
  size (1), palette colours (4), palette indices (4), intra residuals (48), MIX residuals (48).
* **Backward-adaptive tables.** Static per-frame tables at first cost 27% of the scroll stream
  (about 3.7 KB/frame of tables). Each context now keeps a history `acc[s]` of decoded symbol
  counts, decayed by 1/4 in each frame the context is used and reset at keyframes. The default
  table for a frame is built from `acc·4 + 1` (every symbol gets a floor once the context has any
  history), which encoder and decoder compute identically. The encoder sends an explicit table
  only when `bits(explicit) + 8·size(table) < bits(adaptive)`, in exact integer arithmetic.
* Encoder decisions use integer fixed-point cost estimates, never floating point, so output is
  bit-identical across platforms and thread counts.

### 3.8 Slices and threads
A slice is a band of tile rows with its own rANS stream. Contexts and tables are frame-global
(statistics come from all slices). The slice count is a bitstream parameter, so output never
depends on the thread count (tested). Encoder: change detection, anchor extraction, tile
modelling and rANS run on a persistent pool. Vector voting and table selection are serial.
Decoder: slices decode in parallel. A slice with zero entropy (all SKIP) costs one byte.

### 3.9 Keyframes and seeking
`keyint` (default 120 frames) bounds the distance to the previous keyframe. A trailer index lists
every frame record's byte offset and key flag. To seek to frame N, read the index, decode from
the last keyframe ≤ N. Without the index (a recording cut short by a crash), the stream is still
decodable sequentially up to the last complete frame record, because every record is
self-delimiting with its own magic, length and CRC. That property matters for a recorder.

## 4. Bitstream (version 1)

All integers little-endian. `varint` = LEB128 (≤ 5 bytes).

### 4.1 File header (32 bytes)
| off | size | field |
|---:|---:|---|
| 0 | 4 | magic `WSCS` |
| 4 | 2 | version = 1 |
| 6 | 2 | header size = 32 |
| 8 | 4 | width (1..16384) |
| 12 | 4 | height (1..16384), width·height ≤ 2^26 |
| 16 | 1 | channels: 3 or 4 |
| 17 | 1 | tile_log2: 4, 5 or 6 |
| 18 | 2 | flags = 0 (reserved; non-zero is rejected) |
| 20 | 4 | fps numerator (≠ 0) |
| 24 | 4 | fps denominator (≠ 0) |
| 28 | 4 | keyint (informational) |

### 4.2 Frame record
| off | size | field |
|---:|---:|---|
| 0 | 4 | magic `WSCF` |
| 4 | 4 | payload size P |
| 8 | 4 | frame index (informational) |
| 12 | 1 | type: 0 = key, 1 = inter |
| 13 | 1 | slice count S (1..tile rows) |
| 14 | 2 | reserved = 0 |
| 16 | 4 | CRC-32 (IEEE) of the payload |
| 20 | P | payload |

Payload:
1. `u8 nvec`, then `nvec` × (`i16 dx`, `i16 dy`). Must be 0 on keyframes.
2. Table bitmap: 15 bytes, bit c = "explicit table for context c follows". Bits ≥ 116 must be 0.
3. Explicit tables, in context order: `u8 n−1`. If `n = 1`, `u8 symbol` (probability 1).
   Else if `n ≤ 32`, `n` strictly ascending symbol bytes, else a 32-byte symbol bitmap. Then
   `n−1` varint frequencies, each 1..4095 with running sum < 4096. The last is 4096 − sum.
   Contexts without a bit use the adaptive table from history (§3.7). Using a context that has
   neither is an error.
4. `S` varint slice sizes, which must sum exactly to the rest of the payload.
5. Slice data. Slice s covers tile rows `[s·TH/S, (s+1)·TH/S)`. Size 0 means an empty rANS stream
   (state `L`, every decoded symbol must have probability 1). Otherwise the first 4 bytes are the
   initial state (must be in `[L, 2^31)`). The stream must end with state exactly `L` and every
   byte consumed.

Per tile, in raster order within the slice: mode symbol (context = previous tile's mode in the
slice, SKIP at slice start), then:
* MOVE / MIX: vector index (< nvec). The displaced tile must lie fully inside the frame.
* SOLID: one byte per channel.
* PAL: `n − 2` (n ≤ 254), n·C colour bytes, then one index symbol per pixel (§3.3).
* INTRA: per pixel, per plane, one residual symbol (§3.5).
* MIX: per pixel, per plane, one residual symbol (§3.6).

### 4.3 Index and trailer
`WSCI`, `u32 count`, `count` × `u64` (frame record offset, bit 63 = keyframe), `u32 CRC-32 of
the entries`, then a 16-byte trailer: `WSCE`, `u32 0`, `u64 offset of WSCI`.

### 4.4 Validation (decoder treats input as hostile)
Every length, count, index and vector is range-checked before use. Bounded readers never read
past the payload, and rANS refuses to read past its slice. Table sums are checked and LUT
entries can only map to present symbols. Structural invariants are enforced (keyframe tile modes,
end-of-stream state, reserved bits). A failed frame invalidates the reference, so the decoder
refuses inter frames until the next keyframe and never silently decodes against the wrong
reference. Covered by truncation, bit-flip and CRC-fixing mutation fuzz tests under ASan+UBSan
(see tests/).

## 5. 10-bit / HDR: what it would take

ScreenCaptureKit can deliver 10-bit (`l10r`, ARGB 2:10:10:10) or half-float RGBA for HDR/EDR
displays. WSC v1 is 8-bit only. A v2 would need:
* 16-bit sample storage. The RCT mod 2^10 is still exactly invertible (`U = R − G + 512 mod 1024`).
* Residual alphabets of 1024 instead of 256: either 16-bit symbols with larger tables (LUT size
  and table-header cost grow), or a split "magnitude class + raw low bits" binarisation
  (as in JPEG-LS/FFV1). The class symbol stays ≤ 256 so the rANS core is unchanged.
* Wider palette/colour keys (40-bit) and wider hash pixels. Mechanical changes.
* Half-float capture: lossless coding of float bit patterns works poorly with linear prediction.
  Either quantise to 10/12-bit PQ first (then it is no longer lossless relative to the capture)
  or predict on the integer reinterpretation, which is monotonic for positive floats. Unmeasured.
* Header flags for transfer function / primaries (the reserved `flags` field) so a player can
  tone-map.
None of this is implemented or measured.

## 6. Known limitations
* Single reference frame. Content that disappears and comes back (switching tabs, window
  raise/lower) is re-coded. A long-term reference would help, at the cost of memory.
* No intra block copy / glyph cache (§3.4).
* Encoder speed on natural video inside the screen is poor: about 15 fps single-threaded at
  1080p when half the screen is video, because each tile is trial-coded 2-3 ways.
* Memory: encoder ≈ 2 frames + per-slice symbol buffers; decoder ≈ 2 frames + 1.9 MB of LUTs.
