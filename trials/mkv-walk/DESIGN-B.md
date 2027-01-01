# Arm B: the walk in C++

`block_walk.hpp` and `block_walk.cpp`: one class, `BlockWalk`, with `enter` and `next`.
`block_walk_seam.cpp` only maps its status to mkw.h. The design as it is now; the log of how it
got here is at the end.

## Data layout
One object of 30 KiB that the caller places, with three kinds of state:
- **Settings**, written by the constructor only: limits, up to 64 tracks, their count.
- **ReadWindow**: 28 KiB of file bytes, the file range they came from, and the last range that
  could not be read in one piece. It knows nothing about Matroska.
- **Place**: the next element `at_`; the end `end_` of the range given to `enter`; and, inside a
  Cluster, an `optional<Cluster>`: its end, whether its size is unknown, where its Timestamp is,
  how many elements it may still have.

Everything else lives for one call. A `Range {at, end}` is a place and the end of the parent it
may not leave. A `Cursor` is a Range being read, which also knows up to where the window holds its
bytes; so one comparison answers both "is it in the parent" and "is it in memory". Both are file
offsets, never pointers. The window gives out its bytes as 64-bit numbers, first byte on top: a
field is a shift, and nothing can dangle after a refill.

## Who owns each buffer
| buffer | owner | borrowed by |
|---|---|---|
| window bytes | `ReadWindow` | nobody: `peek` returns a number |
| event, frames | the caller of `next` | `Step`, one call of `next`; filled in place, no second copy |
| tracks, limits | `BlockWalk` | `Step` |
| reader, token | the caller | the walk, for its life |

## When a read happens
Only in `ReadWindow::fill`, when `peek(cursor, n)` needs bytes that are not held. Skipping is
arithmetic on `at_`. If less than 16 KiB was skipped since the last read, a whole window is read,
frames and all; after a longer gap 4 KiB, enough for the small Blocks around a header.
`peek` asks for exactly what the format needs next (one byte, then the width it states), so a
read-ahead that fails is repeated with exactly those bytes, and until the walk leaves the range that
failed nothing is read ahead in it: a bad sector costs one failed read and about 30 short ones.

## How errors travel
`WalkStatus` is the return value of all that can fail. 0 is good, so every caller passes a fault
on with `if (const auto stop = f()) return stop;`; `[[nodiscard]]` on the type makes it impossible
to forget. Results go through a reference. INVALID for "cut short" comes from `fill` alone.
The token is checked when `next` starts and after every read, so there is a check between any two
reads, and no verdict is given on top of a cancellation.

## What survives between calls, and why it is the minimum
`at_` moves only when a child is finished, so the repetition of a failed call starts at the same
child. (Elements it counted stay counted; the contract leaves that open.) Without one of these the
next call could not go on: `at_`, `end_`; the Cluster's end, which bounds its children; unknown size,
because a Segment child ends such a Cluster and breaks another; the Timestamp's offset, because only a
second one is a fault and the walk meets the first again; elements left. The window survives, even
`enter`, because one read holds many children: its bytes belong to the file, not to a range.

## Order of refusals
One function per row of the contract, each checking from top to bottom: `readElement` (header),
`admit` (budget, width, unknown size), `readBlockHead`, `report` (track), `placeFrames` (lace). In
a lace the encodings only produce the stated sizes; one loop then places the frames and makes
every check that has to wait for the last size.

## Revisions: what the profile said, what changed (instructions per Block, own, playback)
1. First version, 560: the compiler made 7 calls of `peek` per Block, then a loop per byte of each
   field. `peek` now returns 8 bytes as a number instead of a pointer. 430.
2. `readVint` still compared with the window twice and with the parent twice. The `Cursor` compares
   once, and a miss is out of the way. 340.
3. Cursor and event were passed down five levels by reference and lived in memory. One call of
   `next` became an object, `Step`, and a cursor's address is never given away. 290. This also took
   the private functions out of the header.
4. The premise "read to the end of the page, the kernel handles it whole" was wrong. A read costs
   4,800 instructions and 2,300 cycles, a KiB 310 and 250 (fitted, reader of the harness included).
   Whole windows: 25% fewer reads. But on a
   film of ten times the bitrate they cost 80% more cycles than they should, which the trial's film
   does not show; hence the 4 KiB after a long gap. 28 KiB instead of 16: 12% fewer instructions.
Tried and dropped: separate loops for Segment and Cluster children (more code, 6% slower); bytes
joined by eight shifts (not inlined, 30% slower); a 1 or 2 KiB glance (misses laced audio).
