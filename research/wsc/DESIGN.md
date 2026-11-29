# WSC: WAM Screen Codec (research), design

Status: research prototype. Not wired into the recorder. Bitstream versions 1, 2 and 3 (v3 =
hybrid: video regions as hardware HEVC, §9). Playback support lives on the separate branch
`feat/wsc-playback`, behind `WAM_ENABLE_WSC` (off by default).

## 0. Implementations

* **Rust (`rust/`) is the implementation.** It is a workspace with three crates:
  * `wsc` is the library plus the `wsc` and `wsc-rt` CLIs. It is std-only, has no dependencies
    and is `#![forbid(unsafe_code)]`.
  * `wsc-ffi` is the C ABI (`cdylib` + `staticlib`, header `rust/wsc-ffi/include/wsc.h`). It is
    one of two crates that contain `unsafe`, confined to turning C pointers into slices.
  * `wsc-vt` (macOS) implements the core's portable `RegionEncoder`/`RegionDecoder` traits with
    VideoToolbox HEVC (§9), plus the `wsc-vt` CLI. It is the other `unsafe` crate. With no
    crates available offline (no objc2/core-foundation), it declares the few VideoToolbox,
    CoreMedia, CoreVideo and CoreFoundation C functions it needs by hand. These are plain C
    APIs, so no ObjC shim or C build step is needed.

  Keeping FFI in its own crates means the codec crate's `forbid` is real: it cannot be overridden
  by an `allow`, and the core stays portable.

  rayon would have been acceptable for threading, but it is not in the offline cargo cache and
  nothing could be installed. A ~70-line persistent pool (`common.rs`, safe: `'static` jobs, data
  in `Arc`) does the job (§7.6). No SIMD module needed `unsafe` (§7.7).
* **The Rust encoder writes v2 by default.** `--format 1` (or `StreamInfo::version = 1`) writes
  the frozen v1 bitstream, byte-identical to the C++ encoder. The Rust decoder reads both versions.
* **C++ (`src/`, `tools/`, `tests/`) is the v1-only cross-check reference.** The Rust v1 encoder
  is byte-identical to the C++ encoder, and each decoder decodes the other's v1 streams. This is
  checked over the real benchmark clips and over the seeded property corpus
  (`rust/wsc/tests/cross_cpp.rs` with `WSC_CPP_CLI` set; random sequences covering tile sizes
  16/32/64, 3/4 channels, 1-9 slices, keyint 0-6, palette limits 2-254 and search on/off).
  The C++ code does not implement v2 and is not developed further.
* **v2 correctness rests on Rust tests** (`rust/wsc/tests/roundtrip.rs`):
  * Property round trips with randomised technique switches. Every v2 tile mode and every
    vector reference kind (previous frame, long-term reference, current frame) must actually
    occur.
  * A near-lossless test: every pixel within ±δ.
  * A differential test: a single-threaded reference decoder path against the threaded path,
    on clean and mutated streams. Both must agree on success/failure and on every pixel.
  * Fast vs generic encoder kernels must give identical output (`fastenc.rs`, unit test).
  * Truncation, bit-flip and CRC-fixing mutation fuzz tests.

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

The code is the normative definition. For v1 both implementations agree byte for byte; v2 is
defined by the Rust code. §1-§6 describe v1, §7 the v2 changes and their measured value, and §8
video regions.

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
* (v1) Single reference frame; no intra block copy. Both are addressed in v2 (§7.2, §7.5).
* The long-term reference only lives within a keyframe interval (§7.5).
* Video regions are the dominant cost of realistic recordings and are only trimmed, not solved
  (§8).
* The decoder now runs on the persistent pool too (§9.6), but this did not change its speed;
  its serial part is the copy into the caller's buffer.
* Memory: encoder ≈ 2 frames + per-slice symbol buffers; decoder ≈ 2 frames + 1.9 MB of LUTs.

## 7. Bitstream v2: what changed and what each change earned

Every change was measured on its own against v1, on two dev corpora: 90-frame 1080p60 clips of
the synthetic generator (`s_*`) and of the browser-rendered generator (`w_*`, headless Chrome;
plus a 60-frame Retina-2x clip `w2_article` and a 240-frame app-switch clip `w_switch`). A change
was kept only if it earned its place. The table shows the size change when each technique is
*removed* from full v2 (positive = the technique helps). Generated by `bench/dev_eval.py`; the
full table, with fps, is in RESULTS.md §9.

| clip | v1 → v2 | −intra block copy | −BLEND | −colour cache | −long-term ref | −fast path |
|---|---:|---:|---:|---:|---:|---:|
| s_drag | −13.5% | +3.0% | +7.1% | +1.4% | 0.0% | 0.0% |
| s_idle | −14.9% | +5.3% | +9.6% | +2.1% | 0.0% | 0.0% |
| s_scroll | −23.9% | +1.1% | +23.0% | +3.7% | 0.0% | 0.0% |
| s_slides | −15.2% | +26.7% | 0.0% | 0.0% | 0.0% | 0.0% |
| s_terminal | −34.3% | +28.4% | +9.9% | +0.2% | 0.0% | 0.0% |
| s_video | +0.2% | 0.0% | +0.1% | 0.0% | 0.0% | −0.1% |
| w_article | −0.1% | 0.0% | 0.0% | +0.1% | 0.0% | 0.0% |
| w_chat | −1.4% | +0.1% | +1.1% | +0.2% | 0.0% | −0.1% |
| w_editor | −7.5% | +4.8% | +4.0% | +0.4% | 0.0% | 0.0% |
| w_sheet | −16.7% | +22.1% | 0.0% | 0.0% | 0.0% | 0.0% |
| w_switch | −0.7% | +0.8% | +0.1% | +0.1% | 0.0% (−1.0% at 10 s keyframes) | 0.0% |
| w2_article | −0.8% | +0.5% | +0.2% | +0.2% | 0.0% | 0.0% |

The browser clips with an embedded moving image (article, chat, switch) barely move: their bytes
are dominated by that image, a few hundred noisy tiles per frame that no lossless technique
compresses. That is the subject of §8.

### 7.1 Per-slice vector lists (enabler, costs ~1.5%)
v1 carried one global vector list per frame, built by a serial vote over all tiles. v2 puts a
vector list at the start of each slice's rANS stream (count, then dx/dy/ref as bytes under six
contexts). Each entry carries a **reference id**: 0 = previous frame, 1 = long-term reference,
2 = current frame (intra block copy). Analysis that does not need global information moves into
the parallel slice jobs. The previous-frame hash lookups still run before the slices, but per tile
row in parallel, so the most-voted vectors of *this* frame can be tried on every changed tile (a
scroll moves everything by the same vector). An early version used last frame's popular vectors
instead and was 2x worse on momentum scrolling, where the vector changes every frame. With all
other techniques off, v2 is within 1.5% of v1 (the cost of the per-slice lists).

### 7.2 Intra block copy (kept: up to −28%)
Vectors with reference 2 point into the already-decoded part of the *current* slice. The block
must lie in tile rows above the current one, or in the current tile row strictly to its left
(`ibc_valid`). The encoder indexes the slice's own rows with the same content-defined hash
anchors as motion search. Both MOVE (exact copy) and MIX (per-pixel predictor switching, which
tolerates partial matches) can use these vectors. It pays off on repeated UI structure and text:
terminal −28%, slides −27%, spreadsheet −22%, editor −5%. Keyframes may use it, since it needs no
previous frame.

### 7.3 BLEND tiles for anti-aliased text (kept: up to −23%)
A tile's pixels are modelled as `bg + α·(fg − bg)` (per channel, integer, rounded), plus a
residual. The tile stores two colours (through the colour cache), an α plane (MED-predicted,
eight activity contexts) and per-channel residuals (contexts by channel and α class 0 / 255 /
other). The encoder picks bg = most frequent colour, fg = the frequent colour farthest from bg,
α = least-squares projection. Residuals are mostly 0 or ±1. It is a trial mode like the others,
chosen by estimated cost. Grayscale-AA text on flat backgrounds is exactly this model: scroll −23%,
idle −10%, terminal −10%. On real Chrome text the gain is smaller (editor −4%, chat −1%), because
coloured syntax spans put several foreground colours in one tile.

### 7.4 Colour cache (kept: small)
A per-slice move-to-front cache of 63 recent palette/BLEND colours. A colour costs one symbol
when it hits, instead of three or four explicit bytes. Gains are 1-4% on synthetic UI and ~0 on
the browser corpus. It stays because it is ~40 lines and costs nothing when it misses.

### 7.5 Long-term reference (kept, but only matters within a keyframe interval)
A frame flag (frame header, bit 0 of the formerly reserved field) means "after this frame,
LTR := the previous frame". Tiles can then copy or MIX from the LTR (reference 1), and motion
search also looks in the LTR's anchor table, which is kept when the LTR is saved. That way a
window that scrolled a little while it was in the background is still found. The encoder saves
on a *scene change*: more than half the tiles changed and fewer than a quarter are explained by
motion (a first version saved on any frame with half the tiles changed, so scrolling kept
overwriting it). On the app-switch clip, the switch-back frame shrinks from 168 KB to 62 KB
(−63%). But keyframes reset all references so that any keyframe is seekable, and with the
default 2 s keyframe interval the LTR had already been dropped when the user switched back.
Net effect: 0.0% at keyint 120, −1.0% at keyint 600. **A recorder that wants this should use a
longer keyframe interval** (5-10 s; seeking then decodes up to 10 s of frames, which is under a
second at WSC decode speeds). That would also cut the keyframe cost itself (−1.5% on the switch
clip going from 2 s to 10 s).

### 7.6 Threading that scales (encoder)
The profile showed:
* a serial vote/lookup phase (now row-parallel, §7.1);
* per-frame scoped thread spawns, about 0.13 ms per parallel section with 8 threads, 5 sections
  per frame, so about 17% of a 1080p screen frame at 8 threads (now a persistent pool);
* per-frame allocation of large per-slice histograms and buffers (now persistent per-slice
  state);
* small per-tile allocations in the slice loop (now fixed-size arrays).

The remaining serial work per frame is table selection (~0.3 ms), payload assembly and the
reference bookkeeping. Measured scaling at 1/2/4/8 threads is in RESULTS.md §10. It is
confounded by the shared machine (load average 20-40 on 16 cores during the runs), so RESULTS
also gives the Amdahl bound from the measured serial fraction. The decoder still uses one scoped
section per frame (one spawn per frame, ~12% of a 1080p decode at 8 threads): moving it to the
pool needs per-band frame storage, which was not done.

Memory: lossless v2 never copies the input frame. `encode_owned` moves it in, it becomes the
reference, and the retired buffer is handed back for the next capture. Peak RSS is at parity with
C++ v1 (RESULTS.md §10).

### 7.7 SIMD
In the decoder every prediction depends on decoded neighbours, so INTRA/MIX/PAL/BLEND decoding
is inherently serial per tile. In the encoder all source pixels are known, so prediction, error
and context computation are data-parallel. `fastenc.rs` rewrites the encoder-side INTRA and MIX
trial kernels as per-row array passes that LLVM auto-vectorises (NEON on arm64). It is safe Rust
with no intrinsics, and a unit test checks it is identical to the generic kernels over 3,000
random tiles. Measured: +25% encode on the synthetic video clip, +10% on the web article, ~0 on
screen content (dominated by compares and hashing, which are already `memcmp`/SIMD).
Hand-written NEON intrinsics would need `unsafe`; the measured headroom did not justify it.

### 7.8 Encoder fast path for natural tiles (kept: speed)
A tile with more than ¾ distinct colours (16x16: >192) is "natural". It skips the palette and
BLEND trials, and tries MIX from the previous frame only if a sampled SAD says the previous frame
is already close. Size change ≤0.1%. Encode speed on the synthetic video clip goes from 15 to
25 fps. On the browser clips the fps differences were within this shared machine's timing noise,
in both directions.

### 7.9 v2 bitstream summary
* File header: version 2. The flags field is `near_delta << 8` (low byte 0; δ ≤ 31; 0 = lossless).
* Frame header: the reserved u16 becomes flags. Bit 0 = LTR save (invalid on keyframes); other
  bits must be 0.
* Payload: there is no global vector list. Then the table bitmap, now 193 bits (25 bytes);
  contexts 0-115 are the v1 ones, unchanged. Then explicit tables, varint slice sizes and slices.
* Slice: vector list (count, then per vector dx lo, dx hi, dy lo, dy hi, ref), then tiles.
  Tile modes 0-7 (6 = BLEND, 7 = NEAR). Mode contexts for previous mode 6/7 are 116/117.
* New contexts: vectors 118-123, colour cache 124, BLEND α 125-132, BLEND residual 133-144,
  NEAR 145-192.
* Vector validity: previous-frame and LTR references need an inter frame and a block inside the
  frame; LTR also needs a valid LTR; current-frame references need `ibc_valid`.
* MIX uses the previous-frame zero vector as its second predictor whenever the frame is inter
  and the vector is not itself that.
* PAL/BLEND colours are coded through the colour cache: symbol 0 = explicit bytes, k = cache
  slot k−1.
* NEAR tiles are only valid if the header declares δ > 0.

## 8. Video regions: measured options

A video, GIF or animated canvas inside the captured screen is natural content. Losslessly it
costs about 40 KB per 320x180 region per frame, and it dominated the realistic web corpus.

**(a) Implemented and measured: NEAR tiles (near-lossless, optional, lossy).** With δ > 0 in the
header, tiles the fast-path detector calls natural are coded with closed-loop, near-lossless MED
per RGB channel, with error ≤ δ per channel. JPEG-LS-style quantisation is
`q = sign(r)·⌊(|r|+δ)/(2δ+1)⌋` and the reconstruction is clamped to 0-255. Text and UI tiles
are untouched (decoded bit-exactly in every run). The encoder keeps the reconstruction as its
reference, so encoder and decoder never drift. Its SKIP test compares against the previous
*source* frame and then copies the previous *reconstruction*, exactly as the decoder does. A
first version did not copy it, and the near-lossless property test caught the desync. Results
(RESULTS.md §9):
* Synthetic video: −39% at δ=1 (56 dB), −53% at δ=2 (51 dB), −66% at δ=4 (46 dB PSNR).
* Web pages with a moving image: −10% to −24% at δ=2-4. δ=1 is slightly *larger* than lossless
  there (+1-2%).

Even at δ=4 a video region costs ~15-20x what hardware HEVC spends on it. Near-lossless is a
bandwidth trim, not an answer for video.

**(b) Hybrid tiles — designed here in round 2, implemented in round 3 as bitstream v3 (§9).** Mark the natural region (the same detector,
made spatially coherent: a rectangle of natural tiles stable for N frames) and code it with
hardware HEVC as a second video track. WSC would get a tile mode "EXTERNAL" that the decoder fills
by compositing the decoded HEVC frame region. What it would take:
* a container with two video tracks and a region map per frame (Matroska BlockAdditions, or a
  WSC side channel), plus timestamps shared exactly;
* a VideoToolbox session per region, at a resolution that changes as the region moves or
  resizes; on a resize, restart the session at the next keyframe;
* compositing in the player (the playback branch already converts WSC frames to BGRA).
Expected effect from these measurements: video regions would cost about what the HEVC
reference does (~0.1 bits/px), and the screen part stays lossless. It is the only option that
fixes the dominant cost in realistic content, and the most work. It was left as a design.

## 9. Hybrid streams (v3): video regions as hardware HEVC

Round 2 showed the dominant cost of realistic recordings: a small video, GIF or animated canvas
inside the captured screen is natural content that no lossless coder compresses well. v3 sends
such regions to a hardware HEVC sub-stream and keeps everything else exact WSC.

### 9.1 Format
* File header: version 3. Flags bit 0 = **"exact outside video regions"**. It is set on every v3
  stream, because a v3 encoder may create regions at any time. A v1/v2 stream is exact
  everywhere, apart from v2/v3 near-lossless tiles declared by the δ in the flags' high byte.
  Players should label v3 recordings "lossless outside video regions".
* Frame payload: a region record comes first.
  * `u8 count` (≤ 8; the encoder uses ≤ 4).
  * Per region: `u8 slot`, `u16 x, y, w, h` (tile units), `u8 flags` (bit 0 IDR).
  * On IDR: `u8 n` parameter sets (`u16 len` + bytes; VPS/SPS/PPS).
  * Then `u32 len` + the HEVC access unit (4-byte length-prefixed NAL units).
  * The v2 payload follows unchanged.
* Validity (enforced by the decoder):
  * rectangles inside the tile grid, with even pixel sizes (4:2:0);
  * no overlap, unique slots;
  * an IDR on every keyframe, and whenever a region is new or its rectangle changed.
* **Region tiles carry no WSC symbols, and WSC never references region pixels.** Specifically:
  * no SKIP of a tile that was in a region in the previous frame;
  * no previous-frame or long-term vector whose source overlaps that reference's region mask;
  * no intra-block-copy source overlapping a current region;
  * MIX's implicit zero-vector predictor is absent for previous-region tiles.

  This is the key design property. The WSC part decodes bit-exactly whichever HEVC decoder
  (VideoToolbox here, WAM's own path in the player, or none) fills the regions. A decoder without
  a region codec still produces exact pixels outside the regions, with grey regions.

### 9.2 Region tracking (encoder)
* **Candidate tiles:** changed tiles that motion search could not explain (no hash hit) with more
  than 1/4 distinct colours. 3/4 was tried first and missed video shown upscaled on Retina,
  which repeats pixels. The motion condition keeps scrolled photos and emoji out.
* **Hysteresis:** per-tile heat, `h ← h − h/4 + 64` when the tile is natural. On at ≥ 100 (two
  natural frames in a row); off below 32 (about five frames without).
* **Moving video:** when one vector explains ≥ 1/4 of the changed tiles (a scroll), the heat map
  is shifted with it, so a video inside a scrolling page keeps its region. An ungated shift
  followed spurious vectors and lost a chat image. Both failures were caught on the browser
  corpus.
* **Rectangles:** bounding boxes of 4-connected active components, at least 4x4 tiles (64x64 px)
  and ≥ 30% filled, padded by one tile and merged when they touch. At most 4 regions.
* **Stability:** a slot's rectangle is kept while its content fits, grows at once (IDR), and
  shrinks only after 60 frames of being ≥ 1.5x too large (IDR). A region ends when no active
  tile touches it. Regions that grow into each other are merged.

### 9.3 Decisions
* **Resize handling: grow-only with late shrink, not a new IDR per change.** A VideoToolbox
  session has a fixed size, so every rectangle change costs an IDR (5-100 KB). The one-tile
  padding plus "grow now, shrink after a second" keeps sessions stable. Example: the
  video-in-window clips use one region for the whole sequence. The cost is that the padding ring
  (16 px around the content) is HEVC-coded and so lossy. A stable bounding box padded to the
  maximum extent would waste more lossy area. Re-creating the session for every small change
  would waste bits on IDRs.
* **4:2:0 in the region.** VideoToolbox's hardware HEVC path here is Main (4:2:0). Text stays
  exact outside regions, so this is acceptable. Inside a region, anything that is not video (a
  player's controls, captions, the window edge in the padding ring) is lossy and
  chroma-subsampled. At region edges there is no bleed into WSC pixels: compositing is per
  rectangle, and the rectangle is tile-aligned. What can be visible is a quality step between the
  HEVC rectangle (35-39 dB) and its exact neighbours.
* **Colour:** RGB → HEVC uses BT.709, and the session is tagged BT.709 (matrix, primaries,
  transfer). Untagged, the decoder converted back with a different matrix: 29 dB instead of
  47 dB on a smooth test pattern.
* **Seeking:** every WSC keyframe forces an IDR in every region of the same frame record, so any
  WSC keyframe is a random access point for both sub-streams. No region state crosses a
  keyframe.
* **No VideoToolbox:** at start the encoder probes for a hardware HEVC encoder. Without one it
  writes a plain v2 stream (pure WSC). If VideoToolbox fails mid-stream, the current frame is
  redone without regions and the rest of the stream is pure WSC (still v3, just without
  regions). Tiles that were in regions are re-coded, since they cannot be referenced.
* **Rate:** the region budget is per pixel, `bits_per_pixel × area × fps`. By default it matches
  the whole-frame VideoToolbox reference (8 Mb/s at 1080p60).
* **Concurrency:** the region pixels are copied out, then VideoToolbox encodes them on a separate
  thread while the WSC slices are modelled on the pool. Each region AU is produced synchronously
  within the frame (`VTCompressionSessionCompleteFrames`), so there is no extra frame of latency.

### 9.4 Platform boundary
The core crate defines `RegionEncoder`/`RegionDecoder` (`rust/wsc/src/region.rs`) and contains
no platform code; tests use a portable fake codec. `wsc-vt` implements them with VideoToolbox.
The C ABI exposes the regions of each decoded frame (rectangle, IDR flag, parameter sets, NAL
data), so a player can decode them through its own VideoToolbox path, or it can ask the Rust
decoder to composite them (`wsc_decoder_enable_videotoolbox`).

### 9.5 What v3 does not do
* Regions are rectangles. A video that is not rectangular on screen (rounded corners, an
  overlay over part of it) makes the rectangle include non-video pixels, which become lossy.
* No HEVC sub-stream rate control across regions or against the WSC part; no 10-bit (the
  sub-stream is 8-bit Main).
* The HEVC part is not bit-reproducible across machines or OS versions (hardware encoders
  aren't); the WSC part is.

### 9.6 Decoder pool (round 3)
The decoder now uses the same persistent pool as the encoder:
* frames are stored as one buffer per slice band (`Arc`-shared, read row by row);
* each job owns the band it writes;
* a decoded frame becomes the next reference without a copy.

At load average ~5 this changed nothing measurable: 1080p scroll went from 875 to 899 fps and
4K article from 190 to 191 fps at 8 threads. The decoder's remaining serial cost is the copy
into the caller's buffer and table construction, not thread start-up. Kept for the cleaner
structure, but it was not a speed fix.

### 9.7 Round 4: async regions, error latch, low power

- **Async regions** (`EncoderConfig::async_regions`, C flag `WSC_ASYNC_REGIONS`).
  - The region codec lives on a persistent worker thread. Frame N's record is completed and
    emitted during the call for frame N+1, and `finish` emits the last one. Records stay in
    frame order, and the bytes equal synchronous mode.
  - If the codec fails in async mode, the in-flight frames' regions are emitted as empty IDR
    AUs (shown blank) and hybrid is disabled. The WSC part never depended on them.
- **Decoder error latch.**
  - A failed region AU latches its slot. Until the slot's next IDR it is not decoded, and it
    shows its last good pixels (grey if the region is new).
  - Reason: a P-frame chain after a bad AU only spreads damage. Text is unaffected.
- **Low-power profile** (`EncoderConfig::low_power()`, `WSC_LOW_POWER`): no IBC, LTR or BLEND,
  `mix_candidates = 1`, used with 32 px tiles. Size and speed: RESULTS §25.
- **Encoder hot-path cuts.**
  - Flatness is a run length carried in the rolling-hash loop (O(1)).
  - No anchors or lookups inside previous-frame regions, since they can never be referenced.
  - Output is unchanged.
