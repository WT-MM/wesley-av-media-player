# Fuzzing

Coverage-guided fuzzing (libFuzzer, ASan + UBSan) of every in-tree parser that
reads bytes from a file WAM did not write, plus the state file. Harnesses live
in `tests/fuzz/`; this file says how to run them, what each one drives, what
the campaign reached and what it found.

## Build and run

Apple's toolchain ships no libFuzzer runtime, so the fuzzers build with
Homebrew LLVM (`WAM_FUZZ_LLVM`, default `/opt/homebrew/opt/llvm`) in their own
tree. `WAM_BUILD_FUZZERS` is `OFF` by default, and then nothing under
`tests/fuzz` is configured, built or run: a normal build and CI never see it.

```sh
tests/fuzz/build.sh                       # -> <repo>-fuzz-build/tests/fuzz/wam_fuzz_<name>
python3 tests/fuzz/make_seeds.py <repo>-fuzz-build/seeds   # synthetic seeds (needs ffmpeg)
tests/fuzz/run.sh matroska 1200           # one harness, 20 minutes
tests/fuzz/run.sh wma 0                   # replay the committed corpus once
```

Two harnesses compile the app's Qt-side code, so the build also needs Qt
(`WAM_FUZZ_QT`, default `/opt/homebrew/opt/qt`) and the pinned FFmpeg headers
in `third_party/ffmpeg-lgpl`.

`build.sh` links against Homebrew's own libc++ (its libFuzzer crashes in
`AddToCorpus` against the system one), names the Xcode `ld` explicitly (a conda
`ld64` earlier in `PATH` asserts), and leaves `CMAKE_BUILD_TYPE` empty so
`NDEBUG` is undefined and product asserts fire.

`run.sh` runs one fuzzing process (`-fork=1` with `-ignore_crashes/timeouts/
ooms`, so a long run collects every distinct finding) with `-timeout=10
-rss_limit_mb=2048 -malloc_limit_mb=1024`; any single allocation above 1 GiB is
a finding. Corpus, findings and logs go to `<build>/corpus/<name>`,
`<build>/artifacts/<name>` and `<build>/logs/<name>.log`. Harnesses that parse
the same container read each other's corpora. Keep at most three running at
once, for example:

```sh
printf '%s\n' "matroska 1200" "mpegts 1200" ... |
  xargs -P 3 -L 1 zsh -c 'tests/fuzz/run.sh $0 $1'
```

`WAM_FUZZ_VERBOSE=1 <fuzzer> <file>` makes the demux harnesses say how deep an
input got (prepare verdict, samples per cursor, format description, sample
build; chapters, tracks and cues for the others), which is how the seed set was
checked to actually reach the code each harness is for.

### Regression cases

Every fuzz finding is a test of the normal suite, next to the other tests of
the code it broke, so it runs without a fuzzer build: see the findings table.
After changing a parser, replay its full corpus (see "Seeds and corpus") with
`run.sh <harness> 0`.

## Harnesses

Every harness is one `WAM_FUZZ_TARGET` in `tests/fuzz/fuzz_<name>.cpp|.mm`.
Readers are memory-backed (`MemoryReader`), and fail a read across EOF the way
`StableFileReader` does; they also abort on read amplification (more than
64 MiB + 4096 passes over the input), the I/O face of an unbounded rescan.
Loops in the harnesses are bounded, the product's are not: a product loop that
does not terminate shows up as a libFuzzer timeout.

| Harness | Drives | Reachable from |
|---|---|---|
| `quicklook` | The thumbnail extension's exact path (`wam_thumbnail_frame.mm`): `prepare` with a required video track, the 10 %-in `planGeneration`, the first keyframe, `createVideoFormatDescription` (avcC/hvcC/vpcC/av1C/esds into CoreMedia) and the compressed sample build (Annex B to AVCC for TS). Matroska first, MPEG-TS as fallback, as the appex does. Only the final VideoToolbox decode is left out. | **QuickLook** (Finder thumbnails files the user never opened) |
| `matroska` | `prepareMatroska` (EBML header, SeekHead, Info, Tracks, Cues or Cluster scan, CodecPrivate admission for every track: avcC/hvcC/av1C/vpcC, AAC, AC-3, MP3, Opus, Vorbis, FLAC, PCM, ACM), `planGeneration` at six targets in both seek modes, video and audio cursors read to the end (lacing: Xiph, EBML, fixed), every sample's ranges copied out | open, drag-and-drop, QuickLook (shared prepare) |
| `mpegts` | `prepareMpegTs` (188/192-byte framing, PAT/PMT and program grading, the first units and the last time stamps, codec configuration capture incl. LATM StreamMuxConfig), planning, cursors, every unit framed for the decoder. The unit reader alone is also compared with a plain oracle, on the branch `perf/ts-reader-trials` | open, drag-and-drop, QuickLook |
| `matroska_subtitles` | The subtitle inventory pass and every track's load: S_TEXT/UTF8, ASS, SSA, WebVTT Blocks and BlockGroups, S_HDMV/PGS and S_VOBSUB (with the .idx CodecPrivate), zlib streams, and the Cues and Tags that name and count a track's Blocks. A text track read through its index must have every caption the walk alone finds | open (inventory); track pick (load); default/forced tracks auto-load |
| `mp4_subtitles` | `inspectMp4SubtitleTracks` and `loadMp4SubtitleTrack` (moov walk, stsd/stts/stsz/stsc/stco/co64, tx3g samples with styl) | open (inventory); track pick (load) |
| `fragmented_mp4` | `fmp4::readMovie` and `fmp4::Walk` (moov, moof, tfhd/tfdt/trun) through a large and a tiny window, and every seek against a full list of the samples | open and playback of a fragmented MP4 |
| `flv_tags` | `flv::Walk` and `flv::readEnds` (tag headers, AVC and AAC packet types) through a large and a tiny window, every seek against a full list of the samples, and the end read backwards against the walk | open and playback of an FLV |
| `ts_packet` | TS headers/adaptation fields, PSI section assembly, PAT/PMT, PES headers, the Annex B walker and AVCC conversion, access-unit scans, HEVC SPS, MPEG-2 sequence headers, ADTS, a LOAS/LATM frame chain | as `mpegts`, without needing a valid stream first |
| `video_config` | `inspectVideoCodecConfiguration` for every codec x record kind, VP8/VP9 keyframe headers, MPEG-4 Visual VOL/esds and the esds builder | open, QuickLook (via the demuxers); libavformat open (extradata) |
| `audio_codecs` | AAC AudioSpecificConfig, AC-3/E-AC-3 syncframes and their per-packet match, MPEG audio headers and the LAME/Xing tag, OpusHead and TOC, Vorbis and FLAC CodecPrivate, WAVEFORMATEX for WMA, ADPCM MS/IMA formats and block decode | open (all routes) |
| `captions` | A/53 cc_data from AVCC SEI, the CEA-608 decoder on all four channels, `LiveCaptionFeed` | open (H.264/HEVC with captions) |
| `text_subtitles` | SRT, ASS/SSA, WebVTT sidecar parsers, `parseSubtitleFile`, Block payload rendering and tag stripping, `normalizeCueText`, the tx3g sample decoder; cue ordering and lookup invariants | drag-and-drop / sidecar subtitle, track pick |
| `pgs` | PGS display sets as Matroska Blocks, down to RLE and palette expansion | track pick; default/forced tracks auto-load |
| `vobsub` | VobSub .idx metadata and SPU packets, RLE, the duration policy | track pick |
| `wma` | The in-tree WMA v2 decoder (`third_party/wam-wmcodecs`), configured as `WamWmaBackend` does, superframe count, decode, flush, drain | open of an ASF/WMA file |
| `wmv3` | The in-tree WMV3 (VC-1 Simple/Main) decoder, STRUCT_C admission and frames at any coded size up to 200x200; every plane's stated geometry is touched | open of an ASF/WMV file |
| `state_store` | The state file loader (settings, positions, recent files, saved queue, per-file memory), then save and reload, which must keep all of it | launch (hostile only: the file is WAM's own) |
| `chapters` | `loadMatroskaChapters` (editions, atoms, displays), `loadMp4Chapters` (QuickTime chapter track, Nero `chpl`) by path and in memory, which must agree, and `sanitizeTitle`; lists must be sorted, bounded and valid UTF-8 | open |
| `sidecar_subtitles` | `SubtitleSources`: the sidecar naming rule, then the file as a selected source (extension, bounded read, parse, cue lookup) | open (a subtitle next to the video attaches by itself), drag-and-drop |
| `track_inventory` | `probeNativeAudioTracks` for MPEG-TS (PAT/PMT, languages, channel counts), Matroska's head, the container sniff and MP4 top-level box walk that pick the backend, the menu labels, `inspectMp4SubtitleTracks`; the first two listed audio tracks are then opened with `preferredAudio` | open; Audio menu |

## Seeds and corpus

`tests/fuzz/make_seeds.py` writes every seed from scratch: ffmpeg lavfi
sources (64x48 pictures, one second, each file well under 100 KB) for the
container and codec matrix, and hand-assembled bytes for what ffmpeg never
writes (Matroska lacing, BlockGroups with durations, PGS and VobSub tracks,
A/53 SEI, WMV3 frames from `tests/software_wmv3_test.mm`, WMA with the LSP
exponent flag). No private media is used. `tests/fuzz/dict/` holds the
Matroska element IDs and CodecIDs, TS/PES/start-code tokens, ISO BMFF box names
and subtitle syntax.

`tests/fuzz/corpus/` holds only the minimised inputs of F1, F2, F4
and F7. `run.sh <harness> 0` replays them, and says so when a harness has none.

The campaign's corpus is kept on the `test/fuzzing` branch, at f4421e81
(3.4 MB, 7,866 inputs). To use it, put it in the working tree without
committing it:

```sh
git restore --source=f4421e81 -- tests/fuzz/corpus
```

It is each harness's corpus reduced to the inputs that add coverage (`-merge=1`, or `-set_cover_merge=1` for
`chapters`, `sidecar_subtitles`, `track_inventory` and `state_store`), from
inputs under a per-harness size cap (800 B to 6 KB), plus the minimised
findings. It reaches the "reduced edges" below; the rest of the full corpora
(over 100 MB) is reproduced by regenerating the seeds and fuzzing.

## Campaign

The first campaign ran on the code before #70: 180,938,939 executions over the
first fifteen harnesses, which found F1, F2 and F4. The second ran on the
merged code (`main` at #72 plus the input-bounds fixes), three processes at a
time on a busy machine, which is why the counts are lower. It found nothing
new; "edges" is libFuzzer's `cov` at its end, "reduced" what the corpus at
f4421e81 alone reaches.

| Harness | First campaign execs | Second: min | Second: execs | Edges | Reduced edges |
|---|---:|---:|---:|---:|---:|
| `matroska` | 3,743,071 | 20 | 229,363 | 4308 | 2790 |
| `mpegts` | 937,443 | 20 | 115,757 | 2477 | 914 |
| `quicklook` | 3,520,831 | 20 | 105,388 | 5390 | 2314 |
| `matroska_subtitles` | 41,591,142 | 20 | 935,309 | 2529 | 1872 |
| `mp4_subtitles` | 2,146,470 | 16 | 201,698 | 856 | 715 |
| `ts_packet` | 6,415,217 | 20 | 1,076,063 | 664 | 653 |
| `video_config` | 48,114,008 | 20 | 6,721,592 | 2083 | 2064 |
| `audio_codecs` | 35,612,773 | 20 | 23,937,065 | 572 | 546 |
| `captions` | 4,268,185 | 20 | 2,324,481 | 662 | 654 |
| `text_subtitles` | 18,649,361 | 20 | 4,434,882 | 985 | 980 |
| `pgs` | 1,666,596 | 20 | 320,862 | 695 | 678 |
| `vobsub` | 524,611 | 20 | 177,026 | 484 | 480 |
| `wma` | 217,745 | 20 | 10,360 | 594 | 579 |
| `wmv3` | 12,326,393 | 20 | 1,379,485 | 1448 | 1444 |
| `state_store` | 1,205,093 | 20 | 430,492 | 1397 | 1393 |
| `chapters` | - | 20 | 3,543,881 | 1969 | 1848 |
| `sidecar_subtitles` | - | 16 | 212,428 | 1199 | 1195 |
| `track_inventory` | - | 20 | 551,580 | 5368 | 2733 |

46,707,712 executions in the second campaign, plus 2,996,964 from 20-minute
runs of `mp4_subtitles` and `sidecar_subtitles` that a bug in `run.sh` (fixed)
started without seeds. Their seeded reruns were stopped at 16 minutes. All
of it preceded the F6 fix; afterwards the `pgs` and `matroska_subtitles`
campaign corpora were replayed clean, not fuzzed further.

Per product file, the union of the harnesses' edge coverage (from
`-print_coverage`, first campaign) was about 36 % of `matroska_demuxer.cpp`, 45 % of
`matroska_ebml.cpp`, 44 % of `mpegts_demuxer.cpp`, 59 % of
`mpegts_packet.cpp`, 63 % of `video_codec_configuration.cpp`, 55 % of
`mp4_subtitles.cpp`, 40 % of `wmv3dec.c` and 38 % of `wma_decoder.cpp`.
Edge counts include every refusal branch, so these are lower bounds on
what is exercised, not targets.

## Findings

None is reachable from QuickLook. MP4 text tracks are never auto-selected, so
F1-F3 need the user to pick the subtitle track: open + one click. F5, F6
and F7 also apply to a default or forced PGS track, which loads by itself. F3,
F5 and F6 were found by reading the code while writing a harness and confirmed
by measurement, F7 in review, the others by fuzzing.

| # | Input | Effect | Root cause | Regression test (normal suite) |
|---|---:|---|---|---|
| F1 | 592 B | `reserve(0xFFFFFFFF)` of `uint64_t`: a 32 GiB allocation inside a `noexcept` function | `mp4_subtitles.cpp`: the stco/co64 entry count was trusted before the box bounded it | `mp4_subtitle_findings` |
| F2 | 592 B | cues that end before they start reach cue lookup and the overlay | `mp4_subtitles.cpp`: `ticks * 1e9` wraps in 64 bits, and a >1 GHz timescale truncates a one-tick cue to nothing | `mp4_subtitle_findings` |
| F3 | generated, 13 MB moov (800k chunks) | ~16 s at 800k chunks, hours at the 64 MB moov cap, on a worker the UI joins at the next open or close | `mp4_subtitles.cpp`: every stsc entry rewrote its chunk run with no ordering check, so entries x chunks | `chapters` |
| F4 | 18 B (a WAVEFORMATEX) | undefined float-to-int conversion; no live misbehaviour observed | `wma_decoder.cpp`: `nAvgBytesPerSec` up to 2^32-1 makes bytes per frame exceed `int` | `wma_decoder_limits` |
| F5 | 230 B | a 512 MB picture composed on the GUI thread (17 GB in the far corner of the canvas) | `subtitle_sources.cpp`: each PGS object's size is bounded, the rectangle around two objects placed anywhere on a 65535x65535 canvas was not | `player_controller_lazy` |
| F6 | 13 KB per 8.8 MB kept | decoded PGS cues held without a byte limit | `subtitle_pgs.cpp`: the running total was reset at every epoch start while the cues were kept | `subtitle_bitmap` |
| F7 | 1.9 KB (zlib) | 13 s of drawing, with no cancel within a Block; 335 KB of another kind held 290 MB | `subtitle_pgs.cpp`: a composition could show a full-screen object 255 times, and an epoch's objects were kept without a limit | `subtitle_bitmap` |

## What is not covered

* **The VideoToolbox decode** in the QuickLook path, the AVFoundation route and
  libavformat/libavcodec themselves: system or third-party code. WAM's own code
  on the libavformat route (extradata through `parseOpusIdentificationHeader`,
  `parseAacLcAudioSpecificConfig`, `parseWmaWaveFormat`,
  `inspectVideoCodecConfiguration`) is covered by the leaf harnesses.
* **Audio sample builds and format descriptions** on the open path
  (`matroska_media_source.mm`, `mpegts_media_source.mm`,
  `layOutMpegTsAudioFrames`, `findAdtsAccessUnitStart`: 0 % in
  `mpegts_sample_builder.mm`). They need the CoreAudio converter set-up the
  sources do; only the video build that QuickLook uses is driven.
* **`validateWaveAdpcm` and `mp3LsfGapless`** (`avfoundation_media_source.mm`)
  read RIFF chunks and an MP3 header from disk inside an anonymous namespace.
  Reviewed instead: both bound every read by the chunk size, the file size and
  a fixed buffer; the parsers they call (`parseAdpcmWaveFormat`,
  `inspectMp3LsfGapless`) are fuzzed.
* **WMV3 loop filter, range reduction, multires and B-frames**: refused by
  `parse_sequence`, so `wmv3_dsp.c`'s loop filters (0 %) are unreachable.
  P-picture motion compensation is reached but shallowly (`wmv3_put_mspel8`
  64/246 edges): the only seeds are four hand-built 16x16 Simple-profile
  packets, as no WMV3 encoder exists.
* **WMA** runs at ~30 execs/s (the per-decoder VLC table build dominates), so
  it had the fewest executions; noise coding and the LSP path are reached but
  `decode_block` stays near 60 %.
* **Deeper Matroska and MPEG-TS states**: Cues with many CuePoints
  (`parseCues` ~60 %), the variable-frame Vorbis descriptor, the TS refine
  scan and `buildAvcCFromAnnexB` remain partly uncovered: they need large,
  internally consistent files that byte mutation of 64x48 seeds rarely builds.
  A structure-aware (EBML/TS-aware) mutator would be the next step.
* **M2TS track inventory**: the campaign ran before `probeNativeAudioTracks`
  could read 192-byte-packet files (4513545b), so `track_inventory` has barely
  been there.
* **Matroska subtitle path form** (`loadMatroskaSubtitleTrack(path, ...)`): the
  harness drives the reader form; the path form adds only the open and the
  file-identity recheck.
