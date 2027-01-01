# Arm B: the walk in C++

`block_walk.hpp` and `block_walk.cpp`, one class `BlockWalk`. Written before the code;
"Revisions" at the end says what the profile changed.

## Data layout
Three kinds of state, in one object of about 18 KiB that the caller places:
- **Settings**, written by the constructor only: limits, up to 64 tracks, and their count.
- **ReadWindow**: 16 KiB of file bytes and the file range they came from. It knows nothing
  about Matroska.
- **Place**: the next element `at_`, the end `end_` of the range given to `enter`, and, while
  inside a Cluster, an `optional<OpenCluster>`: its end, whether its size is unknown, where its
  Timestamp is, and how many elements it may still have.

Everything else is a value on the stack: a `Range {at, end}` is a place and the end of the
parent it may not leave; an `Element` is an ID and its data `Range`. Places are file offsets,
never pointers, so a refill cannot leave one dangling.

## Who owns each buffer
| buffer | owner | borrowed by |
|---|---|---|
| window bytes | `ReadWindow` | a decoder, from one `peek` to the next |
| event, frames | the caller of `next` | the walk, for that call; filled in place, no second copy |
| tracks, limits | `BlockWalk` | - |
| reader, token | the caller | the walk, for its life |

## When a read happens
Only in `ReadWindow::load`, when `peek(range, n)` asks for bytes that are not held. It reads from
the first byte needed to the end of the 16 KiB page that holds the last one: the kernel handles
that page anyway, and no page is read twice. Skipping is arithmetic on `at_`.
`peek` asks for exactly what the format needs next (one byte, then the width it states), so when a
read-ahead fails, the same call repeats it with exactly those bytes. Until the walk is past the
range that failed it does not read ahead again, so one bad sector costs one failed read.

## How errors travel
`Status` is the return value of everything that can fail, `[[nodiscard]]`, and is passed up at
once; results go through a reference. Each reason has one origin:
- INVALID for "cut short by its parent" in `peek`; for a rule of the format where it is decoded.
- IO and CANCELLED in `load`. The token is checked after every read, and once when `next` starts,
  so there is a check between any two reads and a verdict is never given on top of a cancellation.
- LIMIT where the number is known.

## What survives between calls, and why it is the minimum
`at_` moves only after a child is finished, so a failed call has nothing to undo and its repetition
starts at the same child. Without one of these the next call could not go on:
`at_`, `end_` (where, until where); the Cluster's end (its children are checked against it);
unknown size (a Segment child ends such a Cluster and breaks another); the Timestamp's offset (only a
second one is a fault, and the walk meets the first again); elements left (the budget spans calls).
The window survives because its bytes are needed again: one page holds many children. It belongs to
the file, not to the range, so `enter` keeps it.

## Order of refusals
One function per row of the contract, each checking top to bottom: `readElement` (header),
`admit` (budget, width, unknown size), `readBlockHead`, `report` (track), `layFrames`.
A SimpleBlock and a BlockGroup share the last three.
For a lace, the three encodings only fill in the stated sizes; one loop then places the frames and
makes every check that has to wait until all sizes are known.

## Revisions
None yet.
