# Design A: a walk over one window

## What the walk needs from the file
At most 23 bytes of a Block: an element header (12) and a Block head (11). A lace
only when its track is selected. Everything else is skipped by its stated size.

## Two layers
**Decoders** are pure. Each gets a *piece*: a range of the file, and as many of its
first bytes as are present. It answers with a value, with "refused", or with "I would
need n bytes". It cannot read, be cancelled or fail to read, and its type says so.
**take(range)** runs a decoder on the window. If the answer is n bytes: more than the
range has is INVALID, otherwise it fetches that many and runs the decoder again.
This is the only place that knows "cut short" from "not read yet", so no decoder
checks a parent's end twice, and a byte is only insisted on when a decoder that saw
everything before it has asked for it. Running again costs nothing: it happens once
per read.

## Data
    Walk (the caller's memory, one object, 30 KB)
      reader, cancellation, limits, tracks[64]      set once, borrowed or copied
      at, end, stop, timestamp, left, level         the walk itself, 40 bytes
      base, present, window[12 + 28672 + 8]         what was read last
`level` says what `at` points into: Segment, LoneCluster (the range is one Cluster),
Cluster, OpenCluster (unknown size). "Unknown size" outside a Segment cannot be
written down. END needs no state: it is at == end == stop, and stays so.

## Who owns what
The window belongs to the walk. A piece borrows it for one decoder call; what comes
out is numbers, so nothing can outlive the next fetch. Event and frames belong to
the caller. Stated lace sizes go straight into frames[i].size, and a second pass
turns them into ranges, so there is no table on the stack. An event is built aside
and handed over whole when nothing can fail any more.

## When a read happens
Only in fetch(), only for bytes that are not in the window. It keeps the few bytes
it has of the value (under 12), and reads ahead to the next multiple of 28 KiB in the
file, never past the range. If that fails it asks once more for exactly the missing
bytes, and only that can fail the walk. Cancellation is looked at when next() starts
and after each read, so no read starts once it was seen, and the bytes are kept.

## Errors
One status: Cancelled, Io, Invalid, Limit. Returned where it is found, passed on by
every caller, never stored. `at` and `left` change only when a child is finished,
which is all of "any other result leaves the walk before the child".

## State between calls, and why it is the minimum
at, end, stop: a position and two ends, since a walk of a Segment returns from inside
a Cluster. level, timestamp: two rules of the contract depend on them. left: the
budget is per Cluster. The window could be dropped without changing an event; it
stays because one read holds the next few children.

## Known price
The lace of a BlockGroup is read after its other children, as the contract orders
it. If the Block is larger than the window its first bytes are read twice. Likewise the
children before a late Timestamp. Both are rare, and remembering would be state.

## How it changed
1. *Before any run*: `need(at, n)` before every number, decoders that read.
2. *The first check* (harness): the event was filled in step by step, and a skipped
   BlockGroup left its reference count in the next CLUSTER event. Events are now
   built aside. Cancellation moved from before a read to after it.
3. *The first profile* (Blood): 37% of the samples were under need() and 58% under
   the integer decoder, seven window checks for each Block. That split the decoders
   from the reading: two checks for each Block, and 26% fewer instructions in all.
4. *The second profile* (Blood): allocations and copies 0, so nothing to do there.
   What looked slow was the language handing results back through memory. Trying to
   avoid that gave decoders one error type without Io and Cancelled, which did not
   help the speed but is right. next() became three functions, and the zero budgets
   became part of the walk.
5. *The port* (C++): a decoder returns the number of bytes it takes. More than it has
   means run again, and "refused" is more than any piece has. One number replaces
   the value, the two failures and the width.
6. *The benchmark* (harness): reading ahead to a 16 KiB page costs 1,044-1,074 Mcycles
   for two hours of playback with the kernel, to 28 KiB 953-996; 8 KiB 1,115; windows
   that do not end on a page cost more although they read less often. 28 KiB is what
   the state budget leaves. The walk's own work is then 4% of the cycles and 18% of
   the instructions. Stopped there: inlining the decoders by hand would take some of
   it, at the price of the two layers.
