# What Blood said, and what it did not

Kept while writing. "Shape": the design changed because of it. "Slip": a line did.

## Refused or warned, and what came of it

| # | What Blood said | What changed | Kind |
|---|---|---|---|
| 1 | `match` and `is` cannot change what they look at (`if mut w.file is .Some(f)`) | The file is taken out once for an event and put back once. So commands about a file live in one function that has a `File` in hand, and rule 16 has one place | shape |
| 2 | `w.file = .Some(f)` "would discard its unconsumed linear value", also after `take` | `update` takes the core by value, takes it apart, and gives it back | shape |
| 3 | `w.file`: "an element cannot be disassembled" if `w` is linear too | File and job stand beside the window's other state, not in it. It reads better: what may vanish is seen at the top | shape |
| 4 | a linear value must be consumed on every path | `Core.end` had to say what happens to a file and a job when a window goes | shape, small |
| 5 | `f64` is no `Place`, "construct with Place(x), which traps, or Place.check(x), which answers an Option" | every time from outside goes through `place()`, every other number through `within()`. 19 events carry numbers; no NaN ever got in | shape |
| 6 | an `if` or a nested literal has no type for `.Some`/`.None`/`.Off` (6 times) | a type written on the `let` | slip |
| 7 | cannot move out of a read parameter (4), use after move (2): enums of the schema do not derive `Copy` | `.clone()` or `move` | slip |
| 8 | `[Promise]` is an array of one, not a list (1) | a type on the `let` | slip |
| 9 | `.Some(.Export(order))` matched with `match move`: "borrowed view escapes" | two steps instead of one pattern. The message names the symptom; the rule is in traps.md | slip, puzzling |
| 10 | "`w` is left moved-out at exit 1", at the last arm of a match of 60 | the cause was `format: w.format` 50 lines above. Found by taking arms out one by one, the longest stop of all | slip, misleading |
| 11 | lint: dropped failures in `Queue.shift` and `remove` (`insert`, `remove` can fail) | the error's name instead of `_`. The index is checked a line before; Blood has no way to say so but a trap | slip |
| 12 | lint: `Motion` is a large `Copy` type; `Numbers` could be `Copy` | nothing. `Numbers` must not be `Copy`, or a number could come twice | none |
| 13 | no impl of `Show` for a foreign type, no values in release asserts | the model's test builds its own message | slip |
| 14 | an `impl` method cannot declare `needs`, nor provide a foreign service | the model of `pkg/verify` cannot be pointed at a C library. It was written again in C++ | limit |

Nothing was refused for an effect or an unhandled error: `fails { Why }` was right the first time in all 13 places.

## Found by the model check, and by nothing else

**The lost seek.** `Opened`, `Seek{6}`, `Drag{0}`, `Device{another}`, `DragEnd{}`: the file opened again under the finger, at 0,
and when the finger was called off it stayed there. The seek to 6 was gone.

*Why the walks missed it.* Not because it is rare: with the corrected rule 129 of 20,000 walks come through it. Nobody
objected. The contract let a re-opening start "at the same place", which the judge took for the place shown, and after a
drag that is called off "here is where the engine is", so the judge believed the engine. The toy world keeps an account of
its own of what the person asked for, and that was still open. Since then the harness keeps one too.

*What it took.* The first version of the model caught 4 of 8 deliberate breaks, because it asked the core about itself.
With its own finger, aim and device it caught 13 of 14, and the lost seek came in five steps. "Proved" alone says little.

*What it costs and covers.* One file, three places, two unanswered moves; no lists, queue or jobs. 39,002 states and 289,471
steps over the seam, under 30 s. With loops it does not come to an end. In C++ it is cpp/explore.cpp: 250 lines, and it knows a
core only by its dylib. Given the corrected rule 27 it found that gap too, in six steps, in the C++ that was not changed yet.

## Found by long walks only

- **Rule 46** (1 of 100,000 walks of 60 steps, 1 of 8,000 of 600; no scene; not noticed by Blood). I had taken "no list is
  due" for "the list was taken". Another folder's list came first, the queue was one by hand by then, and it went on by
  itself. Every type was right; the sentence was wrong.

## What the stricter judges found, in each version as it was

| Judge | Blood | C++ | What it was |
|---|---|---|---|
| its own account of the place (6431b08a) | 2 scenes, 129 + 1 of 20,000 walks | the same | rule 7 as corrected; my way round the lost seek still opened under the finger |
| the same, after that was mended | 1 of 40,000 walks | the same code | a file left at 9.3 s, dragged to 4.3 and skipped by 5 while it opens: a needless seek, and not told that it resumed |
| recordings of the app (50204d80) | 5 of 7 new scenes, 89 of 8,000 walks | the same | the place at the end (2), ends that count late (3). Rule 55 was right in both: a place is looked up, not stored |
| captions by entry (20f9f19c) | 2 of 2 new scenes | the same | a correction of the contract: a job belongs to the entry it was ordered for |
| the other C++ version, both given the same 20,000 walks (e47cf762) | 2 of 4 new scenes | the same | **two faults of mine**, below |

**The two that only the other version showed.** Neither language, nor the scenes, nor 1,000,000 walks in step, nor the explorer
had seen them: two cores of one design make the same mistake, and their agreement proves nothing about it.

- *The same file opened again loses its audio track.* `ChooseAudio{3}`, the engine plays 3, `Open` of the same file with a record
  that says 3: refused at once. Between an `Open` and `settle` the session is still the one of the file before, and `weigh_audio`
  took its answer for one about the new file. The session even held the number of its file; nothing made anybody look at it.
  First a condition more, then a better shape in both versions: the session lives in the file, and a new file has none.
- *5, 1, 5 before the first answer comes.* An answer to an older wish was not written down, so the one before it stood as the
  last, and the track chosen last was refused.

Both versions answered alike each time, so they count once. The first three were mended in one place each: the start of a session is a
place and no longer a number, and an end is a fact that `conclude` looks at after every event.

## The price of the step back into C++

- **A reference to a local that was gone.** A function returned a table of lambdas that had caught a local of it by reference.
  The scenes crashed in the release build only. ASan and UBSan said nothing, also with use-after-return switched on; clang's
  warnings neither. **Blood would have stopped it** ("a closure that captures can only be called or passed on"). It is the one
  fault of this trial of which that is true.
- **Subtitle files that came back.** I reused the app's `PlayQueue`, which holds names, and kept an entry's subtitle files in a
  map beside it. An entry that was removed and added again got its old ones. In Blood an entry holds its own. Scenes and walks
  were content; only running in step with Blood showed it (1 of 40,000 walks). The language had no part in it: a second owner had.
- A class called `Core` in the same namespace as the harness's: the loader merged their `view()`. C++ says nothing.

| What Blood held | What holds it in C++ |
|---|---|
| linear `File` and `Job` | `Held<T>`: a dropped `take()` is a warning, putting one over another stops a debug build |
| `Place`, `within()` | the same, and stronger: the only constructor is private |
| sealed `News` | the same: `say` does not compile for an effect of the engine |
| a match covers every event: **not so here.** Mine ends in `_ => {}`, for commands without a file, and a new event was dropped in silence; only its field in the view was asked for | better: a table of overloads without a last row for the rest. "Stop after this file" did not compile until it had its row |
| `fails { Why }` | `[[nodiscard]] std::optional<Why>`: a warning instead of an error |
| no reference outlives its owner | nothing. Returned tables hold references to parameters only; a test in release |
| integers trap | unsigned, or 64 bits wide where signs matter; doubles are cut before they become integers |

## What neither noticed

- The seam's handle was pinned to one thread. `cost` measures on another, every call was refused, and `cost` printed 100 ns for
  each. Found because a view of 5,000 names cannot take 123 ns.
- Most of what changed was the contract: whose list counts, who may refuse a track, where a file is at its end. Those are facts
  about engines. No language, and no model of an engine that one makes up, knows them. Recordings of the app did.

## Passed at once

The first Blood version that compiled passed all 154 scenes and 2,000 walks; the first C++ that ran did 160 and 20,000, in step.
The same author had the contract, the judge and the scenes in front of them, so this speaks for those as much as for a language.

## Build time, memory and size

2027-01-01 22:29 to 22:41, one run of seven rounds, both cores in turn, on a busy Mac (load 34 to 166, other agents): the
medians compare, the spread is the Mac's. Sources of 77726e14, before "stop after this file". At most 4 jobs each.

| Wall clock, seconds: median (least to most) | Blood | C++ |
|---|---|---|
| check alone, clean | 0.76 (0.45 to 1.06) | - |
| check alone, one line changed | 0.05 to 0.10 (0.04 to 0.20) | - |
| release, clean | 6.51 (3.37 to 9.79) | 5.73 (4.29 to 18.78); with the codec 21.12 (12.39 to 49.66) |
| release, one line in the main file | 1.04 (0.71 to 3.39) | 6.36 (3.93 to 14.62) |
| release, one line deep down | 0.77 (0.64 to 1.90), motion.blood | 5.50 (3.89 to 11.33), the largest header |
| debug, clean | 4.58 (2.84 to 6.08) | 5.84 (3.11 to 9.13); with the codec 10.94 (8.12 to 29.12) |
| debug, one line in the main file | 0.40 (0.36 to 0.93) | 5.18 (3.07 to 12.52) |

| One core | Blood | C++ |
|---|---|---|
| a file that plays, 5 tracks of each kind, after 100 positions | 3.0 KB (2.8 to 3.3) | 2.4 KB (2.2 to 2.6) |
| most over a walk of 3,000 steps, seeds 1, 2, 3 | 8.1, 6.5, 5.0 KB | 11.4, 9.4, 8.7 KB |
| machine code; stripped library (Blood's with its runtime) | 295 KB; 361 KB | 359 KB; 421 KB |

- **Blood builds this core faster**: a clean build about equal to C++ without the codec and a third of it with (Blood derives the
  codec in the same build), and a rebuild five to ten times faster. It compiles by function and keeps the rest; C++ compiles
  core.cpp again, with its templates. I checked that the library changes with each edit and that an error is reported in 0.05 s.
- Memory and size do not differ enough for anyone to notice. What one event costs stands in the report, from `cost`.
- C++ is built as run.sh does: cmake, ninja, Apple clang 21, release `-O3 -DNDEBUG`, debug `-O0 -g`. Blood 0.0.30: `--release`, which
  is `--opt 3`, and `--dev`. Clean means an empty build folder, and for Blood empty caches too (`XDG_CACHE_HOME`, `BLOOD_OBJ_CACHE`).

```
. /Users/wesleymaa/Github/wam-blood-trial/env.sh
BUILD=<folder> trials/app-core/run.sh trials/app-core/cpp                # once, for the harness's libraries and messages
trials/app-core/measure/measure.py <folder> blood=trials/app-core/blood cpp=trials/app-core/cpp runs=7
#   builds: blood check; blood build . --release|--dev --emit cdylib --emit-header core.h -o core.dylib   (BLOOD_JOBS=4)
#           cmake -G Ninja -DCMAKE_BUILD_TYPE=Release|Debug -DCORE=<core>; ninja -j4 core
#   memory: measure/memory.cpp, 200 cores in step, footprint of the process / 200: memory <core.dylib> cores=200 length=3000 seed=1
#   size:   size -m <core.dylib>, section __text; strip -x
```

## Where it stands: 68818e9e

Both versions: 197 scenes, 16 recordings of the app, every order of events in the small world (39,002 states). In step with
each other: 1,000,000 walks of 90 steps and 400 of 3,000, 98.8 million events, no rule broken, no difference. C++: 116 breaks
on purpose, all noticed by scenes and walks; ASan and UBSan quiet on the scenes and the walks they were given. Not compiled
with GCC or MSYS2: neither is on this Mac; Apple clang 21 and Homebrew's clang 21 with -Weverything have nothing to say but
about style.

## After that: lengths that change, C++ only (92be9dac, 2960dcca)

Built from the contract's text before anything was run: 200 scenes right, 11 of 40,000 walks not, and for two older faults that
this version, 68818e9e and Blood have alike. A file that starts over took the finger off the slider; a place asked for while
opening was taken for the remembered one if both lay beyond the end. Walks with lengths that change were the first to get there.
Mended in C++; the Blood version stays at 68818e9e and has both. Then 1,000,000 walks of 90 steps and 400 of 3,000, and 6,000
under ASan and UBSan. Three walks in the million object: two (110281596, 110892626) want the next file although "stop at the end"
was chosen meanwhile, one (110999980) keeps a place beyond the end that the core brought into the file. Nothing was changed for
them; the contract's author has both. Of 122 breaks I ran the seven for this change and one more: six are noticed. Not noticed: a
finger beyond a shorter end gets no picture (real), and a place heard beyond it stays (cannot happen while engines keep E13).

## The other C++ version (8c2a08fe), read when mine had passed

*I would take*: its session, which is in the file as `variant<Opening, Live>` from the start, so that my first fault had no form
there; wishes for tracks as a variant with `Automatic`, `Off` and an older WAM's `Place` by name; `best()`, three plain steps for
automatic subtitles; `goOn()`, one function for the end and for the list that it waited for; one slot for each engine command, so
that "at most one, in this order" is a type; handlers as plain overloads, which hold no references.

*I would not defend in mine*: tables of lambdas returned from functions (they brought the dangling reference, and the slow
rebuild); `Pick`, where no key means off and id 0 an older WAM; the packed score of automatic subtitles; `OverForList`, a matter of
the queue inside `Play`; the record worked out before and after every event, where a file could keep the one saved last, empty in a
fresh file; `Held`, which only stops debug builds.

*I would keep*: moves as wishes with a number, compared with what an engine was given, so that no handler sends one; `Motion` by
itself, without files or tracks; `conclude`, for what depends on two reports; an entry that names what stays; `Place`.

