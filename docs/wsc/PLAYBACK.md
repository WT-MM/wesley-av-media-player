# WSC playback in WAM

WSC (WAM Screen Codec) is the lossless screen-content research codec from
branch `research/wsc-codec` (bitstream: `research/wsc/DESIGN.md` section 4
there). WAM plays it only when configured with `-DWAM_ENABLE_WSC=ON`; the
option defaults OFF, and an OFF build compiles exactly what origin/main does:
every change outside the WSC-only files is under `#if defined(WAM_ENABLE_WSC)`
(a tree-wide definition, because `MediaCodec::Wsc` is an enumerator), and
removing those blocks (`unifdef -t -UWAM_ENABLE_WSC`) gives the base files byte
for byte. The codec is vendored at `third_party/wsc` (snapshot of `392819c9`,
which decodes bitstream v1, v2 and v3) and built as a static library by
`cmake/RustCrate.cmake`; on macOS it pulls in the workspace's `wsc-vt` crate, so
the archive also links VideoToolbox, CoreMedia, CoreVideo and CoreFoundation.
A v2 stream whose header declares `near_delta > 0` may contain near-lossless
tiles (per-channel error at most `near_delta`), and a v3 stream may carry
lossy hardware-HEVC "video regions" (below); "bit-exact" means exact with what
the codec decodes, which for lossless WSC tiles is the source.

## Container decision

**WSC video is carried in Matroska, and a raw `.wsc` file is read as the
Matroska document it maps onto.** There is one demuxer: the existing one.

Matroska carriage:

| Matroska | WSC |
|---|---|
| `CodecID` | `V_WSC` |
| `CodecPrivate` | the 32-byte stream header (`WSCS` ...) |
| one `SimpleBlock` | exactly one complete frame record (`WSCF` header + payload) |
| `SimpleBlock` key flag | set on key records |
| `DefaultDuration`, `Cues`, audio tracks | as for any Matroska video |

Why this is the simplest robust choice, after reading the demuxer:

- `src/media/matroska_demuxer.cpp` already owns everything a playable track
  needs -- duration, the seek planner (Cues, or a scanned key-frame index when
  a file has none), accurate-seek preroll marking, A/V interleave, every audio
  codec WAM plays, the preview and QuickLook entry points, file-identity
  checks. Adding WSC there is one CodecID row and one descriptor branch, the
  same shape as `V_VP8`. A second container would have meant a new
  `MediaSourceBackendKind`, source, preview source, asset context and sample
  builder (the MPEG-TS backend is about 1,500 lines of platform code on top of its own demuxer), all to
  re-derive what Matroska already proves.
- Audio needs no new code: any track the Matroska source admits plays beside
  V_WSC (the tests use PCM).
- A raw `.wsc` (header, records, optional `WSCI`/`WSCE` trailer index) is
  structurally a degenerate Matroska file: one video track, self-delimiting
  frames, key flags. `wsc::makeRawMatroskaView` (`src/media/wsc_stream.cpp`)
  synthesizes only the EBML element headers (EBML header, Segment, Info with
  the exact duration, one V_WSC track, Clusters and SimpleBlock headers) and
  maps every payload byte straight onto the file. `prepareMatroskaLocalFile`
  wraps a file that starts with `WSCS` in that view; the file's own reader
  still proves identity. So raw files get the same seek, duration, preview
  and thumbnail code with no second demuxer.

Raw-file frame extents come from the trailer index when it is present and
proven (magic, exact size, CRC-32), else from a walk over the record headers
(`wsc_frame_header`). A record chain that does not tile the file (truncated,
damaged header) refuses the open: `Failed`, `InvalidContainer`, with the reason.

Timestamps in the raw view: one Matroska tick per frame when the frame
duration is a whole number of nanoseconds (25, 50, 60 fps ...), otherwise a
1 ms grid (30 fps: 0, 33, 67, 100 ms) with no `DefaultDuration`, so each frame
lasts until its successor rather than overlapping it. Rates above 1000 fps on
the millisecond grid are refused.

## Decode stage

`src/platform/macos/software_wsc_decoder.{hpp,mm}` implements the decoder
backend contract (`video_decoder_contract.hpp`) exactly as the WMV3 and VP8
stages do, and `VideoDecodeLane` selects it on the `'wscv'` codec type before
any VideoToolbox/libavcodec plan (WSC has one decoder, like WMV3).

- Capability: the codec is linked statically, so `available()` is a constant
  `true`; the facts row, the Matroska CodecID row, `machineAdmits` and the
  consumer's `admittedVideoCodec` all exist only in a WSC build.
- Threading: synchronous decode on the dispatcher worker; the codec splits
  slices across up to four scoped threads inside the call. One converted frame
  waits for `drainPresentation()`; surfaces come from the shared
  `SoftwarePresentationPool` (depth 6). A BGRA surface is exactly the
  worst-case surface the process budget is sized for (static_assert in
  `native_video_consumer.hpp`).
- Output: on the default layer route (`DisplayLayer` interop) the stage emits
  `32BGRA`, bit-exact with the encoded RGB (NEON swizzle; alpha forced
  opaque), tagged BT.709 primaries / sRGB transfer. The scene-graph route and
  the scrub preview sample NV12 in process, so for them the stage converts to
  BT.709 video-range NV12 (a scalar, lossy 4:2:0 view).
- Failure classification: key-frame gating after configure/flush; a sync
  sample whose record is not a key record is refused; a record the codec
  rejects (CRC, structure) is a `Rejected` submission whose latched error
  names the codec's reason, and the stage then refuses inter records until the
  next key frame (the codec has dropped its reference). Nothing decodes
  against a wrong reference.

## v3 hybrid streams: video regions

A v3 frame record carries, ahead of the WSC payload, up to eight tile-aligned
rectangles ("video in a window") whose pixels are an HEVC sub-stream, one slot
per region: 4-byte length-prefixed NAL units, with an IDR and VPS/SPS/PPS
whenever a region starts or resizes and on every WSC key frame. Outside the
regions the frame is exact WSC and never depends on region pixels. The codec
leaves region pixels grey and reports each region after a decode
(`wsc_decoder_region`).

**Playback decodes regions through WAM's own VideoToolbox stage**
(`RegionCompositor` in `software_wsc_decoder.mm`), not the codec's built-in
client: the region surfaces then obey the same decoder contract, surface
budget and hardware policy as every other HEVC decode in the player, and the
stage keeps one owner of VideoToolbox sessions. Per slot:

- On an IDR whose parameter sets differ from the slot's (a new or resized
  region, or the first after a seek), CoreMedia builds the format description
  from the VPS/SPS/PPS and its `hvcC`, and a `VideoToolboxDecoder` (OpenGL
  interop, so its surfaces are validated CPU-readable NV12/420f) is
  configured from that record.
- Each access unit is submitted and drained synchronously until its frame
  reaches the slot's sink (bounded at 2 s), then converted to RGB(A) with the
  BT.709 matrix the encoder tags (bilinear chroma, range from the surface) and
  written into the decoded WSC frame. Only then does the stage convert the
  frame for presentation, so the BGRA layer route and the NV12 scene-graph /
  preview route both get the composited frame.
- A slot absent from a frame has ended and is closed; `flush` (every seek)
  closes all of them, and the WSC key frame a seek lands on carries IDRs for
  every region.
- A region that cannot be decoded rejects the frame with the reason and
  waits for the next key frame (the WSC reference is intact, but the region
  needs an IDR).

Export (`wsc::writeRawFrames`, in the platform-neutral core) and the QuickLook
appex (which by design links no platform decode stage) cannot reach that
stage, so they let the codec composite the regions with its own VideoToolbox
client (`wsc_decoder_enable_videotoolbox`). Measured on the generated test
stream: WAM's path 38.3 dB region PSNR against the source, the codec's own
client 37.9 dB on the same access units.

## Seeking, duration

Unchanged Matroska machinery: the planner picks the key frame at or before the
target from Cues (or the scanned index -- the raw view writes no Cues, so raw
files always use the scan, whose entries are at least 1 s apart), the
consumer discards the `decodeOnly` preroll, and `flush` resets the codec's
reference. Duration is the Matroska duration (exact for raw files).

## Export

ffmpeg cannot decode WSC, so for a WSC input (`wsc::probeExportSource`) the
export feeds decoded frames to ffmpeg through the existing job runner:
`EditOptions::raw_video` makes `buildExportProcess` read
`-f rawvideo -pix_fmt rgb24|rgba -video_size WxH -framerate N/D -i pipe:0` as
input 0 and the original file as input 1 for audio (Matroska only), and
`BackgroundJob::start(label, command, feed)` writes the child's stdin from
`wsc::writeRawFrames` on a second thread. Every preset, trim, crop and retime
then works unchanged; a raw stream is never a stream copy. A child that stops
reading early (an `-t` trim) is success; a decode failure fails the job even
though ffmpeg exits 0 on the truncated input.

## QuickLook

The appex already decodes the planned key frame of a Matroska file; for V_WSC
it decodes that key record with the (static) codec and wraps it as an sRGB
CGImage -- one WSC decode (v3 regions composited by the codec, above).
`.mkv` is already a claimed type. Raw `.wsc` is a document type of its own in a
WSC build: `com.wesleymaa.wam.wsc` (conforms to `public.movie` and
`public.data`, extension `wsc`) is exported by the app with an Owner-rank
document type, and imported and listed in `QLSupportedContentTypes` by the
appex, which must declare a type itself for LaunchServices to route it (see
that plist's note on `.mkv`). The declarations are substituted into both
plist templates by CMake only when `WAM_ENABLE_WSC` is ON; an OFF build's
placeholders expand to nothing. `macos_wsc_uti` checks the built plists; the
thumbnail decode itself is checked by `macos_quicklook_thumbnail_wsc`.
Finder's own routing was not exercised (no GUI session in the tests).

## Known limits

- **Frame records over 8 MiB are refused** (`SampleLimit`, at open), like any
  oversized access unit. Kept, not lifted: 8 MiB
  (`MediaSourceLimits::kHardMaximumVideoSampleBytes`) is the player-wide
  compressed-sample contract -- the Matroska parser's block cap, the source's
  sample validation, the dispatcher's documented 12 MiB video read-ahead bound
  (4 MiB high-water + one maximum sample, static_asserted), and every
  decoder's access-unit check all derive from it. A WSC-only bound derived
  from the stream (e.g. 2 x width x height x channels + headers, ~57 MB at the
  4K envelope) means threading a per-track limit through those eight sites
  and re-deriving the read-ahead budget; that is a cross-cutting change for
  the owner to decide, not a codec plumbing detail. Measured at 3840x2160:
  two frames of testsrc2 (synthetic natural content) are 1.1 MB in total, a
  frame of pure noise is 23.9 MB. Real screen content sits far below the cap,
  and v3 hands exactly the natural content that inflates a record to
  hardware HEVC, so a hybrid recording keeps its records small.
- **Coded size is capped by the player's 4K envelope** (4096x2320, at most
  9,502,720 px), not the codec's 16384. Kept: it is the decoded-surface
  envelope of the whole player. The process-wide surface budget is 384 MiB,
  and a WSC display-layer surface is BGRA at 4 B/px in a pool of six:
  6 x 38 MB fits at 4K; 5K (5120x2880) is 6 x 59 MB = 354 MB, the whole
  budget for one window; 6K (6016x3384) is 6 x 81 MB = 490 MB, over it; 8K
  is 6 x 133 MB. Lifting it means re-deriving that budget (and the
  VideoToolbox surfaces that share it) for every codec, or a smaller WSC
  pool -- again an owner decision. A 5K/6K recording today is refused at open
  as `Unsupported` (`CodedDimensionLimit`), so the session falls back to the
  compatibility route, which cannot decode WSC either; the user sees a
  failure, not a crash.
- Raw-file seeks use the scanned key-frame index (>= 1 s apart), so a seek may
  decode up to a second plus one GOP of preroll.
- Export decodes from the first frame even for a trimmed range (ffmpeg drops
  the leading frames); a plan from the key frame before the in point is the
  upgrade.
- Export failure text from the decode feed is not surfaced in the UI (the job
  runner reports an exit code).
- The UI's "stream copy" hint for the MKV preset does not know about WSC; the
  export itself re-encodes.
- `cmake/RustCrate.cmake` itself tracks `wsc-ffi/src/*.rs` only; the WSC
  block in `CMakeLists.txt` appends every workspace `*.rs`/`*.toml` and the
  lock file to the archive's dependencies (`add_custom_command(... APPEND)`
  on the helper's output path), so a resync rebuilds without a manual clean.

## Tests (`-DWAM_ENABLE_WSC=ON`)

- `macos_wsc_playback` (`tests/wsc_playback_test.mm`): synthetic screen
  frames encoded in process through the C ABI; raw files with and without the
  index and V_WSC Matroska with PCM audio, through `MatroskaMediaSource` and
  the decode lane; bit-exact BGRA against the source frames; exact timing and
  duration on both tick grids, for v2 (default) and v1 streams; a v2
  `near_delta = 2` stream within +-2 of the source; accurate seeks equal
  sequential decode (raw and Matroska Cues); truncated / bad-header files refuse the open with
  `InvalidContainer`; an over-cap record is refused as `SampleLimit`; a
  corrupted record is a classified `Rejected` and decode resumes at the next
  key frame; the NV12 path; export of Matroska+audio and a trimmed raw export
  through the job runner, checked with ffprobe (frame count, size, audio
  stream). v3: a 320x192 stream with a natural-content window encoded in
  process with hardware HEVC regions (`version = 3`,
  `wsc_encoder_enable_regions`); every pixel outside the regions bit-exact,
  region PSNR > 30 dB (and within 1.5 dB of the codec's own client), a seek
  into a region GOP identical to sequential decode, the NV12 route's region
  luma > 30 dB, and a v3 export frame count. The region checks print a skip
  and pass when no hardware HEVC encoder is available.
- `macos_quicklook_thumbnail_wsc`: the appex decode path on the generated
  files, a v3 file included (its planned key frame carries a region IDR).
- `macos_wsc_uti`: the built app and appex plists declare and claim the type.
- `wsc_ffi_rust`, `wsc_ffi_rust_lint`: the vendored crate's own tests, fmt
  and clippy.
- `jobs` (WSC builds): the raw-video export arguments and the stdin feed.
