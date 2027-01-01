# Design A: a walk over one window (version 1, before any code)

## What the walk needs from the file
Per Cluster child at most 25 bytes: an element header (12) and a Block head (11),
plus a lace header when its track is selected. Everything else is skipped by size.
So the unit of reading is a window, and the unit of decoding is a number at an
offset: a track number, an ID, a size, a lace size are all the same variable-length
integer, and it is decoded in one function.

## Data
    Walk (caller's memory, one object)
      file        read callback, cancel callback, context        set by init
      limits      as given                                       set by init
      tracks[64]  as given, and how many                         set by init
      place       at, end, outer, level, stamp, left             the walk itself
      window      base, length, bytes[16 KiB + 16]               what was read last
Hot state is `place` (48 bytes). `next` works on a copy of `at` and `left` and
stores them only when a child is finished: that is the whole of "any result but OK
leaves the walk before the child".

`level` says what `at` points into, so that no impossible mix can be written:
    Segment       between Clusters; end == outer
    LoneCluster   CLUSTER_DATA; end == outer
    Cluster       a Cluster of a Segment; end <= outer
    OpenCluster   the same, of unknown size; end == outer
`stamp` is where the Timestamp of this Cluster was found; any other one is the
second. `left` is the element budget of this Cluster.

END needs no state: it is at == end == outer, and stays so.

## Who owns what
The window belongs to the Walk and is lent to nobody outside. `need(at, n)` makes
n bytes at `at` present; what is taken from them are numbers, never a view that
outlives the next `need`. Frames and the event belong to the caller and are written
in place: lace sizes go straight into frames[i].size, and a second pass turns them
into ranges. No array on the stack.

## When a read happens
Only in `need`, and only when the bytes are not in the window. It keeps the tail
that it already has (under 12 bytes), and reads ahead to the end of the 16 KiB page
of the file, never past `outer`. Checks cancellation before every callback. A read
that fails is repeated once with exactly the bytes that are missing, and only that
one can fail the walk. A short read just leaves the loop one turn longer.

## Errors
One enum: Cancelled, Io, Invalid, Limit, returned by every function that reads or
judges. Nothing is caught on the way except the failed read-ahead. `next` turns it
into the status.

## Order
next:    cancelled? -> at == end -> budget -> header -> by level
child:   A3 -> size, head, track, lace       A0 -> fields, then the same judge
         anything else -> skipped
cluster: header -> search the Timestamp (normally the first child) -> event
Block and SimpleBlock share head (with the mask of reserved bits as the only
difference), track and lace.

## Minimum state, and why
at/end/outer: a position and two ends are needed by any walk that reports a Cluster
and returns. level and stamp: two rules of the contract depend on them. left: the
budget is per Cluster, not per call. The window could be dropped between calls
without changing one event; it stays because a page holds the next few children.
