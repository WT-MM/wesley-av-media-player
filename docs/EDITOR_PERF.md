# Timeline editor performance

Release build on an Apple M3 Max running macOS 26.3.1, background and muted. Each row uses a fresh process, one generated six-second 320×180 H.264 file and four-second clips every five seconds on the indicated video tracks. Measurements include the main window and editor in the same process. RSS is in MiB and excludes helper processes. Peak is the process high-water mark at the last sampled operation. CPU uses process user + system time over two settled seconds, with 100% equal to one core. A single run on a shared workstation measures the workload, not a universal latency guarantee.

## Baseline

The unmodified 85a1aac5 loader refuses 20,000 clips and 64 tracks. The large control row changes only the admission limits to 32,768 clips and 64 tracks, leaving space to insert at the benchmark size. The existing 4 MiB file bound still applies.

| Clips / tracks | Open ms | First timeline swap ms | Scroll + zoom p50 / p99 ms | Scrub dispatch / native draw ms | Idle CPU % | Idle / peak MiB |
|---|---:|---:|---:|---:|---:|---:|
| 10 / 4 | 33.5 | 61.2 | 9.2 / 26.6 | 0.39 / 9.5 | 17.9 | 196 / 249 |
| 1,000 / 16 | 81.0 | 129.1 | 15.9 / 93.9 | 0.51 / 35.7 | 50.2 | 446 / 770 |
| 20,000 / 64 | 309.6 | 498.2 | 11.0 / 200.4 | 0.77 / 36.5 | 37.5 | 911 / 1,590 |

| Clips / tracks | Insert at end ms | Ripple tail trim ms | Trim ms | Undo ms | Save to disk ms |
|---|---:|---:|---:|---:|---:|
| 10 / 4 | 11.5 | 2.0 | 3.2 | 1.6 | 2.6 |
| 1,000 / 16 | 260.2 | 8.9 | 6.6 | 6.1 | 1.9 |
| 20,000 / 64 | 125.8 | 71.3 | 106.0 | 66.7 | 5.5 |

Open ends when the controller returns. First swap ends when Qt presents the timeline after open. Opening a project does not cue Program. The script cues Program at 1 s, then scrubs to 2 s. The native draw column measures the latter request to draw telemetry. No draw proof arrived before the second request on these baseline first cues. Scroll/zoom samples actual window swaps under a 16 ms input timer, with a window update requested each tick. The first clip is shortened, undone and ripple-extended before appending a clip and saving. Every operation must succeed.

## Controlled before and after

Both builds ran a parked 960 × 600 editor on the same 120 Hz Retina display. The control at `61e14d54` includes the admission fix and the same test drivers and window placement. Each size uses a fresh application home. Open, save and edits time the real controller and attached view. Cold video times project open through the first verified native draw in a separate process that immediately starts Program. Scrub times a subsequent seek within the same source. The input-paced pass sends gestures every 16 ms. The refresh-paced pass sends the next gesture after each presentation. Each frame percentile describes intervals between actual swaps.

| Clips / tracks | Build | Open ms | Timeline / cold video ms | Input-paced p50 / p99 ms | Refresh-paced p50 / p99 ms | Refresh swaps | Scrub dispatch / draw ms | Idle CPU | Idle / peak MiB |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 10 / 4 | Before | 35.73 | 48.68 / 185.15 | 9.45 / 16.97 | 7.29 / 14.84 | 272 | 0.61 / 16.67 | 15.48% | 184.38 / 225.08 |
| 10 / 4 | After | 24.31 | 37.79 / 159.68 | 8.45 / 19.07 | 8.32 / 14.80 | 274 | 0.31 / 8.45 | 0.12% | 166.72 / 188.33 |
| 10 / 16 | Before | 44.82 | 60.81 / 167.02 | 8.35 / 16.06 | 8.24 / 14.61 | 281 | 0.31 / 21.37 | 37.05% | 257.94 / 367.20 |
| 10 / 16 | After | 35.62 | 46.05 / 144.73 | 9.64 / 20.43 | 8.23 / 14.96 | 278 | 0.50 / 14.98 | 0.15% | 162.64 / 179.23 |
| 10 / 64 | Before | 75.16 | 103.05 / 249.91 | 11.52 / 31.52 | 11.39 / 19.86 | 248 | 0.26 / 17.62 | 32.57% | 505.06 / 737.20 |
| 10 / 64 | After | 41.41 | 51.76 / 172.00 | 8.75 / 18.89 | 6.88 / 16.80 | 278 | 0.60 / 20.35 | 0.14% | 167.94 / 184.50 |
| 1,000 / 4 | Before | 40.44 | 53.00 / 376.98 | 8.34 / 40.23 | 8.29 / 35.88 | 253 | 0.28 / 16.58 | 62.78% | 374.86 / 550.92 |
| 1,000 / 4 | After | 43.71 | 56.16 / 190.20 | 9.82 / 18.59 | 8.02 / 15.82 | 271 | 0.50 / 19.35 | 0.27% | 176.06 / 188.31 |
| 1,000 / 16 | Before | 53.62 | 84.69 / 438.14 | 7.99 / 41.77 | 8.31 / 46.83 | 243 | 0.37 / 18.22 | 52.77% | 444.62 / 700.88 |
| 1,000 / 16 | After | 28.64 | 44.84 / 193.95 | 10.27 / 18.20 | 8.32 / 15.05 | 270 | 0.34 / 10.16 | 0.12% | 267.45 / 287.56 |
| 1,000 / 64 | Before | 143.34 | 222.51 / 588.61 | 8.43 / 75.77 | 8.53 / 66.69 | 210 | 0.25 / 32.02 | 77.64% | 589.88 / 1007.34 |
| 1,000 / 64 | After | 58.09 | 73.33 / 206.90 | 9.60 / 34.95 | 7.96 / 17.12 | 272 | 1.02 / 22.46 | 0.29% | 194.28 / 220.62 |
| 20,000 / 4 | Before | 93.15 | 105.86 / 243.83 | 10.82 / 40.48 | 10.74 / 34.25 | 224 | 1.50 / 24.75 | 21.92% | 277.92 / 493.86 |
| 20,000 / 4 | After | 55.08 | 69.36 / 188.26 | 8.81 / 18.91 | 7.82 / 14.56 | 280 | 0.91 / 24.25 | 0.21% | 183.41 / 205.53 |
| 20,000 / 16 | Before | 108.31 | 135.40 / 270.16 | 12.62 / 41.49 | 12.80 / 978.92 | 55 | 1.23 / 11.97 | 34.26% | 367.83 / 1098.94 |
| 20,000 / 16 | After | 57.03 | 69.57 / 170.02 | 9.17 / 17.63 | 7.99 / 15.05 | 275 | 0.42 / 20.14 | 0.28% | 189.11 / 208.45 |
| 20,000 / 64 | Before | 203.20 | 289.56 / 508.35 | 10.42 / 132.34 | 10.40 / 121.09 | 30 | 0.85 / 27.15 | 33.35% | 694.89 / 5527.58 |
| 20,000 / 64 | After | 43.73 | 58.40 / 188.62 | 8.37 / 18.71 | 8.33 / 14.68 | 281 | 0.44 / 6.50 | 0.21% | 192.30 / 206.02 |

| Clips / tracks | Build | Insert at end ms | Ripple trim ms | Trim ms | Undo ms | Save ms |
|---|---|---:|---:|---:|---:|---:|
| 10 / 4 | Before | 12.43 | 1.41 | 2.12 | 1.76 | 1.25 |
| 10 / 4 | After | 2.31 | 1.18 | 2.16 | 1.07 | 1.24 |
| 10 / 16 | Before | 25.23 | 4.61 | 5.62 | 4.10 | 1.25 |
| 10 / 16 | After | 4.85 | 3.10 | 8.75 | 2.32 | 1.20 |
| 10 / 64 | Before | 61.47 | 1.97 | 2.56 | 3.67 | 1.06 |
| 10 / 64 | After | 10.48 | 1.11 | 8.76 | 2.82 | 4.42 |
| 1,000 / 4 | Before | 181.99 | 11.60 | 4.96 | 4.17 | 1.63 |
| 1,000 / 4 | After | 4.60 | 3.94 | 6.99 | 3.16 | 5.45 |
| 1,000 / 16 | Before | 185.55 | 6.27 | 5.19 | 4.22 | 1.54 |
| 1,000 / 16 | After | 5.36 | 1.12 | 2.29 | 1.40 | 1.33 |
| 1,000 / 64 | Before | 243.22 | 4.97 | 5.18 | 4.93 | 1.73 |
| 1,000 / 64 | After | 19.67 | 4.28 | 7.50 | 3.27 | 5.33 |
| 20,000 / 4 | Before | 82.38 | 67.21 | 91.39 | 48.27 | 8.67 |
| 20,000 / 4 | After | 8.24 | 4.60 | 2.66 | 7.22 | 24.30 |
| 20,000 / 16 | Before | 71.58 | 51.76 | 65.82 | 56.99 | 4.46 |
| 20,000 / 16 | After | 8.60 | 1.39 | 5.87 | 6.40 | 13.81 |
| 20,000 / 64 | Before | 3787.99 | 73.08 | 58.52 | 82.84 | 4.71 |
| 20,000 / 64 | After | 3.11 | 1.47 | 2.87 | 2.19 | 4.99 |

At 20,000 clips the optimized refresh-driven run averaged 119.0 Hz. Its 14.68 ms p99 exceeded the 8.33 ms refresh interval. The control produced only 30 swaps over the scrolling pass. The extra refresh-driven pass also raised the control process high-water mark beyond the earlier input-paced baseline. The 1,000-clip fixture keeps more detailed delegates visible than the dense 20,000-clip overview, which explains why RSS need not increase with project size. Idle editor swaps were zero in all nine configurations. Across the three 20,000-clip track counts, open took 44–57 ms, idle RSS was 183–193 MiB and the refresh-driven pass averaged 118–119 Hz.

## Integrated editor

The optimized branch incorporated the published editor revision `e8c95f8c` in `818370b8`. The following independent run includes its native parking, project-frame fitting and capture changes. It ran while other tests were active. The earlier matched results above retain their original workload and control.

| Clips / tracks | Open ms | Timeline / cold video ms | Refresh p50 / p99 ms | Observed Hz | Idle CPU | Idle / peak MiB | Scrub draw ms |
|---|---:|---:|---:|---:|---:|---:|---:|
| 10 / 4 | 28.0 | 42.5 / 143.7 | 8.30 / 11.92 | 120.0 | 0.24% | 167.6 / 189.8 | 15.06 |
| 10 / 16 | 28.6 | 40.8 / 147.5 | 8.30 / 13.58 | 119.1 | 0.20% | 162.0 / 177.5 | 10.61 |
| 10 / 64 | 49.7 | 60.8 / 161.1 | 8.29 / 12.03 | 119.9 | 0.23% | 168.8 / 184.6 | 6.39 |
| 1,000 / 4 | 34.6 | 47.8 / 162.2 | 8.31 / 10.91 | 120.0 | 0.22% | 169.0 / 184.1 | 7.33 |
| 1,000 / 16 | 38.4 | 51.7 / 197.0 | 8.28 / 12.83 | 120.2 | 0.20% | 274.4 / 287.8 | 6.45 |
| 1,000 / 64 | 39.8 | 53.7 / 193.1 | 8.29 / 12.31 | 120.1 | 0.23% | 202.9 / 220.6 | 11.71 |
| 20,000 / 4 | 43.0 | 55.5 / 198.3 | 8.30 / 12.15 | 120.0 | 0.17% | 184.3 / 204.5 | 10.20 |
| 20,000 / 16 | 53.6 | 66.3 / 183.2 | 8.32 / 12.10 | 119.7 | 0.18% | 184.2 / 204.4 | 8.05 |
| 20,000 / 64 | 50.5 | 64.9 / 169.0 | 8.31 / 12.74 | 119.9 | 0.24% | 198.2 / 208.1 | 8.49 |

At 20,000 clips / 64 tracks, append, ripple trim, trim and undo took 6.92, 2.94, 4.00 and 1.85 ms respectively. Save took 5.16 ms. The eight-source soak delivered 6,299 seeks and 3,009 native draws. RSS was 215.7 MiB after warmup, peaked at 219.8 MiB among the ten minute samples and ended at 191.9 MiB. Single unlinked lifts and ripple deletes subsequently used three C++ heap calls each at 20,000 clips, including the deletion request vector.

## Measurements between changes

These iterations used the original input-paced driver on the 20,000-clip / 64-track project. They predate the parked control and refresh-driven workload above, so compare within this table.

| Change applied | Open ms | Scroll p99 ms | Idle CPU | Idle MiB | Trim ms |
|---|---:|---:|---:|---:|---:|
| Admission control only | 309.59 | 200.38 | 37.49% | 910.53 | 105.95 |
| Viewport-limited delegates | 48.17 | 44.56 | 12.81% | 670.20 | 11.93 |
| Stop unnecessary idle frames and saves | 47.85 | 19.21 | 0.22% | 236.17 | 29.02 |
| Local history and indexed edits | 56.30 | 17.57 | 0.16% | 229.73 | 2.59 |
| Keyframe sampling and compositor reuse | 48.18 | 17.07 | 0.15% | 229.72 | 2.56 |
| Background artwork and decoder lifetime changes | 54.36 | 26.47 | 0.20% | 225.75 | 5.87 |

## Where the work went

- The view searches sorted lane times, loads rows only for visible lanes and switches above 64 visible clips per lane to one reusable scene-graph mesh. Geometry is bounded by viewport columns. The lane budget places 20,000 clips into 800 columns and checks geometry coordinate count, zero detailed rows in the overview, zero resets for local edits, one changed row for a trim and no repeated row materialization for an unchanged span. The end-to-end budget counts actual clip items in the QML visual tree and compares them with the visible model rows in both detail and overview modes.
- The clip identity index and inverse edit records remove whole-project validation and serialization from simple edits. At 20,000 clips / 64 tracks, model-only trim went from 120,742 C++ heap calls to 2, ripple trim from 140,759 to 2, append from 140,767 to 3 and undo from 157 to 2. Building the index increased parse work from 7.07 ms / 141,462 calls to 8.24 ms / 222,083 calls. The complete project still has to be read and saved.
- The editor stops repainting and autosaving once settled. Playback looks up clips by time, reuses compositor geometry and title bindings, and samples keyframes in Rust without a heap allocation. Metadata probing and media art run off the UI thread with concurrency limits. Filmstrips and waveforms load on demand through a 16 MiB decoded sheet LRU, an 8 MiB peak cache and a 512 MiB disk cache. Live scene textures and decoder surfaces are additional memory.
- Program uses the current decoder and pre-cues a cut up to three seconds ahead. A seek into a gap releases the parked decoders. The cold test observed one active and zero in the gap at every size. Native GPU tests check IOSurface identity through GL composition and output.
- The single-source growth run delivered 6,298 seeks over a 30-second warmup and ten measured minutes. Warm RSS was 213.0 MiB, the highest subsequent minute sample was 205.2 MiB, and final RSS was 191.9 MiB. The soak requires both actual draws and completed scrubs, and fails on a sampled increase of 32 MiB or more.

A second 10-minute run with `--sources 8` switched among eight paths to the same encoded media. It performed 6,294 scrubs including warmup, recorded 3,005 distinct native draws in the measured interval, and sampled 214.8 MiB warm, 185.3 MiB maximum after warmup, and 184.8 MiB at the end. An earlier attempt stopped reporting after about eight minutes and timed out. It showed no sustained RSS increase before the timeout. The instrumented repeat completed and the earlier stall remains unexplained.

## Remaining limits

Time lookup is logarithmic within a lane and clip-id lookup is amortized constant. Middle inserts move a vector suffix, ripple retimes the affected suffix, and linked, sync-locked and compound edits can still validate or snapshot the whole project. Those operations have no general logarithmic bound. The allocation counts cover C++ model calls and keyed interpolation. Qt, codec internals, fallback decoding and export have no blanket per-frame allocation or zero-copy guarantee. RSS samples cover one process and can miss between-sample peaks during a soak. The default fixtures reuse one short local H.264 asset. Different codecs, source counts and visible effect stacks can change these numbers.

## Reproduction

From the source worktree with a telemetry-enabled Release build beside it:

```sh
b=../editor-perf-build
# Set X/Y for the bottom-right of the actual screen; these fit a 1512 × 982 desktop.
export WAM_TEST_GEOMETRY=480x270+1499+955 WAM_TEST_ALL_WINDOW_GEOMETRY=1
export WAM_TEST_BACKGROUND=1 WAM_TEST_MUTED=1 QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM=1
"$b/wam_editor_model_bench"
python3 benchmarks/editor_perf.py --app "$b/WAM.app/Contents/MacOS/WAM" --output "$b/editor-bench"
python3 benchmarks/editor_perf.py --app "$b/WAM.app/Contents/MacOS/WAM" --output "$b/editor-soak" --size 20000 64 --soak 600 --budget
ctest --test-dir "$b" -R 'editor_(model|lane|art_cache|viewport)_budget' --output-on-failure
```

Both harnesses default to all nine clip/track combinations. The headless executable prints elapsed milliseconds and C++ heap calls per operation. The macOS harness saves the fixture, app log, saved project and JSON result for each size. Repeat `--size CLIPS TRACKS` to choose additional combinations. The growth run scrubs different clips at 10 Hz for 30 seconds of warmup plus the requested interval, samples RSS every minute and checks a 32 MiB growth allowance.
