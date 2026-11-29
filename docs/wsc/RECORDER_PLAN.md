# WSC recorder integration plan ("Crisp text" mode)

Status: **plan only.** Nothing here is implemented in any recorder. The screen
recorder lives outside this repository and was not read or changed. This
document records what a recorder would have to do to write WSC, what the codec
side already offers, and what still has to be measured on real captures before
the mode ships. Codec evidence: `research/wsc/RESULTS.md` (rounds 1-4) and
`research/wsc/DESIGN.md` on branch `research/wsc-codec`. Playback of what the
recorder would write: `docs/wsc/PLAYBACK.md` (this branch).

## 1. What gets written

One Matroska file, as today, with:

| Track | CodecID | Content |
|---|---|---|
| video | `V_WSC` | WSC bitstream v3 (hybrid). `CodecPrivate` = the 32-byte stream header. One frame record per SimpleBlock; the key flag comes from the record header. |
| audio | `A_AAC` (or `A_OPUS`) | system audio and/or microphone, as the recorder encodes it now |
| cursor (optional) | `S_WAM/CURSOR` (new, see §2.4) | cursor sprite changes and per-frame position |

The playback branch already demuxes `V_WSC` through the existing Matroska path
(a CodecID row and one descriptor branch). The audio track needs no new code.
Cues: one per keyframe record. The WSC seek index (`WSCI` trailer) is only for
raw `.wsc` files and is not written into Matroska.

## 2. Capture-side API

### 2.1 Encoder setup

C ABI (`research/wsc/rust/wsc-ffi/include/wsc.h`):

```c
wsc_stream_info s; wsc_stream_info_default(&s);
s.width = w; s.height = h; s.channels = 3;     /* see 2.2 */
s.fps_num = 60; s.fps_den = 1; s.version = 3;  /* hybrid */
s.keyint = 0xFFFFFFFF;                          /* the recorder forces keys by time, 2.5 */
wsc_encoder_config c; wsc_encoder_config_default(&c);
c.threads = <performance-core count>;
c.flags = WSC_ASYNC_REGIONS;                    /* | WSC_LOW_POWER with s.tile_log2 = 5 */
wsc_encoder* e = wsc_encoder_new(&s, &c);
wsc_encoder_enable_regions(e, 0.0643);          /* bits/pixel/frame for video regions */
```

The `flags` field is new this round. `WSC_ASYNC_REGIONS` matters for
real time: each call returns the previous frame's record, and HEVC latency
leaves the frame's deadline. With a deterministic region codec the bytes are
identical to synchronous mode (test `async_regions_same_stream_as_sync`).
`wsc_encoder_encode` can therefore return zero, one or two records. The
recorder splits them with `wsc_frame_header` and stamps each with the PTS of
the frame it belongs to: the record header carries `frame_no`, and the
recorder keeps a small FIFO of `frame_no -> PTS`. `wsc_encoder_finish`
returns the last frame's record ahead of the index.

### 2.2 Frame ownership

ScreenCaptureKit delivers `CMSampleBuffer`s backed by IOSurface `CVPixelBuffer`s
(BGRA, row pitch ≥ width·4) from a small pool (`queueDepth`, default 3).

- **Copy once and release at once.** Lock the base address and copy the rows
  into a recycled, tightly packed buffer that drops alpha (BGR, 3 channels:
  WSC accepts any channel order with green second). Then unlock and release
  the sample buffer before encoding.
  - The copy costs about 1 ms at 1080p and about 3-4 ms at 4K on one core, and
    it is the only copy.
  - The encoder keeps the frame as its next reference. With async regions it
    also keeps the region pixels for one more frame. Encoding straight from the
    IOSurface would therefore pin 2-3 surfaces and starve the capture pool,
    which shows up as dropped frames, not as an error.
- **Proposed ABI addition:** `wsc_encoder_encode_strided(e, base, stride,
  src_channels, ...)`, folding the de-stride and BGRA→BGR into the encoder's
  own buffer recycling. The Rust API already takes ownership with zero copy
  (`Encoder::encode_owned`) and hands back the retired reference buffer for
  reuse, so steady state allocates nothing.
- **Memory bound:** the encoder holds current + previous + long-term reference
  (+ one pending frame in async mode). At 4K BGR that is about 100-125 MB.
  The 31-minute soak (RESULTS §27) measured bounded RSS (177-248 MB, including an in-process decoder).

### 2.3 Dirty rects instead of re-detection

`SCStreamFrameInfo.dirtyRects` (an attachment on each sample) already says
what changed. WSC currently re-detects changes itself: phase A hashes every
tile row. That costs about 2.5-3.5 ms per 4K frame, a large share of the
remaining 4K60 budget (RESULTS §24).

Proposed ABI: `wsc_encoder_encode_dirty(e, pixels, len, rects, n_rects, ...)`.
Tiles outside every rect are treated as unchanged without comparing them.

Dirty rects are a hint from another component. If a rect is ever missing, a
lossless codec silently becomes wrong, so:

- **Backstop:** every Nth frame (default 60, once per second) runs full
  detection. Any tile the hint missed is coded normally and counted
  (`missed_dirty_tiles` in the stats). One wrong frame can persist for at most
  1 s.
- Any `SCStreamFrameInfo.status` other than `.complete` (`.idle`, `.blank`,
  `.suspended`, `.started`), a `contentRect`/`scaleFactor` change or a display
  reconfiguration forces full detection. A size change also starts a new
  keyframe (and a new segment, §3).
- **Validation mode** (debug builds and the real-capture study, §5): full
  detection on every frame, with a log of any disagreement. The hint is only
  trusted in production once that study shows zero misses.

Idle frames (`status == .idle`) are not encoded at all: the Matroska track is
variable frame rate. A static screen costs nothing, and no SKIP-only records
are needed.

### 2.4 The cursor as a separate layer

Set `SCStreamConfiguration.showsCursor = false` and record the cursor
separately:

- **Sprite:** the current cursor image (`NSCursor.currentSystem` image +
  hotspot), deduplicated by hash. It is written as a block in the
  `S_WAM/CURSOR` track only when it changes. The sprite is an RGBA PNG, a few
  KB, rare.
- **Position and visibility:** sampled at each captured frame's timestamp, in
  display points converted to capture pixels. It is written as a compact block
  (x, y as int16, sprite id, visible bit) in the same track.

Why:

- A cursor baked into the pixels dirties 1-4 tiles every frame it moves; these
  are INTRA or MIX tiles over whatever is underneath.
- It also invalidates the dirty-rect hint around itself.
- Separately it stays crisp at any playback zoom and can be hidden or
  highlighted after the fact.

Playback composites the sprite over the decoded frame; the cursor track is
designed to be ignorable. A player without cursor-track support shows no
cursor, so until WAM's player renders the track the recorder keeps
`showsCursor = true` (baked) as the default. This is a two-step rollout:
player support ships first, then the recorder flips.

### 2.5 Keyframes and timing

- **Keyframes by time:** force a key (`force_key = 1`) every 2 s of wall time,
  not every N frames, because the track is variable frame rate. Every keyframe
  also restarts all HEVC regions with an IDR, so seeking stays exact (soak:
  every keyframe of a 31-minute stream seeks bit-exactly).
- **Timestamps:**
  - Block timestamps are the capture PTS (host clock) of the frame each record
    belongs to; async mode makes this matter (§2.1).
  - Audio uses the same host clock, as the recorder does now.
  - A/V sync is therefore what it is today, plus nothing: the WSC delay is in
    encode latency, not in timestamps.
- **Latency:** in async mode a frame's bytes leave about one frame period
  later (RESULTS §23 has the end-to-end p50/p95/p99). For a file recorder this
  only affects how long the final frame takes to flush at stop.

### 2.6 Audio

Unchanged in principle. ScreenCaptureKit system audio (`capturesAudio = true`,
48 kHz float) and/or the microphone are encoded as the recorder does now and
muxed as their own Matroska track(s) beside `V_WSC`. The playback branch
already plays any admitted audio track beside `V_WSC` (its tests use PCM).

## 3. Fallback rules to plain HEVC

"Crisp text" is opt-in (§4). Even when it is on, the recorder writes plain
whole-frame VideoToolbox HEVC (today's path) when any of these hold at the
start of a recording:

1. **No hardware HEVC encoder** (`VtEncoder::available() == false`). Without
   it the hybrid cannot carry video regions; pure-WSC v2 at 60 fps with video
   on screen missed 23% of deadlines in round 3.
2. **Resolution × frame rate outside the measured budget** for the machine
   class. From rounds 3-4 on P-cores, with async regions:
   - up to 1440p60: OK;
   - 4K/5K at 60: not sustained in round 4 (RESULTS §23-24: the Retina
     article is 23-51% late), so 30 fps or plain HEVC until re-measured;
   - efficiency cores only (background QoS): never (RESULTS §23, §25).
   The table is data, shipped with the recorder, and should be re-measured per
   chip generation.
3. **Low Power Mode on, or battery below 20%, or `thermalState >= .serious`.**
   Hybrid costs 7-10x the CPU of whole-frame HEVC (RESULTS §23).
4. **HDR / 10-bit / extended-range capture** (`pixelFormat` other than 8-bit
   BGRA, or an EDR display without SDR tone mapping). WSC is 8-bit only.
5. **The user wants a file to share outside WAM.** WSC plays only in WAM. The
   recording UI offers "Export as HEVC" (a WAM-side transcode) instead of
   recording twice.

During a recording, a degrade ladder runs whenever the encoder falls behind:
more than 5% of frames late over a 2 s window, or queue depth above 2.

1. Switch to the low-power mode trials at the next keyframe. The tile size
   is fixed per stream, so mid-stream this is `WSC_LOW_POWER` without 32 px
   tiles; a new recording can start with 32 px tiles. Size cost: RESULTS §25.
2. Halve the capture rate (SCStream `minimumFrameInterval`). This is legal at
   any time in a VFR track.
3. Close the WSC segment and continue in plain HEVC in a new file, recorded as
   a linked pair: Matroska `SegmentFamily` / chapter, shown as one recording.
   This is a last resort. It is user-visible ("Crisp text paused: this Mac
   could not keep up") and logged.

Automatic fallbacks in the other direction already exist inside the codec:

- if the VideoToolbox region session fails mid-stream, the encoder continues
  as pure lossless WSC (tests: contained, text exact; RESULTS §27);
- region decode errors on playback freeze the region until its next IDR.

## 4. User-facing name: "Crisp text"

- **Setting:** *Crisp text* (off by default), in the recorder's quality
  options.
- **Description:** "Keeps text, code and interface pixel-perfect. Video on
  screen is compressed as usual. Files play in WAM; use Export to share them
  elsewhere."
- **When it is unavailable or falls back**, say why in one line: "Crisp text
  needs a Mac with a hardware HEVC encoder", "…is off in Low Power Mode",
  "…is limited to 1440p at 60 fps on this Mac".
- **Size hint** next to the toggle: an estimated MB/min from the measured
  averages (RESULTS §16, §22), shown as an estimate, not promised.
- Do not call it "lossless". It is lossless outside video regions only. The
  file header carries the "exact outside video regions" flag (DESIGN §9), and
  the player's info panel can show "Crisp text (text exact, video HEVC)".

## 5. Validation still needed on real captures (with consent)

Everything so far is synthetic or headless Chrome rendering (DESIGN §8). No
real screen was captured, by design. Before shipping:

1. **Consent and handling.**
   - Captures come only from people who opt in explicitly, for this study,
     knowing what is recorded. Team test machines running scripted workloads
     are preferred over anyone's real desktop.
   - Processing is local. Only aggregate metrics leave the machine (sizes,
     timings, detector decisions, hashes), never pixels. Captures are deleted
     once metrics are extracted.
   - Anyone can withdraw and have their numbers dropped.
   - Private media referenced in WAM's test notes stays out of this entirely.
2. **Content coverage:**
   - Retina 2x and 1x, external and mixed-DPI displays, ProMotion 120 Hz,
     dark/light mode;
   - IDEs and terminals, browsers (long scroll), slides, spreadsheets;
   - video calls, embedded video in pages, full-screen video, games;
   - window drags, Mission Control and Spaces transitions, notifications.
3. **Measurements:**
   - size per minute against plain HEVC at matched video quality (the method
     of RESULTS §22);
   - real-time misses and end-to-end latency (p50/p95/p99), CPU and energy
     (`powermetrics`), split P-cores vs E-cores;
   - RSS over 1 h or more.
4. **Region detector accuracy:**
   - precision and recall against hand-labelled video areas on a sample;
   - how often text is wrongly sent to HEVC (that text becomes lossy, the one
     outcome "Crisp text" must avoid);
   - how often video is left to WSC (cost only).
5. **Dirty-rect trust:** validation mode (§2.3) on every capture. The count of
   tiles that changed while outside the reported dirty rects must be zero
   before the hint is used without the per-second backstop.
6. **A/V sync and cursor:** sync drift over 1 h; cursor position against the
   baked cursor (record both in the study).
7. **Playback:** WAM decode timing on the real files (the method of
   PLAYBACK.md's 4K measurements); seeking and scrubbing across window
   switches; error containment with truncated or damaged files.

## 6. API additions this plan implies (none implemented)

| Addition | Why |
|---|---|
| `wsc_encoder_encode_strided` | one copy from IOSurface rows, BGRA→BGR folded in |
| `wsc_encoder_encode_dirty` + `missed_dirty_tiles` stat | ScreenCaptureKit dirty rects instead of re-detection, with backstop |
| per-record PTS passthrough (or a `frame_no` → PTS helper) | async records carry the right timestamp |
| `S_WAM/CURSOR` Matroska track (writer + WAM renderer) | cursor as a separate layer |
| switching mode trials (low power) mid-stream without a new encoder | degrade ladder step 1 |
