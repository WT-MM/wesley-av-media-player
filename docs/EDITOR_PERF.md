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

## Reproduction

From the source worktree with a telemetry-enabled Release build beside it:

```sh
b=../editor-perf-build
"$b/wam_editor_model_bench"
python3 benchmarks/editor_perf.py --app "$b/WAM.app/Contents/MacOS/WAM" --output "$b/editor-bench"
python3 benchmarks/editor_perf.py --app "$b/WAM.app/Contents/MacOS/WAM" --output "$b/editor-soak" --size 20000 64 --soak 600
```

The headless executable exercises all nine clip/track combinations and prints elapsed milliseconds and C++ heap calls per operation. The macOS harness saves the fixture, app log, saved project and JSON result for each size. Repeat `--size CLIPS TRACKS` to choose additional combinations. The growth run scrubs different clips at 10 Hz for 30 seconds of warmup plus the requested interval, samples RSS every minute and checks a 32 MiB growth allowance.
