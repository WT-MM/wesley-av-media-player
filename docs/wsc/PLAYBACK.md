# WSC playback in WAM

WSC (WAM Screen Codec) is the lossless screen-content research codec from
branch `research/wsc-codec` (bitstream: `research/wsc/DESIGN.md` section 4
there). WAM plays it only when configured with `-DWAM_ENABLE_WSC=ON`; the
option defaults OFF, and an OFF build compiles none of the code below. The
codec is vendored at `third_party/wsc` (snapshot of `7170526`, which decodes
bitstream v1 and v2) and built as a static library by `cmake/RustCrate.cmake`.
A v2 stream whose header declares `near_delta > 0` may contain near-lossless
tiles (per-channel error at most `near_delta`); "bit-exact" below means exact
with what the codec decodes, which for a lossless stream is the source.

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
CGImage -- one decode, no VideoToolbox. `.mkv` is already a claimed type, so
WSC-in-Matroska thumbnails work. Raw `.wsc` decodes in the harness too, but
Finder will not ask until an exported `.wsc` UTI is declared in
`packaging/quicklook/Info.plist` and `packaging/Info.plist.in`; that is left
for when the format is no longer a research format.

## Known limits

- A frame record over 8 MiB (`MediaSourceLimits::kHardMaximumVideoSampleBytes`)
  is refused by the source, like any oversized access unit. Screen content
  stays far below that; noise-like 4K content may not.
- Coded size is capped by the player's 4K envelope (4096x2320), not the
  codec's 16384.
- Raw-file seeks use the scanned key-frame index (>= 1 s apart), so a seek may
  decode up to a second plus one GOP of preroll.
- Export decodes from the first frame even for a trimmed range (ffmpeg drops
  the leading frames); a plan from the key frame before the in point is the
  upgrade.
- Export failure text from the decode feed is not surfaced in the UI (the job
  runner reports an exit code).
- The UI's "stream copy" hint for the MKV preset does not know about WSC; the
  export itself re-encodes.
- `cmake/RustCrate.cmake` tracks `wsc-ffi/src/*.rs` only, so editing the
  vendored `wsc/src` needs a clean of `<build>/cargo/wsc_ffi` (a resync).

## Tests (`-DWAM_ENABLE_WSC=ON`)

- `macos_wsc_playback` (`tests/wsc_playback_test.mm`): synthetic screen
  frames encoded in process through the C ABI; raw files with and without the
  index and V_WSC Matroska with PCM audio, through `MatroskaMediaSource` and
  the decode lane; bit-exact BGRA against the source frames; exact timing and
  duration on both tick grids, for v2 (default) and v1 streams; a v2
  `near_delta = 2` stream within +-2 of the source; accurate seeks equal sequential decode (raw and
  Matroska Cues); truncated / bad-header files refuse the open with
  `InvalidContainer`; a corrupted record is a classified `Rejected` and decode
  resumes at the next key frame; the NV12 path; export of Matroska+audio and
  a trimmed raw export through the job runner, checked with ffprobe (frame
  count, size, audio stream).
- `macos_quicklook_thumbnail_wsc`: the appex decode path on the generated
  files.
- `wsc_ffi_rust`, `wsc_ffi_rust_lint`: the vendored crate's own tests, fmt
  and clippy.
- `jobs` (both builds): the raw-video export arguments and the stdin feed.
