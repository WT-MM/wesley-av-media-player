# The core in Blood: design

One idea carries it: **events change what is wished, and one function tells the engine the difference.** Nobody
sends a command, so nobody has to remember to send one again.

    event -> wishes (Window, File, Entry, Motion) -> settle(wishes, Session) -> stop, open, seek/step, apply, preview
                                                     the Session is what the engine has been told

`settle` runs after every event. It compares, in the order of `schema.py`: is there a session for a file that is
gone; has this file no session, or one that cannot take what is wished; is there a move that this engine has not
been given; do the settings differ; is a picture wanted that was not asked for. A new engine, file or track list
changes one side of a comparison, so what is needed goes out by itself.

## Lifetimes are structs

A fact lives in the struct that dies when the fact does. To drop or replace the struct is the whole clean-up.

| Struct | Dies with | Holds |
|---|---|---|
| `Window` | the window | numbers, volume, muted, rate, device, format, prefs, `Queue`, the panel's `Asked`, `Session` |
| `File` (linear) | `Open`, `Close`, `Failed`, all through `File.leave` | source, delays, picture, `Kept`, `Entry` |
| `Kept` | the name: the same file opened again gets it | the reader's lists, files beside, made tracks, languages heard |
| `Entry` | an entry of a playlist; else the file | facts, `Motion`, loop, edit, engine's lists, choices of tracks |
| `Session` | the next `OpenSession`, `Close`, `Failed` | its number, the settings it was told, `Live` |
| `Live` | another engine taking over (E8) | which move and which drag it was given, the preview it owes |
| `Job` (linear) | `JobEnded` | number, source, what it makes, questions asked, tracks of a file that was left |

Rule 10 is a new `Entry`, rule 9 is a new `Live`, and rule 7 is nothing at all: a re-opening replaces the session only.

## Types in which the wrong thing cannot be written

```
type  Place   = f64 where self >= 0 && finite           a number of an event gets in through place() -> Option only
enum  Play    { On, Off, Over { for_list } }            never playing and ended; the wait of rule 46 dies with the end
struct Go     { to: Place, step: Option<i32>, wish }    the newest move, until it is answered
struct Drag   { to: Place, wish }
struct Motion { play, go: Option<Go>, drag: Option<Drag>, heard: Place, left }
enum  Looping { None, From { a }, Between { a, b, untold } }   untold: remembered, and `Kept` has to be told
enum  Pick    { Off, File { id, place }, Beside { path }, Captions, Made { track } }
picks: Vec<Pick>                                        as they were made, each once; the last counts, none = automatic
enum  Auto    { Untried, Asked { id }, Refused }        rule 40's "once per file"
enum  Hand    { Followed { awaits }, ByHand, Restored } how the queue came about, and whether a folder's list is due
enum  Asked   { Export { order }, Captions { order } }  the order is made when it is asked, so rule 61 needs no care
enum  Work    { Export, Captions { .. }, Translation { .. } }
```

- **Here** (rule 20) is `drag.to`, else `go.to`, else `heard`. An `OpenSession` carries a `Go` like a `Seek` does and
  `Opened` answers it, so "where it will start", "the seek that waits" and "where it opens again" are one fact.
- **`wish`** is a number drawn for each move and each new place of a drag. `Live` holds the last wish it was given, so
  "sent or not" is a comparison, not a flag to keep up. A new `Live` has been given nothing and gets it all.
- **Derived, never stored**: phase, paused, the subtitles shown, the audio asked for, `repeat`, whether the queue
  goes on, obstacles, the record of rule 53. Opening = the entry has no facts yet; re-opening = it has, and no `Live`.
- **Two wishes an engine may not be able to do** (audio delay, deinterlacing) are stored as wished, shown as done.

## What Blood's own means carry

- **Linear** `File`: it can be taken apart in `leave` only, which saves the position, ends a translation and hands
  over `Kept`. So no way out of a file can forget rules 56 and 65. Linear `Job`: a second one cannot be written over
  a first, and it ends in one function.
  Not linear: a move that waits. It may be answered, overtaken, or die with its session; "exactly once" is not its
  law, "the newest" is, and comparing numbers says that. Nor the panel's order: dropping it is allowed.
- **Errors as values**: `may_export`, `may_translate`, `may_start` are `fails { Why }`. One place turns a `Why` into
  `Refused`; the view shows the same function's answer as the obstacle. The order of refusals is the order of lines.
- **A sealed `News`**: handlers get a `mut News`, which can save, tell and ask but has no word for the engine. Only
  `settle` has the list of effects. "Only settle talks to the engine" is checked when compiling.
- **Read or `mut` in signatures**: what derives (`wanted`, `shown`, `here`) takes the state by read and cannot change it.
- **Refinement**: `Place`. Volume, rate and delays are cut by `within() -> Option<f64>`; a type each would say no more.
- **Model checking** (`pkg/verify`): `Motion`, `Live` and the moves of `settle` are plain values. A test explores them
  with a toy engine (few places, late answers, takeover, failure, re-opening) and proves: at rest the place shown is
  where the engine is; one preview at most; an engine is never left paused.
- **Services** (`needs`) do not fit: the core has no outside, and a layer that collects effects would need a lock.

## Enforced by: T types, F one function, C a test only

| Rules | By | How |
|---|---|---|
| order, at most one, no needless `Apply`, numbers once | T, F `settle` | straight down; the sealed `News` keeps others out |
| 1, 7, 9, 10, 11, 58 fresh | T | the struct is replaced, or is not |
| 2 | F `update` | one look at the number of a report, before anything |
| 3, 4, 25 | F `opened` | a start is a `Go` |
| 5, 6, 9 sends again | F `settle` | comparison |
| 8, 56, 65 | T, F `leave` | linear `File` |
| 12, 14, 17, 20 | T | `Play`, `here`, `Place`; the newest wins because there is one `Go` |
| 13, 32, 43f, 57 | F `wanted` | derived |
| 15, 27, 31 | F `takes_back`, `at_end` | the same function for all three |
| 16 | T | a command about a file is handled where there is a `File` in hand |
| 18, 19, 21 to 24 | F `Motion` | every jump is `seek`, which ends the drag |
| 26, 28 to 30 | F, C | arithmetic |
| 33, 40 once, 46 | T | the fact dies with what it is about |
| 34, 35, 43e | F `within` | |
| 36, 37, 41 | T, F `lists` | the reader's and the engine's list live in different structs; the first wins |
| 38, 39, 42, 43a to d | F `automatic`, `choose` | picks are a history, so "the one before" exists |
| 44 to 52 | F `Queue`, C | the queue knows names only |
| 53 to 55 | F `update` | the record before and after an event is compared; nobody calls "save" |
| 59, 60, 63 | F `may_*` | |
| 61 | T | `Asked` holds the order |
| 62, 64, 67 | T, F | the offer to show a track is the job's, and is used once |
| 66 | F | a small map by track |

## Left open by the contract; done here until its author answers

1. 41, audio: a remembered track is not asked for before it is listed: a second opening if the engine is not live.
   One condition in `audio_wish` decides it.
2. 36 with 43a: a dropped subtitle file is kept when the same film is opened again, if the memory names it.
3. 53: captions that appear, get their file or fail, and a file that cannot be read, change the record. It is saved.
4. 55: captions that have no file yet are stored as the choice before them.
5. 65: `Failed` ends a translation as `Close` does.
6. 9 and E8: a step that waited becomes a seek to where it began, so here does not move.
7. 50: `QueueClear` with one entry leaves folders that are due, as `walk.cpp` has it. The text drops them.
8. `audio_wanted` is the track asked for; `listing` is any folder's list that is due; `NoFile` comes before `Busy`.
