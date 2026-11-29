# Threading contract and open concurrency leads

Status: written at the end of an interrupted second invariants audit
(branch `test/invariants-2`). Almost all of it comes from reading the code
(file:line as of commit e5294bec). Nothing here is enforced by new asserts
yet. The "Open leads" section lists what was found and not fixed.

## Threads

- **Main thread** (AppKit and the Qt GUI thread are the same thread). It runs
  `NativePlaybackOwner` (`src/platform/macos/native_playback_owner.mm` and the
  Qt subclass `src/qt/native_playback_owner.mm`), `PlaybackRouter`,
  `MpvEngine`, `PlayerController`, every QTimer, the observation drain
  (`native_playback_owner.mm:661`), the phase watchdog (`:101`) and the
  retirement completion (`native_retirement.mm:67`).
- **Session worker.** One `std::thread` per `NativeMediaSession`
  (`native_media_session.mm:3644`, loop `work()` `:3120`, one autorelease pool
  per pass). It sleeps on `NativeMediaSessionWake`, a capacity-one atomic edge
  plus a semaphore (`:413-461`).
- **Dispatcher audio-configure thread.** A short-lived `std::thread` for
  dual-track opens (`native_media_dispatcher.cpp:649`), joined at `:680`.
- **Retirement queue.** A GCD global queue (`native_retirement.mm:57`). It
  destroys the whole session graph, including `NativeAudioSession::close()`
  and the AudioUnit dispose.
- **CoreAudio HAL IO thread.** Runs `NativeAudioOutput::renderCallback`
  (`native_audio_output.mm:1718`).
- **HAL notification thread.** Runs `devicePropertyChanged` (`:1811`).
- **VideoToolbox callback threads.** Decompression is asynchronous
  (`video_toolbox_decoder.mm:46-49`). The callback can also run inline inside
  `DecodeFrame`, `Wait` or `Finish`.
- **mpv threads.** Wakeup and render-update callbacks hop to the GUI thread
  with a queued `invokeMethod`. The Qt render thread runs
  `MpvRenderNode::render`.
- **Jobs and captions.** The `BackgroundJob` worker (`jobs.cpp:872`) and its
  detached reaper (`:157`), the `CaptionService` and Whisper workers
  (`caption_service.cpp:799`, `:511`), `std::async` threads for Apple speech,
  and a detached caption-teardown thread (`player_controller.cpp:213-215`).
- **avcodec decode worker.** A `std::thread` per `DecodeWorker`
  (`src/media/avcodec/decode_worker.cpp:85`). It is not a separate process:
  there is no IPC framing, no fds and no child reaping, and a libavcodec
  crash takes the app down.
- None of these files use CVDisplayLink, CADisplayLink, NSThread, NSTimer or
  `dispatch_sync`.

## Per class

| Class | Who calls it | What protects state | Lock order |
|---|---|---|---|
| `NativeMediaSession` | Public methods from main. `metrics()` from any thread (relaxed atomics). | `Impl::mutex` guards command and observation slots, `public*` facts, `generationHighWater`, the `liveIssueActive` permit and `endingStamp`. Commit phase and `activeGeneration` belong to the worker, except during command acceptance under the mutex (`:1177-1287`). | The mutex is a leaf. Exception: `shutdown()` (`:684-692`) and `stop()` (`:4124`) call the dispatcher's `requestCancel`, which only does atomic stores, while holding it. `queueObservations` drops the mutex before it signals. |
| `NativeMediaDispatcher` | Session worker only. Exception: `requestCancel` and `requestRetirementCancellation`, called from main under the session mutex (release/acquire atomics). | No mutex. The configure thread's results are published by the join. | none |
| `NativeAudioSession` | Documented as "owner thread" (`hpp:121-125`). In fact it is called from the worker, from the dispatcher configure thread (ordered by the join), from the retirement GCD queue (destructor and `close`), and from another window's worker (`drainQuarantine`, `:1469-1476`). | `gSessionMutex` (`:128`) guards only the envelope registry and the quarantine. | leaf |
| `NativeAudioOutput` | Owner methods from the worker. The render callback runs on HAL IO. The device listener runs on the HAL notification thread. | Lock-free gates: `CallbackBridge::gate` packs Detached, Paused and an entry count (`:23-49`). `admission_gate_`, `render_gate_`. | none |
| `NativeAudioRenderCore` | `render()` on HAL IO. Control methods on the worker (atomics only). `activate`, `settlePausedAfterStop` and `clearTerminal` only while quiescent. | `callback_gate_` | none |
| `NativePcmRing` | Single producer (the converter pump on the worker) and single consumer (the render callback). | release/acquire cursors | none |
| `NativeMediaClock` | Single writer through the `writer_gate_` CAS. That is the render callback while running, and the worker after the output stop. Readers are the worker and the callback. | four pinned slots | none |
| `VideoToolboxDecoder` | Every public method takes `operationMutex`, except `takeLastError`. The VT callback takes `state.mutex` and `deliveryMutex`, never `operationMutex`. | as named | `operationMutex` before `deliveryMutex` before `state.mutex` before the preview sink's `mutex_`. Consistent at every nested site. |
| `NativeVideoConsumer`, `NativePreviewFrameLane` | Worker only. The VT callback never touches their sinks. | `gQuarantineMutex` guards only registry bookkeeping. | leaf |
| `NativePlaybackOwner`, `PlaybackRouter` | Main only. `assert([NSThread isMainThread])` or `Q_ASSERT`, both compiled out in release builds. | none | none |
| jobs / caption | | | `worker_mutex_` before `label_mutex_`. `worker_mutex_` before `status_mutex_`. Swift `Session.lock` before `mutex_` before `status_mutex_`. |
| `PlayerCore` (mpv) | | `render_mutex_` is held across `mpv_render_context_*`. | `render_mutex_` before `owner_mutex_`. |

There is no `std::mutex` wrapper class and no clang thread-safety
annotation (`GUARDED_BY` and similar) in `src`, so the enforcement step
below adds none.

## Settled questions (from docs/invariants.md)

- **R7, `flush` with no render callback in flight: holds (PROVED-BY-ARGUMENT).**
  - Only two production calls to `ring.flush` exist, both on the worker:
    `native_audio_session.mm:1336` (retire) and `:2128` (seek).
  - Each is reached only after `stop()`, `close()` or `quiesceForSeek()`
    returns Done.
  - Done requires `renderBridgeDrained(gate.fetch_or(kBridgePaused))`
    (`native_audio_output.mm:1352`, `:821-829`). The callback enters with a
    CAS on the same atomic and returns before `render_core_` if it saw Paused
    (`:257-272`, `:1890-1894`). Two read-modify-writes on one atomic form a
    total order, so either stop sees the entry and retries, or the callback
    sees Paused.
  - This does not depend on `AudioOutputUnitStop` being synchronous.
  - `resetUnreadPcmByteHighWater` has no production caller.
- **M20 holds, given R7.**
- **M14, a re-seek racing `publishCommitReady`: real race (by reading; not reproduced).**
  1. Commit #1 (G1 to G2) is AwaitingProofs.
  2. Main drains observations (`native_playback_owner.mm:265`) and finds none.
  3. The worker publishes CommitReady (`publicActiveGeneration = G2`).
  4. Main's `router_.commitSeek` stamps `sourceGeneration = G1`
     (`playback_router.cpp:478`).
  5. The session refuses it at `native_media_session.mm:3942-3943` and answers
     Invalid.
  6. `rejectNativeCommand` reports `onNativeFailed(Protocol)`, and the router
     stops native and falls back to mpv.
  - The window is main-thread preemption between `:265` and `:600`.
  - `commitSeek` already resets an undrained `commitReadySlot` (`:3979`), so
    superseding was intended; the generation check runs first and blocks it.
  - Suggested fix: also admit a command whose source is the undrained ready
    commit's source generation. The worker never reads
    `command.sourceGeneration`.
- **M13: no functional harm.** `native_media_session.mm:1249` steps
  AwaitingProofs straight to PausingSource, which the step table does not
  admit. The superseding commit resets every proof and its baseline. Only the
  documented "only through the table" claim (`hpp:72-78`, `mm:40-46`) is
  false.
- **M18: real but small.** `NativeMediaClock::pause()` reads `now`
  (`clock.cpp:845`) before it publishes (`:853`). A worker reader that sampled
  in between can return a position later than the paused one. The step back
  is bounded by how long the HAL IO thread is preempted, times the rate.

## Sanitizer runs

- **Build.** ThreadSanitizer and ASan+UBSan builds configure with the flags
  added to `CMAKE_{C,CXX,OBJC,OBJCXX}_FLAGS` and the linker flags.
  `scripts/package_wamkit.py` refused the sanitizer runtime; commit e5294bec
  fixes that.
- **TSan suite: incomplete.** The run was stopped at the wrap-up request after
  48 of 214 tests had run. All 48 passed with no ThreadSanitizer report. They
  included `native_media_dispatcher`, `native_pcm_ring`, `native_media_clock`,
  `native_retirement`, `caption_service` and `caption_flow`.
  `native_media_session`, `native_audio_output`, `native_audio_render_core`,
  `video_toolbox_decoder`, wamkit and the `ui_*` tests did not run.
- **ASan suite: never run.** The build finished.

## The `ui_rapid` / AVAssetReader `startReading` crash: status UNRESOLVED

- **Report from another agent, not reproduced here.** A seek crashes inside
  `-[AVAssetReader startReading]`, called from
  `AVFoundationMediaSource::seek` and then `ProductionGeneration::start`
  (`src/platform/macos/avfoundation_media_source.mm`), with invalid or freed
  CoreFoundation objects.
  - About 1 in 6 runs on main of a "fallback seek, then native load" loop,
    more often with lossless H.264.
  - A crashed run leaves an orphaned VideoToolbox service, which is what
    `macos_video_service_lifetime` then reports.
  - `ui_rapid` has crashed under load and passes when run alone.
- **Smallest repro.** `.claude/worktrees/perf-launch-harness/repro.py`
  (13 lines; a copy that prints each run's exit code is in
  `.claude/worktrees/invariants-2-crash/repro.py`).
  - The script launches WAM on a fallback (mpv) file, skips +8 s and −6 s,
    then alternates `load:0:<native.mp4>` and `load:0:<fallback.wmv>` three
    times.
  - Media used: `ffmpeg -f lavfi -i testsrc2=size=640x360:rate=30:duration=20
    -f lavfi -i sine=sample_rate=48000:duration=20 -c:v libx264 -qp 0
    -preset ultrafast -c:a aac native.mp4`. The fallback file is wmv2 + wmav2.
  - In this session, one run started under heavy load (load average above
    130) and was stopped before any run finished, so nothing was observed. Run
    0's log ends cleanly with "retired owned VideoToolbox service".
- **Not done.** No crash stack was captured. ASan, TSan, NSZombie and
  MallocScribble were not tried. No suspect was confirmed or ruled out.
- **Leads, by reading only:**
  - `ProductionGeneration::start` builds a new `AVAssetReader` on the
    generation's asset context (`avfoundation_media_source.mm:2489-2548`).
    The context's `__bridge` handles are borrowed
    (`avfoundation_asset_context.mm:41-43`). They are safe only while a
    `shared_ptr` to the context is held across `startReading`. Check that the
    previous generation's retirement on the GCD queue (`native_retirement.mm`)
    cannot drop the last reference to a context the new generation borrowed.
  - `RoutedMediaSource::open` does not reset `active_` at entry
    (`routed_media_source.mm:27-69`). A failed re-open without `close()`
    leaves the old backend armed. That fits "fallback, then native load".
- **Next step.** Build ASan, set `NSZombieEnabled=YES MallocScribble=1`, run
  the repro with `WAM` launched directly under
  `lldb -b -o run -o bt all`, and collect only DiagnosticReports for this
  build dir's binary path.

## Open leads from the second audit (by reading, not fixed)

Each was found by a read-only audit pass. Items marked (repro) were also
shown by a scratch program outside the suite. None has a committed test yet.

**Concurrency**
- **avcodec `DecodeWorker` lost wakeup.** The worker checks `stopping`
  (`decode_worker.cpp:149`) before it loads `signal` (`:150`). A `close()`
  between the two leaves the worker waiting forever at `:235`, and `close()`
  then blocks in `join` (`:332`). Fix: load `observed` before the exit test.
- **avcodec end of stream can drop the final packet.** `eos` is read at `:229`
  after `write` was read at `:188`. Fix: also require `read == write` (with an
  acquire load) before sending the null packet.
- **A queued avcodec audio backend always fails.**
  `software_avcodec_audio_backend.cpp:98-100` takes `conversionStorage()`
  before the worker has allocated it (`decode_worker.cpp:82`). That read is
  also a data race. Reached by the 17th concurrent worker. Fix: take the slab
  lazily in `receive`.
- **`~NativeLayerVideoOutput` writes the wake seam while a signal may still
  read it.** `native_layer_video_output.mm:393-396`. Fix:
  `tracked.detachWake()`.
- **The tracked video arbiter can freeze main video.** If a preview lane is
  torn down with an untaken event, the main lane gets Backpressure forever
  (`native_tracked_video_arbiter.mm:139`, `:194`).
- **`NativeRetirement::retire()` twice.** Guarded only by `assert`
  (`native_retirement.mm:52`); API misuse only.

**Single-threaded**
- **Seek reader range drops AAC tail access units.** When audio has a
  positive leading empty edit (an ordinary `-itsoffset` file), `audioEnd` is
  on the media timeline but is compared with the movie-time `readerEnd`
  (`avfoundation_media_source.mm:2517-2523`). Two tail AUs are lost; measured
  with AVAssetReader on a synthetic file.
- **The preview lane publishes media-timeline stamps.** It should restate
  them to the movie timeline as the main lane does
  (`avfoundation_preview_source.mm:341-345`). Latent today.
- **VP8 decodes a delta frame as a key frame after a flush.** It trusts the
  container's sync flag (`software_vp8_decoder.mm:290-296`).
- **WMA exponent bands do not cover the block at 953 sample rates up to
  50 kHz.** `decode_exp_vlc` then reads the next row
  (`third_party/wam-wmcodecs/src/wma_decoder.cpp:329-339`, `:478`).
- **Float-to-int overflow at `wma_decoder.cpp:289`.** API misuse.
- **A forked job child can run the app's SIGTERM handler before `exec`** and
  quit the whole app (`jobs.cpp:418-422`, `caption_service.cpp:406-421`).
  (repro: 191 of 200 trials)
- **Two instances saving at once delete `state.tsv`.** Both use a fixed
  `.tmp` name, and the remove-then-rename fallback runs on failure
  (`state_store.cpp:340`, `:366-371`). (repro)
- **A state file truncated mid-number loads as valid** with the cut value
  (`state_store.cpp:272-296`). (repro)
- **Any URL scheme reaches mpv `loadfile`**, for example `fdclose://N` or
  `edl://` (`player_controller.cpp:284`, `mpv_engine.cpp:104`).
- **A device or FIFO chosen as a subtitle bypasses the 16 MiB cap**
  (`subtitle_sources.cpp:445-450`). (repro with `/dev/zero`)
- **`WAMPlayer` deallocated off the main thread** leaves an unretained
  callback context behind, a use-after-free (`wamkit.mm:402-404`).
- **Seek flush stops charging a surface the layer still displays**
  (`native_layer_video_output.mm:717`). Accounting only.

Proved by argument in this pass, among others:
- VT format and session CF lifetimes, decode-credit and `activeCallbacks`
  balance, surface-budget refunds (no underflow), and the graph envelope.
- ADPCM IMA and MS bounds, WMA payload and output bounds, and WMV3 bit
  reader, coefficient and motion-compensation bounds.
- Edit-list shape admission, export and caption argv safety, and mpv
  callback lifetimes.
