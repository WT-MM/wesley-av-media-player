# Design

## What costs today
At 8 Mbit/s, 62 % of the time is one function that looks for start codes byte by
byte, and it runs twice over every picture (`nextAnnexBNal`, to size the repack
and to do it). The rest: the third read of the same bytes, a window of 64 KiB
that is filled with zeros for every unit, and three `fstat` per unit.
A seek first probes the clock at up to 512 places from the start of the file,
then scans what is between two of them.

## The reader
`UnitReader` (mpegts_units) gives the units of one PID with their bytes.

    window -> packets of the PID -> PES header -> one buffer -> cut -> unit

- The buffer starts with the unit that is being put together. A packet's payload
  is copied to its end and the new bytes are searched for start codes there, once,
  with `memchr`. In one piece of memory no start code, NAL header or zero can be
  split, so there is no state for that.
- The search leaves a list of NAL units. From it the builder writes the decoder's
  block: sizes are known, nothing is searched again. Copies: into the window, into
  the buffer, into the block.
- A PES packet is a mark on a place in the stream with its time. A unit takes the
  time of the last mark at or before its first byte, if nobody took it. Sound and
  MPEG-2 are cut at the marks, H.264 and HEVC where a NAL unit starts a picture.
- A packet is taken whole or not at all, and everything that can fail comes before
  the first change of state. That is what makes every call repeatable.

So the gather is gone, and with it the two rules that disagreed on which packets
count, the packet offsets in a sample, and the grid to which a start was snapped.

## Two lanes, two readers
Sound and picture of the same moment are 0.2 to 1 second apart in the file. One
pass for both needs a queue of that length (10 MB at 80 Mbit/s) and a rule for a
lane that runs ahead. The second pass costs 0.4 Minstr a second at 8 Mbit/s and
reads from the page cache. Not worth it, and not close: no second design.

## Seeks
No index. The clock is a function of the place in the file, so the place is found
by interpolation between two known clocks, with a bisection step every other time
for streams that are not even. The target of that search is a window of one second
that ends one second before the picture that is wanted. From there the reader runs
to the target and remembers the last cold unit. If there is none it goes back two,
four, eight seconds and reads only what it has not seen. Nothing is kept between
seeks, so there is nothing to lock.
It stops at the first unit that is decoded after the target: no later one can be
shown before it.

## A recording that is still being written
The file is the one of the size it had at the open. It may grow; then the bytes
in front are still the same. It fails when it got shorter, or was written to
without growing. The last unit may be cut off: sound that misses its end is left
out, as in any file that ends in the middle.

## Shared with Matroska
Once, in `read_window.hpp`: the window over a `SeekableByteReader` (exact retry,
no read after a cancel, small reads around a place that cannot be read) and the
status it returns. Its size is a parameter, because Matroska skips most of a file
and a transport stream is read whole. In `byte_source`: file, identity, growth.
Not shared, on purpose: walking, damage, time stamps, seeks. They only look alike;
a base for both would have a hook for every line that differs.

## Left alone
The open's own scans, because perf/native-reach is changing them. They use the
same window and the same packet walk.
