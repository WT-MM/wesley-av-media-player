# WSC: benchmark results

**Round 3 bottom line: hybrid v3 (supersedes rounds 1-2 where they differ).** v3 sends
detected video regions to hardware HEVC and keeps everything else exact WSC.
* **Size:** smaller than whole-frame VideoToolbox HEVC on every sequence of both corpora
  (0.09x-0.84x). Bit-exact outside the video regions on every frame of every sequence
  (md5-verified). Screen content without video is unchanged and exact everywhere: the
  detector raised no region on it.
* **Video in a window:** 109x smaller than pure WSC.
* **Web pages with a moving image:** 4-6x smaller than pure WSC, 0.38-0.71x of whole-frame HEVC.
* **Real time at 1080p60 on the performance cores:** now sustainable for video-in-window as well
  (pure WSC was not), at 40-58 CPU-s/min against 5-6 for hardware HEVC.
* **Still not sustainable:** 4K60 video-in-window (0.77x of real time) and anything on the
  efficiency cores.
* **Verdict (§20):** a reasonable *opt-in* "crisp text" recording mode up to 1080p60/1440p on
  P-cores, with playback working in WAM behind a build flag. Not the default.

**Round 2 bottom line.**
* **Lossless size, both corpora.** WSC v2 (Rust) is the smallest lossless codec on every
  screen-content sequence: 1.1x to 37x smaller than x264 lossless at the medium preset, and 1.8x to
  111x smaller than x264-ultrafast. That holds on the synthetic corpus and on a new corpus of real
  browser text rasterisation (headless Chrome). v2 is 6-42% smaller than v1 on synthetic screen
  content and text-only pages, and 0-3% smaller on pages with a moving image.
* **Video inside the screen.** WSC still loses here (x264-medium is 13-15% smaller).
* **Realistic pages with a small moving image (GIF/video thumbnail).** The image dominates the
  size. Lossy hardware HEVC is then 2-3x *smaller* than lossless WSC, even though WSC beats every
  lossless baseline.
* **Real time.** On the performance cores WSC sustains 1080p60 with 0.4-0.7 cores busy and
  4K60-Retina with about 2.7 cores. It is **not** sustainable at 4K60 on the efficiency cores,
  nor at 1080p60 there for pages with moving images. Hardware HEVC uses 8-12x less CPU time
  everywhere.
* **Verdict** (§13): worth having as an optional lossless/"crisp text" recording mode (with
  playback now working behind a build flag). Not a replacement for the HEVC default. Round 1's
  bottom line follows unchanged for the record.

**Round 1 bottom line.** On synthetic screen content, WSC is lossless and produces the smallest file of
any lossless codec tested on 7 of the 8 screen-content sequences. The exception is the idle desktop,
where x264-medium is 6% smaller. On those 7 it is 1.2x to 21x smaller than x264 lossless (medium
preset). Across all 8 it is 5.8x to 65x smaller than x264-ultrafast and 10x to 113x smaller than
FFV1. Single-threaded, it encodes 3.8x to 28x faster than x264-medium, using 10x-18x less memory.
It loses on the one class it was not designed for: video playing inside the screen. There it is
15-18% bigger than x264-medium and 3x-5x slower than x264-ultrafast. Against the recorder's
current path (hardware VideoToolbox HEVC, lossy), WSC's lossless files are *smaller* on every
screen-content sequence at the bitrates tested (1.1x-7.6x), but WSC costs real CPU where HEVC costs almost none, and video-in-window recordings would
be about 50x larger. Verdict in section 6.

## 1. What was measured, and how

* **Machine:** Apple M3 Max (12 performance + 4 efficiency cores), 64 GB, macOS 26.3.1. The machine
  was **shared with other heavy jobs** during the runs. Load average ranged from about 10 to about
  400 (recorded per run in the JSON). Timings are therefore noisy and are reported as the median
  of 3 runs with min-max in brackets. Any run longer than 20 s was not repeated (`n=1`). Sizes are
  deterministic and are the primary result.
* **Software:** Homebrew ffmpeg 9.1 (libx264 r3222, libx265 4.3), Apple clang 21 (`-O3`, CMake
  Release), Rust 1.95 (release, thin LTO, 1 codegen unit).
* **Threads:** "1T" = `-threads 1` (ffmpeg) / `-t 1` (WSC). "8T" = 8 threads for both. WSC always
  uses 16 slices, so its output is identical at any thread count.
* **Timing:** wall clock of the whole process via `/usr/bin/time -l`. That includes process start,
  reading raw rgb24 frames from a file in the page cache, and writing the output. Decoders write
  to ffmpeg's null muxer or `/dev/null`. WSC's codec-only time (excluding I/O) is also recorded.
  "Peak RSS" is the maximum resident set size of the 8-thread run.
* **Losslessness:** every lossless codec's output was decoded to rgb24 and its md5 compared with
  the source. **All matched** (the `check` column). For the lossy references the RGB PSNR is given.
* **Codec settings:** `ffv1 -level 3 -g 1 -slices 8`; `libx264rgb -qp 0 -preset ultrafast|medium`
  (lossless RGB 4:4:4; plain `libx264` would need a lossy RGB→YUV conversion); `libx265 -preset fast
  lossless=1` on gbrp; `png` (in .mov); `utvideo`/`magicyuv` (gbrp); `huffyuv` (rgb24).
  `hevc_videotoolbox -realtime 1` at 8 Mb/s (1080p) or 20 Mb/s (4K), nv12 4:2:0. That is
  the WAMKit encoding API's codec (HEVC Main 8-bit), at bitrates I chose, since the recorder
  branch has no fixed video default. `prores_videotoolbox -profile 4444`. Both VideoToolbox
  encoders are hardware; their CPU time is mostly ffmpeg's RGB→YUV conversion.
* **WSC:** the C++ reference CLI, default settings (16x16 tiles, palette ≤ 254, motion search on,
  keyint 120). The WSC rows in the tables come from the second, paired C++/Rust run, so they line
  up with the Rust rows (sizes are identical in both runs). Baseline rows come from the first run.

### Test content (synthetic — read this)
Sequences were generated by `bench/gen_content.py` (PIL + numpy). Nothing was captured from a real
screen. The classes are: an editor scrolling in bursts (`scroll`), a terminal typing with output
bursts (`terminal`), a window dragged over a smooth wallpaper with two static windows (`drag`),
a slideshow with cuts and 10-frame dissolves (`slides`), an idle desktop with a moving cursor and
a ticking clock (`idle`), and a half-screen synthetic video with sensor-like grain inside an editor
UI (`video`). Each class was rendered at 1080p60 (300 frames) and at 4K30 (180 frames, UI at 2x
"Retina" scale). Text uses Menlo/Helvetica with grayscale anti-aliasing.

What this means for the conclusions:
* Real captures are **less clean**. Sub-pixel text rendering, translucency/vibrancy, blur
  materials, animated UI (smooth scrolling with non-integer offsets, fades, shadows) and real
  photos/wallpapers all add noise and break exact matching. WSC's SKIP and MOVE wins depend on
  exact pixel repetition. A real recording will compress worse than these numbers, and the gap to
  x264 (which tolerates near-matches) will probably be smaller.
* The mix is chosen, not observed. A recording that is 30% video-in-window looks like the `video`
  rows for that 30%.
* The generator's scrolling moves by whole pixels. macOS trackpad scrolling at 2x is often
  integer in device pixels, but not always.
* The relative ranking of the generic codecs is probably robust. The magnitude of WSC's advantage
  is the uncertain part.

## 2. Summary

Size columns are each codec's size divided by WSC's size (>1 = WSC smaller). Speeds are frames
per second, wall clock, median of runs.

| sequence | WSC MB | WSC MB/min | best other lossless | x264-medium | x264-ultrafast | ffv1 | VT HEVC (lossy) | WSC enc fps 1T / 8T | x264-ultrafast enc 1T / 8T | x264-medium enc 1T / 8T | WSC dec 1T | x264-medium dec 1T |
|---|---:|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| scroll-1080p60 | 1.06 | 12.7 | x264-medium 1.69× | 1.69× | 7.10× | 68.28× | 4.38 MB (4.14×) | 385 / 571 | 159 / 753 | 68 / 309 | 768 | 541 |
| terminal-1080p60 | 0.49 | 5.8 | x264-medium 5.24× | 5.24× | 15.41× | 89.95× | 3.67 MB (7.57×) | 872 / 1108 | 56 / 248 | 31 / 123 | 1009 | 233 |
| drag-1080p60 | 1.19 | 14.3 | x264-medium 1.23× | 1.23× | 9.92× | 65.92× | 3.49 MB (2.92×) | 244 / 251 | 143 / 790 | 64 / 333 | 593 | 529 |
| slides-1080p60 | 1.29 | 15.5 | x264-medium 2.21× | 2.21× | 5.84× | 10.42× | 1.46 MB (1.13×) | 345 / 708 | 106 / 414 | 27 / 70 | 565 | 150 |
| idle-1080p60 | 0.72 | 8.6 | x264-medium 0.94× | 0.94× | 14.04× | 112.93× | 2.91 MB (4.04×) | 660 / 916 | 133 / 377 | 62 / 261 | 924 | 529 |
| video-1080p60 | 260.40 | 3124.8 | x264-medium 0.87× | 0.87× | 0.99× | 0.94× | 5.08 MB (0.02×) | 14 / 42 | 68 / 237 | 7 / 38 | 29 | 21 |
| scroll-4k30 | 1.83 | 18.3 | x264-medium 21.56× | 21.56× | 64.69× | 51.65× | 7.84 MB (4.29×) | 81 / 139 | 30 / 91 | 9 / 36 | 141 | 42 |
| terminal-4k30 | 0.88 | 8.8 | x264-medium 7.94× | 7.94× | 20.20× | 68.59× | 5.39 MB (6.15×) | 142 / 159 | 41 / 220 | 18 / 78 | 187 | 113 |
| drag-4k30 | 1.88 | 18.8 | x264-medium 1.41× | 1.41× | 24.87× | 55.98× | 6.04 MB (3.21×) | 67 / 130 | 34 / 169 | 17 / 79 | 163 | 139 |
| video-4k30 | 621.94 | 6219.4 | x264-medium 0.85× | 0.85× | 0.97× | 0.92× | 12.47 MB (0.02×) | 2 / 13 | 7 / 90 | 1 / 6 | 7 | 4 |

Timing caveat: the terminal-1080p and video-4k **baseline** runs coincided with load averages of
about 400 from other jobs, so the baselines' fps on those two rows is depressed and WSC's speed
advantage there is overstated. The sizes are unaffected.

### Rust vs the C++ reference

The Rust build is the implementation going forward (see DESIGN.md §0). It ran interleaved with the
C++ build, same machine and state, 3 repeats each. Every stream was byte-identical and every
decode md5-verified.

| sequence | size identical | C++ enc 1T | Rust enc 1T | C++ enc 8T | Rust enc 8T | C++ dec 1T | Rust dec 1T | C++ dec 8T | Rust dec 8T | codec-only enc 1T C++ / Rust | peak RSS enc C++ / Rust MB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| scroll-1080p60 | yes | 385 (373–386) | 364 (329–371) | 571 (560–604) | 559 (506–563) | 768 (763–791) | 761 (751–773) | 1555 (1446–1593) | 1508 (1312–1534) | 442 / 370 | 34 / 45 |
| terminal-1080p60 | yes | 872 (842–875) | 775 (737–790) | 1108 (1054–1220) | 1083 (1063–1177) | 1009 (1005–1017) | 975 (967–975) | 2455 (2012–2489) | 2064 (2040–2170) | 949 / 797 | 33 / 47 |
| drag-1080p60 | yes | 244 (237–255) | 213 (202–239) | 251 (246–328) | 385 (305–390) | 593 (534–613) | 600 (584–608) | 799 (700–839) | 1080 (1020–1175) | 253 / 215 | 42 / 58 |
| slides-1080p60 | yes | 345 (280–405) | 406 (395–411) | 708 (677–716) | 640 (593–657) | 565 (560–575) | 566 (554–578) | 1596 (1575–1745) | 1735 (1707–1757) | 376 / 413 | 31 / 45 |
| idle-1080p60 | yes | 660 (652–683) | 569 (552–595) | 916 (810–1027) | 917 (649–1039) | 924 (924–926) | 808 (802–887) | 2357 (2283–2421) | 2100 (1835–2145) | 698 / 603 | 39 / 57 |
| video-1080p60 | yes | 14 (n=1) | 10 (n=1) | 42 (34–43) | 33 (27–43) | 29 (29–31) | 29 (29–30) | 130 (129–134) | 116 (116–119) | 14 / 11 | 38 / 57 |
| scroll-4k30 | yes | 81 (77–83) | 92 (92–93) | 139 (125–150) | 129 (106–130) | 141 (128–163) | 175 (159–177) | 373 (355–402) | 343 (309–361) | 86 / 93 | 100 / 148 |
| terminal-4k30 | yes | 142 (134–142) | 126 (119–130) | 159 (135–186) | 200 (199–227) | 187 (171–211) | 187 (170–194) | 318 (271–366) | 498 (482–528) | 145 / 129 | 106 / 150 |
| drag-4k30 | yes | 67 (65–71) | 72 (69–74) | 130 (123–144) | 131 (130–137) | 163 (154–164) | 165 (163–166) | 366 (356–391) | 419 (412–420) | 72 / 73 | 132 / 187 |
| video-4k30 | yes | 2.1 (n=1) | 2.5 (n=1) | 13 (11–13) | 12 (12–12) | 7.1 (n=1) | 7.1 (n=1) | 36 (36–38) | 37 (35–38) | 2 / 2 | 126 / 187 |

Reading: Rust is within about ±15% of C++, and the sign varies by sequence. Single-thread encode
is slower on 6 of 10 sequences (5-14%, plus 29% on the single-run video-1080p) and faster on 4
(slides, 4K scroll/drag/video). Decode is at parity. With load averages between 24 and 189 during this run,
differences under ~15% are within noise. So the port neither costs nor gains speed measurably.
Peak RSS is about 1.4x higher in Rust (per-slice symbol histograms and work buffers are allocated
per frame instead of reused). That is fixable but was not optimised. No SIMD or `unsafe` was used
in either implementation, so there was no measured case for an `unsafe` SIMD module.

## 3. Where WSC wins

* **Scrolling and window drags** (1.2x-21x smaller than x264-medium). Hash-anchor motion search
  finds displacements of any size. x264's motion search (`merange` 16 at medium) does not find
  large vertical scrolls, and the effect grows with resolution. At 4K with 2x UI scale, the same
  scroll moves twice as many device pixels per frame, and x264-medium's output grows to 21x
  WSC's (1.7x at 1080p).
* **Text-heavy content** (terminal: 5x-8x smaller than x264-medium, 15x-20x vs x264-ultrafast).
  The palette mode with copy-left/copy-up contexts suits anti-aliased text on flat backgrounds.
* **Speed on screen content.** Static and moved tiles cost a `memcmp`, so single-thread encode
  runs at 240-870 fps (1080p) and 67-142 fps (4K), against 27-68 and 9-18 fps for x264-medium.
  Single-thread decode is faster than x264-medium on every sequence (1.1x-7x on screen content).
* **Memory:** 30-60 MB at 1080p and 100-190 MB at 4K. x264-medium uses about 490 MB and 1.8 GB,
  x265 1 GB and 3.3 GB.
* **Against intra-only lossless codecs** (FFV1, PNG, UtVideo, MagicYUV, HuffYUV), WSC is 10x-1300x
  smaller on screen content, simply because they re-code every unchanged pixel of every frame.

## 4. Where WSC loses or ties

* **Video inside the screen** (`video` rows): x264-medium is 13-15% smaller, FFV1 6-8% smaller.
  Hardware HEVC is 50x smaller there (lossy, 43 dB).
  WSC encode is slow: 14 fps 1T / 42 fps 8T at 1080p, and 2 / 13 fps at 4K (that run was under a
  load average of ~140; the first run gave 2.7 / 8 fps). Each video tile is trial-coded as intra,
  palette (when it has ≤ 254 colours) and up to two MIX candidates. x264-ultrafast is 3x-6x
  faster at the same size. Lossless video of video is huge for everyone: 3-6 GB per minute.
* **Idle desktop** (cursor + clock): x264-medium is 6% smaller, though 10x slower. Both are tiny
  (8.6 MB/min for WSC).
* **Multi-thread encode scaling is weak**: 1.0x-2.1x from 1 to 8 threads on screen content
  (x264-ultrafast scales 2.8x-5.5x on screen content, 13x on 4K video). Vector voting, table selection and frame assembly are serial, and slice workloads are
  uneven. For screen content it hardly matters, since one thread is already far faster than real
  time at 1080p60. For video-in-window at 4K it does.
* **Hardware HEVC is in a different cost class.** VideoToolbox encodes in dedicated silicon at
  ~143 fps (1080p) or ~48 fps (4K, apparently a realtime cap) with almost no CPU. Its output
  here is lossy (RGB PSNR 38.6-48.6 dB on screen content, 4:2:0 chroma) and, on screen content,
  1.1x-7.6x *bigger* than lossless WSC at these bitrates. The size comparison
  depends on the bitrate chosen. The CPU and energy comparison does not favour WSC: software
  coding of a 4K60 screen at 67-142 fps per core (the 4K30 rates measured here, extrapolated to
  60 fps) keeps 0.4-0.9 cores busy before any video appears.
  **Energy was not measured.**

## 5. Storage rates (WSC, lossless)

Screen content: 6-16 MB/min at 1080p60 and 9-19 MB/min at 4K30 (0.1-0.3 GB/hour). For
comparison, HEVC at 8 Mb/s is 60 MB/min. Video-in-window: 3.1 GB/min (1080p60) and 6.2 GB/min
(4K30). A one-hour recording with a video playing in half the screen would be roughly 190-370 GB.

## 6. Verdict

WSC clearly beats every general-purpose lossless codec available here on synthetic screen content,
in size, speed and memory. It is a real win for **lossless** screen capture. It should **not**
replace the recorder's hardware HEVC path, because it costs CPU where HEVC costs almost none, and
it explodes on video-in-window (which no lossless codec avoids).

Recommendation: do not integrate now. If WAM wants a "lossless / crisp text" recording mode, WSC
is a sound basis for it, after these steps (roughly in order):
1. **Validate on real captures.** Record a few minutes of real use (scrolling in Safari/Xcode,
   terminal, a video call, a YouTube tab) with the user's consent, store them as FFV1, and re-run
   this harness. If the win over x264-medium shrinks below about 1.5x on real text/scroll content,
   the case for a custom format weakens a lot, since x264 lossless is interoperable.
2. **Measure energy and real-time behaviour** in the capture pipeline: ScreenCaptureKit BGRA
   IOSurfaces with row padding (WSC needs a stride parameter, which is trivial to add), frame
   pacing, and dropped frames under load. Compare against the existing HEVC path with the
   audio-energy harness that the recorder branch already has.
3. **Handle video regions.** Either detect high-entropy tiles and fall back to a lossy codec for
   them (a hybrid file), or accept that the "lossless" mode warns about video. Without this, one
   video in the corner makes files about 20x larger.
4. **Playback.** WAM's player would need a WSC demuxer/decoder (the Rust crate's C ABI is ready
   for this). Nothing else plays .wsc, so an export-to-HEVC/ProRes path is mandatory.
5. **Speed work** that would matter: a fast path for video tiles (skip trial coding when the
   intra estimate is high), parallel vector voting, and reused per-slice buffers.

If step 1 shows real screens behave like these synthetic ones, step 2 is the go/no-go. If either
fails, drop WSC and use `libx264rgb -qp 0 -preset ultrafast` (or x264-medium offline) for any
lossless needs. It is 6x-65x bigger than WSC on screen content, but it is standard.

## 7. Not measured

* Real screen recordings (none were captured, by design).
* Energy, battery drain, thermal behaviour; CPU cost inside the actual ScreenCaptureKit pipeline.
* Frame drops/latency under real-time capture; ScreenCaptureKit stride/IOSurface handling.
* 10-bit/HDR (unsupported), alpha content (supported and tested for correctness, not benchmarked),
  non-integer scroll, sub-pixel text, translucency.
* Seek latency/scrubbing in the player; files longer than 300 frames; hours-long memory stability.
* Thread counts other than 1 and 8; x86; quality-equivalent lossy comparisons (VT HEVC was run at
  one bitrate per resolution only).
* LZ/intra-block-copy, long-term references (designed out of v1; see DESIGN.md).
* miri: it needs a nightly toolchain, which is not installed, and nothing could be installed
  offline. The codec crate contains no `unsafe` (`forbid`). The FFI crate was exercised from C
  under ASan+UBSan instead, and the C++ reference passes its tests under ASan+UBSan.

## Appendix: per-sequence results

Generated by `bench/run_bench.py --report results.jsonl,results-rust.jsonl`. "vs WSC" = size / WSC
(C++) size. CPU ms/frame is the user+sys CPU time of the 1-thread encode.

#### scroll-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 1.06 | 1762:1 | 1.00× | 385 (373–386) | 571 (560–604) | 768 (763–791) | 1555 (1446–1593) | 3.0 | 34/27 | lossless ✓ |
| **wsc-rust** | 1.06 | 1762:1 | 1.00× | 364 (329–371) | 559 (506–563) | 761 (751–773) | 1508 (1312–1534) | 3.3 | 45/28 | lossless ✓ |
| x264-medium | 1.79 | 1045:1 | 1.69× | 68 (68–70) | 309 (304–325) | 541 (534–551) | 1211 (1178–1280) | 15.6 | 486/114 | lossless ✓ |
| vt-hevc | 4.38 | 426:1 | 4.14× | 87 (73–92) | 124 (109–129) | 86 (74–86) | 282 (267–287) | 6.8 | 122/109 | lossy, PSNR 38.627202 dB |
| x264-ultrafast | 7.53 | 248:1 | 7.10× | 159 (156–160) | 753 (644–823) | 449 (445–452) | 1502 (1363–1558) | 7.2 | 223/112 | lossless ✓ |
| x265-fast | 11.71 | 159:1 | 11.05× | 45 (44–46) | 108 (96–114) | 239 (232–291) | 931 (878–972) | 59.5 | 1024/148 | lossless ✓ |
| png | 58.16 | 32:1 | 54.90× | 38 (36–39) | 194 (194–245) | 97 (96–98) | 560 (545–576) | 26.9 | 176/86 | lossless ✓ |
| ffv1 | 72.34 | 26:1 | 68.28× | 56 (52–56) | 216 (213–281) | 96 (95–99) | 452 (445–477) | 19.9 | 225/115 | lossless ✓ |
| magicyuv | 293.07 | 6:1 | 276.63× | 26 (21–26) | 90 (83–131) | 87 (79–90) | 300 (283–320) | 41.9 | 234/142 | lossless ✓ |
| utvideo | 293.10 | 6:1 | 276.66× | 49 (37–50) | 137 (119–146) | 93 (91–105) | 430 (366–443) | 22.5 | 261/149 | lossless ✓ |
| vt-prores4444 | 318.90 | 6:1 | 301.01× | 14 (n=1) | 57 (53–64) | 24 (19–24) | 101 (94–115) | 21.8 | 272/211 | lossy, PSNR 49.421699 dB |
| huffyuv | 537.66 | 3:1 | 507.50× | 64 (51–81) | 175 (171–188) | 41 (34–48) | 192 (160–194) | 17.0 | 367/216 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 442 fps, decode 791 fps. Load average during run ≈ 24.

#### terminal-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 0.49 | 3845:1 | 1.00× | 872 (842–875) | 1108 (1054–1220) | 1009 (1005–1017) | 2455 (2012–2489) | 1.6 | 33/26 | lossless ✓ |
| **wsc-rust** | 0.49 | 3845:1 | 1.00× | 775 (737–790) | 1083 (1063–1177) | 975 (967–975) | 2064 (2040–2170) | 1.8 | 47/26 | lossless ✓ |
| x264-medium | 2.54 | 734:1 | 5.24× | 31 (25–36) | 123 (110–124) | 233 (211–371) | 304 (303–318) | 20.5 | 487/132 | lossless ✓ |
| x265-fast | 3.32 | 563:1 | 6.83× | 27 (24–31) | 56 (55–70) | 225 (206–251) | 447 (418–561) | 61.6 | 1028/142 | lossless ✓ |
| vt-hevc | 3.67 | 508:1 | 7.57× | 143 (141–143) | 144 (143–144) | 455 (437–460) | 981 (901–1025) | 3.8 | 121/108 | lossy, PSNR 48.021783 dB |
| x264-ultrafast | 7.48 | 250:1 | 15.41× | 56 (47–63) | 248 (241–269) | 221 (195–226) | 621 (505–622) | 9.7 | 220/114 | lossless ✓ |
| png | 40.88 | 46:1 | 84.23× | 31 (30–33) | 91 (90–124) | 57 (33–59) | 206 (204–209) | 31.9 | 176/79 | lossless ✓ |
| ffv1 | 43.65 | 43:1 | 89.95× | 15 (15–17) | 56 (39–65) | 26 (22–29) | 250 (230–264) | 28.6 | 224/104 | lossless ✓ |
| utvideo | 187.75 | 10:1 | 386.85× | 36 (31–38) | 262 (171–275) | 133 (116–142) | 681 (629–812) | 26.1 | 256/132 | lossless ✓ |
| vt-prores4444 | 200.16 | 9:1 | 412.42× | 104 (103–108) | 303 (281–346) | 108 (105–108) | 547 (376–593) | 11.0 | 280/219 | lossy, PSNR 75.381635 dB |
| magicyuv | 266.03 | 7:1 | 548.14× | 52 (52–53) | 298 (265–320) | 174 (170–175) | 992 (947–1037) | 20.8 | 230/140 | lossless ✓ |
| huffyuv | 507.10 | 4:1 | 1044.85× | 142 (123–144) | 464 (414–466) | 65 (56–80) | 543 (534–561) | 8.6 | 361/210 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 949 fps, decode 1043 fps. Load average during run ≈ 43.

#### drag-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 1.19 | 1565:1 | 1.00× | 244 (237–255) | 251 (246–328) | 593 (534–613) | 799 (700–839) | 4.6 | 42/28 | lossless ✓ |
| **wsc-rust** | 1.19 | 1565:1 | 1.00× | 213 (202–239) | 385 (305–390) | 600 (584–608) | 1080 (1020–1175) | 5.1 | 58/28 | lossless ✓ |
| x264-medium | 1.47 | 1273:1 | 1.23× | 64 (62–67) | 333 (301–381) | 529 (509–535) | 1403 (1346–1411) | 16.3 | 486/114 | lossless ✓ |
| vt-hevc | 3.49 | 535:1 | 2.92× | 142 (139–143) | 142 (142–142) | 405 (404–411) | 971 (963–980) | 3.8 | 121/108 | lossy, PSNR 43.855636 dB |
| x265-fast | 4.46 | 419:1 | 3.74× | 51 (42–52) | 109 (108–109) | 351 (322–368) | 1082 (924–1091) | 55.2 | 1029/143 | lossless ✓ |
| x264-ultrafast | 11.83 | 158:1 | 9.92× | 143 (140–145) | 790 (739–863) | 387 (382–393) | 1529 (1431–1604) | 7.8 | 221/116 | lossless ✓ |
| png | 73.79 | 25:1 | 61.88× | 24 (23–24) | 122 (121–123) | 96 (94–96) | 548 (497–563) | 42.1 | 177/93 | lossless ✓ |
| ffv1 | 78.61 | 24:1 | 65.92× | 49 (49–50) | 179 (160–221) | 75 (75–76) | 367 (365–408) | 21.9 | 225/123 | lossless ✓ |
| vt-prores4444 | 253.53 | 7:1 | 212.61× | 98 (93–100) | 251 (223–258) | 78 (63–78) | 433 (403–444) | 12.4 | 300/221 | lossy, PSNR 42.993349 dB |
| magicyuv | 281.77 | 7:1 | 236.29× | 44 (36–50) | 197 (167–244) | 133 (133–140) | 769 (751–779) | 24.1 | 234/143 | lossless ✓ |
| utvideo | 282.16 | 7:1 | 236.61× | 45 (44–48) | 247 (205–286) | 156 (122–159) | 590 (454–635) | 24.8 | 261/141 | lossless ✓ |
| huffyuv | 512.58 | 4:1 | 429.84× | 143 (136–144) | 370 (354–371) | 71 (65–78) | 412 (403–421) | 8.8 | 364/207 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 253 fps, decode 608 fps. Load average during run ≈ 58.

#### slides-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 1.29 | 1442:1 | 1.00× | 345 (280–405) | 708 (677–716) | 565 (560–575) | 1596 (1575–1745) | 3.2 | 31/26 | lossless ✓ |
| **wsc-rust** | 1.29 | 1442:1 | 1.00× | 406 (395–411) | 640 (593–657) | 566 (554–578) | 1735 (1707–1757) | 3.0 | 45/28 | lossless ✓ |
| vt-hevc | 1.46 | 1280:1 | 1.13× | 136 (136–141) | 141 (140–142) | 581 (558–581) | 1329 (1268–1358) | 4.5 | 121/108 | lossy, PSNR 45.634678 dB |
| x264-medium | 2.85 | 654:1 | 2.21× | 27 (23–28) | 70 (58–83) | 150 (146–163) | 372 (336–377) | 17.8 | 509/123 | lossless ✓ |
| x264-ultrafast | 7.56 | 247:1 | 5.84× | 106 (102–141) | 414 (383–426) | 312 (299–365) | 1107 (1061–1125) | 8.4 | 219/119 | lossless ✓ |
| ffv1 | 13.49 | 138:1 | 10.42× | 66 (62–66) | 393 (382–397) | 162 (161–162) | 923 (882–971) | 16.9 | 224/109 | lossless ✓ |
| png | 16.34 | 114:1 | 12.63× | 25 (12–27) | 43 (40–51) | 23 (20–25) | 83 (81–96) | 25.6 | 176/77 | lossless ✓ |
| x265-fast | 57.70 | 32:1 | 44.59× | 12 (n=1) | 33 (25–34) | 45 (44–49) | 83 (79–117) | 72.2 | 1162/221 | lossless ✓ |
| vt-prores4444 | 64.40 | 29:1 | 49.77× | 100 (97–101) | 273 (249–330) | 143 (139–146) | 680 (677–699) | 11.7 | 243/201 | lossy, PSNR 44.338800 dB |
| utvideo | 245.36 | 8:1 | 189.62× | 14 (n=1) | 72 (56–75) | 64 (53–78) | 307 (304–317) | 25.4 | 263/144 | lossless ✓ |
| magicyuv | 245.47 | 8:1 | 189.70× | 46 (42–48) | 145 (135–153) | 115 (111–134) | 441 (422–447) | 23.8 | 235/142 | lossless ✓ |
| huffyuv | 481.99 | 4:1 | 372.49× | 139 (74–142) | 290 (264–317) | 90 (76–93) | 326 (321–339) | 8.7 | 367/206 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 376 fps, decode 576 fps. Load average during run ≈ 53.

#### idle-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| x264-medium | 0.67 | 2766:1 | 0.94× | 62 (59–63) | 261 (258–307) | 529 (515–531) | 887 (838–923) | 16.6 | 485/114 | lossless ✓ |
| **wsc** | 0.72 | 2589:1 | 1.00× | 660 (652–683) | 916 (810–1027) | 924 (924–926) | 2357 (2283–2421) | 2.0 | 39/27 | lossless ✓ |
| **wsc-rust** | 0.72 | 2589:1 | 1.00× | 569 (552–595) | 917 (649–1039) | 808 (802–887) | 2100 (1835–2145) | 2.2 | 57/28 | lossless ✓ |
| x265-fast | 0.82 | 2289:1 | 1.13× | 33 (32–34) | 79 (73–80) | 338 (258–357) | 817 (771–870) | 50.0 | 1016/146 | lossless ✓ |
| vt-hevc | 2.91 | 641:1 | 4.04× | 134 (124–138) | 138 (127–145) | 273 (244–274) | 810 (751–866) | 4.6 | 121/108 | lossy, PSNR 42.604301 dB |
| x264-ultrafast | 10.12 | 184:1 | 14.04× | 133 (123–136) | 377 (353–424) | 345 (345–351) | 797 (776–802) | 8.4 | 217/114 | lossless ✓ |
| png | 73.26 | 25:1 | 101.65× | 14 (n=1) | 160 (158–163) | 96 (93–96) | 539 (456–546) | 46.3 | 177/87 | lossless ✓ |
| ffv1 | 81.39 | 23:1 | 112.93× | 43 (42–44) | 211 (199–218) | 72 (71–73) | 418 (327–430) | 25.6 | 226/115 | lossless ✓ |
| vt-prores4444 | 253.96 | 7:1 | 352.37× | 106 (104–108) | 264 (255–265) | 84 (80–85) | 388 (352–395) | 11.4 | 270/215 | lossy, PSNR 42.831064 dB |
| magicyuv | 285.85 | 7:1 | 396.63× | 50 (48–52) | 237 (175–269) | 166 (166–168) | 548 (515–574) | 22.4 | 240/146 | lossless ✓ |
| utvideo | 285.93 | 7:1 | 396.73× | 48 (47–48) | 233 (223–241) | 158 (156–159) | 958 (934–997) | 23.3 | 266/142 | lossless ✓ |
| huffyuv | 513.43 | 4:1 | 712.39× | 138 (92–147) | 307 (305–352) | 80 (80–80) | 522 (520–548) | 8.5 | 366/211 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 698 fps, decode 953 fps. Load average during run ≈ 39.

#### video-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 5.08 | 367:1 | 0.02× | 143 (143–144) | 143 (141–144) | 258 (257–264) | 965 (833–980) | 3.8 | 121/108 | lossy, PSNR 43.046256 dB |
| x264-medium | 225.60 | 8:1 | 0.87× | 7.4 (n=1) | 38 (38–38) | 21 (21–21) | 114 (114–118) | 135.5 | 503/154 | lossless ✓ |
| x265-fast | 230.74 | 8:1 | 0.89× | 11 (n=1) | 36 (36–37) | 23 (23–24) | 107 (105–108) | 237.3 | 1049/167 | lossless ✓ |
| ffv1 | 244.50 | 8:1 | 0.94× | 35 (34–35) | 142 (137–144) | 41 (40–41) | 248 (238–251) | 31.2 | 229/134 | lossless ✓ |
| x264-ultrafast | 257.85 | 7:1 | 0.99× | 68 (67–71) | 237 (233–258) | 63 (63–65) | 333 (329–336) | 16.1 | 230/138 | lossless ✓ |
| **wsc** | 260.40 | 7:1 | 1.00× | 14 (n=1) | 42 (34–43) | 29 (29–31) | 130 (129–134) | 69.8 | 38/29 | lossless ✓ |
| **wsc-rust** | 260.40 | 7:1 | 1.00× | 10 (n=1) | 33 (27–43) | 29 (29–30) | 116 (116–119) | 92.8 | 57/28 | lossless ✓ |
| png | 303.88 | 6:1 | 1.17× | 18 (18–18) | 113 (112–115) | 73 (72–73) | 406 (367–418) | 55.9 | 190/116 | lossless ✓ |
| vt-prores4444 | 408.91 | 5:1 | 1.57× | 100 (96–100) | 273 (250–284) | 56 (55–57) | 339 (336–339) | 12.2 | 336/235 | lossy, PSNR 43.998218 dB |
| utvideo | 482.30 | 4:1 | 1.85× | 50 (49–51) | 237 (218–244) | 117 (115–117) | 574 (574–584) | 22.9 | 283/158 | lossless ✓ |
| magicyuv | 488.40 | 4:1 | 1.88× | 54 (49–54) | 214 (190–244) | 122 (119–122) | 618 (557–660) | 21.9 | 255/156 | lossless ✓ |
| huffyuv | 661.00 | 3:1 | 2.54× | 114 (113–124) | 278 (247–310) | 63 (61–64) | 363 (359–380) | 10.6 | 358/188 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 14 fps, decode 29 fps. Load average during run ≈ 67.

#### scroll-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 1.83 | 2453:1 | 1.00× | 81 (77–83) | 139 (125–150) | 141 (128–163) | 373 (355–402) | 13.6 | 100/82 | lossless ✓ |
| **wsc-rust** | 1.83 | 2453:1 | 1.00× | 92 (92–93) | 129 (106–130) | 175 (159–177) | 343 (309–361) | 14.4 | 148/82 | lossless ✓ |
| vt-hevc | 7.84 | 572:1 | 4.29× | 48 (48–48) | 48 (47–48) | 112 (109–114) | 324 (316–325) | 13.6 | 367/380 | lossy, PSNR 40.854501 dB |
| x264-medium | 39.36 | 114:1 | 21.56× | 8.8 (n=1) | 36 (32–44) | 42 (39–42) | 111 (94–124) | 110.0 | 1811/401 | lossless ✓ |
| png | 84.01 | 53:1 | 46.01× | 11 (10–11) | 65 (64–66) | 25 (24–25) | 158 (138–158) | 95.9 | 652/293 | lossless ✓ |
| ffv1 | 94.30 | 47:1 | 51.65× | 15 (15–16) | 61 (40–64) | 31 (30–31) | 131 (119–140) | 73.4 | 846/385 | lossless ✓ |
| x265-fast | 103.98 | 43:1 | 56.96× | 5.7 (n=1) | 19 (15–21) | 25 (21–33) | 171 (165–179) | 389.6 | 3302/567 | lossless ✓ |
| x264-ultrafast | 118.10 | 38:1 | 64.69× | 30 (29–31) | 91 (85–102) | 56 (53–58) | 171 (158–181) | 37.4 | 784/409 | lossless ✓ |
| vt-prores4444 | 443.10 | 10:1 | 242.70× | 28 (28–28) | 102 (99–103) | 29 (29–30) | 177 (171–180) | 42.8 | 814/803 | lossy, PSNR 49.263088 dB |
| utvideo | 648.55 | 7:1 | 355.23× | 11 (11–12) | 57 (57–59) | 40 (36–41) | 196 (186–221) | 100.3 | 990/515 | lossless ✓ |
| magicyuv | 648.61 | 7:1 | 355.26× | 13 (13–13) | 71 (70–76) | 44 (44–44) | 266 (256–275) | 86.3 | 879/509 | lossless ✓ |
| huffyuv | 1221.75 | 4:1 | 669.20× | 28 (21–42) | 66 (61–71) | 22 (22–23) | 138 (134–144) | 33.7 | 1379/797 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 86 fps, decode 144 fps. Load average during run ≈ 37.

#### terminal-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 0.88 | 5109:1 | 1.00× | 142 (134–142) | 159 (135–186) | 187 (171–211) | 318 (271–366) | 10.4 | 106/81 | lossless ✓ |
| **wsc-rust** | 0.88 | 5109:1 | 1.00× | 126 (119–130) | 200 (199–227) | 187 (170–194) | 498 (482–528) | 11.3 | 150/80 | lossless ✓ |
| vt-hevc | 5.39 | 831:1 | 6.15× | 47 (47–48) | 48 (47–48) | 116 (116–123) | 304 (283–308) | 15.6 | 366/377 | lossy, PSNR 48.611799 dB |
| x264-medium | 6.96 | 644:1 | 7.94× | 18 (18–18) | 78 (66–80) | 113 (111–114) | 231 (225–232) | 59.3 | 1812/389 | lossless ✓ |
| x265-fast | 9.80 | 457:1 | 11.18× | 15 (13–16) | 44 (43–46) | 111 (106–111) | 289 (285–297) | 194.6 | 3270/515 | lossless ✓ |
| x264-ultrafast | 17.71 | 253:1 | 20.20× | 41 (41–42) | 220 (215–227) | 115 (113–116) | 460 (455–461) | 27.6 | 778/371 | lossless ✓ |
| ffv1 | 60.13 | 74:1 | 68.59× | 17 (17–17) | 80 (77–81) | 38 (37–38) | 229 (225–233) | 66.4 | 843/348 | lossless ✓ |
| png | 60.56 | 74:1 | 69.08× | 9.4 (8–11) | 32 (31–33) | 13 (13–15) | 71 (69–72) | 98.9 | 650/285 | lossless ✓ |
| vt-prores4444 | 327.43 | 14:1 | 373.50× | 21 (17–24) | 81 (68–83) | 27 (25–28) | 137 (120–152) | 50.0 | 780/796 | lossy, PSNR 77.824007 dB |
| utvideo | 423.96 | 11:1 | 483.61× | 7.7 (n=1) | 36 (36–37) | 26 (25–27) | 58 (52–71) | 98.7 | 950/435 | lossless ✓ |
| magicyuv | 611.34 | 7:1 | 697.35× | 11 (10–12) | 41 (35–42) | 35 (30–37) | 134 (124–137) | 98.3 | 845/437 | lossless ✓ |
| huffyuv | 1181.06 | 4:1 | 1347.21× | 20 (20–25) | 47 (47–52) | 18 (17–19) | 77 (75–77) | 41.7 | 1335/650 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 145 fps, decode 192 fps. Load average during run ≈ 115.

#### drag-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc** | 1.88 | 2382:1 | 1.00× | 67 (65–71) | 130 (123–144) | 163 (154–164) | 366 (356–391) | 17.0 | 132/83 | lossless ✓ |
| **wsc-rust** | 1.88 | 2382:1 | 1.00× | 72 (69–74) | 131 (130–137) | 165 (163–166) | 419 (412–420) | 17.3 | 187/82 | lossless ✓ |
| x264-medium | 2.65 | 1692:1 | 1.41× | 17 (15–17) | 79 (77–82) | 139 (139–139) | 409 (381–418) | 62.6 | 1806/387 | lossless ✓ |
| vt-hevc | 6.04 | 742:1 | 3.21× | 46 (43–46) | 48 (47–48) | 83 (71–99) | 331 (304–335) | 16.9 | 367/379 | lossy, PSNR 45.663010 dB |
| x265-fast | 26.52 | 169:1 | 14.10× | 13 (13–14) | 30 (28–37) | 82 (78–83) | 294 (290–294) | 231.6 | 3308/518 | lossless ✓ |
| x264-ultrafast | 46.77 | 96:1 | 24.87× | 34 (34–35) | 169 (156–176) | 80 (79–81) | 297 (292–299) | 33.1 | 776/378 | lossless ✓ |
| ffv1 | 105.28 | 43:1 | 55.98× | 15 (15–15) | 42 (41–49) | 26 (25–26) | 119 (103–125) | 75.5 | 846/389 | lossless ✓ |
| png | 106.79 | 42:1 | 56.79× | 8.2 (n=1) | 42 (41–43) | 22 (21–25) | 129 (126–134) | 123.6 | 654/299 | lossless ✓ |
| vt-prores4444 | 379.19 | 12:1 | 201.63× | 26 (26–28) | 102 (86–112) | 28 (26–28) | 148 (136–150) | 43.2 | 752/803 | lossy, PSNR 42.996172 dB |
| magicyuv | 629.28 | 7:1 | 334.61× | 12 (11–12) | 80 (74–81) | 43 (42–44) | 199 (182–244) | 88.6 | 836/452 | lossless ✓ |
| utvideo | 629.63 | 7:1 | 334.80× | 9.0 (8–10) | 47 (45–48) | 33 (32–34) | 145 (112–162) | 105.4 | 964/448 | lossless ✓ |
| huffyuv | 1185.86 | 4:1 | 630.57× | 34 (32–35) | 196 (185–207) | 21 (19–21) | 128 (123–130) | 33.4 | 1328/669 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 72 fps, decode 166 fps. Load average during run ≈ 99.

#### video-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 12.47 | 359:1 | 0.02× | 47 (47–47) | 48 (48–48) | 69 (69–71) | 272 (239–292) | 14.6 | 367/379 | lossy, PSNR 43.437739 dB |
| x264-medium | 531.26 | 8:1 | 0.85× | 1.1 (n=1) | 6.0 (n=1) | 3.8 (n=1) | 20 (17–20) | 592.6 | 1831/439 | lossless ✓ |
| x265-fast | 549.76 | 8:1 | 0.88× | 2.8 (n=1) | 6.5 (n=1) | 3.9 (n=1) | 20 (20–21) | 1008.4 | 3190/542 | lossless ✓ |
| ffv1 | 573.12 | 8:1 | 0.92× | 5.9 (n=1) | 18 (13–19) | 8.4 (n=1) | 21 (21–22) | 133.9 | 848/370 | lossless ✓ |
| x264-ultrafast | 602.75 | 7:1 | 0.97× | 6.6 (n=1) | 90 (81–92) | 0.4 (n=1) | 92 (91–101) | 74.7 | 806/422 | lossless ✓ |
| **wsc** | 621.94 | 7:1 | 1.00× | 2.1 (n=1) | 13 (11–13) | 7.1 (n=1) | 36 (36–38) | 360.3 | 126/83 | lossless ✓ |
| **wsc-rust** | 621.94 | 7:1 | 1.00× | 2.5 (n=1) | 12 (12–12) | 7.1 (n=1) | 37 (35–38) | 403.4 | 187/84 | lossless ✓ |
| png | 707.71 | 6:1 | 1.14× | 3.6 (n=1) | 30 (30–31) | 18 (18–18) | 118 (116–119) | 235.7 | 673/318 | lossless ✓ |
| vt-prores4444 | 922.33 | 5:1 | 1.48× | 24 (23–24) | 74 (73–77) | 16 (16–16) | 92 (91–101) | 47.2 | 834/772 | lossy, PSNR 43.689286 dB |
| utvideo | 1144.44 | 4:1 | 1.84× | 11 (10–12) | 41 (36–48) | 24 (23–26) | 159 (150–161) | 94.0 | 1006/468 | lossless ✓ |
| magicyuv | 1160.85 | 4:1 | 1.87× | 14 (12–14) | 70 (59–70) | 32 (32–32) | 168 (156–190) | 80.2 | 889/469 | lossless ✓ |
| huffyuv | 1576.21 | 3:1 | 2.53× | 27 (26–28) | 89 (86–91) | 16 (16–17) | 97 (90–102) | 39.0 | 1359/690 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 2 fps, decode 7 fps. Load average during run ≈ 138.

---

# Round 2

## 8. Corpus 2: real browser rasterisation (not a capture)

`bench/gen_browser.py` renders local, generated HTML in headless Chrome 158. It uses a fresh
temporary profile, DNS mapped to nowhere, `--remote-debugging-pipe` (no port), and opens no
window. It captures each frame as a lossless PNG screenshot after a deterministic JS `step(i)`.
Nothing is read from the display and the owner's Chrome profile is not touched. Content:

* `article`: a long page mixing serif, sans and mono fonts, emoji, tables, code blocks and
  photo-like images. Trackpad-like momentum scrolling (fractional offsets). A sticky translucent
  header with `backdrop-filter: blur`, a moving cursor, and a 320x180 animated canvas (blobs +
  grain) inside the page.
* `editor`: a dark code editor. Typing at ~12 chars/s, a 1 Hz caret blink, scrolling by
  fractional `translateY` (text is re-rasterised at sub-pixel offsets), a minimap, status bar.
* `sheet`: a 26x300 spreadsheet. Moving selection, cell edits, a live SVG chart, row scrolling.
* `chat`: messages slide and fade in, avatars, emoji, a typing indicator, smooth auto-scroll, a
  240x135 animated image in one message.
* `switch`: two apps (`article`, `sheet`) alternate in front every 1.5 s, like cmd-tab.
* Each at 1080p (device scale 1), 300 frames at 60 fps. `article`, `editor`, `chat` also at
  Retina 2x (3840x2160 device pixels, 1920x1080 CSS), 180 frames at 30 fps.

What this still is not:
* No WindowServer compositing (window shadows, menu bar, vibrancy materials, other apps).
* No ScreenCaptureKit output (BGRA IOSurfaces with row padding, colour conversion, frame
  duplication/pacing, cursor compositing).
* No real user behaviour.
* Chrome headless renders grayscale-AA text. That matches current macOS, which dropped
  sub-pixel LCD AA in 10.14, but other apps' text stacks differ.

Lesson from this corpus: the realistic pages contain a small moving image (a GIF, a video
thumbnail, an animated canvas). That image, a few hundred noisy tiles per frame, dominated the
lossless size. Scrolling itself is pixel-exact in Chrome even with fractional scroll offsets
(93% of pixels match at the best integer shift; the rest is the blurred header and the canvas).

## 9. v1 vs v2, technique by technique (dev corpus)

Dev corpus: 90-frame 1080p clips of both generators (`s_*` synthetic, `w_*` browser), a 240-frame
app-switch clip, and a 60-frame Retina-2x clip. Sizes are deterministic. fps is codec-only,
1 thread, on a shared machine (noisy). Columns "−X" show the size change when technique X is
removed from full v2 (positive = X helps).

| clip | v1 KB | v2 base KB | v2 KB | v2 vs v1 | −IBC | −BLEND | −colour cache | −LTR | −fast path (size) | v1 enc fps | v2 enc fps | v2 −fast fps |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| s_drag | 380 | 373 | 328 | -13.5% | +3.0% | +7.1% | +1.4% | +0.0% | +0.0% | 215 | 164 | 185 |
| s_idle | 232 | 237 | 197 | -14.9% | +5.3% | +9.6% | +2.1% | +0.0% | +0.0% | 495 | 430 | 424 |
| s_scroll | 466 | 473 | 354 | -23.9% | +1.1% | +23.0% | +3.7% | +0.0% | +0.0% | 172 | 186 | 181 |
| s_slides | 47 | 50 | 40 | -15.2% | +26.7% | +0.0% | +0.0% | +0.0% | +0.0% | 537 | 696 | 720 |
| s_terminal | 190 | 189 | 125 | -34.3% | +28.4% | +9.9% | +0.2% | +0.0% | +0.0% | 464 | 505 | 520 |
| s_video | 78152 | 78179 | 78345 | +0.2% | +0.0% | +0.1% | +0.0% | +0.0% | -0.1% | 11 | 25 | 15 |
| w_article | 5832 | 5836 | 5829 | -0.1% | +0.0% | +0.0% | +0.1% | +0.0% | +0.0% | 62 | 72 | 76 |
| w_chat | 3437 | 3431 | 3389 | -1.4% | +0.1% | +1.1% | +0.2% | +0.0% | -0.1% | 108 | 148 | 139 |
| w_editor | 167 | 171 | 154 | -7.5% | +4.8% | +4.0% | +0.4% | +0.0% | +0.0% | 556 | 486 | 524 |
| w_sheet | 253 | 258 | 211 | -16.7% | +22.1% | +0.0% | +0.0% | +0.0% | +0.0% | 331 | 268 | 299 |
| w_switch | 10379 | 10403 | 10308 | -0.7% | +0.8% | +0.1% | +0.1% | -0.0% | +0.0% | 81 | 61 | 96 |
| w2_article | 10059 | 10056 | 9979 | -0.8% | +0.5% | +0.2% | +0.2% | +0.0% | +0.0% | 18 | 19 | 23 |

**Near-lossless video tiles (optional, lossy; text/UI tiles stay exact):** PSNR is RGB over all
frames; 99.0 means bit-exact.

| clip | lossless v2 KB | δ=1 KB | PSNR | δ=2 KB | PSNR | δ=4 KB | PSNR | max err δ=4 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| s_drag | 328 | 328 | 99.0 | 328 | 99.0 | 328 | 99.0 | 0 |
| s_idle | 197 | 197 | 99.0 | 197 | 99.0 | 197 | 99.0 | 0 |
| s_scroll | 354 | 354 | 99.0 | 354 | 99.0 | 354 | 99.0 | 0 |
| s_slides | 40 | 40 | 99.0 | 40 | 99.0 | 40 | 99.0 | 0 |
| s_terminal | 125 | 125 | 99.0 | 125 | 99.0 | 125 | 99.0 | 0 |
| s_video | 78345 | 47504 | 56.1 | 36917 | 51.4 | 26414 | 46.1 | 4 |
| w_article | 5829 | 5933 | 68.2 | 5239 | 63.4 | 4564 | 58.2 | 4 |
| w_chat | 3389 | 3435 | 69.0 | 2998 | 64.2 | 2569 | 59.1 | 4 |
| w_editor | 154 | 154 | 99.0 | 154 | 99.0 | 154 | 99.0 | 0 |
| w_sheet | 211 | 211 | 99.0 | 211 | 99.0 | 211 | 99.0 | 0 |
| w_switch | 10308 | 10483 | 69.9 | 9253 | 65.2 | 8056 | 59.9 | 4 |
| w2_article | 9979 | 10047 | 83.9 | 10026 | 79.0 | 10003 | 74.5 | 4 |

LTR with 10 s keyframes (w_switch, 240 frames): 10149 KB -> 10045 KB (-1.0%)

Reading:
* Intra block copy and BLEND are the two techniques that earn the most (up to −28% and −23%).
* The colour cache is small but positive.
* The long-term reference only shows up with longer keyframe intervals. The switch-back frame
  itself shrinks by 63% (168 → 62 KB), but 2 s keyframes reset it first (DESIGN §7.5).
* Near-lossless leaves all text/UI clips bit-exact. It cuts video regions by 39-66% at
  46-56 dB, still ~15-20x hardware HEVC (DESIGN §8).

## 10. Thread scaling and memory

Codec-only fps (the CLIs' internal timer, excluding file I/O), median of 3, at 1/2/4/8 threads.
Run at load average 17-40 on this 16-core machine (12P+4E) shared with other jobs, so the 4→8
step is contention-limited for every implementation, including C++.

| clip | impl | enc fps 1 / 2 / 4 / 8 threads | enc speedup 8T | dec fps 1 / 2 / 4 / 8 | dec speedup 8T | peak RSS enc / dec MB |
|---|---|---:|---:|---:|---:|---:|
| s_scroll | cpp-v1 | 302 / 420 / 393 / 478 | 1.58× | 662 / 948 / 1046 / 1208 | 1.83× | 32 / 26 |
| s_scroll | rust-v1 | 270 / 357 / 418 / 403 | 1.49× | 574 / 762 / 901 / 973 | 1.69× | 30 / 26 |
| s_scroll | rust-v2 | 191 / 249 / 331 / 356 | 1.86× | 533 / 686 / 785 / 845 | 1.59× | 33 / 26 |
| w_editor | cpp-v1 | 786 / 1144 / 1482 / 1316 | 1.67× | 1025 / 1555 / 2083 / 2354 | 2.30× | 31 / 26 |
| w_editor | rust-v1 | 677 / 955 / 1074 / 1021 | 1.51× | 870 / 1269 / 1601 / 1766 | 2.03× | 31 / 25 |
| w_editor | rust-v2 | 563 / 731 / 998 / 1080 | 1.92× | 766 / 1019 / 1272 / 1346 | 1.76× | 32 / 26 |
| w_article | cpp-v1 | 81 / 141 / 211 / 217 | 2.68× | 207 / 352 / 537 / 594 | 2.87× | 32 / 26 |
| w_article | rust-v1 | 73 / 125 / 178 / 175 | 2.41× | 197 / 341 / 505 / 519 | 2.64× | 33 / 27 |
| w_article | rust-v2 | 89 / 151 / 213 / 222 | 2.50× | 193 / 318 / 459 / 487 | 2.52× | 34 / 27 |
| w2_article | cpp-v1 | 23 / 41 / 59 / 61 | 2.62× | 65 / 119 / 186 / 203 | 3.10× | 103 / 80 |
| w2_article | rust-v1 | 21 / 36 / 53 / 55 | 2.68× | 64 / 112 / 176 / 191 | 2.98× | 100 / 80 |
| w2_article | rust-v2 | 23 / 42 / 70 / 77 | 3.28× | 64 / 112 / 173 / 184 | 2.90× | 102 / 80 |

* Before the round-2 work, Rust v1/C++ scaled 1.0-2.1x on 8 threads. Rust v2 now scales 1.9x
  (light 1080p) to 3.3x (4K), against C++ v1's 1.6-2.7x on the same runs.
* Serial fraction measured from the single-thread stage breakdown on the scroll clip (tables
  + payload assembly ≈ 9% of frame time). That gives an Amdahl bound of ~4.9x at 8 threads on
  an idle machine. The measured 1.9x is set by load and memory bandwidth, not by the code's
  serial part.
* Single-thread v2 is slower than v1 on light content (scroll 191 vs 270 fps): it tries more
  modes (BLEND, intra copy). On heavy content it is faster than v1 (4K article 23 vs 21 fps;
  video 1080p 26 vs 14 fps in the full run), thanks to the natural-tile fast path and the
  vectorisable kernels.
* Memory: peak RSS of Rust v1 and v2 is at parity with C++ (within ±10%; video clip v2 40 vs
  35 MB). Lossless v2 never copies the input frame (`encode_owned`); the CLI reads one frame ahead.
* The decoder scales 1.6-2.9x. It still spawns one scoped thread section per frame (DESIGN §7.6).

## 11. Real time and energy proxy

`wsc-rt` feeds preloaded frames to the streaming encoder at 60 fps wall clock for 20 s, with
4 threads. x264-ultrafast (lossless RGB) and VideoToolbox HEVC get the same frames through ffmpeg
`-re`. VT gets pre-converted NV12, so ffmpeg's colour conversion does not inflate its CPU, as a
real capture pipeline would feed it. "CPU s per min" is user+sys from `/usr/bin/time` per minute
of video. It is a proxy for energy, not a measurement: there was no `powermetrics` (needs root).
Background QoS = `taskpolicy -c background`, which confines work to the efficiency cores and
coalesces timers. Load average 5-20 during these runs. 2 repeats, medians.

| content | QoS | encoder | kept up? | CPU s per min of video | late frames / speed | latency p50 / p99 ms | output Mbit/s |
|---|---|---|---|---:|---|---:|---:|
| s_scroll | default | wsc-v2 | yes | 23.7 | 0.5% late | 6.3 / 12.8 | 1.7 |
| s_scroll | default | x264-ultrafast-lossless | yes | 25.6 | speed 1.02× | – | – |
| s_scroll | default | vt-hevc | yes | 2.9 | speed 1.02× | – | – |
| s_scroll | background | wsc-v2 | no | 65.0 | 97.5% late | 136.9 / 594.4 | 1.7 |
| s_scroll | background | x264-ultrafast-lossless | yes | 80.1 | speed 1.02× | – | – |
| s_scroll | background | vt-hevc | yes | 5.0 | speed 1.02× | – | – |
| w_article | default | wsc-v2 | yes | 43.9 | 0.3% late | 8.3 / 13.5 | 30.8 |
| w_article | default | x264-ultrafast-lossless | yes | 28.9 | speed 1.02× | – | – |
| w_article | default | vt-hevc | yes | 4.1 | speed 1.02× | – | – |
| w_article | background | wsc-v2 | no | 152.1 | 100.0% late | 3200.6 / 5582.2 | 30.8 |
| w_article | background | x264-ultrafast-lossless | yes | 93.1 | speed 1.02× | – | – |
| w_article | background | vt-hevc | yes | 5.0 | speed 1.02× | – | – |
| w2_article | default | wsc-v2 | no | 160.0 | 25.7% late | 15.0 / 66.7 | 78.7 |
| w2_article | default | x264-ultrafast-lossless | yes | 113.5 | speed 1.02× | – | – |
| w2_article | default | vt-hevc | yes | 12.9 | speed 1.02× | – | – |
| w2_article | background | wsc-v2 | no | 588.8 | 100.0% late | 34314.8 / 66711.6 | 78.7 |
| w2_article | background | x264-ultrafast-lossless | no | 404.4 | speed 0.43× | – | – |
| w2_article | background | vt-hevc | yes | 16.8 | speed 1.02× | – | – |

Reading:
* **Performance cores, 1080p60:** WSC keeps up with ~0.4-0.7 cores busy (24-44 CPU-s/min). That
  is about x264-ultrafast lossless (26-29) and **8-12x hardware HEVC (3-4)**. On the page with a
  moving image, WSC costs more CPU than x264-ultrafast.
* **Performance cores, 4K60 Retina:** throughput is sustained (20.2 s wall for 20 s of video),
  but 26% of frames miss their 16.7 ms deadline. That is 2.7 cores busy, against 0.2 for HEVC.
* **Efficiency cores (background QoS):**
  * 1080p screen content keeps throughput, but with a ~140 ms constant lag from timer
    coalescing. The 97% "late" there is wake-up delay, not encode time.
  * The 1080p page with a moving image falls behind: 25-27 s wall for 20 s of video.
  * 4K60 is far off: 87 s wall for 20 s (0.23x). x264-ultrafast also fails there (0.43x).
  * **WSC is not sustainable at 4K60 on the efficiency cores.**
* What this does not capture: ScreenCaptureKit's own cost (the same for every encoder), the
  memory copy from the capture IOSurface (the driver copies each frame, as a real integration
  would), and actual watts. Hardware encoders' energy is not zero; it is not visible as CPU time.

## 12. Full benchmark: v2 vs v1 vs baselines, both corpora

Sizes are deterministic and every lossless decode was md5-verified. Ratios are each codec's size
divided by WSC v2's size (>1 = WSC v2 smaller). Speeds are wall-clock fps of the whole CLI
process, median of 3. The v2 run was at load average 7-25; baselines are from earlier runs.

| sequence | WSC v1 (C++) MB | WSC v2 (Rust) MB | v2 vs v1 | x264-medium | x264-ultrafast | ffv1 | png | VT HEVC (lossy) | v2 enc fps 1T / 8T | v2 dec fps 1T / 8T | x264-ultrafast enc 1T / 8T |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| drag-1080p60 | 1.19 | 1.06 | -11.4% | 1.39× | 11.20× | 74.44× | 69.88× | 3.49 MB (3.30×) | 190 / 444 | 487 / 851 | 143 / 790 |
| drag-4k30 | 1.88 | 1.42 | -24.3% | 1.86× | 32.87× | 73.99× | 75.06× | 6.04 MB (4.24×) | 66 / 167 | 180 / 422 | 34 / 169 |
| idle-1080p60 | 0.72 | 0.62 | -14.3% | 1.09× | 16.38× | 131.80× | 118.64× | 2.91 MB (4.72×) | 484 / 1083 | 748 / 1459 | 133 / 377 |
| scroll-1080p60 | 1.06 | 0.79 | -25.2% | 2.25× | 9.49× | 91.24× | 73.36× | 4.38 MB (5.53×) | 288 / 510 | 639 / 954 | 159 / 753 |
| scroll-4k30 | 1.83 | 1.06 | -41.9% | 37.08× | 111.26× | 88.84× | 79.14× | 7.84 MB (7.38×) | 87 / 181 | 233 / 407 | 30 / 91 |
| slides-1080p60 | 1.29 | 1.22 | -5.6% | 2.34× | 6.19× | 11.04× | 13.37× | 1.46 MB (1.19×) | 365 / 1016 | 530 / 1228 | 106 / 414 |
| terminal-1080p60 | 0.49 | 0.33 | -32.1% | 7.71× | 22.70× | 132.53× | 124.10× | 3.67 MB (11.15×) | 665 / 1236 | 782 / 1442 | 56 / 248 |
| terminal-4k30 | 0.88 | 0.51 | -41.6% | 13.60× | 34.60× | 117.51× | 118.35× | 5.39 MB (10.53×) | 161 / 268 | 270 / 621 | 41 / 220 |
| video-1080p60 | 260.40 | 261.07 | +0.3% | 0.86× | 0.99× | 0.94× | 1.16× | 5.08 MB (0.02×) | 26 / 84 | 36 / 118 | 68 / 237 |
| video-4k30 | 621.94 | 624.21 | +0.4% | 0.85× | 0.97× | 0.92× | 1.13× | 12.47 MB (0.02×) | 6 / 27 | 10 / 40 | 7 / 90 |
| web-article-1080p60 | 16.16 | 16.15 | -0.1% | 1.60× | 2.11× | 3.84× | 5.59× | 5.53 MB (0.34×) | 94 / 229 | 215 / 500 | 119 / 402 |
| web-article-2x30 | 18.55 | 18.40 | -0.8% | 1.60× | 2.77× | 4.35× | 6.16× | 7.85 MB (0.43×) | 30 / 78 | 87 / 210 | 32 / 158 |
| web-chat-1080p60 | 14.14 | 13.97 | -1.2% | 1.42× | 1.91× | 4.91× | 5.90× | 4.82 MB (0.34×) | 70 / 248 | 174 / 506 | 124 / 421 |
| web-chat-2x30 | 24.89 | 24.19 | -2.8% | 1.24× | 1.82× | 4.04× | 4.90× | 7.55 MB (0.31×) | 18 / 76 | 52 / 199 | 31 / 109 |
| web-editor-1080p60 | 0.53 | 0.49 | -7.4% | 2.02× | 7.76× | 100.93× | 179.41× | 3.55 MB (7.22×) | 523 / 977 | 811 / 1460 | 157 / 773 |
| web-editor-2x30 | 0.77 | 0.63 | -18.5% | 1.81× | 12.47× | 112.04× | 207.93× | 5.44 MB (8.63×) | 145 / 278 | 267 / 678 | 40 / 212 |
| web-sheet-1080p60 | 0.92 | 0.81 | -11.8% | 2.74× | 16.33× | 91.93× | 116.05× | 6.00 MB (7.37×) | 255 / 579 | 706 / 1246 | 138 / 562 |
| web-switch-1080p60 | 12.66 | 12.56 | -0.8% | 1.66× | 2.31× | 5.23× | 7.30× | 5.85 MB (0.47×) | 115 / 308 | 277 / 635 | 145 / 669 |

* **Synthetic screen content and text-only web pages** (editor, sheet): v2 is 6-42% smaller than
  v1, and the smallest lossless codec on every row. Round 1's one loss (idle, where x264-medium was
  6% smaller) is now a 1.09x win.
* **Realistic pages with a moving image** (web article/chat/switch): WSC v2 is 1.2-1.7x smaller
  than x264-medium and 1.8-2.8x smaller than x264-ultrafast. Lossy HEVC at 8/20 Mb/s is 0.31-0.47x
  of WSC's size.
* **Video:** unchanged (+0.3%); x264-medium is 13-15% smaller.

## 13. Revised verdict (round 2)

WSC is a good lossless screen codec. On both corpora it beats every lossless codec available
here on size, and it is faster than x264-medium at equal or better size. v2's intra block copy and
BLEND made a real difference on text. It is still the wrong default for WAM's recorder: hardware
HEVC costs ~10x less CPU, keeps up at 4K60 on any cores, and on realistic content with any moving
image it is 2-3x smaller than lossless WSC.

Recommendation:
* **Ship nothing to users yet.** If the owner wants a "lossless / crisp text" recording option,
  WSC v2 is a sound basis and playback already works behind `WAM_ENABLE_WSC`
  (`feat/wsc-playback`).
* **Conditions before offering it:** P-cores only; warn or fall back to HEVC at 4K60 or when
  natural content is detected; a keyframe interval of 5-10 s.
* **The next real step, if any, is the hybrid** (DESIGN §8b): hardware HEVC for detected video
  regions, WSC for the rest. It is the only option that addresses the dominant cost in realistic
  content.
* **Before any of that,** validate on a few minutes of real ScreenCaptureKit recordings (with
  consent) and measure energy with `powermetrics`.
* If those fail, drop WSC: use x264 lossless for any lossless needs and keep HEVC as the
  default.

## 14. Not measured (round 2)

* Real ScreenCaptureKit recordings, WindowServer compositing, real apps other than Chrome.
* Watts/energy (only CPU time as a proxy), battery, thermals; P-core/E-core residency directly.
* HEVC at other bitrates, or any lossy-vs-lossless quality-equivalence comparison.
* Thread scaling on an idle machine (only under load 17-40, plus an Amdahl estimate).
* The hybrid video-region design (not implemented); hand-written NEON (not justified by the
  profile); a pooled decoder.
* miri (needs a nightly toolchain that is not installed); the FFI was exercised from C under
  ASan+UBSan instead.

## Appendix B: per-sequence results, browser corpus (round 2)

#### scroll-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.79 | 2354:1 | – | 288 (280–292) | 510 (480–511) | 639 (630–644) | 954 (885–961) | 4.0 | 36/27 | lossless ✓ |

#### terminal-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.33 | 5666:1 | – | 665 (650–681) | 1236 (1236–1273) | 782 (716–786) | 1442 (1436–1477) | 2.2 | 33/25 | lossless ✓ |

#### drag-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 1.06 | 1767:1 | – | 190 (186–205) | 444 (435–448) | 487 (471–491) | 851 (842–936) | 6.0 | 44/27 | lossless ✓ |

#### slides-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 1.22 | 1527:1 | – | 365 (355–368) | 1016 (1009–1018) | 530 (516–534) | 1228 (1228–1250) | 3.3 | 37/33 | lossless ✓ |

#### idle-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.62 | 3022:1 | – | 484 (473–485) | 1083 (1078–1087) | 748 (735–764) | 1459 (1458–1459) | 2.5 | 43/27 | lossless ✓ |

#### video-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 261.07 | 7:1 | – | 26 (25–26) | 84 (84–85) | 36 (34–37) | 118 (78–145) | 39.3 | 42/28 | lossless ✓ |

#### scroll-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 1.06 | 4220:1 | – | 87 (85–87) | 181 (173–182) | 233 (227–234) | 407 (403–409) | 14.6 | 104/81 | lossless ✓ |

#### terminal-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.51 | 8753:1 | – | 161 (159–165) | 268 (263–269) | 270 (265–273) | 621 (546–628) | 9.3 | 100/79 | lossless ✓ |

#### drag-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 1.42 | 3148:1 | – | 66 (65–67) | 167 (167–177) | 180 (179–185) | 422 (373–435) | 18.3 | 149/81 | lossless ✓ |

#### video-4k30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 624.21 | 7:1 | – | 6.5 (n=1) | 27 (24–28) | 9.5 (9–10) | 40 (40–41) | 155.6 | 135/84 | lossless ✓ |

#### web-article-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 5.53 | 338:1 | 0.34× | 143 (141–143) | 142 (142–142) | 359 (337–365) | 842 (828–869) | 3.7 | 122/109 | lossy, PSNR 48.163669 dB |
| **wsc-rust** | 16.15 | 116:1 | 1.00× | 94 (91–95) | 229 (228–231) | 215 (215–219) | 500 (499–505) | 11.3 | 37/27 | lossless ✓ |
| **wsc** | 16.16 | 115:1 | 1.00× | 77 (77–79) | 128 (95–135) | 191 (184–193) | 260 (243–271) | 13.6 | 38/29 | lossless ✓ |
| x264-medium | 25.92 | 72:1 | 1.60× | 32 (31–32) | 86 (79–97) | 111 (109–114) | 424 (423–430) | 31.7 | 495/129 | lossless ✓ |
| x264-ultrafast | 34.13 | 55:1 | 2.11× | 119 (118–120) | 402 (344–403) | 245 (238–249) | 825 (802–840) | 9.2 | 221/132 | lossless ✓ |
| ffv1 | 62.00 | 30:1 | 3.84× | 50 (47–53) | 198 (173–206) | 93 (92–96) | 444 (430–449) | 22.0 | 225/113 | lossless ✓ |
| png | 90.30 | 21:1 | 5.59× | 32 (27–32) | 173 (167–183) | 76 (75–78) | 436 (431–528) | 31.5 | 178/92 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 79 fps, decode 193 fps. Load average during run ≈ 77.

#### web-editor-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.49 | 3798:1 | 0.93× | 523 (492–532) | 977 (968–1024) | 811 (775–811) | 1460 (1456–1463) | 2.5 | 33/26 | lossless ✓ |
| **wsc** | 0.53 | 3517:1 | 1.00× | 623 (599–632) | 1084 (674–1086) | 937 (917–980) | 2275 (1223–2289) | 2.2 | 34/28 | lossless ✓ |
| x264-medium | 0.99 | 1878:1 | 1.87× | 73 (72–73) | 378 (351–392) | 505 (469–506) | 1333 (1316–1360) | 14.5 | 485/125 | lossless ✓ |
| vt-hevc | 3.55 | 526:1 | 6.69× | 143 (142–143) | 143 (136–143) | 473 (433–474) | 969 (959–972) | 3.7 | 121/108 | lossy, PSNR 45.891438 dB |
| x264-ultrafast | 3.81 | 490:1 | 7.18× | 157 (155–164) | 773 (705–805) | 493 (490–496) | 1846 (1786–1860) | 7.1 | 215/109 | lossless ✓ |
| ffv1 | 49.60 | 38:1 | 93.48× | 56 (54–58) | 281 (265–301) | 116 (115–118) | 683 (682–684) | 19.4 | 224/112 | lossless ✓ |
| png | 88.16 | 21:1 | 166.16× | 33 (30–34) | 203 (187–206) | 91 (89–91) | 574 (501–575) | 30.7 | 178/95 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 663 fps, decode 968 fps. Load average during run ≈ 33.

#### web-sheet-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.81 | 2294:1 | 0.88× | 255 (248–257) | 579 (555–587) | 706 (695–711) | 1246 (1174–1256) | 4.5 | 39/26 | lossless ✓ |
| **wsc** | 0.92 | 2022:1 | 1.00× | 331 (331–355) | 627 (623–636) | 719 (701–758) | 1779 (1645–1801) | 3.6 | 42/28 | lossless ✓ |
| x264-medium | 2.23 | 838:1 | 2.41× | 56 (54–61) | 276 (275–294) | 393 (367–398) | 915 (843–916) | 17.9 | 488/127 | lossless ✓ |
| vt-hevc | 6.00 | 311:1 | 6.50× | 141 (135–142) | 142 (142–142) | 311 (305–312) | 690 (686–691) | 4.1 | 122/110 | lossy, PSNR 50.396827 dB |
| x264-ultrafast | 13.28 | 140:1 | 14.39× | 138 (134–146) | 562 (520–590) | 445 (395–475) | 1327 (1275–1343) | 8.1 | 226/132 | lossless ✓ |
| ffv1 | 74.78 | 25:1 | 81.04× | 55 (53–55) | 258 (255–260) | 99 (98–99) | 462 (454–469) | 20.6 | 225/107 | lossless ✓ |
| png | 94.40 | 20:1 | 102.30× | 27 (25–27) | 152 (140–157) | 84 (82–87) | 406 (362–471) | 38.3 | 179/91 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 343 fps, decode 739 fps. Load average during run ≈ 40.

#### web-chat-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 4.82 | 388:1 | 0.34× | 142 (141–143) | 143 (142–143) | 352 (340–357) | 1014 (975–1015) | 3.8 | 121/108 | lossy, PSNR 37.005195 dB |
| **wsc-rust** | 13.97 | 134:1 | 0.99× | 70 (70–71) | 248 (245–250) | 174 (173–177) | 506 (505–508) | 15.0 | 37/27 | lossless ✓ |
| **wsc** | 14.14 | 132:1 | 1.00× | 61 (61–63) | 126 (107–130) | 128 (109–131) | 301 (261–376) | 16.9 | 37/28 | lossless ✓ |
| x264-medium | 19.89 | 94:1 | 1.41× | 34 (32–35) | 104 (102–115) | 140 (131–146) | 480 (459–498) | 29.5 | 493/126 | lossless ✓ |
| x264-ultrafast | 26.73 | 70:1 | 1.89× | 124 (119–124) | 421 (374–422) | 264 (261–273) | 854 (797–923) | 9.1 | 218/133 | lossless ✓ |
| ffv1 | 68.62 | 27:1 | 4.85× | 47 (47–48) | 260 (243–263) | 86 (81–88) | 513 (501–535) | 23.1 | 225/114 | lossless ✓ |
| png | 82.39 | 23:1 | 5.83× | 33 (33–34) | 177 (170–189) | 93 (93–94) | 555 (546–592) | 30.4 | 178/90 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 62 fps, decode 129 fps. Load average during run ≈ 155.

#### web-switch-1080p60 (1920x1080, 60 fps, 300 frames, raw 1866 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 5.85 | 319:1 | 0.46× | 137 (137–137) | 138 (135–141) | 257 (249–300) | 707 (692–751) | 4.1 | 122/110 | lossy, PSNR 48.001118 dB |
| **wsc-rust** | 12.56 | 149:1 | 0.99× | 115 (114–118) | 308 (302–309) | 277 (275–282) | 635 (621–637) | 9.3 | 46/33 | lossless ✓ |
| **wsc** | 12.66 | 147:1 | 1.00× | 99 (97–99) | 254 (252–271) | 259 (237–261) | 733 (672–804) | 10.8 | 44/27 | lossless ✓ |
| x264-medium | 20.81 | 90:1 | 1.64× | 42 (41–42) | 148 (140–156) | 158 (157–162) | 545 (524–566) | 24.7 | 496/122 | lossless ✓ |
| x264-ultrafast | 29.00 | 64:1 | 2.29× | 145 (143–145) | 669 (632–680) | 340 (340–347) | 1227 (1187–1230) | 7.8 | 226/127 | lossless ✓ |
| ffv1 | 65.73 | 28:1 | 5.19× | 56 (55–57) | 236 (235–248) | 100 (100–100) | 477 (474–577) | 19.8 | 225/115 | lossless ✓ |
| png | 91.76 | 20:1 | 7.25× | 33 (33–33) | 147 (133–148) | 94 (89–94) | 411 (409–412) | 31.3 | 181/85 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 100 fps, decode 262 fps. Load average during run ≈ 39.

#### web-article-2x30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 7.85 | 571:1 | 0.42× | 48 (48–48) | 48 (48–48) | 109 (105–112) | 347 (315–356) | 14.0 | 367/380 | lossy, PSNR 52.011122 dB |
| **wsc-rust** | 18.40 | 243:1 | 0.99× | 30 (30–31) | 78 (77–78) | 87 (86–90) | 210 (204–215) | 36.3 | 107/80 | lossless ✓ |
| **wsc** | 18.55 | 241:1 | 1.00× | 26 (26–27) | 50 (42–54) | 73 (69–74) | 184 (183–192) | 40.3 | 109/80 | lossless ✓ |
| x264-medium | 29.45 | 152:1 | 1.59× | 12 (11–12) | 51 (42–54) | 58 (55–61) | 222 (220–224) | 87.7 | 1812/407 | lossless ✓ |
| x264-ultrafast | 50.91 | 88:1 | 2.74× | 32 (32–34) | 158 (147–181) | 75 (74–80) | 248 (237–261) | 34.3 | 780/381 | lossless ✓ |
| ffv1 | 80.06 | 56:1 | 4.32× | 16 (15–16) | 67 (66–70) | 32 (32–32) | 184 (174–192) | 72.9 | 844/384 | lossless ✓ |
| png | 113.31 | 40:1 | 6.11× | 7.9 (n=1) | 53 (52–56) | 24 (24–25) | 156 (149–159) | 126.7 | 654/300 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 27 fps, decode 74 fps. Load average during run ≈ 100.

#### web-editor-2x30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| **wsc-rust** | 0.63 | 7103:1 | 0.81× | 145 (144–146) | 278 (275–279) | 267 (262–274) | 678 (660–681) | 9.9 | 98/80 | lossless ✓ |
| **wsc** | 0.77 | 5787:1 | 1.00× | 155 (153–157) | 242 (233–245) | 247 (240–252) | 567 (489–582) | 9.9 | 100/80 | lossless ✓ |
| x264-medium | 1.14 | 3917:1 | 1.48× | 19 (19–19) | 106 (98–107) | 153 (148–160) | 453 (453–462) | 55.8 | 1800/380 | lossless ✓ |
| vt-hevc | 5.44 | 823:1 | 7.03× | 48 (48–48) | 48 (48–48) | 136 (135–137) | 234 (222–266) | 13.6 | 367/379 | lossy, PSNR 48.595370 dB |
| x264-ultrafast | 7.87 | 569:1 | 10.16× | 40 (40–41) | 212 (199–212) | 119 (115–119) | 494 (469–497) | 27.8 | 772/381 | lossless ✓ |
| ffv1 | 70.65 | 63:1 | 91.28× | 17 (17–17) | 96 (93–98) | 36 (36–36) | 242 (226–243) | 68.2 | 843/348 | lossless ✓ |
| png | 131.12 | 34:1 | 169.40× | 9.6 (10–10) | 66 (63–66) | 24 (24–25) | 160 (159–163) | 106.5 | 652/293 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 160 fps, decode 252 fps. Load average during run ≈ 33.

#### web-chat-2x30 (3840x2160, 30 fps, 180 frames, raw 4479 MB)

| codec | size MB | ratio | vs WSC | enc fps 1T | enc fps 8T | dec fps 1T | dec fps 8T | enc CPU ms/frame | peak RSS enc/dec MB | check |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| vt-hevc | 7.55 | 593:1 | 0.30× | 48 (48–48) | 48 (48–48) | 107 (106–108) | 385 (380–394) | 14.0 | 366/379 | lossy, PSNR 40.415140 dB |
| **wsc-rust** | 24.19 | 185:1 | 0.97× | 18 (18–19) | 76 (76–77) | 52 (52–53) | 199 (190–210) | 56.9 | 107/81 | lossless ✓ |
| **wsc** | 24.89 | 180:1 | 1.00× | 15 (14–15) | 33 (32–37) | 40 (38–40) | 118 (102–128) | 69.7 | 106/83 | lossless ✓ |
| x264-medium | 30.02 | 149:1 | 1.21× | 11 (10–11) | 39 (39–46) | 56 (55–58) | 169 (169–183) | 96.8 | 1810/406 | lossless ✓ |
| x264-ultrafast | 44.03 | 102:1 | 1.77× | 31 (30–31) | 109 (108–115) | 66 (65–66) | 223 (212–226) | 36.1 | 770/369 | lossless ✓ |
| ffv1 | 97.65 | 46:1 | 3.92× | 14 (14–14) | 63 (56–66) | 27 (27–28) | 155 (147–158) | 80.7 | 846/355 | lossless ✓ |
| png | 118.53 | 38:1 | 4.76× | 6.3 (n=1) | 47 (47–49) | 23 (22–23) | 137 (127–143) | 137.2 | 652/293 | lossless ✓ |

WSC codec-only (excluding file I/O), 1 thread: encode 15 fps, decode 40 fps. Load average during run ≈ 419.

---

# Round 3: hybrid v3 (video regions as hardware HEVC)

## 15. What was measured
* **Encoders:** pure WSC v2 (`wsc`) and hybrid v3 (`wsc-vt`, VideoToolbox HEVC regions at the
  same per-pixel rate as the whole-frame HEVC reference, 8 Mb/s at 1080p60). Both used 8
  threads; the hybrid's HEVC encode runs on its own thread, concurrently with the WSC slices.
* **Content:** all 18 sequences of both corpora, regenerated with the same seeds.
* **Correctness:** decoded with VideoToolbox region decoding. The pixels outside the regions
  were md5-compared with the source on every frame (`bench/region_check.py`).
* **Baselines** (x264, whole-frame VT HEVC) are from the round 1/2 runs (same content).
* Load average during the size runs was about 5-15.

## 16. Sizes: hybrid vs pure WSC vs baselines

| sequence | WSC v2 MB | hybrid MB (HEVC share) | hybrid vs v2 | vs whole-frame VT HEVC | x264-medium / hybrid | region area | region PSNR | pixels outside regions | enc fps v2 / hybrid (8T) | hybrid dec fps (8T) |
|---|---:|---:|---:|---:|---:|---:|---:|---|---:|---:|
| drag-1080p60 | 1.06 | 1.06 (0%) | 1.00× smaller | 0.30× | 1.39× | 0.0% | – | exact (0 md5 mismatches) | 267 / 252 | 593 |
| drag-4k30 | 1.42 | 1.42 (0%) | 1.00× smaller | 0.24× | 1.86× | 0.0% | – | exact (0 md5 mismatches) | 103 / 97 | 309 |
| idle-1080p60 | 0.62 | 0.62 (0%) | 1.00× smaller | 0.21× | 1.09× | 0.0% | – | exact (0 md5 mismatches) | 643 / 684 | 844 |
| scroll-1080p60 | 0.79 | 0.79 (0%) | 1.00× smaller | 0.18× | 2.25× | 0.0% | – | exact (0 md5 mismatches) | 300 / 433 | 777 |
| scroll-4k30 | 1.06 | 1.06 (0%) | 1.00× smaller | 0.14× | 37.07× | 0.0% | – | exact (0 md5 mismatches) | 112 / 120 | 271 |
| slides-1080p60 | 1.22 | 1.22 (0%) | 1.00× smaller | 0.84× | 2.34× | 0.0% | – | exact (0 md5 mismatches) | 535 / 490 | 799 |
| terminal-1080p60 | 0.33 | 0.33 (0%) | 1.00× smaller | 0.09× | 7.71× | 0.0% | – | exact (0 md5 mismatches) | 688 / 745 | 904 |
| terminal-4k30 | 0.51 | 0.51 (0%) | 1.00× smaller | 0.09× | 13.59× | 0.0% | – | exact (0 md5 mismatches) | 210 / 225 | 327 |
| video-1080p60 | 261.07 | 2.40 (58%) | 108.73× smaller | 0.47× | 93.96× | 27.5% | 37.6 dB | exact (0 md5 mismatches) | 54 / 84 | 302 |
| video-4k30 | 624.21 | 5.72 (37%) | 109.05× smaller | 0.46× | 92.81× | 26.2% | 38.0 dB | exact (0 md5 mismatches) | 25 / 53 | 153 |
| web-article-1080p60 | 16.15 | 2.66 (41%) | 6.07× smaller | 0.48× | 9.75× | 7.8% | 36.9 dB | exact (0 md5 mismatches) | 223 / 124 | 351 |
| web-article-2x30 | 18.40 | 3.95 (44%) | 4.65× smaller | 0.50× | 7.45× | 5.0% | 39.3 dB | exact (0 md5 mismatches) | 80 / 65 | 125 |
| web-chat-1080p60 | 13.97 | 3.43 (5%) | 4.07× smaller | 0.71× | 5.80× | 3.1% | 29.8 dB | exact (0 md5 mismatches) | 250 / 190 | 420 |
| web-chat-2x30 | 24.19 | 4.48 (14%) | 5.40× smaller | 0.59× | 6.70× | 4.6% | 34.9 dB | exact (0 md5 mismatches) | 80 / 48 | 133 |
| web-editor-1080p60 | 0.49 | 0.49 (0%) | 1.00× smaller | 0.14× | 2.02× | 0.0% | – | exact (0 md5 mismatches) | 1047 / 1026 | 1408 |
| web-editor-2x30 | 0.63 | 0.63 (0%) | 1.00× smaller | 0.12× | 1.81× | 0.0% | – | exact (0 md5 mismatches) | 430 / 442 | 598 |
| web-sheet-1080p60 | 0.81 | 0.81 (0%) | 1.00× smaller | 0.14× | 2.73× | 0.0% | – | exact (0 md5 mismatches) | 597 / 548 | 1326 |
| web-switch-1080p60 | 12.56 | 2.23 (30%) | 5.64× smaller | 0.38× | 9.35× | 5.3% | 36.9 dB | exact (0 md5 mismatches) | 315 / 162 | 440 |

Reading:
* **No false regions.** All 11 screen-content sequences without moving images have 0% region
  area and are byte-for-byte the v2 result plus 1 byte per frame (the empty region record).
  They are exact everywhere.
* **Video in a window:** 261 MB → 2.4 MB at 1080p and 624 → 5.7 MB at 4K (109x). That is under
  half of whole-frame HEVC (0.47x), because only the video's ~27% of the screen is
  HEVC-coded. **The rates are not quality-matched**: region PSNR is 37.6-38.0 dB, while the
  whole-frame HEVC reference reached 43 dB over the whole frame (most of it static). The claim
  is "the same per-pixel rate, and text stays exact", not "the same quality for fewer bits".
* **Pages with a moving image:** 4-6x smaller than pure WSC, 0.38-0.71x of whole-frame HEVC, and
  5.8-9.8x smaller than x264-medium. The chat image is small and sits in a rounded bubble;
  its rectangle includes bubble edges, so region PSNR there is lowest (29.8 dB at 1080p, 34.9 at
  2x).
* **Detector development** (found on these corpora, DESIGN §9.2):
  * The first rule (>3/4 distinct colours) missed Retina-upscaled video: the 2x article went
    18.4 → 18.2 MB, no regions.
  * An ungated heat shift lost the chat image.
  * The final rule finds both and still raises nothing on screen content.

## 17. Real time and energy proxy (hybrid)

Same method as §11: a 60 fps wall-clock feed, 20 s per run, 4 threads, 2 repeats (medians), at
load average about 5-15. Background QoS confines work to the efficiency cores.
`s_video4k` is the 4K60 video-in-window case.

| content | QoS | encoder | kept up? | CPU s per min of video | late frames / speed | latency p50 / p99 ms | output Mbit/s |
|---|---|---|---|---:|---|---:|---:|
| s_video | default | wsc-v2 | no | 142.9 | 23.0% late | 15.7 / 28.2 | 417.9 |
| s_video | default | x264-ultrafast-lossless | yes | 51.5 | speed 1.02× | – | – |
| s_video | default | vt-hevc | yes | 5.1 | speed 1.02× | – | – |
| s_video | default | wsc-hybrid | mostly | 57.9 | 3.6% late | 12.5 / 32.7 | 2.8 |
| s_video | background | wsc-v2 | no | 471.8 | 100.0% late | 50247.1 / 95717.5 | 417.9 |
| s_video | background | x264-ultrafast-lossless | no | 194.6 | speed 0.59× | – | – |
| s_video | background | vt-hevc | yes | 6.7 | speed 1.01× | – | – |
| s_video | background | wsc-hybrid | no | 155.0 | 100.0% late | 8358.4 / 16066.5 | 2.8 |
| w_article | default | wsc-v2 | mostly | 54.1 | 1.2% late | 8.9 / 17.6 | 31.0 |
| w_article | default | x264-ultrafast-lossless | yes | 33.4 | speed 1.02× | – | – |
| w_article | default | vt-hevc | yes | 6.3 | speed 1.02× | – | – |
| w_article | default | wsc-hybrid | no | 39.5 | 21.0% late | 10.0 / 65.2 | 2.9 |
| w_article | background | wsc-v2 | no | 162.6 | 100.0% late | 7857.0 / 15326.4 | 31.0 |
| w_article | background | x264-ultrafast-lossless | no | 106.8 | speed 0.98× | – | – |
| w_article | background | vt-hevc | yes | 8.2 | speed 1.02× | – | – |
| w_article | background | wsc-hybrid | no | 109.2 | 100.0% late | 9133.3 / 16031.5 | 2.9 |
| w2_article | default | wsc-v2 | no | 159.8 | 20.8% late | 14.8 / 34.5 | 78.7 |
| w2_article | default | x264-ultrafast-lossless | yes | 115.1 | speed 1.02× | – | – |
| w2_article | default | vt-hevc | yes | 16.0 | speed 1.02× | – | – |
| w2_article | default | wsc-hybrid | no | 93.0 | 97.6% late | 308.0 / 473.9 | 10.0 |
| w2_article | background | wsc-v2 | no | 638.1 | 100.0% late | 51025.9 / 103794.2 | 78.7 |
| w2_article | background | x264-ultrafast-lossless | no | 430.6 | speed 0.27× | – | – |
| w2_article | background | vt-hevc | yes | 14.7 | speed 1.01× | – | – |
| w2_article | background | wsc-hybrid | no | 344.9 | 100.0% late | 31886.7 / 62266.7 | 10.0 |
| s_video4k | default | wsc-v2 | no | 559.8 | 100.0% late | 20976.8 / 41253.9 | 1665.1 |
| s_video4k | default | x264-ultrafast-lossless | yes | 207.3 | speed 1.02× | – | – |
| s_video4k | default | vt-hevc | yes | 17.1 | speed 1.02× | – | – |
| s_video4k | default | wsc-hybrid | no | 166.4 | 100.0% late | 2711.5 / 5432.1 | 10.1 |
| s_video4k | background | wsc-v2 | no | 1990.0 | 100.0% late | 135794.0 / 268651.7 | 1665.1 |
| s_video4k | background | x264-ultrafast-lossless | no | 699.2 | speed 0.22× | – | – |
| s_video4k | background | vt-hevc | yes | 19.2 | speed 1.01× | – | – |
| s_video4k | background | wsc-hybrid | no | 604.1 | 100.0% late | 36101.7 / 78992.3 | 10.1 |

Reading:
* **1080p60 video in a window, performance cores:** pure WSC could not keep up (23% late, 143
  CPU-s/min). The hybrid keeps up (3.6% late, 58 CPU-s/min).
* **1080p web article, performance cores:** throughput holds (20.2 s wall for 20 s), but 21% of
  frames miss their deadline (p99 65 ms). The region AU is produced synchronously inside each
  frame, and VideoToolbox's completion time varies. Pipelining the region encode by one frame
  is the obvious fix and was not done. Pure WSC met the deadlines here but used more CPU (54 vs
  40 CPU-s/min).
* **4K Retina article, performance cores:** throughput holds with a bounded lag (p50 0.3 s, from
  start-up; 20.5 s wall). 93 CPU-s/min against 160 for pure WSC.
* **4K60 video in a window:** not sustainable. The hybrid runs at 0.77x real time (pure WSC
  0.32x); x264-ultrafast (lossless) and VideoToolbox keep up.
* **Efficiency cores:** no WSC variant keeps up at any size. The hybrid is better than pure WSC
  on video and at 4K (1080p video 0.55x vs 0.18x real time, 4K video 0.2x vs 0.07x), and about
  the same on the 1080p article (0.5x vs 0.56x).
* **CPU cost:** at 1080p60 the hybrid uses 40-58 CPU-s per minute of video (0.7-1 core), against
  5-8 for hardware HEVC, so 6-11x the CPU time. Energy itself was not measured.
* **Hybrid decode:** 302 fps (1080p video), 153 fps (4K video), 125-133 fps (4K Retina pages) at
  8 threads, on the Rust decoder with VideoToolbox region decode (§16 table). That is at least
  2x headroom for 4K60 playback.

## 18. Decoder pool and decode scaling (round 3)

The decoder moved to the persistent worker pool with banded frames (DESIGN §9.6). Codec-only
decode fps, 1 / 2 / 4 / 8 threads, at load average ~5:

| clip | scoped threads (round 2) | persistent pool (round 3) |
|---|---|---|
| s_scroll (1080p) | 563 / 741 / 876 / 875 | 551 / 720 / 826 / 899 |
| w2_article (4K Retina) | 65 / 115 / 173 / 190 | 67 / 115 / 172 / 191 |

No measurable change. The decoder's serial part is the final copy into the caller's buffer and
table construction, not thread start-up. Decode scales 1.6x (light 1080p) to 2.9x (4K). 4K60
playback headroom is ~3x at 8 threads and ~1.1x single-threaded.

## 19. Playback in WAM (branch `feat/wsc-playback`, from the subagent's report; not re-run here)
* v3 regions are decoded through WAM's own VideoToolbox decoder stage (one session per slot,
  format description from the IDR's parameter sets) and composited before the BGRA/NV12 output
  conversion, so both presentation routes show them. Region PSNR on the test stream: 38.3 dB on
  WAM's path vs 37.9 dB with the codec's own VideoToolbox client on the same AUs. Export and the
  QuickLook extension use the codec's client (`wsc_decoder_enable_videotoolbox`).
* Tests: outside-region pixels bit-exact; seek into a region GOP identical to sequential decode;
  NV12 route region luma > 30 dB; v3 export and QuickLook thumbnail work. ON build ctest 194/197,
  OFF 190/192. The failures are one pre-existing, and `ui_fill`, which also fails in OFF and is
  probably environmental (to re-check on an idle machine).
* The OFF build now compiles exactly the base's code. `unifdef -UWAM_ENABLE_WSC` of every
  modified file equals the base byte for byte.
* Raw `.wsc` is a declared document type (`com.wesleymaa.wam.wsc`), so QuickLook can thumbnail
  it. Finder routing was not verified without a GUI session.
* **The two size caps were kept, not lifted.** They are player-wide budgets: an 8 MiB compressed
  record (shared by the demuxer, the read-ahead bound and every decoder) and 4096x2320 (the
  decoded-surface pool budget: 5K uses the whole 384 MiB, 6K exceeds it). Over-cap files are
  refused cleanly at open. v3 makes the 8 MiB cap practical, since natural 4K frames, the only
  ones that came near it (~24 MB of pure noise), now go to HEVC. 5K/6K recordings need the owner
  to re-derive the surface budget.
* The branch was not rebased onto the 4 newer main commits.

## 20. Verdict (round 3)

**With the hybrid, a "crisp text" recording mode is a reasonable *option*, not a reasonable
*default*.** For it:
* Text and UI stay bit-exact (verified on every frame of both corpora), and video regions get
  HEVC.
* Files are smaller than WAM's current whole-frame HEVC at the same per-pixel rate on every
  sequence tested.
* 1080p60, including video in a window, is now sustainable on the performance cores.
* WAM can play the files.

Against making it the default:
* It costs 6-11x the CPU time of hardware HEVC.
* It cannot keep up at 4K60 with video, nor on the efficiency cores.
* The 21% deadline misses at 1080p with small images need the one-frame pipelining fix.
* Nothing but WAM plays `.wsc`.
* All of this is on synthetic and browser-rendered content, not real ScreenCaptureKit
  recordings.

If shipped as an option, I recommend:
* P-cores only, at up to 1440p; fall back to HEVC at 4K60 when regions are active, or when
  frames fall behind.
* A keyframe interval of 5-10 s.
* Label files "lossless outside video".
* Pipeline the region encode by one frame.
* Before that: a few minutes of real captures (with consent) and a `powermetrics` energy
  measurement against the current HEVC path.

## 21. Not measured (round 3)
* Real ScreenCaptureKit recordings; energy in watts; thermals/battery.
* Quality-matched comparison of the hybrid's HEVC regions against whole-frame HEVC (only equal
  per-pixel rate).
* Pipelined (one-frame-delayed) region encoding; multiple simultaneous videos beyond the
  synthetic one-to-two-region tests; non-rectangular or partially covered video.
* WAM playback timing on 4K hybrid files (functional tests only); Finder UTI routing; ui_fill on
  an idle machine.

# Round 4 (pass 4). Partial: stopped early at the owner's request; gaps are marked

Load average 6-11 throughout (owner's apps and other agents). Timings are under contention and
are not the idle-machine numbers.

## 22. Quality-matched hybrid vs whole-frame VideoToolbox HEVC

`bench/quality_match.py`, 90-frame clips. In-region = the hybrid's region rectangles; out = the
rest. Hybrid text is exact (PSNR inf). Whole-frame HEVC text: 47-51 dB RGB, 50-57 dB Y, SSIM
0.9991-0.9999. PNG crop pairs (source / whole-frame / hybrid, text and video, 2x nearest) are in
`wsc-codec-build/crops/` (not committed). At 8 Mb/s, black-on-white text is visually almost
indistinguishable: the difference is pixel exactness and chroma on coloured text, not visible blur.

| seq | codec | rate | MB | PSNR in | Y-PSNR in | SSIM in | PSNR out | Y-PSNR out | SSIM out |
|---|---|---|---|---|---|---|---|---|---|
| s_video | hybrid | 0.25x bpp0 | 1.04 | 37.92 | 41.25 | 0.9304 | inf | inf | 1.0000 |
| s_video | hybrid | 0.5x bpp0 | 1.14 | 37.95 | 41.36 | 0.9307 | inf | inf | 1.0000 |
| s_video | hybrid | 1x bpp0 | 1.34 | 37.71 | 41.40 | 0.9308 | inf | inf | 1.0000 |
| s_video | hybrid | 2x bpp0 | 1.75 | 37.75 | 41.49 | 0.9321 | inf | inf | 1.0000 |
| s_video | hybrid | 4x bpp0 | 2.58 | 37.81 | 41.76 | 0.9362 | inf | inf | 1.0000 |
| s_video | hybrid | 8x bpp0 | 4.26 | 37.93 | 42.42 | 0.9457 | inf | inf | 1.0000 |
| s_video | vt-hevc-wholeframe | 4 Mb/s | 0.73 | 38.38 | 41.26 | 0.9315 | 46.94 | 51.98 | 0.9993 |
| s_video | vt-hevc-wholeframe | 8 Mb/s | 1.62 | 38.48 | 41.68 | 0.9380 | 46.58 | 51.49 | 0.9991 |
| s_video | vt-hevc-wholeframe | 16 Mb/s | 3.10 | 38.58 | 42.44 | 0.9489 | 47.26 | 52.86 | 0.9994 |
| w_article | hybrid | 0.25x bpp0 | 0.54 | 32.20 | 32.87 | 0.8968 | inf | inf | 1.0000 |
| w_article | hybrid | 0.5x bpp0 | 0.57 | 34.56 | 35.34 | 0.9040 | inf | inf | 1.0000 |
| w_article | hybrid | 1x bpp0 | 0.61 | 36.50 | 37.31 | 0.9091 | inf | inf | 1.0000 |
| w_article | hybrid | 2x bpp0 | 0.71 | 37.47 | 38.22 | 0.9176 | inf | inf | 1.0000 |
| w_article | hybrid | 4x bpp0 | 0.93 | 38.70 | 39.57 | 0.9343 | inf | inf | 1.0000 |
| w_article | hybrid | 8x bpp0 | 1.44 | 40.86 | 42.19 | 0.9631 | inf | inf | 1.0000 |
| w_article | vt-hevc-wholeframe | 4 Mb/s | 1.07 | 38.47 | 39.36 | 0.9196 | 47.89 | 49.88 | 0.9995 |
| w_article | vt-hevc-wholeframe | 8 Mb/s | 1.73 | 40.25 | 41.42 | 0.9563 | 48.50 | 50.81 | 0.9996 |
| w_article | vt-hevc-wholeframe | 16 Mb/s | 3.03 | 43.51 | 45.79 | 0.9834 | 51.20 | 56.67 | 0.9999 |
| s_video4k | hybrid | 0.25x bpp0 | 3.97 | 38.16 | 41.22 | 0.9277 | inf | inf | 1.0000 |
| s_video4k | hybrid | 0.5x bpp0 | 4.20 | 38.07 | 41.24 | 0.9275 | inf | inf | 1.0000 |
| s_video4k | hybrid | 1x bpp0 | 5.17 | 37.70 | 41.27 | 0.9274 | inf | inf | 1.0000 |
| s_video4k | hybrid | 2x bpp0 | 6.71 | 37.76 | 41.34 | 0.9285 | inf | inf | 1.0000 |
| s_video4k | hybrid | 4x bpp0 | 9.99 | 37.84 | 41.60 | 0.9329 | inf | inf | 1.0000 |
| s_video4k | hybrid | 8x bpp0 | 16.52 | 37.95 | 42.21 | 0.9421 | inf | inf | 1.0000 |
| s_video4k | vt-hevc-wholeframe | 10 Mb/s | 1.00 | 38.35 | 41.09 | 0.9274 | 48.79 | 52.95 | 0.9995 |
| s_video4k | vt-hevc-wholeframe | 20 Mb/s | 3.95 | 38.36 | 41.24 | 0.9300 | 48.48 | 52.09 | 0.9993 |
| s_video4k | vt-hevc-wholeframe | 40 Mb/s | 7.98 | 38.41 | 41.65 | 0.9369 | 48.90 | 53.24 | 0.9995 |

## Matched in-region quality

| seq | whole-frame rate | whole-frame MB | hybrid MB @ same Y-PSNR in | ratio | hybrid MB @ same SSIM in | ratio |
|---|---|---|---|---|---|---|
| s_video | 4 Mb/s | 0.73 | 1.05 | 1.43x | 1.55 | 2.12x |
| s_video | 8 Mb/s | 1.62 | 2.32 | 1.44x | 2.84 | 1.76x |
| s_video | 16 Mb/s | 3.10 | > sweep | - | > sweep | - |
| w_article | 4 Mb/s | 1.07 | 0.89 | 0.83x | 0.73 | 0.68x |
| w_article | 8 Mb/s | 1.73 | 1.26 | 0.73x | 1.29 | 0.75x |
| w_article | 16 Mb/s | 3.03 | > sweep | - | > sweep | - |
| s_video4k | 10 Mb/s | 1.00 | 3.97 | 3.96x | 5.17 | 5.16x |
| s_video4k | 20 Mb/s | 3.95 | 4.15 | 1.05x | 7.67 | 1.94x |
| s_video4k | 40 Mb/s | 7.98 | 10.40 | 1.30x | 12.41 | 1.56x |

**Start-up caveat (it dominates the short clips).** Frame 0 has no history, so video already on
screen is coded losslessly in the first keyframe: 0.91 MB at 1080p and 3.56 MB at 4K. Regions are
active from frame 1. Steady state (frames 10+), at matched in-region Y-PSNR:
* s_video, whole-frame 4 Mb/s: 0.73 MB vs hybrid ≤0.11 MB, **≤0.15x**.
* s_video4k, whole-frame 20 Mb/s: 3.54 MB vs hybrid 0.60 MB, **0.17x**.
* w_article (real browser text, moving image), whole-frame 8 Mb/s: 1.58 MB vs hybrid about
  1.0 MB, **about 0.65x**.

Including the start-up frame, 90-frame totals: w_article 0.68-0.83x, s_video 1.4-2.1x,
s_video4k 1.05-5x.

The synthetic video adds σ=3 grain to every frame, so both codecs saturate near 38.5 dB RGB
whatever the rate.

Fix for the start-up cost (not done): classify natural tiles on the first keyframe by colour
statistics alone.

## 23. One-frame-delayed region encode: real time (partial)

`EncoderConfig::async_regions` / `--async`. The region codec runs on a persistent worker thread
and frame N's AUs are collected while frame N+1 is coded. With a deterministic region codec the
stream is byte-identical to synchronous mode (test). VideoToolbox itself is not run-to-run
deterministic: two sync runs differ in about 5 bytes.

On the async 4K file: 0 md5 mismatches outside regions, region PSNR 37.7 dB.

`rt_bench.py --round4`: 60 fps, 4 threads, 20 s, median of 2. Frame = encode call;
e2e = deadline → record written.

| case | QoS | codec | late % | frame p50/p95/p99 ms | e2e p50/p95/p99 ms | CPU-s/min | Mb/s | load |
|---|---|---|---|---|---|---|---|---|
| s_video | default | vt-hevc | speed 1.02x | - | - | 3 | - | 6.4 |
| s_video | default | wsc-hybrid | 2.8 | 7.8/10.0/14.5 | 10.9/12.9/31.8 | 25 | 2.8 | 6.5 |
| s_video | default | wsc-hybrid-async | 1.0 | 1.8/2.6/9.9 | 22.6/25.5/32.8 | 27 | 2.8 | 6.1 |
| s_video | default | wsc-hybrid-async-lowpower | 1.3 | 1.4/2.3/8.6 | 23.2/25.3/33.5 | 21 | 3.0 | 6.1 |
| s_video | background | wsc-hybrid | 99.5 | 15.2/20.7/80.2 | 790.0/1220.7/1271.5 | 65 | 2.8 | 7.5 |
| s_video | background | wsc-hybrid-async | 97.0 | 10.9/16.2/44.8 | 113.6/263.8/329.4 | 65 | 2.8 | 11.7 |
| s_video | background | wsc-hybrid-async-lowpower | 97.6 | 11.4/16.8/54.6 | 122.6/213.2/256.9 | 52 | 3.0 | 10.2 |
| w_article | default | vt-hevc | speed 1.02x | - | - | 3 | - | 6.7 |
| w_article | default | wsc-hybrid | 12.9 | 5.4/22.5/24.9 | 9.1/34.1/58.2 | 33 | 2.6 | 6.6 |
| w_article | default | wsc-hybrid-async | 3.0 | 4.8/9.0/20.1 | 24.8/30.0/42.5 | 32 | 2.6 | 6.0 |
| w_article | default | wsc-hybrid-async-lowpower | 1.1 | 3.8/6.4/12.3 | 23.7/27.7/33.5 | 28 | 3.2 | 5.3 |
| w_article | background | wsc-hybrid | 100.0 | 19.2/63.3/107.0 | 5848.3/10108.8/10242.5 | 103 | 2.6 | 6.1 |
| w_article | background | wsc-hybrid-async | 100.0 | 20.1/56.7/83.3 | 3532.9/6326.4/6459.6 | 100 | 2.6 | 6.2 |
| w_article | background | wsc-hybrid-async-lowpower | 99.8 | 14.9/46.5/80.7 | 1634.9/2423.2/2568.4 | 83 | 3.2 | 6.5 |
| w2_article | default | vt-hevc | speed 1.02x | - | - | 13 | - | 6.9 |
| w2_article | default | wsc-hybrid | 68.5 | 12.0/27.8/34.5 | 41.5/239.1/273.5 | 87 | 5.6 | 10.6 |
| w2_article | default | wsc-hybrid-async | 51.5 | 12.1/22.3/29.3 | 34.0/108.0/148.3 | 89 | 5.6 | 9.6 |
| w2_article | default | wsc-hybrid-async-lowpower | 22.6 | 11.5/21.6/23.4 | 30.2/60.1/82.3 | 74 | 6.3 | 8.7 |
| w2_article | background | wsc-hybrid | 100.0 | 72.9/156.4/267.1 | 38586.2/70106.4/71830.9 | 332 | 5.6 | 8.1 |
| w2_article | background | wsc-hybrid-async | 100.0 | 67.2/137.0/249.2 | 35165.6/62010.5/63458.0 | 321 | 5.6 | 10.0 |
| w2_article | background | wsc-hybrid-async-lowpower | 100.0 | 59.9/133.2/205.1 | 26803.0/55058.9/57421.2 | 243 | 6.3 | 10.0 |

* **1080p web article:** late 12.9% (sync) → 3.0% (async) → 1.1% (async + low power).
  p99 frame time 24.9 → 20.1 → 12.3 ms.
* **1080p video-in-window:** late 2.8% → 1.0%.
* **4K Retina article:** still 51% late async and 23% with low power, so not sustained.
* **E-cores:** nothing is sustained, at any size.

**Not run (stopped):**
* s_video4k, s_scroll and w_editor rows in this harness;
* a quiet-machine rerun of the 4K cases.

## 24. 4K60 with video: profile and cuts

* **O(1) run-length flatness** instead of a 32-pixel scan per anchor candidate, plus no
  anchors or lookups inside previous-frame video regions. Output is identical.
  4K hybrid encode, 4 threads: 47 → 59.5 fps.
* **Async:** → 115-119 fps codec-only (8.4 ms/frame at 4 threads).
* **Remaining time per 4K video frame:**
  * analysis + region tracking: about 3.6 ms;
  * waiting for the previous frame's HEVC AUs: about 3.8 ms. The worker calls CompleteFrames
    on every frame, so it holds only one frame in flight;
  * memset/zeroing of per-frame buffers.
* **Next cuts, not done:**
  * a VideoToolbox submit without CompleteFrames, with two frames in flight;
  * ScreenCaptureKit dirty rects in place of phase A;
  * reusing the per-frame vectors.
* **Verdict:** codec-only throughput clears 4K60. Sustained real-time 4K60 on this loaded
  machine was **not demonstrated**: the 4K Retina article is 23-51% late.

## 25. Low-power profile

`EncoderConfig::low_power()` / `--low-power`: no IBC, no LTR, no BLEND, one MIX candidate,
32 px tiles. v2 lossless, 90-frame clips:

| seq | default MB | low-power MB | size cost | default fps | low-power fps |
|---|---|---|---|---|---|
| s_scroll | 0.35 | 0.66 | +87.1% | 364 | 410 |
| w_article | 5.83 | 5.93 | +1.8% | 217 | 297 |
| w_editor | 0.15 | 0.17 | +10.8% | 1197 | 1447 |
| s_video | 78.34 | 78.07 | -0.3% | 71 | 101 |
| w2_article | 14.82 | 14.63 | -1.3% | 68 | 90 |
| s_video4k | 312.17 | 311.60 | -0.2% | 21 | 22 |

* **Where the scroll cost comes from:** 32 px tiles +37% and dropping BLEND +23%.
* **16 px variant** (`--tile 16 --no-ibc --no-ltr --mix 1`): +21% on scroll, +2% on article,
  +5% on editor, with a smaller speed gain.
* **E-cores (background QoS):** 1080p60 does not hold even with low power, for screen content
  with video (late 97-100%). The s_scroll and w_editor E-core rows were not run (stopped).

## 26. Playback in WAM, 4K hybrid (subagent report, branch `feat/wsc-playback` @ bcbd11b7)

* **Branch state:** rebased onto origin/main ab74d113. ctest ON 231/233 and OFF 226/228; the
  two failures (`macos_native_coverage_integration`, `ui_fill`) fail identically on a clean
  main build.
* **Per-frame decode at 3840x2160** (p50/p95/p99, ms):

  | file | WSC part | full stage (incl. HEVC regions and composite) |
  |---|---|---|
  | v4k | 2.1/2.3/4.1 | 11.7/12.3/14.6 |
  | a4k | 3.2/4.9/6.0 | 7.7/13.9/15.5 |

* **WAM's region path costs about 5 ms more than the codec's own VideoToolbox client.** The
  likely cause is a scalar NV12→RGB composite.
* **Real-time playback in WAM.app:** 300/300 frames drawn, 0 dropped, 60-69% of one core
  (plus VideoToolbox's XPC service).

## 27. 31-minute soak (1080p60, async, `wsc-soak --seed 7`)

* **Content:** 111,600 frames in real time. 79 video opens, 79 closes, 62 resizes; 60 app
  switches (21 back to an earlier window set); 121 focus changes; scrolling and typing.
* **Live decode:**
  * every frame decoded;
  * **0 mismatches outside regions**;
  * **0 region drift frames**;
  * region PSNR p50 35.6 dB, p1 33.0 dB, min 26.3 dB (on IDR frames after a resize).
* **Memory:** RSS 177 MB at minute 2, max 248 MB, 219 MB at minute 31. That is bounded, and
  it includes the in-process decoder.
* **Seek:** all **930 keyframes** decoded 3 frames bit-exactly from a reset decoder (every
  10th from a fresh one).
* **Lateness:** 468 frames late (0.4%), including the live checker's load.
* **Containment over the full stream: not completed (stopped).** Covered instead by the
  1-minute runs (272 corrupted AUs: 0 frame errors, 0 text mismatches, all affected regions
  frozen or blank, 0 undetected garbage), by tests `bad_region_au_freezes_slot_until_idr` and
  `region_codec_failure_is_contained`, and by the new decoder rule: a failed AU latches its slot
  until the next IDR.

## 28. Verdict (round 4)

Unchanged in direction, sharper in numbers: **"Crisp text" is a reasonable opt-in mode up to
1080p/1440p60 on performance cores, not a default.**

For it:
* At matched video quality and in steady state, the hybrid is smaller than whole-frame HEVC
  (0.15-0.65x) while text is exact.
* With async regions, 1080p60 misses ≤1-3% of deadlines.
* A 31-minute stream with constant window and region churn stays exact, drift-free and
  seekable, in bounded memory.

Against:
* 7-10x the CPU of hardware HEVC (§23).
* 4K60 is not sustained in real time.
* Efficiency cores: no.
* A one-off lossless start-up keyframe when video is already on screen.
* Only WAM plays it.
* Still no real ScreenCaptureKit captures. The plan for those is `docs/wsc/RECORDER_PLAN.md` on
  `feat/wsc-playback`.
