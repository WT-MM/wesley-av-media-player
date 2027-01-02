# App core: one window's playback, without the window

Everything a WAM window decides: which file it plays, where, how loud, with which
tracks, what comes next, what is remembered, and what an export or a caption job
is given. It gets events and answers with effects. It draws nothing, reads no
file, knows no clock, and talks to no engine; others do that and report back.

`trials/RULES.md` says how an arm is written. Its rule 3 (no allocation) does not
hold here; rules 1 and 2 (one owner, no sharing) do. `schema.py` lists every
message with its fields, `app_core.h` is the interface, `examples.cpp` has a scene
or more for every rule, under its number. Where this text and the harness disagree,
report it; do not guess.

**Outside**, so not asked for: finding the subtitle line for a time, drawing
subtitle pictures, screenshots, Media Info, the sentences shown to people (the
core names a message, others word it), checking paths and addresses, scroll
gestures (they arrive as `Volume`, `Drag` and `DragEnd`), window size, timers,
track labels and chapter titles (others find them by id or place).

## Interface

`app_core_new`, `app_core_free`, `app_core_send(event) -> effects`,
`app_core_show() -> view`. Messages are packed as `schema.py` says, which is what
Blood's `bind.Pack` derives. `send` answers with a `Vec<Effect>`. A returned
length is the number of bytes plus one; 0 means that the library trapped, a
negative number that a message could not be read or the buffer was too small. One
core per window, called from one thread, never from inside a call.

A new core has no file, an empty queue, volume 1, rate 1, not muted, the device
`{0, false, "auto"}`, format Mp4H264, and the prefs `{Stop, keep_pitch true,
maximum_volume 2, all else off or empty}`. Numbers in events may be NaN, infinite,
negative or huge; an event whose number makes no sense changes nothing.

## Words

- **The file**: what `Open` named, until `Close`, another `Open` or `Failed`. A
  playlist is one file, whatever it plays.
- **Session**: one `OpenSession` and all that belongs to it. A file can have
  several, one after the other.
- **Opening**: from `OpenSession` to its `Opened`. **Re-opening**: the same for a
  file that had been opened before; it stays on screen meanwhile.
- **Here**: the position shown (rule 20).
- **Chosen**: picked by a person, now or remembered from then. Everything else is
  **automatic**.
- **End** of the file: its duration. 0 means that nobody knows it.

## What engines promise

- E1 A report names its session. Those of one session come in order. After
  `StopSession` or a newer `OpenSession`, old reports may still come, at any time.
- E2 `OpenSession` ends whatever played before. It is answered by `Opened` or
  `Failed`, or in the worst case never.
- E3 `Seek` and `Step` are answered by one `SeekDone` or `SeekFailed` with their
  number, unless a newer one takes their place; then the old answer may be missing
  or still come. Each says where the engine is now. An engine that cannot go exactly
  there goes as near as it can. `Step` starts from where the last seek lands.
- E4 `At` says where playback is, and for how long the picture on screen goes on
  (`left`, 0 unknown). Until a seek is answered it may still be the old place. Where the
  sound is longer than the picture it stops with the last picture, before `Ended`.
- E5 `Preview` is answered by one `PreviewDone`, drawn or not. An engine that has to
  go there to draw says so with `At`.
- E6 `Ended` comes once each time playback runs to the end, when the sound is over too,
  and says where that was, whatever the duration claimed. The last picture
  stays, and only a seek gets anything moving again: after it the engine plays on unless
  its settings say `paused`, whatever it did to itself at the end.
- E7 `Apply` carries all settings; the engine works out what changed and ignores
  what it cannot do. An engine with `live` in its facts takes a new audio track or
  device that way, and says with `AudioIs` which track plays afterwards, and which
  wish (`asked`, as in the settings) that answers. In the facts `audio_asked` says the
  same for `audio`. The other kind takes them only from an `OpenSession`. An id that the
  file does not have is refused like one that the engine cannot play: it plays another.
- E8 The other engine may take a file over in the middle: a second `Opened` with
  the same session and the same `entry`. It has the last settings. A seek, step or
  preview that was not answered is forgotten.
- E9 In a playlist each file begins with an `Opened` with a higher `entry`. `Ended`
  comes after the last one only. A playlist's tracks come from `Listed` alone.
- E10 An open at a position that the file does not have is not a failure. The
  engine opens, and its facts tell.
- E11 `last` in the facts is the latest position that has both picture and sound (0
  unknown). An engine with `repeats` starts a file again by itself while `repeat`
  is set, and then does not report the end.
- E12 A track has one number, the same on both engines and in `Tracks`, and never 0: the
  container's own, or places from 1 for all if it gives a sound or a moving picture 0 or
  none (cover art and closed captions do not count for that). The
  lists differ: mpv sends its own with `Listed` and knows tracks that WAM's readers leave
  out. The native engine sends no list; `Tracks` is what it can know.
- E13 The duration may turn out to be another one while a file plays: an estimate that
  gets better, a recording that grows. `Length` says so, and before a place or an end
  beyond the old one. It is never less than where the engine is.

## Effects, and their order

In one answer, effects for the engine come in the order of `schema.py`: stop,
open, seek or step, apply, preview. So an engine is moved before it is let go, and
paused before it draws for a drag. At most one of each. Nothing goes to a session
that is not the current one, or that has not opened yet. The order of the other
effects is free. `Apply` comes only when the settings differ from the last ones that
this session got. Numbers for sessions, seeks, jobs and made tracks are never 0 and
never used twice.

## Rules

In brackets: the bugs (`docs/bug-properties.md`, commits) and tests behind a rule.

**Files and sessions**

1. `Open` always makes a new file, also for the name that is open. It wants to
   play. [B038, ui_rapid]
2. A report counts only for the current session. [B026 B030 B033 82835a09]
3. A file starts at `resume` if that is 5 s or more, else at 0.
4. If it turns out to end less than 5 s after the place it was resumed at, it
   starts over: `Seek` to 0, and `SavePosition` with none. Otherwise `Resumed` is
   told in the answer to its first `Opened`.
5. A seek, a drag, Play, Pause or any choice made during an opening counts. What the
   session was not opened with goes out when it opens. [795f8a3f, ui_openseek]
6. If, at `Opened`, another audio track or device is wanted than the session was
   opened with, and the engine is not `live`, it is opened again at once, at the same
   place. A, then B, then A again during an opening with A opens nothing. [57774360
   c64a1da1 2026f102]
7. A re-opening keeps everything of the file: position, size, duration, loop,
   tracks, edit, whether it wants to play, whether it has ended. It starts where the file
   is; while a drag is on, where it would be without the drag, which may be called off. [2026f102 5dd124b3]
8. `Failed` empties the window and tells `OpenFailed`. The queue keeps its place.
   [B039, ui_failed, ui_queue]
9. A takeover (E8) keeps everything of the file but its facts. A seek that was
   waiting is sent again; a step that was waiting becomes a seek to where it began. Its
   `Opened` says where the engine is, as `At` does. [f293bde2 65c35047 013f8569 1ab2abc0]
10. A new entry of a playlist (E9) replaces the facts and starts where it says. A drag
    ends, a waiting seek is forgotten, loop and edit go. All tracks go, its own until
    `Listed`, and files that were added or made for good: they were the other video's.
    Subtitles that were chosen off stay off, any other choice of a track becomes
    automatic. [ui_playlisttitle]
11. `Close` stops the session and empties the window. Queue, levels and a job that
    does not need the file stay. Without a file it does nothing.

**Playing**

12. Play, Pause and Toggle show at once. Toggle turns round what is shown.
    [795f8a3f cc8fce60 01b308c6 B054]
13. The engine is paused while the file does not want to play or a drag is on.
14. Shown playing is: wants to play and has not ended. Also while opening.
15. Play at the end starts over: from the loop's start if the loop would take
    playback back from here (rule 31), else from 0. "At the end" is: ended, or
    within max(0.05 s, `left`) of it. If the file does not want to play and `last` is
    known and at most 0.25 s before the end, `last` counts as the end here. Before
    `Opened`, and while a seek is waiting or a drag is on, only "ended" counts. [B086,
    fix/jan-end, native_play_seek_test]
16. Without a file, a command about one does nothing.

**Seeking**

17. A target is brought into [0, end]. The newest seek or step wins; only its own
    answer ends the wait. [B020 B328 B330]
18. `Skip` counts from here, so two quick ones add up. [ui_skip]
19. If the newest seek fails, here is again what the engine last said, be it in the
    answer to an older one.
20. Here is: the drag's target, else the waiting seek's, else, while opening, where
    it will start, else what the engine last said. A waiting step does not move it. Once it
    has ended it is where `Ended` says, whatever the last `At` was. If that is no
    number it has ended where it is. `Length` changes the end and nothing else, except that
    here is never beyond it, nor the picture of a drag.
21. `Step` while playing only pauses. Otherwise it is sent, also at the end, and takes
    the place of a waiting seek. While opening it only pauses. [B034]
22. The first `Drag` begins a drag. One `Preview` is out at a time, also from one drag
    to the next; when it is answered
    and the drag has moved on since, the newest target goes out. [B252,
    bug_properties_controller]
23. `DragEnd` with a place seeks there; without one, here is where the engine is.
    Without a drag it does nothing: the file may have changed under it. [B046]
24. Any seek, skip, step or chapter ends a drag.
25. During an opening a drag shows where it is, and moves the start only when it is let
    go. If the file opens before that, the drag goes on and asks for its picture.
26. `NextChapter` is the first that starts more than 0.05 s after here.
    `PreviousChapter` is the one here if here is more than 2 s after its start, else
    the one before it, at least the first. Each, and `GoChapter`, seeks to its start
    and tells `Chapter`. If there is none, nothing happens. The chapter here is the
    last that starts at or before here + 0.05 s.

**The end, and loops**

27. `Ended` counts unless a seek is waiting or a drag is on. If that seek fails, or the
    drag is called off, and the engine has not moved since, it counts then. If the end had
    counted before, the file has simply ended: nothing takes it back a second time. If the file wants to
    play, the first of these that fits happens, in the same answer: the loop takes it
    back (31); the queue repeats this entry, `Seek` to 0; the queue goes on (44) and has
    a next entry, `OpenEntry`; else nothing. In the last two cases the file has ended,
    and does not want to play. [B261 B327 ui_abloop ui_repeat ui_queue]
28. A loop has only a start, or both ends at least 0.1 s apart. `LoopKey` here: with no
    loop it sets the start; with a start, the end (swapped if it is before); with both,
    none is left. Too close: nothing changes, `TooShort`.
29. `LoopPoint` at a time, brought to the end of the file if later. Start: the end
    stays if it is later, else there is only a start. End: with only a start, as
    `LoopKey`; else the start stays if there is one and it is earlier, or becomes 0.
    `LoopRange`: cut to the file. [transport_math_test]
30. Each tells `Cleared`, `Started`, `Set` or `TooShort`; `ClearLoop` with no loop tells
    nothing. A loop that gets both ends this way plays: if here is outside [a, b),
    `Seek` to a.
31. Playback that runs from inside [a, b) to b or past it, by at most max(1 s, rate),
    goes back to a. A seek, a drag or a file that does not want to play never does. If b
    is within 0.05 s of the end of the file, only `Ended` takes it back. `Ended` takes
    it back if here is at or after a, and before b unless b is at the end.
    [3f4d2c79 ca3d8bdd ui_abloop]
32. `repeat` in the settings: the queue repeats this entry, and no loop has both ends.
    [a354c7ea]
33. A loop that was remembered tells `Kept` once, as soon as playback is before its
    end: with the first `Opened`, `At` or `SeekDone` for which that holds. Changing the
    loop first tells nothing later. [5ffacf5d 6267015a]

**Levels**

34. `Volume` is brought into [0, maximum] and unmutes. `Rate` into [0.25, 4], to the
    nearest 1/64. Both stay from file to file. [ui_volume ui_mute ui_rate]
35. A maximum set below the volume lowers it and tells `VolumeLowered`. Muted stays
    muted.

**Tracks**

36. When a local file is opened that was not open just before, `ReadTracks` and
    `ReadBeside` go out; `also` is the remembered subtitle file, or empty. The same file
    opened again keeps what was read, added and made for it, and asks for nothing.
37. The file's list (tracks and chapters) is the newest `Listed`, if there is one, else
    `Tracks` if it is `known`. An `Opened` of the native engine and an `Open` of the same
    file forget what was `Listed`. So the list may become longer or shorter when another
    engine plays; the two are never merged. An answer for a file that is not open any more
    is dropped. [B281 65c35047 dd42f61b]
38. Subtitles are listed in this order: the file's own, `Captions` once `SawCaptions`
    came, then files and made tracks as they were added. A file is listed once. [B282]
39. Automatic subtitles are the first of these that there is:
    a file beside with `exact`, the first;
    one of the file's own that is `forced`, else `default`, with the lowest rank;
    with `captions_for_deaf`, one of its own that is not forced, and that has a rank
    below 1000 or is for the deaf and has no language: the lowest rank, at the same rank
    for the deaf first;
    none. At the same rank the earlier wins. Pictures count like text. [db02a663
    ui_subdrop]
40. Automatic audio is what the engine plays, with one exception: if another track with
    the same `default` has a lower rank, the one with the lowest is asked for, once per
    file.
41. A chosen track that is not listed is waited for; meanwhile the automatic one shows.
    If it never comes that stays, and the choice stays remembered. An audio track with an
    id is asked for at once, list or no list: waiting would open a film twice on an engine
    that is not `live`. [ec5be7c0 f2dac196 ui_late_cc_memory]
42. `ToggleText` turns shown subtitles off, and brings back the last that this file
    showed, else the automatic one, else the first listed. With none it tells `NoText`.
    [ui_subtitles]
43. More about tracks:
    a. `AddText` lists the file and chooses it. `Open` does that with its `text`, the last
       one chosen. They belong to that file: another one does not get them. [af0f115b
       ui_same_source_subdrop ui_subdropmulti]
    b. `TextUnreadable` is told. A file beside is taken off the list, and if it was
       shown, the choice before it comes back. Any other track stays. [a09e0e59]
    c. If the engine plays another track than the chosen one it was opened with or given,
       `AudioRefused` is told and what plays becomes the choice. If it plays it, and
       something else did before, `AudioNow`. An automatic wish that is refused is
       dropped in silence. Neither is tried again. Only an answer to what was asked last
       (E7) can be a refusal; an older one just tells what plays. A chosen track that the list
       does not have is no refusal either: nothing is told, and the choice stays, since the
       other engine may know it. If a list comes later that has it, that is when it is told.
       [05350771 ui_trackmatrix]
    d. Of two choices the later wins, also while the first is on its way. Choosing a track
       that is not listed changes nothing.
    e. `TextDelay` into [-60, 60], to the millisecond. `AudioDelay` into [-10, 10], to the
       millisecond, and always 0 on an engine without `delays_audio`.
    f. `text` in the settings is the track that is shown. `audio_wanted` is `audio` in the
       settings: the track that is asked for, if any.

**Queue**

44. After the end the queue goes on if it was put together by hand, or repeats all, or
    `at_end` is Next. [12cc7174 ui_queue ui_repeat]
45. `Open` of a name in the queue moves to it. Any other name becomes the queue, and with
    `folder`, `ListFolder` asks for its neighbours. The answer is taken only if the queue
    is still that one file, was not put together by hand, and the file is in it.
    [ui_queuefolderreplace]
46. If the end came first, and only the missing list kept the queue from going on, it
    goes on when that list arrives, unless a command about playing came in between, the
    file has failed, or the queue would not go on any more (44). Another
    folder's list (rule 50) is not it.
    [4434dbe6]
47. The repeat mode is what was chosen in the window. Before that, and again after every
    `AtEndChosen`, it is One if `at_end` is Loop, unless the queue was put together by hand
    and has more than one entry; else Off. All over one entry repeats that entry.
    [queue_controller_test]
48. `Next`, `Previous` and `Jump` move first and then ask with `OpenEntry`, so a file that
    fails is passed next time. `Previous` more than 3 s in, and `Jump` to the current entry
    while a file is open, seek to 0 instead. With Repeat All both ends join, if there is
    more than one entry.
49. `OpenEntry` is answered with an `Open` of that name by whoever has the memory. Subtitle
    files that came with the entry are added before those of that `Open`.
50. `QueueOpen` with two or more entries replaces the queue and asks for its first; with
    fewer it does nothing. `QueueAdd` and `QueueFolder` append what is not there yet, 5,000
    in all. Folders are listed one after the other, at most 8 at a time, the next asked for
    when the last has answered; a new queue and `QueueClear` drop the rest. With fewer than two
    entries `QueueClear` does nothing at all. `listing`: any folder's list is due, also that
    of rule 45. [54d76eb5
    fa52cf58]
51. `QueueRemove` of the current entry asks for the one that takes its place; the last
    entry stays. `QueueClear` keeps the current one. Move and shuffle keep the current one
    current; shuffle puts it first and orders the rest as `PlayQueue::shuffle` does for that
    seed. Each of these, and adding, makes it a queue put together by hand.
52. `QueueRestore` fills an empty queue, by hand, and opens nothing. The first `Open` that
    does not answer an `OpenEntry` replaces it. Choosing anything in it makes it an ordinary
    queue. [e48a80b8]

**Memory and position**

53. Only for local files. Whatever changes the record of the open file (audio, subtitles,
    subtitle delay, loop, volume, rate, rotation, flips) sends `SaveMemory` with all of it in
    the same answer: a person, a refusal, captions that get their file or fail, a file that
    cannot be read. Opening and a new entry save nothing, and an id or a place that a list
    only fills in need not. What is automatic is not stored as a choice.
    [81869677 cb0c5934 ui_filememory]
54. Volume, rate and rotation are always in the record. `Open` puts each back only if its
    setting is on; if not, volume and rate stay as they are and the picture is upright. Volume put
    back does not unmute. Trim, crop, export speed and deinterlace are never remembered.
    [464391bc]
55. A track is stored with its id and its place among the file's own of that kind, in the
    list there is. Id 0 was
    written by an older WAM: then the place counts, once the list is there. A made track that
    was saved to a file is stored as that file. One that was not is stored as what it was made
    from. Captions are made from nothing: without a file they, and a translation of them, are
    stored as the last choice that was neither. [369debd0]
56. `SavePosition` goes out for a local file that had opened: at `Checkpoint`, and before it is
    left by `Open`, `Close` or `Failed`. None if here is less than 5 s after the start, or before
    the end if that is known, or if it has ended. [B381 ui_resume ui_replace_resume]

**Picture and Quick Edit**

57. Quarter turns add up, and an odd number of them swaps width and height. Deinterlacing only
    on an engine that can.
58. `EditFrom` at or past the out point puts that back to the end. `EditTo` at or before the in
    point puts that back to 0. Both are brought into [0, end]. Speed into [1/16, 16]. A crop is
    brought to at least 0.02 wide and high, then inside the picture. The format stays from file to
    file, all else of the edit starts fresh. [4cc7f6e6]
59. `copies`: MkvCopy at speed 1 with no crop, turn or flip. `obstacle`: `EmptySelection` if the
    end is known and out is not more than 0.001 after in; else `TooLarge` with limit 4096 if a
    side is longer than that, for Mp4H264, and for MkvCopy if it does not copy. The sides are the
    stored ones, swapped if the file's and the person's turns add up to an odd number, each times
    its crop, halved, rounded down, doubled. If nobody knows the stored ones, the shown size takes
    their place, not swapped again.

**Jobs**

60. One at a time, whatever it is. Refused, in this order: `NoFile`, `Busy`, and for an
    export its obstacle.
61. What is exported or captioned is what was there at `AskExport` or `AskCaptions`, however long
    the panel stays open; an open end is the duration. Tracks are ordered by number, not by
    place: a list may leave some out that whoever does the job has to count. `AskedNowhere` forgets it. Asking twice asks
    with the newer. `ExportTo` and `CaptionsTo` without having asked do nothing. [3ab85856]
62. A caption job makes a track, numbered in `StartCaptions`, and a second one if `translate_to` is
    set. `MadeTrack` lists or updates it, if its file is open. The first time, the captions are
    shown, and a translation if subtitles are on, unless the person chose something since the job
    began. Showing them is a choice from then on. They belong to the
    entry they were ordered for. If another entry begins, the job goes on and saves its
    file, but nothing of it is listed from then on. [1ab2abc0 caption_flow_test]
63. `Translate` makes a track from the shown one. Refused, in this order: `NoFile`, `NoTranslator`, `NoText`,
    `Bitmap`, `LiveCaptions` (origin Captions), `Busy`, `SameLanguage`. If this file has a track made
    from that one into that language, it is chosen instead.
64. `JobEnded` that is not Done takes away the job's tracks that are not complete. If one was shown,
    a translation goes back to what it was made from, captions to off. It is told, with `here` if
    its file is open.
65. `Open` of another file, a new entry, `Close` and `Failed` end a translation (`CancelJob`, once), and no other job. Captions
    of a file that was left go on, and are listed again if it comes back, also those that
    appeared meanwhile. [33c60f34 780200ef]
66. `caption_language` is what was chosen for the track that plays, else that track's language.
    `heard_language` is what `JobHeard` said about it, if anything. Each track keeps its own.
67. `JobAsks` is passed on as `Ask`, each question once per job. Messages about a job that is not
    the running one are dropped.

**Stop after this file**

68. While `StopAfter` is on, the end of the file stops it, whatever the queue, its repeat
    mode and `at_end` say. `stop_after` in the view says that it is on.
    a. It belongs to the file: `Open`, `Close` and `Failed` end it. A re-opening, a takeover
       and a playlist's next entry keep it. Without a file the event does nothing.
    b. A loop with both ends still comes first. `repeat` in the settings is false while it
       is on.
    c. When it has stopped the file it is off again: Play after that plays to the end and
       goes on as before.
    d. It does not wait: a folder's list that comes after such an end does not make the
       queue go on (rule 46).
    e. Turned off before the end it leaves everything as if it had never been on. It is
       not remembered.

## What may differ from today's controller

Decided by the owner on 2027-01-01. The harness judges today's code with these names.
Two more are in today's code by now (integ/next 1aab2b96): a file opens upright unless
its rotation is to be remembered, and lowering the maximum volume leaves it muted.

| Name | Today | Here |
|---|---|---|
| AtOnce | Play and Pause show when the engine confirms | rule 12 |
| ResumeOpens | opens, plays, then seeks | rule 3 |
| OpeningCounts | a seek or drag during an opening is lost | rule 5 |
| LastChoice | a second audio choice during a switch is ignored | 43d |
| FreshFile | the same file opened again keeps delays and loop as they are | rule 1 |
| NoDefaults | an automatic track, or none, is stored as a choice | rule 53 |
| TrackIds | tracks are known by their place | rule 55 |
| Playlists | the end of each entry is the end of the file | E9 |
| Small | see below | the rules |

Small ones, which nobody had to decide. Today: a file that is opened again at its end
is no longer "ended"; `ToggleText` without a file says that the file has no subtitles; a
remembered loop is told at the first position after 0, not with `Opened`; closed captions
are listed after files that came before them; captions without a file yet wipe the earlier
choice from the record; a change of `captions_for_deaf` counts from
the next file on; deinterlacing can be set on an engine that cannot (its menu item is off); Repeat All
over one file is not handed to the engine, so mpv leaves a gap.

Judged this way today's controllers fail one scene, and that is a bug of theirs: Play,
pressed while a file that had ended is being opened again (rule 15).

## Inputs

Files of 0 s (unknown) to 24 h, none to 40 tracks of each kind, up to 1,000 chapters, queues of 0
to 5,000. Engines that are quick, slow, out of step, that refuse, take over, fail in the middle, or
never answer. Events in any order; answers nobody asked for, for files long gone, or twice.

## Budgets

In release, measured by `cost` through the seam: an `At` that changes nothing, with 40
tracks and a queue of 5,000, at most 200 ns more than an event that does nothing, and no
allocation more. Any other event without a list at most 5 us. Memory follows the lists;
nothing grows with time or with the number of events. Speed is not what this is for:
in today's controllers an `At` costs under 0.5 us more than nothing, 60 times a second
at most.
