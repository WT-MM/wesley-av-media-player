# The core in Blood: design

One idea carries it: **events change what is wished, and one function tells the engine the difference.** Nobody
sends a command, so nobody has to remember to send one again.

    event -> wishes (Window, File) -> conclude: what follows, what is saved -> settle: stop, open, seek/step, apply, preview
                                                 wishes compared with the Session, which is what the engine was told

`settle` compares, in the order of `schema.py`: is there a session and no file; has the file no session, or one that
cannot take what is wished; is there a move that this engine was not given; do the settings differ; is a picture wanted
that was not asked for. A new engine, file or track list changes one side of a comparison, so what is needed goes out.

## Lifetimes are structs

A fact lives in the struct that dies when the fact does. To drop or replace the struct is the whole clean-up.

| Struct | Dies with | Holds |
|---|---|---|
| `Window` | the window | numbers, levels, device, format, prefs, `Queue`, the panel's `Asked`, whether the engine still has a session |
| `File` (linear) | `Open`, `Close`, `Failed`, all through `leave`; a new entry of a playlist keeps five named fields, all else is fresh | source, `Session`, delays, picture, facts, `Motion`, loop, `Edit`, `Choices`, `Kept` |
| `Kept` | the name: the same file opened again gets it | what was read, added and made, languages heard |
| `Session` | its file, or the next `OpenSession` | its number, where it was told to start, the settings it was told, `Live` |
| `Live` | another engine taking over (E8) | which move and drag it was given, the preview it owes, the audio wish it answered |
| `Job` (linear) | `JobEnded` | number, source, tracks it promised, tracks of a file that was left, questions asked |

Rule 9 is a new `Live`, rule 10 a fresh `File` but for what is named, rule 7 nothing at all: only the session changes.

## Types in which the wrong thing cannot be written

```
type  Place   = f64 where self >= 0 && finite           a number of an event gets in through place() -> Option only
enum  Play    { On, Off, Over { for_list } }            never playing and ended; the wait of rule 46 dies with the end
struct Go     { to: Place, step: Option<i32>, wish }    the newest move, until it is answered
struct Drag   { to: Place, wish }
enum  Stand   { No, Due { last }, Counted }             the engine ran to its end and has not moved since; the end counts once
struct Motion { play, go: Option<Go>, drag: Option<Drag>, heard: Place, left, stand }
enum  Looping { None, From { a }, Between { a, b, untold } }   untold: remembered, and `Kept` has to be told
picks: Vec<Pick { key: Option<TrackKey>, place }>       as they were chosen; the last counts, no key = none, no pick = automatic
enum  Auto    { Untried, Asked { id }, Refused }        rule 40's "once per file"
enum  Hand    { Followed, ByHand, Restored }            how the queue came about
enum  Asked   { Export { order }, Captions { order } }  the order is made when it is asked, so rule 61 needs no care
```

- **Here** (rule 20) is `drag.to`, else `go.to`, else `heard`. An `OpenSession` carries a `Go` as a `Seek` does and
  `Opened` answers it, so "where it will start", "the seek that waits" and "where it opens again" are one fact.
- **`wish`** is a number drawn for each move and each new place of a drag. `Live` holds the last it was given, so
  "sent or not" is a comparison, not a flag to keep up. A new `Live` was given nothing and gets it all.
- **Derived, never stored**: phase, paused, the subtitles shown, the audio asked for, `repeat`, whether the queue goes
  on, obstacles, the record of rule 53. Opening = no facts yet; re-opening = facts, and no `Live`.
- **What an engine may not be able to do** (audio delay, deinterlacing) is stored as wished and shown as done.

## What Blood's own means carry

- **Linear** `File` and `Job`: a file can only be given to `leave`, which saves the position and ends a translation; a job
  cannot be written over another. Within the package the compiler does not stop a function that takes a `File` apart
  without `leave`; it stops one that drops or overwrites it. Not linear: a move that waits. It may be answered, overtaken or
  die with its session; its law is "the newest", and a comparison of numbers says that.
- **Errors as values**: 13 functions `fails { Why }`; one place turns a `Why` into `Refused`, and the view shows the same
  function's answer as the obstacle. The order of refusals is the order of lines.
- **A sealed `News`** can save, tell and ask and has no word for the engine. Only `settle` gets the list of effects.
- **Model checking** (blood/model): the real core and a toy engine, every order of 13 acts. LOG.md says what it is worth.
- **Services** (`needs`) do not fit: the core has no outside, and a layer that collects effects would need a lock.

## Revised, and why

1. **The contract was corrected** (whose list counts; a track that is not listed is not refused). A refusal now depends on
   two things that come in any order. It left the report's handler and became `weigh_audio`, which looks after every event.
2. **The model found a hole**: a re-opening under a finger lost the place beneath it. I made two wishes of the start and the
   move that waits. The contract's author then saw the plainer rule, a session starts beneath the finger, and one was enough.
3. **The largest function, read aloud.** Four of its arms took the session out of the window and put it back. Reports got a
   function with the session in hand (`hears`), rule 2 one line. `Pick` was an enum of five with three functions to turn it
   into a key and back; it is a key now. The fresh start of an entry named what goes; now it names what stays.
4. **Recordings of the app**: an end may come while a seek waits, and count when that fails. Like the refusal it left the
   report's handler: `Stand` is what the engine did, and `count_end` asks after every event whether it counts now.

5. **The other C++ version** showed that after an `Open` the old session was taken for the new file's. The session stood in
   `Window` and held the number of its file; nobody had to look at it. It lives in the file now: a new file has none.

Twice the same lesson: what depends on two reports does not belong to either. It belongs to `conclude`.

## What a reader has to hold in mind

| count_lines.py, without seam and schema | Blood | C++ |
|---|---|---|
| lines; tokens | 1,117; 19,558 | 1,435; 17,962, and `PlayQueue`, which the app has (174; 2,118) |
| types; functions | 28; 179 | 26; 174 |
| over 40 lines | `File.on` 90, `on` 58, `Window.on` 43 | `others` 81, `commands` 65, `view` 44 |

Blood is counted as written, with lines up to 170 wide, C++ laid out at 80: lines do not compare, tokens do. The large
functions are tables, a row for an event; a row that needs a third line of thought has a function beside its type.

The same table holds for the C++, but for what LOG.md says under "The price of the step back".

| Held by | Rules |
|---|---|
| a type (14) | 1, 7, 8, 9, 10, 12, 14, 16, 17, 33, 56, 60, 61, 65 |
| one function (46) | 2 `is_late`; 3, 5, 6 `settle`, `open`; 4, 25 `opened`; 13, 32 `wanted`; 15 `is_at_end`; 18, 20 `here`; 21 `step`; 22 `preview_due`; 23 `drag_end`; 24 `set_off`; 26 `go_chapter`; 27 `count_end`; 28 to 31 `Looping`, `set_loop`; 34, 35 `Window.on`; 36 `open_file`; 37 `lists`; 38 `text_tracks`; 39 `automatic_text`; 40 `weigh_audio`; 41 `text`, `audio_wish`; 42 `toggled`; 44, 47, 48 `Queue`; 46 `waits`; 49, 52 `Queue.open`; 53 `conclude`; 54 `put_back`; 55 `stored`; 57 `turn`; 58 `edit_*`; 59 `may_export`; 63 `may_translate`; 66 `caption_language`; 67 `is_late`; 68 `count_end` |
| several functions, so only a test holds them together (8) | 11 a job that goes on; 19 `heard` is written by every report; 43 a to f; 45, 50 folders are dropped in three places; 51 "by hand" is set in six; 62 the offer is made in one place and withdrawn in another; 64 |
