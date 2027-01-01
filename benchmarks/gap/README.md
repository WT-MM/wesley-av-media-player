# What WAM costs against the least it could cost

Everything here is measured by the kernel's ledgers (`proc_pid_rusage`: instructions, CPU time,
footprint, wake-ups, energy) and by one probe inserted into WAM and the references alike
(`probe.m`: reads, allocations, decode calls, the first picture handed to the layer).

`<build>` is a Release build with `WAM_NATIVE_BENCHMARK_TELEMETRY=ON`.

```sh
benchmarks/gap/build_refs.sh <build>      # probe, references, wam_core
benchmarks/gap/fixtures.sh <build>        # clips, about 220 MB and one 6 GB sparse file
benchmarks/gap/core.py <build>            # containers, subtitles, history, folders: no window
benchmarks/gap/gap.py <build> all         # launch, open, steady play, seeks, scrubbing, subtitles
benchmarks/gap/gap.py <build> report      # min and median of every row so far
benchmarks/gap/memory.py <build>          # footprint by category
benchmarks/gap/wakers.py <build> idle     # which threads wake up (idle, paused, playing)
benchmarks/gap/profile_app.py             # `sample` while a window script runs
benchmarks/gap/exports.sh <build>         # exports against FFmpeg with hardware decode
benchmarks/gap/bundle.py <WAM.app> <dir>  # the bundle by part and how small it gets
benchmarks/gap/make_film.py f.mkv 2       # a 2 GB film's Matroska layout (ref_io mkv-sub|mkv-cues)
```

Instructions, reads and allocations repeat within a few percent on a busy Mac; wall time does not:
compare best-of values from a quiet one. Two traps: `first_frame_drawn` is the second picture when
the session starts playing, so `gap.py` uses the first picture handed to the layer; and `ifstream`
reads do not pass through the probe.
