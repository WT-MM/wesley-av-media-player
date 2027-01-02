# What Blood said, and what it did not

Kept while writing. "Shape" means that the design changed because of it; "slip" that a line did.

## Refused or warned, and what came of it

| # | What Blood said | What changed | Kind |
|---|---|---|---|
| 1 | `match` and `is` cannot change what they look at (`if mut w.file is .Some(f)`) | The file is taken out once for an event and put back once. So commands about a file live in one function that has a `File` in hand, and rule 16 has one place | shape |
| 2 | `w.file = .Some(f)` "would discard its unconsumed linear value", also after `take` | `update` takes the core by value, takes it apart, and gives it back | shape |
| 3 | `w.file`: "an element cannot be disassembled" if `w` is linear too | File and job stand beside the window's other state, not in it. It reads better: what may vanish is seen at the top | shape |
| 4 | a linear value must be consumed on every path | `Core.end` had to say what happens to a file and a job when a window goes | shape, small |
| 5 | `f64` is no `Place`, "construct with Place(x), which traps, or Place.check(x), which answers an Option" | every time from outside goes through `place()`. No NaN test was forgotten in 14 handlers, and the walks' NaN events never found one | shape |
| 6 | an `if` or a nested literal has no type for `.Some`/`.None`/`.Off` (6 times) | a type written on the `let` | slip |
| 7 | cannot move out of a read parameter (4), use after move (2): enums of the schema do not derive `Copy` | `.clone()` or `move` | slip |
| 8 | `[Promise]` is an array of one, not a list (1) | a type on the `let` | slip |
| 9 | `.Some(.Export(order))` matched with `match move`: "borrowed view escapes" | two steps instead of one pattern. The message names the symptom; the rule is in traps.md | slip, puzzling |
| 10 | "`w` is left moved-out at exit 1", at the last arm of a match of 60 | the cause was `format: w.format` 50 lines above. Found by taking arms out one by one: ten minutes, the longest stop of all | slip, misleading |
| 11 | lint: dropped failures in `Queue.shift` and `remove` (`insert`, `remove` can fail) | nothing: the index is checked a line before. Blood has no way to say so but a trap | none |
| 12 | lint: `Motion` is a large `Copy` type; `Numbers` could be `Copy` | nothing. `Numbers` must not be `Copy`, or a number could come twice | none |
| 13 | lint: six `_ =>` in `catch` | the error's name instead | slip |
| 14 | no impl of `Show` for a foreign type, no values in release asserts | the model's test builds its own message | slip |

Nothing was refused for an effect or an unhandled error: `fails { Why }` was right the first time in all seven places.

## Found by the model (`pkg/verify`, blood/model), and by nothing else

- **A re-opening under a finger lost the place beneath it.** Seek to 6, put a finger on 0, change the device, call the
  drag off: the file stayed at 0. No scene, no walk of 29 million events and no rule of the judge saw it. The shape
  changed: a session starts where the finger is, and the move to the place beneath stays a wish of its own.
- It did so only after it was sharpened. The first version proved 4 of 8 deliberate breaks wrong, because it asked the
  core about itself. Now the toy world keeps its own finger, aim and device, and 13 of 14 are caught; the last one
  (open at another place) only costs a seek more since the change above.
- It held through the third revision: a rewrite of a third of the files, and the model said "Proved" again after seconds.
- It is a small world: one file, three places, two unanswered moves, no lists, no queue. 70,036 states, 548,541 steps,
  all of them seen. With loops it stops at 300,000 states and proves nothing, it only looks.

## What Blood did not notice and the harness did

- **Rule 46, by long walks only** (1 of 100,000 of 60 steps, 1 of 8,000 of 600; no scene). I had taken "no list is due"
  for "the list was taken". Another folder's list came first, the queue was one by hand by then, and it went on by
  itself. Every type was right; the sentence was wrong.

- **What the harness itself gets wrong**: a file that has ended opens again under a finger, and Play starts it over. That
  seek ends the drag, but the session is not up, so the judge does not see it and goes on counting a drag (1 of 20,000 walks
  of 600 steps, seed 3010255). It also wants the place to be 0 by then, which no core can do with a finger on it.

## What neither noticed

- **The seam's handle was pinned to one thread** (`try_box_new`). `cost` measures on another, every call was refused, and
  `cost` printed 100 ns for each. Found because a view of 5,000 names cannot take 123 ns.
- Two changes of the contract (who may refuse a track, whose list counts) were corrections of facts about engines. No
  language helps there.

## Passed at once

The first version that compiled passed all 154 scenes and 2,000 walks. The same author had the contract, the judge and
the scenes in front of them, so this speaks for the contract and the design as much as for the language.
