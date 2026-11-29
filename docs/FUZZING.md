# Fuzzing

Coverage-guided fuzzing (libFuzzer, ASan + UBSan) of every in-tree parser that
reads bytes from a file WAM did not write, plus the state file. Harnesses live
in `tests/fuzz/`; this file says how to run them, what each one drives, what
the campaign reached and what it found.

## Build and run

Apple's toolchain ships no libFuzzer runtime, so the fuzzers build with
Homebrew LLVM (`WAM_FUZZ_LLVM`, default `/opt/homebrew/opt/llvm`) in their own
tree. Nothing here touches a normal build: `WAM_BUILD_FUZZERS` is `OFF` by
default and the normal tree only ever builds the replay test.

```sh
tests/fuzz/build.sh                       # -> <repo>-fuzz-build/tests/fuzz/wam_fuzz_<name>
python3 tests/fuzz/make_seeds.py <repo>-fuzz-build/seeds   # synthetic seeds (needs ffmpeg)
tests/fuzz/run.sh matroska 1200           # one harness, 20 minutes
```

`build.sh` links against Homebrew's own libc++ (its libFuzzer crashes in
`AddToCorpus` against the system one), names the Xcode `ld` explicitly (a conda
`ld64` earlier in `PATH` asserts), and leaves `CMAKE_BUILD_TYPE` empty so
`NDEBUG` is undefined and product asserts fire.

`run.sh` runs one fuzzing process (`-fork=1` with `-ignore_crashes/timeouts/
ooms`, so a long run collects every distinct finding) with `-timeout=10
-rss_limit_mb=2048 -malloc_limit_mb=1024`; any single allocation above 1 GiB is
a finding. Corpus, findings and logs go to `<build>/corpus/<name>`,
`<build>/artifacts/<name>` and `<build>/logs/<name>.log`. Harnesses that parse
the same container (Matroska, QuickLook, Matroska subtitles; MPEG-TS and
QuickLook) read each other's corpora. Keep at most four running at once, for
example:

```sh
printf '%s\n' "matroska 1800" "mpegts 1500" ... |
  xargs -P 4 -L 1 zsh -c 'tests/fuzz/run.sh $0 $1'
```

`WAM_FUZZ_VERBOSE=1 <fuzzer> <file>` makes the demux harnesses say how deep an
input got (prepare verdict, samples per cursor, format description, sample
build), which is how the seed set was checked to actually reach the code each
harness is for.

### In ctest

`fuzz_regression` replays the committed corpus (`tests/fuzz/corpus/<name>/`)
through every harness entry point with no fuzzer runtime (`wam_fuzz_replay`),
so a change that makes a corpus input crash or trip a harness invariant fails
the normal suite. `fuzz_finding_<id>` are the per-finding regression tests
(`tests/fuzz/findings_test.cpp`), each embedding its minimized input.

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
| `mpegts` | `prepareMpegTs` (188/192-byte framing, PAT/PMT and program grading, the PES/PTS index scan, codec configuration capture incl. LATM StreamMuxConfig), planning, cursors, `copyAccessUnit` gathers | open, drag-and-drop, QuickLook |
| `matroska_subtitles` | The subtitle inventory pass and every track's load: S_TEXT/UTF8, ASS, SSA, WebVTT Blocks and BlockGroups, S_HDMV/PGS and S_VOBSUB (with the .idx CodecPrivate) | open (inventory); track pick (load); default/forced tracks auto-load |
| `mp4_subtitles` | `inspectMp4SubtitleTracks` and `loadMp4SubtitleTrack` (moov walk, stsd/stts/stsz/stsc/stco/co64, tx3g samples with styl) | open (inventory); track pick (load) |
| `ts_packet` | TS headers/adaptation fields, PSI section assembly, PAT/PMT, PES headers, the Annex B walker and AVCC conversion, access-unit scans, HEVC SPS, MPEG-2 sequence headers, ADTS, a LOAS/LATM frame chain | as `mpegts`, without needing a valid stream first |
| `video_config` | `inspectVideoCodecConfiguration` for every codec x record kind, VP8/VP9 keyframe headers, MPEG-4 Visual VOL/esds and the esds builder | open, QuickLook (via the demuxers); libavformat open (extradata) |
| `audio_codecs` | AAC AudioSpecificConfig, AC-3/E-AC-3 syncframes and their per-packet match, MPEG audio headers and the LAME/Xing tag, OpusHead and TOC, Vorbis and FLAC CodecPrivate, WAVEFORMATEX for WMA, ADPCM MS/IMA formats and block decode | open (all routes) |
| `captions` | A/53 cc_data from AVCC SEI, the CEA-608 decoder on all four channels, `LiveCaptionFeed` | open (H.264/HEVC with captions) |
| `text_subtitles` | SRT, ASS/SSA, WebVTT sidecar parsers, `parseSubtitleFile`, Block payload rendering and tag stripping, `normalizeCueText`, the tx3g sample decoder; cue ordering and lookup invariants | drag-and-drop / sidecar subtitle, track pick |
| `pgs` | PGS display sets as Matroska Blocks, down to RLE and palette expansion | track pick; default/forced tracks auto-load |
| `vobsub` | VobSub .idx metadata and SPU packets, RLE, the duration policy | track pick |
| `wma` | The in-tree WMA v2 decoder (`third_party/wam-wmcodecs`), configured as `WamWmaBackend` does, superframe count, decode, flush, drain | open of an ASF/WMA file |
| `wmv3` | The in-tree WMV3 (VC-1 Simple/Main) decoder, STRUCT_C admission and frames at any coded size up to 200x200; every plane's stated geometry is touched | open of an ASF/WMV file |
| `state_store` | The state file loader, then save and reload | launch (hostile only: the file is WAM's own) |

## Seeds and corpus

`tests/fuzz/make_seeds.py` writes every seed from scratch: ffmpeg lavfi
sources (64x48 pictures, one second, each file well under 100 KB) for the
container and codec matrix, and hand-assembled bytes for what ffmpeg never
writes (Matroska lacing, BlockGroups with durations, PGS and VobSub tracks,
A/53 SEI, WMV3 frames from `tests/software_wmv3_test.mm`, WMA with the LSP
exponent flag). No private media is used. `tests/fuzz/dict/` holds the
Matroska element IDs and CodecIDs, TS/PES/start-code tokens, ISO BMFF box names
and subtitle syntax.

The full campaign corpus is ~125 MB, so what is committed is a budget:
`tests/fuzz/corpus/` (1.99 MB, 7,105 inputs) is each harness's corpus run
through `-merge=1` (set cover over coverage features) restricted to inputs
under a per-harness size cap (800 B to 6 KB), plus the minimized findings.
It reaches the "committed edges" column below; the rest of the coverage is
reproduced by regenerating the seeds and fuzzing.

## Campaign

Four rounds, at most four fuzzing processes at a time. Rounds 2-4 ran with
the MP4 fixes and `origin/main` merged; round 4 also had the WMA fix. "Execs" and "time" sum
all rounds; "edges" and "features" are libFuzzer's `cov`/`ft` when the
final corpus is reloaded (`-runs=0`), so they are comparable across
harnesses; "committed" is the edge count the committed corpus alone reaches.

| Harness | Rounds | Time (min) | Execs | Edges | Features | Corpus | Committed edges |
|---|---|---:|---:|---:|---:|---:|---:|
| `matroska` | 1-4 | 96 | 3,743,071 | 4997 | 13008 | 926 | 2769 |
| `mpegts` | 1-4 | 91 | 937,443 | 2753 | 7508 | 852 | 907 |
| `quicklook` | 1-4 | 105 | 3,520,831 | 5793 | 15211 | 1467 | 2287 |
| `matroska_subtitles` | 1-3 | 60 | 41,591,142 | 2771 | 9624 | 1178 | 1872 |
| `mp4_subtitles` | 1-3 | 56 | 2,146,470 | 842 | 3398 | 354 | 682 |
| `ts_packet` | 1-2 | 18 | 6,415,217 | 659 | 1875 | 414 | 653 |
| `video_config` | 1-3 | 28 | 48,114,008 | 2069 | 4216 | 995 | 2063 |
| `audio_codecs` | 1-2 | 15 | 35,612,773 | 531 | 989 | 301 | 546 |
| `captions` | 1-2 | 13 | 4,268,185 | 654 | 3224 | 575 | 654 |
| `text_subtitles` | 1-2 | 15 | 18,649,361 | 980 | 4111 | 781 | 980 |
| `pgs` | 1-2 | 13 | 1,666,596 | 751 | 2240 | 275 | 751 |
| `vobsub` | 1-2 | 13 | 524,611 | 480 | 1977 | 366 | 480 |
| `wma` | 1-4 | 101 | 217,745 | 601 | 2303 | 361 | 579 |
| `wmv3` | 1-2 | 25 | 12,326,393 | 1444 | 8450 | 2230 | 1444 |
| `state_store` | 1-2 | 10 | 1,205,093 | 744 | 2478 | 388 | 744 |

180,938,939 executions in all. Round 4 added 2-4 % edges to the big
demuxers and found nothing, which is where the campaign stopped. After the
final merge of `origin/main` (Matroska open rewrite #54, MPEG-TS #55) every
full campaign corpus was replayed clean under ASan/UBSan, and a short top-up
on `matroska`, `mpegts`, `quicklook` and `matroska_subtitles` was stopped
early with no findings: the new main code has had a replay, not a campaign.

Per product file, the union of the harnesses' edge coverage (from
`-print_coverage`) is about 36 % of `matroska_demuxer.cpp`, 45 % of
`matroska_ebml.cpp`, 44 % of `mpegts_demuxer.cpp`, 59 % of
`mpegts_packet.cpp`, 63 % of `video_codec_configuration.cpp`, 55 % of
`mp4_subtitles.cpp`, 40 % of `wmv3dec.c` and 38 % of `wma_decoder.cpp`.
Edge counts include every refusal branch, so these are lower bounds on
what is exercised, not targets.

## Findings

Three are in `src/media/mp4_subtitles.cpp`'s sample-table builder and cue
loader; one is in the WMA decoder. MP4 text tracks are inventoried on every
open but never auto-selected (`player_controller.cpp`), so the MP4 three need
the user to pick the subtitle track: open + one click. None is reachable from
QuickLook.

Ranked by exposure. Commits are on `test/fuzzing`; line numbers are before
the fix.

| # | Input | Effect | Root cause | Exposure | Fixed in |
|---|---:|---|---|---|---|
| F3 | generated, 13 MB moov (800k chunks) | O(entries x chunks) stsc pass: ~16 s Release at 800k, hours at the 64 MB moov cap, on a worker the `SubtitleSources` destructor joins, so the UI freezes on the next open or close | `src/media/mp4_subtitles.cpp:163-173`: every stsc entry rewrote its chunk run with no ordering check; alternating `first_chunk` 1 and N+1 re-covers all N chunks per entry | MP4 open + pick the subtitle track | `f010dca4` |
| F1 | 592 B | `reserve(0xFFFFFFFF)` of `uint64_t`: a 32 GiB allocation (`bad_alloc` inside a `noexcept` function terminates the app, or 32 GB of address space) | `src/media/mp4_subtitles.cpp:149`: the stco/co64 entry count was trusted before the box bounded it | MP4 open + pick the subtitle track | `09e73357` |
| F2 | 592 B | cues that end before they start (negative or wrapped nanoseconds) reach cue lookup and the overlay | `src/media/mp4_subtitles.cpp:408`: `ticks * 1e9` in 64 bits wraps past 1.8e10 ticks, and a >1 GHz timescale truncates a one-tick cue to zero length | MP4 open + pick the subtitle track | `37ed538b` |
| F4 | 18 B (a WAVEFORMATEX) | undefined float-to-int conversion; on arm64 it saturates and the stream is then refused, so no live misbehaviour was observed | `third_party/wam-wmcodecs/src/wma_decoder.cpp:289`: `nAvgBytesPerSec` up to 2^32-1 makes bytes per frame exceed `int` | ASF/WMA open | `42fb7ef2` |

Each has a `fuzz_finding_<name>` ctest that fails without its fix (checked by
reverting each fix alone): `mp4-stsc-quadratic`, `mp4-stco-reserve`,
`mp4-cue-time-wrap`, `wma-bitrate-overflow`. F3 was found by reading the
sample-table builder while fixing F1 and confirmed by measurement (the bad
case needs a moov larger than `-max_len`); the other three are fuzzer
findings. Nothing was found in the QuickLook-reachable code.

The MP4 ones are twins of defects already fixed on the Matroska side by
`fix/invariant-counterexamples` (time overflow, untrusted sizes), in the
sample-table code that branch's seeded sweep never reached.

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
* **Matroska subtitle path form** (`loadMatroskaSubtitleTrack(path, ...)`): the
  harness drives the reader form; the path form adds only the open and the
  file-identity recheck.
