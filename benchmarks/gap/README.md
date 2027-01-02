# What WAM costs against the least it could cost

Everything here is measured by the kernel's ledgers (`proc_pid_rusage`: instructions, CPU time,
footprint, wake-ups, energy) and by one probe inserted into WAM and the references alike
(`probe.m`: reads, allocations, decode calls, the first picture handed to the layer).

`<build>` is a Release build with `WAM_NATIVE_BENCHMARK_TELEMETRY=ON`.

```sh
benchmarks/gap/build_refs.sh <build>      # probe, references, generator of the TS clip
benchmarks/gap/fixtures.sh <build>        # clips, about 230 MB and one 6 GB sparse file
benchmarks/gap/core.py <build>            # containers, subtitles, history, folders: no window (the wam_core in <build>/gap/Core)
benchmarks/gap/gap.py <build> all         # launch, open, steady play, seeks, scrubbing, subtitles
benchmarks/gap/gap.py <build> report      # min and median of every row so far
benchmarks/gap/memory.py <build>          # footprint by category
benchmarks/gap/wakers.py <build> idle     # which threads wake up (idle, paused, playing)
benchmarks/gap/profile_app.py             # `sample` while a window script runs
benchmarks/gap/exports.sh <build>         # exports against FFmpeg with hardware decode
benchmarks/gap/bundle.py <WAM.app> <dir>  # the bundle by part and how small it gets
benchmarks/gap/make_film.py f.mkv 2       # a 2 GB film's Matroska layout (ref_io mkv-sub|mkv-cues)
```

## Did a redesign pay?

```sh
benchmarks/gap/check.py --list                                  # rows and groups
benchmarks/gap/check.py <build>/WAM.app                         # every row, about 8 minutes
benchmarks/gap/check.py <build>/WAM.app paused seek seek-long   # only these
benchmarks/gap/check.py <release>/WAM.app bundle
benchmarks/gap/check.py <build>/WAM.app --keep-core <folder>    # its wam_core, to compare with after the build is gone
```

For a fair comparison of times, or of changes under 1.2x, let the old app run in turns with the new one:

```sh
benchmarks/gap/check.py <build>/WAM.app --against <old>/WAM.app --against-core <old wam_core>
```

Prints before (`baseline.json`: 12cc7174, for the bundle v0.4.50), after and floor, a verdict for
each row, and exits 1 when a count got worse or the job was not done in full. The job is part of
every row: all captions found, every seek landed, the export as long and as good as the source. The
references and clips come from `gap-build/gap` beside the worktrees (`--kit` for another place).

**A row names the call path of the app it stands for.** Rows that run a window are the app. A row that calls
WAM's core says in `CALLS` (check.py) which line of the app makes the same call; `--list` prints it, and a
branch where that line is gone skips the row until someone has looked. Before adding a row, read the app's
code to see what it calls. The subtitle row did not: it timed `loadMatroskaSubtitleTrack` for January 2027,
when the app already read captions through `SubtitleTrackReader`, and a wrong number got into the release notes.
Every run is kept with its load and the display's state: use `--json`, and quote nothing that has no row.

Instructions, reads and allocations repeat within a few percent on a busy Mac; wall time does not:
compare best-of values from a quiet one. Four traps: a telemetry build runs a display link of its own (native_late_display_trace.hpp), 120
wake-ups a second that no shipping build has, so the probe refuses to start it; an app launched from its build
folder costs 6 % more instructions than a copy of it, so `check.py` runs copies; `first_frame_drawn` is the second picture when
the session starts playing, so `gap.py` uses the first picture handed to the layer; and `ifstream`
reads do not pass through the probe.
