# Implicit invariants

Things the code relies on without saying so, each with a verdict and the
kind of evidence the verdict rests on. Line numbers are as of the commit that
added this file.

## How to read a verdict

| Class | What it means here |
|---|---|
| **PROVED-EXHAUSTIVE** | A test enumerates a stated finite domain completely. It proves the claim on that domain and nothing beyond it. |
| **PROVED-BY-ARGUMENT** | A written argument from the code's types, ranges and guards, with the guarding lines cited. Not machine-checked unless it says `z3`. Where it says "audit", the argument was made by a read-only review pass and the cited guard lines were spot-checked, not re-derived. |
| **TESTED** | A deterministic seeded sweep found no violation. Evidence, not proof. |
| **COUNTEREXAMPLE** | A concrete input breaks the claim. A failing test is committed and registered `WILL_FAIL`, so the suite stays green and the entry turns red when the defect is fixed. |
| **FIXED** | Was a COUNTEREXAMPLE; the defect is fixed and the same test now runs as an ordinary passing test. |
| **UNKNOWN** | Not decided. "Suspected" means a reading of the code predicts a violation that was not reproduced; treat it as a lead, not a finding. |

Nothing in this file was proved with a proof assistant. The one
machine-checked proof is T9a (z3, bit-vector model written by hand from the
C++ source, so it proves the model and the model was transcribed, not
extracted).

Tests live in `tests/invariants_*_test.cpp`; run them with
`ctest -R invariants`. The sweeps only show memory and overflow safety in a
sanitizer build (`-fsanitize=address,undefined`), which is where they were
run.

## Summary

| Class | Count |
|---|---|
| PROVED-EXHAUSTIVE | 11 |
| PROVED-BY-ARGUMENT | 42 |
| TESTED | 14 |
| COUNTEREXAMPLE | 0 |
| FIXED | 15 |
| UNKNOWN | 25 |

## Counterexamples

Listed first because they are the actionable part. Each names its ctest
entry (`invariants_counterexample_<name>`).

### P1. Vorbis CodecPrivate is parsed from its own bytes only
- Relied on at `src/media/matroska_vorbis.cpp:177` (`bytes.subspan(cursor, lengths[header])`) and the magic checks at `:185-187`.
- Verdict: **FIXED** (was COUNTEREXAMPLE `vorbis-lacing-reads-past-span`; fixed by "Bound Vorbis lacing against the blob without wrapping": the lacing guard is now `part > bytes.size() - length`, which cannot wrap because `length <= bytes.size()` is kept by induction, and that bound is what makes the two later guards wrap-free).
- The three lacing guards subtract unsigned values that are only safe when a lacing byte is no larger than the blob: `:151` `length > bytes.size() - part`, `:159`, `:165`. For a blob of 33..254 bytes a lacing byte above the blob size wraps all three.
- Input: 100 bytes, `02 1E C8`, a 30-byte identification header at offset 3, `03 "vorbis"` at offset 33. The setup header is then looked up at offset 233. The test embeds the blob in a 512-byte array and shows the verdict flips from `UnexpectedMagic` to *admitted* depending on bytes outside the span. The sanitizer build reports `heap-buffer-overflow ... 133 bytes after 100-byte region` at `:104`.
- Reachability: hostile file only (an `A_VORBIS` track whose CodecPrivate is 33..254 bytes). The read is a few bytes at a fixed distance; it is an out-of-bounds read, not a write.

### P2. Every MP4 box walk terminates
- Relied on by `inspectMp4SubtitleTracks`, `inspectMp4SubtitleTracksInMemory`, `loadMp4SubtitleTrack` (all `noexcept`, no cancellation probe inside the walk).
- Verdict: **FIXED** (was COUNTEREXAMPLE `mp4-largesize-wrap-never-terminates`; fixed by "Check MP4 box sizes against the remaining extent": both box walks, `forEachBox` and the file-level `readMoov` walk, now test `size > end - offset`, which cannot wrap because the loop condition keeps `offset <= end`).
- `src/media/mp4_subtitles.cpp:56`: `if (size < header || offset + size > end) return;` adds two 64-bit values. A `largesize` of 2^64 - 16 at offset 16 wraps the sum to 0, passes, and `offset += size` rewinds to the first box.
- Input: 32 bytes — a 16-byte `free` box, then `00 00 00 01 "free" FF FF FF FF FF FF FF F0`. The call never returns (the test gives it 3 s under a watchdog thread).
- Reachability: hostile file only. Effect is a hung worker, with the file's subtitle inventory never arriving. `src/media/libavformat_cursor.cpp:256` does the same check without the wrap.

### P3. Cue lookup does not depend on the hint
- Relied on at `src/qt/subtitle_sources.cpp:495`; the header documents the hint as an accelerator ("any value is safe").
- Verdict: **FIXED** (was COUNTEREXAMPLE `cue-lookup-depends-on-hint`; fixed by "Make cue lookup independent of its hint and window": the intended answer is the latest-starting covering cue (the existing subtitle_text test 'the later-starting cue wins an overlap', and every caller renders exactly one cue); the hint is now returned only when the next cue has not started, which is exactly when the search would return it).
- `src/media/subtitle_text.cpp:627` returns a still-covering hint before the search that prefers the latest-starting cue. With `{1 s..6 s "long"}` and `{2 s..3 s "short"}`, `cueIndexAt(t = 2.5 s, hint = -1)` is 1 and `cueIndexAt(t = 2.5 s, hint = 0)` is 0.
- Reachability: ordinary files with overlapping cues (ASS signs over dialogue, two-speaker SRT). During straight playback the overlapping later line is not shown; after a seek it is.

### P4. Cue lookup finds a covering cue whenever one exists
- Same callers as P3.
- Verdict: **FIXED** (was COUNTEREXAMPLE `cue-lookup-misses-covering-cue`; fixed by "Make cue lookup independent of its hint and window": the eight-cue backward window is gone, so the walk finds a covering cue however many expired cues lie above it; known ceiling, commented in the code: a lookup that finds nothing scans every earlier cue, at most kMaximumCues (65 536) comparisons).
- The backward walk is capped at `kOverlapWindow = 8` (`subtitle_text.cpp:643`). One cue `[0 s, 100 s)` followed by eight one-second cues: at 50 s the lookup returns -1.
- Reachability: ordinary ASS files with a long sign under eight or more short lines, on the no-hint path (after a seek or track switch). The cap is deliberate; the consequence is not stated.

### P5. tx3g style spans index the returned text
- Relied on by consumers of `Tx3gSample::styles`, documented as "UTF-8 byte offsets into `text`".
- Verdict: **FIXED** (was COUNTEREXAMPLE `tx3g-spans-ignore-trimmed-prefix`; fixed by "Move tx3g style spans to where normalisation put their bytes": `normalizeCueText` can now report where each input byte landed, and `decodeTx3gSample` maps every span through that table, so a trimmed prefix, a BOM, a CRLF before the span or the byte cap all keep spans on the same characters; a span with nothing left is dropped).
- Spans are computed on the raw text and only dropped when they run past the end (`src/media/tx3g_text.cpp:196`); they are not shifted when normalisation trims a leading BOM, whitespace or CR. `" Hello"` with characters [1, 2) bold yields text `"Hello"` and a span selecting `"e"`.
- Reachability: ordinary files, only when a styled sample starts with whitespace, a BOM or CRLF. Wrong characters styled; no memory effect.

### P6. A tx3g sample keeps at most 64 style records
- Stated at `src/media/tx3g_text.hpp:76-78`.
- Verdict: **FIXED** (was COUNTEREXAMPLE `tx3g-style-cap-is-per-box`; fixed by "Apply the tx3g style-record cap per sample": `parseStylBody` now limits each box to the room left under kMaximumStyleRecords across the sample and sets `malformed` when it cuts, as the header states).
- The cap is applied per `styl` box (`tx3g_text.cpp:124`); a sample with two boxes of 64 records returns 128 spans and `malformed == false`.
- Reachability: hostile or unusual files; bounded by sample size.

### P7. Matroska text cue times are exact and nonnegative
- Relied on by every consumer of `SubtitleTrackLoad::cues`.
- Verdict: **FIXED** (was COUNTEREXAMPLE `matroska-subtitle-time-overflows`; fixed by "Compute Matroska subtitle block times in 128 bits": both the text and the bitmap visitor now form cluster + relative and tick x scale through one 128-bit helper, `blockNanoseconds`, which refuses a negative time or one past ~73 years (INT64_MAX / 4, so start + duration and the bitmap decoders' small offsets cannot overflow either); an unrepresentable BlockDuration or DefaultDuration counts as no duration).
- `src/media/matroska_subtitles.cpp:180` `tick * scale` and `:188` `duration * scale` are unchecked `int64` (the bitmap path repeats them at `:290`, `:299`). Cluster Timestamp 10^13 at the default 1 ms scale is 10^19 ns: signed overflow (the sanitizer build aborts there) and, without a sanitizer, a cue with a negative start.
- Reachability: hostile file only. The demuxer's own path does this in 128 bits; the subtitle loader does not share it.

### P8. A NAL ends where the next start code's zero run begins
- Relied on at `src/media/mpegts_packet.cpp:688-691`, then by the strict `finishRbsp()` checks in `video_codec_configuration.cpp`.
- Verdict: **FIXED** (was COUNTEREXAMPLE `annexb-keeps-trailing-zeros`; fixed by "End an Annex B NAL before its whole trailing zero run": `nextAnnexBNal` now trims every trailing zero, since a NAL's last byte is never 0x00; its callers (the access-unit scanner, the AVCC repack and the avcC/hvcC builders in mpegts_demuxer.cpp) all get the corrected size).
- Exactly one trailing zero is trimmed. `00 00 01 67 AA 00 00 00 00 01 68 BB` gives a first NAL of 3 bytes, not 2. A transport stream whose SPS or PPS is followed by `trailing_zero_8bits` is then refused at prepare.
- Reachability: legal Annex B that some broadcast encoders emit; not produced by x264 or ffmpeg. A wrong refusal, not a wrong acceptance.

### P9. Key-frame verdict and converted sample agree on the NALs present
- Verdict: **FIXED** (was COUNTEREXAMPLE `annexb-zero-length-nal-drops-slice`). An empty NAL stopped the AVCC repack but not the scanner, so `00 00 01 09 F0 | 00 00 01 | 00 00 01 65 88 80` was a key frame that converted to a sample holding only the AUD.
- Now `UnitReader` (`mpegts_units.cpp`) finds the NAL units once, and verdict and sample come from that one list. Pinned by `mpegts_units` ("an empty NAL unit is none, and what is behind it stays").

### P10. Every legal PES header is decoded
- Verdict: **FIXED** (was COUNTEREXAMPLE `pes-header-length-above-246-refused`; fixed by "Hold the PES header size in 16 bits": `PesHeader::headerBytes` is now `uint16_t` (largest legal total is 9 + 255 = 264) and the 255-byte refusal is gone; every reader already stores it in 32 bits. Not changed: the per-packet feed and sample-builder paths in mpegts_demuxer.cpp decode the header from one TS packet's payload, so any header longer than that payload (PES_header_data_length of about 176 or more, not only 247..255) is still Incomplete there; that is a separate, wider limit).
- Update: that wider limit is lifted by "Read MPEG-TS PES headers longer than one packet's payload" (`decodeOpeningPesHeader` in mpegts_demuxer.cpp reads PTS/DTS from the opening packet and skips the rest of the header in the packets that follow); `mpegts_demuxer_test` covers PES_header_data_length 196 and 255 through the demuxer.
- `mpegts_packet.cpp:574` refuses a total header above 255 bytes because it is stored in a `uint8`; `PES_header_data_length` 247..255 is legal.
- Reachability: unusual muxes with heavy stuffing. A wrong refusal.

### M7. A published Ended or Failed is never lost
- Relied on by the controller for EOF and for fallback after a failure.
- Verdict: **FIXED** (was COUNTEREXAMPLE `router-drops-ended-after-rate-change`; fixed by "Restamp an undrained Ended or Failed with the newer run command": fixed on the session side; the router keeps its exact-match rule. When a run-state command arrives after Ended or Failed is published but before the owner has taken it, `NativeMediaSession::setRunState` restamps the held fact (mailbox or pending-failure holder, plus its diagnostic) with the command's stamp, as its `ending` branch already does, and still answers Ignored. Safe because the owner drives the router, setRunState and takeObservations from the main thread and the session serializes both under its mutex, so a fact still held has not reached the router. Session tests `testUndrainedEndedTakesNewerRunStamp` and `testDispatcherFailureUsesLatestQueuedStamp` fail without it; the counterexample now pins the router half (restamped Ended accepted, stale one refused))
- The session stamps Ended with the run-state command it observed (serial S). `PlaybackRouter::setRate` (`src/media/playback_router.cpp:331`), `setPaused` and `setPreservePitch` mint serial S + 1 while `NativeActive`. The session answers that command `Ignored` once it has ended (`src/platform/macos/native_media_session.mm:3773`) and never publishes again; `onNativeEnded` (`playback_router.cpp:651`) then discards Ended{S} as stale.
- Reachability: an ordinary action (a speed or pitch change) landing between the worker publishing end-of-stream and the main thread draining it. The window is main-queue latency. Effect: the router stays `NativeActive`, EOF never reaches the controller; for Failed, it stays active over a dead session until the user seeks or stops.

### M8. An open the router reports Applied is eventually started
- Verdict: **FIXED** (was COUNTEREXAMPLE `router-swallows-open-after-failed-stop`; fixed by "Start an open queued behind a failed native Stop": when Failed{Stop} moves the router to NativeStopFailed, `NativePlaybackOwner::consumeLifecycle` now retires the session the way the stop watchdog does and calls `retireStoppingAfterSynchronousTeardown`, which now also releases NativeStopFailed (no deadline, since no Stopped proof can arrive) and routes the queued open. `abandonNativeAfterSynchronousRetirement` is unchanged and still discards the queue for surface teardown. The router half is tested; the owner half is by reading).
- In `NativeStopFailed`, `open` queues the request and returns Applied with no action (`playback_router.cpp:252`); the only exit, `abandonNativeAfterSynchronousRetirement`, clears the queue.
- Reachability: only after session retirement itself fails, which is pathological. After that, opening a file does nothing until the surface detaches.

### M9. A running clock snapshot is a valid position proof
- Relied on at `native_media_session.mm` (`publishRunningPositionForVideoLessGeneration`), which drops a proof that fails `valid(AudioClockProof)` (`src/media/native_playback_contract.hpp:586`).
- Verdict: **FIXED** (was COUNTEREXAMPLE `running-clock-rate-fails-its-own-proof`; fixed by "State the transport rate in running audio-clock proofs": `publishRunningPositionForVideoLessGeneration` now puts the snapshot's `requestedRate` (the declared transport rate, which is what a paused proof already carries) in the proof instead of the measured slope; the slope stays in `snapshot.rate` for the video consumer, which schedules against it. The test now builds the proof the way the session does; the session half is by reading and by macos_native_media_session staying green).
- A running snapshot's `rate` is the measured slope of a segment whose host span is whole ticks (`src/media/native_media_clock.cpp:354`); `valid` requires the rate inside [0.25, 4.0] with no tolerance. 2048 frames at 48 kHz and 4x over 10 666 666 ns reads as 4.00000025.
- Reachability: ordinary — an audio-only file at exactly the maximum or minimum speed. Effect: running position proofs are dropped intermittently, so the playhead updates thin out. Position is never wrong.

### S1b. Resume positions survive a save and load unchanged
- Relied on by `PersistentState::operator==` across restarts.
- Verdict: **FIXED** (was COUNTEREXAMPLE `state-position-precision`; fixed by "Write resume positions with round-trip precision": `StateStore::save` now writes positions with `max_digits10` (17) significant digits in the same general notation, so `load(save(x))` returns the same double; the line format and the reader are unchanged, so older builds read new files and new builds read old ones (an old six-digit value just stays six-digit)).
- `src/state_store.cpp:357` writes `seconds` with the stream's default six significant digits: 3723.456 comes back as 3723.46.
- Reachability: ordinary use. Error is at most 0.5 ms for positions below 1000 s, 5 ms below 10 000 s and 50 ms below 100 000 s. A second save and load is stable.

### S5b. The checkpoint gate reports a timer only when one was requested
- Verdict: **FIXED** (was COUNTEREXAMPLE `state-gate-exception-leaves-phantom-timer`; fixed by "Leave the checkpoint timer disarmed when a save throws": the catch path in `StateCheckpointGate::checkpoint` no longer sets `timer_armed_`, so after a throwing save the gate is dirty with no timer, the same state a failed `flushNow` leaves, and the next `request()` returns true and arms one).
- When the save throws, `checkpoint` sets `timer_armed_ = true` and rethrows (`src/state_store.hpp:105`); the caller never receives the `true` asking it to arm, and every later `request()` returns false.
- Reachability: the only caller (`src/qt/window_manager.cpp:373`) has no catch and `StateStore::save` can only throw on allocation failure, so practically out-of-memory only.

## Time and timeline arithmetic

### T1. `mediaTimeFromTicks` returns the unique reduced representative, or empty exactly when it does not fit
- Relied on by `addMediaTime`, `subtractMediaTime`, `avcodecExactTime` and every demuxer (`src/media/media_time.hpp:67`).
- Verdict: **PROVED-BY-ARGUMENT**. The magnitude is formed as `-(ticks + 1) + 1`, which is defined for the most negative 128-bit value; `timescale != 0` makes the gcd nonzero; the two range comparisons are the definition of fitting. Corroborated exhaustively on ticks [-96, 96] x timescale [1, 96] and by 200 000 seeded 128-bit operands (`invariants_time`).

### T2. `mediaTimeToTicks` floors toward negative infinity, `Exact` is defined exactly on the grid, and no intermediate overflows
- `media_time.hpp:116`.
- Verdict: **PROVED-BY-ARGUMENT**. `|value| <= 2^63` and each rate term `< 2^63` bound both products by 2^126; the denominator is positive, so `quotient - (remainder < 0)` is the floor. Corroborated exhaustively on value [-48, 48] x timescale [1, 12] x rate [1, 12]^2, by a round trip over ticks [-200, 200], and by 300 000 full-width operands under UBSan.

### T3. `addMediaTime` / `subtractMediaTime` are exact and cannot overflow
- `media_time.hpp:143`, `:157`.
- Verdict: **PROVED-BY-ARGUMENT**. Each cross product is below 2^63 x 2^31 = 2^94, so the sum is below 2^95; T1 does the rest. Corroborated exhaustively over a 133-element domain squared (commutativity, `a + b - b == a`, sign of the difference).

### T4. `compareMediaTime` is a total order consistent with subtraction
- `src/media/native_media_source.cpp:474`.
- Verdict: **PROVED-EXHAUSTIVE** on the 133-element domain {-9..9} x {1..7}: antisymmetry over all pairs, transitivity over all triples, agreement with the cross product. Beyond that domain it is cross-multiplication by positive denominators in 128 bits (products below 2^94).

### T5. `audioFrameAtOrAfter` is the mathematical ceiling for either sign and is idempotent; `exactAudioFrameIndex` is defined exactly on the grid
- `native_media_source.cpp:415`, `:435`.
- Verdict: **PROVED-BY-ARGUMENT**. C++ division truncates toward zero, which already is the ceiling for a negative quotient; the `remainder > 0` increment handles the positive case. Corroborated exhaustively on value [-60, 60] x timescale [1, 16] x rate [1, 16] and by 300 000 full-width operands at real and extreme rates.

### T6. binary64 and `MediaTime` round-trip: `exactNonnegativeMediaTime` is exact and canonical, `mediaTimeSeconds` is correctly rounded
- `native_media_source.cpp:292`, `:349`, `:66`.
- Verdict: **TESTED**. 400 000 doubles across exponents -40..70 round-trip bit for bit; 400 000 rationals are checked against an exact 128-bit oracle for nearest-even rounding. `correctlyRoundedPositiveRational` itself was not proved.

### T7a. Published positions are monotone in the frame and host-tick count
- `mediaTimeSecondsAtFrame` (`native_media_source.cpp:387`), `mediaTimeSecondsAtHostTicks` (`:368`).
- Verdict: **TESTED**. 60 000 frame sequences and 48 200 host-tick sequences covering all 241 admitted rates; the frame form is also checked equal to `mediaTimeSeconds(origin + frame / rate)`.

### T7b. The unchecked 128-bit products in `mediaTimeSecondsAtHostTicks` fit
- `native_media_source.cpp:374`, `:378`, `:380`.
- Verdict: **PROVED-BY-ARGUMENT**. `rate.valid()` bounds the reduced numerator by 256 and the denominator by 64, so `ticks x numerator x timescale < 2^64 x 2^9 x 2^31` and `frequency x denominator x timescale < 2^64 x 2^7 x 2^31`. The bound on the rate window is now a `static_assert` in `native_playback_contract.hpp`.

### T8a. Every double snaps to a valid, reduced rate ratio without an out-of-range cast
- `nativeRateRatio` (`src/media/native_playback_contract.hpp:252`).
- Verdict: **PROVED-BY-ARGUMENT**. NaN is replaced by 1.0 and the value clamped to [0.25, 4.0] before `static_cast<uint32_t>(scaled + 0.5)`, so the operand is in [16.5, 256.5]; the tick clamp and gcd give a valid reduced ratio.

### T8b. Snapping is the identity on the grid and rounds half away from zero
- Verdict: **PROVED-EXHAUSTIVE** over the 241 grid ticks 16..256, including each half-way point and its lower neighbour.

### T8c. Snapping is monotone
- Verdict: **TESTED** over a 500 001-point sweep of [0, 5].

### T9a. `matroskaFramesFromNanoseconds` never wraps `uint64`
- `src/media/audio_codec_timing.hpp:170`, guard at `:183` `if (magnitude > maximumNanoseconds)`.
- Verdict: **PROVED-BY-ARGUMENT (z3)**. `tests/invariants_proofs/matroska_frames_no_overflow.smt2` models the four intermediates in 128-bit vectors over all nanoseconds in [0, 2^63), rates in [1, 2^32) and ceilings in [0, 2^32); "some intermediate exceeds 2^64 - 1" is `unsat` (about 14 s). Registered as `invariants_proof_matroska_frames_no_overflow` where z3 is installed.

### T9b. It recovers the muxer's frame count for any rounding the muxer used
- Verdict: **PROVED-EXHAUSTIVE** over frames [0, 65 536] x 12 sample rates (8 kHz..192 kHz) x {floor, nearest, ceiling}.

### T10. The seek inactivity deadline saturates and fires after exactly 40 idle polls
- `SeekProgressDeadline::expired` (`src/media/native_seek_progress.hpp:34`).
- Verdict: **PROVED-BY-ARGUMENT**. `idleMilliseconds` only grows while below the deadline and the deadline is a multiple of the poll (now a `static_assert`), so it stops exactly there. Tested for 100 000 further polls.

### T11. An accepted `AacPacketTimeline` is strictly ordered, positive and gap-free, and both lookups invert it
- Relied on by `find` and `indexAtFrame` (`src/media/aac_packet_timeline.hpp:90`, `:95`), which binary-search, and by CoreMedia, which needs positive extents.
- Verdict: **PROVED-BY-ARGUMENT**. The backward walk at `:38` can shorten at most one packet: a stamp accepted after packet k is later than k's observed stamp, which lies within 256 frames of k's grid slot, which is a full 1024 frames after k-1's; and a packet that starts a segment has `observed == start`, so the walk stops immediately. Hence the fix-up loop's early `break` at `:47` never leaves a stale extent, and `return false` at `:39` for `i == 1` is unreachable. The bound 256 < 1024 is now a `static_assert` in `audio_codec_timing.hpp`. Corroborated by 20 000 seeded sequences with in-bound jitter, forward gaps, short access units and off-grid stamps.

### T12. A refused `append` leaves no half-built timeline in use
- Verdict: **PROVED-BY-ARGUMENT**. Both callers discard the timeline on refusal: `src/platform/macos/avfoundation_media_source.mm:2789-2792` returns `nullopt`, `libavformat_media_source.mm:763-765` returns `nullptr`. (By T11 the mutate-then-refuse path is unreachable anyway.)

### T13. `avcodecExactTime` keeps `AV_NOPTS_VALUE` unknown and is otherwise the exact rational
- `src/media/avcodec_time.hpp`.
- Verdict: **PROVED-BY-ARGUMENT** (one guarded multiply below 2^94 into T1); checked exhaustively on pts [-50, 50] x num, den [1, 12].

### T14. Audio priming never asks for a negative first frame and is monotone
- `audioPrimingCeilingFrame` (`audio_codec_timing.hpp:55`).
- Verdict: **PROVED-BY-ARGUMENT** (`max(frame - priming, 0)`); checked for every `MediaCodec` row.

### T15. `isSlowVideoSeek` is the exact comparison `target - start > 12 s`
- `native_seek_progress.hpp:7`.
- Verdict: **PROVED-EXHAUSTIVE** on the 133-element domain squared at offsets {0, 11, 12, 13} s. The products are below 2^94 and 2^66.

### T16. `extendLast` is called on a non-empty timeline whose extended end fits
- `aac_packet_timeline.hpp:77`.
- Verdict: **PROVED-BY-ARGUMENT**. Its one caller checks both first (`libavformat_media_source.mm:817-818`). Now a debug `assert`.

### T17. Sample rates cast from `double` are in range
- `static_cast<std::uint32_t>(audioTrack.audio->sampleRate)` at `libavformat_media_source.mm:735`, `:757`; `frames * wma->frameLength` in `int` at `:746`.
- Verdict: **UNKNOWN**. These rely on upstream admission bounding the rate to (0, 384 000] and the WMA frame count; the admission path was not traced.

### T18. A cursor created after a seek unwraps PTS on the same 33-bit epoch as the origin
- `src/media/mpegts_demuxer.cpp:805`, `:1685`; each cursor starts a fresh unwrapper at `:1636`.
- Verdict: **UNKNOWN** (suspected). Reading predicts that seeking past a mid-file PTS wrap yields times near -2^33 ticks. Not reproduced: it needs a transport stream of 1.5 MiB or more that wraps. Any capture can wrap (probability about duration / 26.5 h), so this is the most consequential open item in the timeline code.
- Update: fixed on main by #52 (cursors seed their unwrappers from the plan's landing, `seedWalkEpoch`), with a regression case in `tests/mpegts_demuxer_test.cpp`; the verdict above is left as it was found.

### T19. The first-to-last PCR span is below 2^32 ticks
- `mpegts_demuxer.cpp:2653-2655`.
- Verdict: **UNKNOWN** (suspected). Recordings of 13.25 h to 26.5 h would be refused with "could not derive a positive duration". Not reproduced.

### T20. Matroska Duration converts to `int64` in range
- `src/media/matroska_demuxer.cpp:753-755`.
- Verdict: **UNKNOWN** (suspected, high confidence). The guard `integralTicks <= static_cast<double>(INT64_MAX)` admits exactly 2^63, whose cast is undefined. Not reproduced through `prepareMatroska`; on arm64 the cast saturates and nothing visible follows.

### T21. Matroska cue ticks, video BlockDuration and seek targets fit signed 64 bits
- Cue ticks cast at `matroska_demuxer.cpp:3542-3544`; BlockDuration at `:3136-3138`; variable-block Vorbis sums at `:2006-2024`; MPEG-TS `targetTick` at `mpegts_demuxer.cpp:1537`.
- Verdict: **UNKNOWN** (suspected). A CueTime of 2^63 or a BlockDuration of all ones would give negative times; `planGeneration` with an enormous target overflows. Hostile or API-argument only; not reproduced.

## State store

### S1. `load(save(x)) == x` for in-range preferences, any admissible source string and six-digit positions; a second save writes the same bytes
- `src/state_store.cpp:316` (`save`), `:101` (`parseQuotedSource`).
- Verdict: **TESTED**. 400 seeded states, sources drawn from the bytes the line format itself uses (quotes, backslashes, spaces, tabs, `#`, high bytes) up to the 4096-byte limit, and up to 200 positions. Equality is on preferences, seconds and recency order; `used` stamps are renumbered by design. See S1b for the precision limit.

### S2. Every loaded preference is inside its documented range
- Clamps at `state_store.cpp:162` and the three following records.
- Verdict: **PROVED-EXHAUSTIVE** over each of the four integer fields on [-520, 520] (which covers every range on both sides) plus ten hostile spellings; the clamp is idempotent across a save and reload. Note the file itself is not clamped: `save` writes the in-memory value as is, and the next load clamps it.

### S3. A damaged file never yields positions and always yields in-range preferences that can be saved again
- `state_store.cpp:308` `if (!valid) loaded.positions.clear();`.
- Verdict: **TESTED** over 6000 seeded mutations of a valid file (byte flips, deletions, token and bulk insertions, truncation).

### S4. The resume cache holds at most 200 entries, evicts the least recently remembered one, and keeps `used` stamps unique
- `StateStore::remember` (`state_store.cpp:385`).
- Verdict: **TESTED** against a list model over 20 000 operations with 260 distinct sources.

### S5. The checkpoint gate never double-arms, and outside a save `dirty()` implies a timer is owed
- `StateCheckpointGate` (`src/state_store.hpp:86-145`), driven from `src/qt/window_manager.cpp:373`, `:390`, `:402`.
- Verdict: **PROVED-EXHAUSTIVE**. The gate's three booleans plus "the caller holds a timer" are explored to a fixed point: 3 reachable joint states, 19 transitions, over request, timer-fires and shutdown-flush with every save outcome and with a re-entrant mutation. The one exception is the state a failed `flushNow` leaves (dirty, no timer), from which the next `request()` re-arms. The throwing save is S5b.

### S6. Everything `save` can write fits the budgets `load` enforces
- `kMaxLineBytes`, `kMaxRecords`, `kMaxFileBytes` (`state_store.cpp:21-33`).
- Verdict: **PROVED-BY-ARGUMENT**, now compile-time: three `static_assert`s state that nine preference records plus 200 positions fit the record budget, that a fully escaped 4096-byte source fits a line, and that the whole file fits 2 MiB.

### S7. `flushNow` terminates
- `state_store.hpp:121`; the loop repeats while the save re-dirties the gate.
- Verdict: **PROVED-BY-ARGUMENT**. The only save passed to it, `WindowManager::saveIfDirty` (`window_manager.cpp:394-398`), calls `rememberTrackedPosition` and `StateStore::save`, neither of which calls `requestCheckpoint`.

### S8. One process writes the state file and a crash never leaves it empty
- Fixed `path + ".tmp"`, no `fsync`, and a remove-then-rename fallback at `state_store.cpp:365`.
- Verdict: **UNKNOWN**. Single-instance enforcement was not traced; an empty file loads as valid defaults.

## PCM ring

### R1. Occupancy is always 0..16 slabs
- `src/media/native_pcm_ring.cpp:68` `if (write - read >= kSlabCount)`.
- Verdict: **PROVED-BY-ARGUMENT**. The producer advances `writeCursor_` only after that check; the consumer advances `readCursor_` only while `read != write` (`:133`); `flush` sets read to write. Checked after every operation of R2.

### R2. Consumed audio is exactly the published audio in order, with an exact silent tail on underrun
- `takeFrames` (`native_pcm_ring.cpp:127`), `consume`.
- Verdict: **TESTED**. 24 seeds x 20 000 interleaved publish, consume, discard, flush and malformed calls against a deque model, comparing every sample.

### R3. `unreadPcmBytes` equals the bytes actually held and the high-water never drops below it
- Verdict: **TESTED** (same model, after every operation).

### R4. A consume request no larger than `readableFrames()` cannot underrun
- `native_pcm_ring.cpp:97`.
- Verdict: **TESTED** (same model; single-threaded, so it shows the count is right, not that it is a lower bound under a concurrent producer).

### R5. Generation zero is never live; `flush` requires a strictly greater generation
- Verdict: **PROVED-BY-ARGUMENT** (`native_pcm_ring.cpp:8-9`, `:51`, `:232`); the edge cases, including `UINT64_MAX` being terminal, are tested.

### R6. The SPSC handoff is data-race-free while only the producer and the consumer run
- Verdict: **PROVED-BY-ARGUMENT**. The producer writes the slab, its generation, frame count and byte charge, then stores `writeCursor_` with release (`native_pcm_ring.cpp:90`); the consumer loads it with acquire before touching the slot. The consumer's last write to a slot precedes its release store of `readCursor_`, which the producer acquires before reusing the slot. Slots are `cursor % 16` over 64-bit cursors (power of two, now a `static_assert`).

### R7. `flush` and `resetUnreadPcmByteHighWater` run only while both endpoints are stopped
- Stated in the header; relied on because `flush` rewrites consumer-owned fields.
- Verdict: **UNKNOWN**. It depends on `output->stop()` guaranteeing no render callback is in flight (`src/platform/macos/native_audio_session.mm`), which was not settled by reading.

## RBSP bit reader

### B1. `reader(escape(P))` yields exactly the bits of `P`
- `src/media/rbsp_bit_reader.hpp:138` (`loadByte`).
- Verdict: **PROVED-EXHAUSTIVE** over all 960 800 payloads of length 0..7 from the alphabet {00, 01, 02, 03, 04, 80, FF}, which covers every byte class the unescape rule distinguishes. The encoder used is written from H.264 7.4.1, not from the reader.

### B2. No read touches a byte outside the span
- Verdict: **PROVED-BY-ARGUMENT**. `loadByte` indexes only under `offset_ < bytes_.size()` (`:139`) and peeks one ahead only after `offset_ >= bytes_.size()` is ruled out (`:142`). The copied probe in `moreRbspData` shares the same span. Run under ASan in B1, B3 and F1.

### B3. Failure is sticky and every later read returns zero
- Verdict: **PROVED-EXHAUSTIVE** over all 137 257 strings of length 0..6 from the same alphabet, for every read form.

### B4. The delivered prefix re-escapes to a prefix of the input, and a stream stops early only at a forbidden `00 00 0x` pattern
- Verdict: **PROVED-EXHAUSTIVE** on the same 137 257 strings.

### B5. Exp-Golomb decoding inverts the standard's encoder over [0, 2^32 - 2] with no `int32` overflow
- `rbsp_bit_reader.hpp:66`, `:91`.
- Verdict: **PROVED-BY-ARGUMENT**. At most 31 leading zeros are admitted (`:69`), so the value is at most 2^32 - 2 and the signed magnitude at most 2^31 - 1. Checked on 0..69 999 and around every power of two up to 2^32.

### B6. `moreRbspData` consumes nothing, and `finishRbsp` succeeds only when it reports no more data
- Verdict: **PROVED-EXHAUSTIVE** over strings of length 0..4 at every bit offset.

## State machines and contracts

### M1. The router state predicates partition the twelve states
- `ownsNativeTransport` relies on enumerator order (`src/media/playback_router.hpp:140`); the fallback range it partitions against is restated in `tests/invariants_router_test.cpp` since the router stopped exporting `ownsFallbackTransport` (no production reader).
- Verdict: **PROVED-EXHAUSTIVE** (12 states).

### M2. Reservation predicates never admit a value that wraps or collides with the terminal stop value
- `native_playback_contract.hpp:150-178`.
- Verdict: **PROVED-BY-ARGUMENT** (each is one comparison against a constant); checked on the boundary set.

### M3. There is one strictly increasing command serial per attempt
- Verdict: **TESTED**. 4000 seeded router walks of 400 inputs each against an environment that answers truthfully, late or not at all; every emitted action's serial exceeds the previous one for its attempt.

### M4. Attempt and generation high-waters never move backwards and bound the live values
- Verdict: **TESTED** (same walks).

### M5. Every router state has an exit
- Verdict: **TESTED**. From wherever each of the 4000 walks stands, a cooperative environment (stop, answer each action truthfully, abandon a failed stop) reaches `Idle` within 16 steps; all 12 states are visited. This is a random walk, not a model check: the router's counters make its state space unbounded.

### M6. An exhausted lineage stops minting instead of wrapping
- Verdict: **TESTED** (one case at `UINT64_MAX`; the reserve helpers were read by the audit).

### M10. Enum switches in the router, dispatcher and contract are total
- Verdict: **PROVED-BY-ARGUMENT**. They are written without `default`, the targets compile with `-Wall` (which enables `-Wswitch`), and the build of `wam_native_core` is free of switch warnings.

### M11. `RenderLifecycle` has an exit from every phase and a stale ticket never validates
- `src/qt/render_lifecycle.hpp`.
- Verdict: **PROVED-BY-ARGUMENT**. Two bits map onto four defined phases; `beginCreation` leaves Empty, `completeCreation` or `invalidate` leaves Creating, `invalidate` leaves Ready, `retryFailure` or `invalidate` leaves Failed. Every return to Empty increments the generation, and both validators compare the whole stamp.

### M12. The commit step table is a single ring
- `nativeMediaSessionCommitStepAdmitted` (`src/platform/macos/native_media_session.hpp:78`).
- Verdict: **PROVED-BY-ARGUMENT** (eight cases, each with exactly one successor, in order).

### M13. Commit phases are entered only through that table
- Stated at `native_media_session.hpp:29`.
- Verdict: **UNKNOWN** (suspected). `native_media_session.mm:1207` assigns `PausingSource` directly when a commit supersedes one that is `AwaitingProofs`, a step the table refuses. Read, not reproduced; no functional harm was identified.

### M14. A CommitSeek the router admits is admitted by the session
- Verdict: **UNKNOWN** (suspected). A re-seek that races the worker's `publishCommitReady` would be answered `Invalid` and retire the native route. Needs a live session to reproduce.

### M15. Clock generations are strictly increasing and `UINT64_MAX` is reserved
- `native_media_clock.cpp:432` and the matching checks in `seek` and `stop`.
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### M16. The tick-to-media path has no unsigned underflow or zero division
- `native_media_clock.cpp:116` `if (sampledHostTicks <= anchorHostTicks) return anchorMediaSeconds;`.
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### M17. Dispatcher generations are monotone and every lifecycle completes, fails terminally or reports a wait
- `src/media/native_media_dispatcher.cpp`.
- Verdict: **PROVED-BY-ARGUMENT** (audit; the middle of `routePending` and the maintain paths were not read).

### M18. A sampled position never steps back across `pause()` or `run()` with a concurrent reader
- `native_media_clock.cpp:834-869`.
- Verdict: **UNKNOWN** (suspected; needs a writer preempted between reading the tick and publishing).

### M19. `NativeSilentTimebase::activate` is all-or-nothing
- `src/platform/macos/native_silent_timebase.cpp:34-37`.
- Verdict: **UNKNOWN** (suspected at API level; the session pauses first, so not reachable today).

### M20. Session clock snapshots and the audio render core's terminal fields are not read torn
- Verdict: **UNKNOWN**. Both reduce to which thread calls the video clock seam and to `output->stop()` quiescence (R7).

## Parsers

### F1. Any byte string is answered without reading outside the span, without integer overflow and in bounded time
- Targets: the MPEG-TS packet layer, Annex B walking and conversion, LATM, every `inspectVideoCodecConfiguration` codec and kind pair, the VP8, VP9 and MPEG-4 header inspectors, the AAC, AC-3, MPEG audio, Opus, WMA and ADPCM header parsers, EBML vints, the Vorbis and FLAC CodecPrivate parsers, caption SEI and CEA-608, the SRT, ASS and WebVTT parsers, tx3g, and the PGS and VobSub decoders.
- Verdict: **TESTED**. `invariants_fuzz`: 400 000 seeded rounds under ASan and UBSan with no report (6000 rounds in the ordinary suite). The inputs are random bytes biased toward each format's tokens, not mutations of valid files, so this is shallow: it does not reach the deep states of the container demuxers. Excluded because a counterexample would stop the run: P1's 33..254-byte Vorbis blobs, the MP4 box walker (P2) and the Matroska subtitle loader (P7).

### P11. Every EBML element lies inside its parent and the file
- `src/media/matroska_ebml.cpp:386`, `:438-440` (`checkedAdd` then `dataEnd > parentEnd || dataEnd > access.fileSize()`).
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### P12. Every EBML child loop makes progress and total work is bounded
- An element is at least two bytes; every header is charged against `maximumElements` (`matroska_ebml.cpp:1007-1009`); depth is capped at `:1004`.
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### P13. Lacing arithmetic cannot overflow or leave the block
- `matroska_ebml.cpp:820-821`, `:852-853`, and the final `cursor != blockEnd` check.
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### P14. Cue and cluster tables are sorted and non-empty before they are binary-searched
- `matroska_demuxer.cpp:4749-4750`, `:4675`; `mpegts_demuxer.cpp:2719-2721`.
- Verdict: **PROVED-BY-ARGUMENT** (audit). Holds in unsigned ticks; see T21 for the signed cast.

### P15. Transport-stream adaptation, pointer, section and PES lengths never leave the packet
- `mpegts_packet.cpp:123`, `:230`, `:281`, `:577`.
- Verdict: **PROVED-BY-ARGUMENT** (audit), with F1.

### P16. SPS geometry cannot underflow and parameter-set tables are indexed in range
- `src/media/video_codec_configuration.cpp:480` and the `...AtMost` readers.
- Verdict: **PROVED-BY-ARGUMENT** (audit), with F1.

### P17. Bitmap subtitle decoders never write outside width x height and never index outside a palette
- `src/media/subtitle_pgs.cpp:315`, `:330`, `:378-379`; `subtitle_vobsub.cpp:153`, `:312`.
- Verdict: **PROVED-BY-ARGUMENT** (audit), with F1, which also checks every finished cue is consistent, positive and sorted.

### P18. Text subtitle timestamps cannot overflow and the line loops progress
- `src/media/subtitle_text.cpp:121`.
- Verdict: **PROVED-BY-ARGUMENT** (audit), with F1.

### P19. Audio header table lookups, ADPCM blocks and CEA-608 tables are indexed in range
- Verdict: **PROVED-BY-ARGUMENT** (audit), with F1.

### P20. FLAC, AAC grid and libavformat tail-scan helpers are bounds- and overflow-checked
- `matroska_flac.cpp:77`, `libavformat_cursor.cpp:256`.
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### P21. A bitmap track is never held as pictures
- `BitmapTrack` (src/media/matroska_subtitles.hpp) keeps the place of each Block, at most 2^20 of them; `pgs::Decoder` keeps one epoch's run-length data, at most 64 objects and 16 MiB and the newest one; the player keeps the pictures of four Blocks.
- Verdict: **FIXED** (was UNKNOWN: a cap on decoded bytes that started again with every epoch). `subtitle_bitmap`, `matroska_subtitles`, and the `pgs` fuzz harness.

### P22. MP4 sample-table counts are validated before allocation, and one unreadable sample skips only that sample
- `mp4_subtitles.cpp:149` reserves from a raw 32-bit count; the loader's `ifstream` is never cleared after a failed read.
- Verdict: **UNKNOWN** (suspected; neither reproduced).

### P23. Transport-stream packet offsets stay on the grid after a resync
- Verdict: **FIXED**; they do not, and nothing assumes it any more. A seek behind missing or extra bytes was snapped to the old grid and began on the wrong unit, which the source refused. A walk now starts at the packet itself. Pinned by `mpegts_units` ("a seek behind missing or extra bytes starts on its key frame").

### P24. A sample's bytes are the packets that its reader counted
- Verdict: **FIXED**. `readNext` dropped transport-error and repeated packets, and the gather that read the sample again did not, so such a unit had wrong bytes or none. There is no gather now: a unit comes with its bytes. Pinned by `mpegts_units` ("a packet that was sent twice counts once", "a packet that is marked as damaged is left out").

### P25. The end of a transport-stream walk means end of file
- By contract it does not: a hole without packets of more than 4 MiB ends the walk too (`PacketWalker::resynchronize`), and the film ends there without an error.
- Verdict: **UNKNOWN** whether any file needs more.

### P26. Any number of access units may complete in one transport packet
- Verdict: **FIXED**; two was the most, and a third failed the read. `UnitReader` gives one per call and goes on in the bytes it holds.

### P27. A failed Matroska subtitle parse is reported
- An oversized Block of the selected track aborts the parse; the loader reports `ok` with the cues collected so far and `truncated == false`.
- Verdict: **UNKNOWN** (suspected).

### P28. VobSub command 0x07 has a length of at least two
- `subtitle_vobsub.cpp:406-412`.
- Verdict: **UNKNOWN** (suspected; corrupt input only).

### P29. The Matroska fast cluster harvest and the full scan agree on which files are admitted
- `matroska_demuxer.cpp:buildClusterDirectory`.
- Verdict: **PROVED-BY-ARGUMENT**: the full scan is gone, and one walk reads every Cluster's Timestamp.

## Pure policy and helpers

### Q1. `playbackBufferPolicy` and `isRemoteFilesystemType` are pure and total
- `src/qt/playback_policy.hpp`.
- Verdict: **PROVED-BY-ARGUMENT** (an if/else over three values; a table scan). The `!= "fuseblk"` clause is dead: a string that starts with `fuse.` cannot equal it.

### Q2. Volume helpers return a value in [0, ceiling] for any double
- `src/qt/scroll_gesture.cpp:16-22`, `:101-105`.
- Verdict: **PROVED-BY-ARGUMENT** (audit).

### Q3. Scroll accumulation is finite for finite input
- `scroll_gesture.cpp:59-60`.
- Verdict: **UNKNOWN** (suspected; two samples of 1e308 overflow to infinity — synthetic only).

### Q4. Export helpers are total over doubles
- `src/jobs.cpp:483`, `:550`.
- Verdict: **UNKNOWN** (suspected). `std::clamp` passes NaN through, so `atempoFilter(NaN)` emits `atempo=nan`; whether a NaN speed can reach it was not traced.

### Q5. `AppSettings::percent` clamps the true value
- `src/qt/app_settings.cpp:50-52` narrows to `int` before clamping.
- Verdict: **UNKNOWN** (suspected; not reachable from the UI as read).

### Q6. `normalizeCueText` is idempotent
- `subtitle_text.cpp:293-300`.
- Verdict: **UNKNOWN** (suspected: `" \xEF\xBB\xBFx"` needs two passes). Nothing was found that depends on it.

## Threading contracts

### C1. Background job, caption service and consent wait cannot miss a wakeup or leave a run non-terminal
- `src/jobs.cpp`, `src/caption_service.cpp:821-842`, `:900-903`.
- Verdict: **PROVED-BY-ARGUMENT** (audit): state changes and predicates are under the same mutex, and `retire()` forces a terminal stage.

### C2. The open-time audio configure thread never outlives `openLocalFile`
- Verdict: **PROVED-BY-ARGUMENT** (audit): it is joined by a scope guard.

### C3. Single-caller assumptions in the caption and job code hold
- `LiveCaptionFeed::noteCompressedPicture` uses scratch storage before taking its mutex; `BackgroundJob::cancel` can race `start`; `respondToDownload` can arrive before the question.
- Verdict: **UNKNOWN**. Each depends on caller threading that was not traced.

## Not covered

- `src/platform/macos/*.mm` beyond the session, audio session and owner state handling: VideoToolbox decoding, the AVFoundation source (4 k lines, including its edit-list handling), the video consumer and presenter, surface budgets, the preview lane.
- The software decoders (`software_vp8_decoder.mm`, `software_wmv3_decoder.mm`, the WMA library, the avcodec worker).
- `src/media/native_audio_render_core.cpp` beyond its control methods and timing helpers; `native_media_dispatcher.cpp`'s routing middle.
- Deep demuxer states: nothing here feeds structure-aware mutations of valid Matroska or MPEG-TS files through `prepareMatroska` / `prepareMpegTs`, plan, cursor and copy. Those paths rest on the audit's reading alone.
- The Qt layer (`player_controller.cpp`, `window_manager.cpp`, QML), `wamkit`, and the mpv engine.
- Real concurrency: every test here is single-threaded. No thread sanitizer run was made.
