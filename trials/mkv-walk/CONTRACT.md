# The Matroska walk

Given the byte range of a Cluster, or of a run of Segment children, report every
Block of the selected tracks: where its frames are, and what its header says. No
payload is delivered; callers read frames themselves. `mkw.h` is the seam.

Today this is the Cluster and Block part of `src/media/matroska_ebml.cpp`. Its
callers, all through `beginClusterChildCursor` and `parseClusterChildAt` unless
noted: playback (`readNextRaw`, matroska_demuxer.cpp:3137), seeks (`scanTrack`,
:2928), rebuilding a missing index (:3003), admission of audio (:1260) and of VP8/VP9
(:844), and subtitle loads (matroska_subtitles.cpp:486, :587, through `parseDocument`).

## Calls
- `init` borrows the callbacks and copies limits and tracks. Over 64 tracks: LIMIT.
  The state is zeroed memory, aligned to 16, that is not moved afterwards. Nothing
  has to be released.
- `enter` starts at `offset` and forgets where the walk was. Bytes already read may
  be kept: they belong to the file, whose identity is the caller's to check. A range
  that is not inside the file: INVALID. It reads nothing.
- `next` returns OK with one event, END, or a reason. `out` is written whole, and only
  with OK, so nobody has to zero it; a field that does not apply is 0. `frames` holds 256 entries and is written
  only up to `frame_count`; both belong to the caller.
- Any result but OK leaves the walk before the child it was reading. Calling again
  tries that child again: CANCELLED and a passing IO then go on without losing or
  repeating an event, a lasting fault returns the same status, END stays END.

## Scopes
- CLUSTER_DATA: the range is one Cluster's data. A Timestamp is an ordinary child
  that reports nothing.
- SEGMENT_DATA: the range is Segment children. Each Cluster first reports a CLUSTER
  event with its Timestamp, then its Blocks, in one pass and in file order. If the
  Timestamp is not the first child, child headers are read on until it is found, and
  then the walk starts at the first child. None in the Cluster, or two: INVALID.
  Other children are skipped by size, unread.
- A Cluster of unknown size (only here) ends before the first child whose ID belongs
  to a Segment or a document: SeekHead, Info, Tracks, Cluster, Cues, Chapters,
  Attachments, Tags, EBML, Segment; or at the end of the range.

## What is refused, in this order
First come, first reported; within one element, top to bottom.

**Element header**, inside its parent's range: ID of 1-4 bytes, in its shortest form,
data neither 0 nor all ones, except the byte 0x80 which is a legal ID; size of 1-8 bytes,
any width, all ones meaning unknown; data ending inside the parent. Else INVALID.

**Cluster child**: over the element budget: LIMIT. An element, at any depth, is charged once
its header is read, so damage in a header comes first. A child that is not finished is
not charged: a repeated call has the same budget. The search for a Timestamp has one of
its own, as large, since the walk meets the same elements again. Size wider than `max_size_width`, unknown size, or one of
the ten IDs above: INVALID. In SEGMENT_DATA a second Timestamp: INVALID.

**SimpleBlock (A3)**: whole element over `max_block_bytes`: LIMIT. Then track number
(1-8 bytes, all ones is a number, 0 is INVALID), 16-bit signed time, flags: INVALID if
cut short, if a reserved flag is set (0x70), or if no payload byte follows. Track not
declared, or laced where the track forbids it: INVALID, also for tracks that are not
selected. A track that is not selected ends here: no event, and its lace is not read.

**BlockGroup (A0)**: size as above. Every child is read before the Block is judged; each
counts in the budget, then its size width, then unknown size. Block (A1), once: size,
head as above with reserved flags 0xF1. BlockDuration (9B) and DiscardPadding (75A2),
once, at most 8 bytes, empty is 0, the second signed by its own width. ReferenceBlock
(FB): over `max_references` is LIMIT before its value is read. CodecState (A4), once,
over `max_codec_state_bytes` LIMIT. BlockAdditions (75A1), once. Anything else is
skipped. Then: no Block INVALID; more than one reference and one of them 0 INVALID;
then the track, then the lace. A second one of what may come once is INVALID.

**Lace**: count byte 0, or more frames than `max_frames`: LIMIT. Fixed: must divide and not
be empty, else INVALID. Xiph: sizes cut short INVALID, over the track's `max_frame_bytes` LIMIT
as soon as the sum shows it. EBML: first size and signed differences; a size that is not positive
INVALID, over the cap LIMIT. After all stated sizes: a zero Xiph size, or no byte left for
the last frame, INVALID; last frame over the cap LIMIT. Unlaced: one frame, same cap.

**Segment child**: header and size width as above; EBML, Segment, an ID shorter than 4 bytes
other than Void (EC) and CRC-32 (BF), or unknown size on anything but a Cluster: INVALID.

## Events
`offset` is the SimpleBlock, BlockGroup or Cluster element itself; callers use it as
the Block's identity. KEY is the flag of a SimpleBlock, and "no references" for a group.
`relative_time` is as stored. Frames are in file order and contiguous.

## Reads and cancellation
- At most 64 KiB, never empty, never past `size`. `size` does not change; noticing that
  a file changed is the caller's job (it has the descriptor).
- A short read is not an error: ask for the rest. 0 or less is.
- A byte the walk did not need must not be able to fail it. An unreadable sector in a
  skipped frame must not stop playback, so a read-ahead that fails is repeated with
  exactly the bytes needed.
- No read starts after cancellation was raised. A call in which it is raised may
  still return its event; the next one returns CANCELLED.

## Limits and why
| limit | the app's value | reason |
|---|---|---|
| `max_frame_bytes` | 8 MiB video, 256 KiB audio, 64 KiB text | what callers allocate for a frame |
| `max_block_bytes` | 64 MiB (512 MiB for subtitles) | a lying size in a damaged file |
| `max_elements` | 1,000,000 per Cluster | a file of empty elements; bounds time |
| `max_frames`, `max_references` | 256, 16 | fixed tables; one byte counts a lace |
| `max_codec_state_bytes` | 256 KiB | as for CodecPrivate |
| `max_size_width` | EBMLMaxSizeLength, 1-8 | the document states it |

## Callers need this; today's code merely does that
Needed: everything above. Not needed, and not compared:
- Four one-field reads per header; no payload byte read for a skipped track; at most
  256 bytes per step (tests/matroska_ebml_test.cpp:1491-1690 pins these; they become budgets).
- **Today's code differs** in SEGMENT_DATA: it validates a whole Cluster before reporting
  from it, so a damaged Cluster reports nothing. Its lace reader looks 256 bytes ahead, so a
  bad byte there can fail it. The checker allows both for today's code only.
- The exact element at which SEGMENT_DATA runs out of its budget. Today one budget covers
  the whole file in a subtitle load.
- Reader identity, moved-from cursors, size() changing, reference values, CodecState's
  range, the size of the element: no caller uses them.

## The C++ that ships
One header and one source in `wam::media::matroska`, taking `SeekableByteReader&`,
`CancellationToken`, limits and tracks, with `enter` and `next` as in `seam.hpp`, all
noexcept. In the trial it may use the structs of mkw.h directly; they get the app's
names later. `SeekableByteReader::readAt` is all or nothing. The object is movable
or not, as it likes; callers keep it in place.

## Budgets (checked by `run.sh`, against the floor)
No allocation; state at most 32 KiB; stack at most 8 KiB; no copy of 256 bytes or more; reads
at most twice the floor's, bytes at most four times. The floor is every byte the walk needs,
one read for each 16 KiB page that holds any. Blood's `@budget` takes the same zeroes.
