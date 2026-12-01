# Timeline editor performance

Release build on Apple silicon, background and muted. Each row uses a fresh process, one generated six-second 320×180 H.264 file and four-second clips every five seconds on the indicated video tracks. Measurements include the main window and editor in the same process. RSS is in MiB and excludes helper processes. Peak is the process high-water mark at the last sampled operation. CPU uses process user + system time over two settled seconds, with 100% equal to one core. A single run on a shared workstation measures the workload, not a universal latency guarantee.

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
| 1,000 / 16 | Before | 53.62 | 84.69 / 438.14 | 7.99 / 41.77 | 8.31 / 46.83 | 243 | 0.37 / 18.22 | 52.77% | 444.62 / 700.88 |
| 1,000 / 16 | After | 28.64 | 44.84 / 193.95 | 10.27 / 18.20 | 8.32 / 15.05 | 270 | 0.34 / 10.16 | 0.12% | 267.45 / 287.56 |
| 20,000 / 64 | Before | 203.20 | 289.56 / 508.35 | 10.42 / 132.34 | 10.40 / 121.09 | 30 | 0.85 / 27.15 | 33.35% | 694.89 / 5527.58 |
| 20,000 / 64 | After | 43.73 | 58.40 / 188.62 | 8.37 / 18.71 | 8.33 / 14.68 | 281 | 0.44 / 6.50 | 0.21% | 192.30 / 206.02 |

| Clips / tracks | Build | Insert at end ms | Ripple trim ms | Trim ms | Undo ms | Save ms |
|---|---|---:|---:|---:|---:|---:|
| 10 / 4 | Before | 12.43 | 1.41 | 2.12 | 1.76 | 1.25 |
| 10 / 4 | After | 2.31 | 1.18 | 2.16 | 1.07 | 1.24 |
| 1,000 / 16 | Before | 185.55 | 6.27 | 5.19 | 4.22 | 1.54 |
| 1,000 / 16 | After | 5.36 | 1.12 | 2.29 | 1.40 | 1.33 |
| 20,000 / 64 | Before | 3787.99 | 73.08 | 58.52 | 82.84 | 4.71 |
| 20,000 / 64 | After | 3.11 | 1.47 | 2.87 | 2.19 | 4.99 |

At 20,000 clips the optimized refresh-driven run averaged 119.0 Hz. Its 14.68 ms p99 exceeded the 8.33 ms refresh interval. The control produced only 30 swaps over the scrolling pass. The extra refresh-driven pass also raised the control process high-water mark beyond the earlier input-paced baseline. The 1,000-clip fixture keeps more detailed delegates visible than the dense 20,000-clip overview, which explains why RSS need not increase with project size. Idle editor swaps were zero at all three sizes.

## Where the work went

- The view searches sorted lane times, loads rows only for visible lanes and switches above 64 visible clips per lane to one reusable scene-graph mesh. Geometry is bounded by viewport columns. The lane budget places 20,000 clips into 800 columns and checks vertex count, zero detailed rows in the overview, zero resets for local edits, one changed row for a trim and no repeated row materialization for an unchanged span.
- The clip identity index and inverse edit records remove whole-project validation and serialization from simple edits. At 20,000 clips / 64 tracks, model-only trim went from 120,742 C++ heap calls to 2, ripple trim from 140,759 to 2, append from 140,767 to 3 and undo from 157 to 2. Building the index increased parse work from 7.07 ms / 141,462 calls to 8.24 ms / 222,083 calls. The complete project still has to be read and saved.
- The editor stops repainting and autosaving once settled. Playback looks up clips by time, reuses compositor geometry and title bindings, and samples keyframes in Rust without a heap allocation. Metadata probing and media art run off the UI thread with concurrency limits. Filmstrips and waveforms load on demand through a 16 MiB decoded sheet LRU, an 8 MiB peak cache and a 512 MiB disk cache. Live scene textures and decoder surfaces are additional memory.
- Program uses the current decoder and pre-cues a cut up to three seconds ahead. A seek into a gap releases the parked decoders. The cold test observed one active and zero in the gap at every size. Native GPU tests check IOSurface identity through GL composition and output.
- The single-source growth run delivered 6,298 seeks over a 30-second warmup and ten measured minutes. Warm RSS was 213.0 MiB, the highest subsequent minute sample was 205.2 MiB, and final RSS was 191.9 MiB. The soak requires both actual draws and completed scrubs, and fails on a sampled increase of 32 MiB or more.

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

The headless executable exercises all nine clip/track combinations and prints elapsed milliseconds and C++ heap calls per operation. The macOS harness saves the fixture, app log, saved project and JSON result for each size. Repeat `--size CLIPS TRACKS` to choose additional combinations. The growth run scrubs different clips at 10 Hz for 30 seconds of warmup plus the requested interval, samples RSS every minute and checks a 32 MiB growth allowance.
