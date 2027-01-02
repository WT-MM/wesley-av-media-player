# Transport stream reader: cursor, gather and seek

From an opened file to the bytes that a decoder is given, and where a seek
starts. `seam.hpp` is the interface, `reference.hpp` is this text as code.
Which program and which streams are played, and everything else that the open
decides, stays as it is.

## What is read
1. A file of 188, 192 or 204 bytes a packet. A packet that does not start with
   0x47 is lost sync: the next packet is at the first 0x47 that is followed by
   another one packet later (or by the end of the file), searched for 4 MiB.
2. Of a stream, these packets count: its PID, no transport_error_indicator, a
   payload, and not the packet before it once more (same counter, same payload,
   no discontinuity_indicator). A repeated counter with other bytes is new data.
3. Its payloads, one after the other, are its PES packets. A PES header may run
   over several packets. One that does not parse costs its own PES packet and
   nothing of the unit before it.

## What is given
4. H.264 and HEVC: one access unit, cut where the standards say, wherever a PES
   ends; length prefixes of four bytes instead of start codes, no zeros after a
   NAL unit. MPEG-2 and sound: the payload of one PES packet, unchanged. What
   has no byte for a decoder is no unit, and neither is the last PES packet of
   MPEG-2 or sound if the file ends before the length that it states.
5. A unit starts with its first start code. A zero in front belongs to it, but
   not across the start of a PES. Every 00 00 01 is a start code, also one right
   behind another.
6. The time of a PES belongs to the first unit that begins in it. Others have no
   presentation time and keep the decode time before them. Times are unwrapped
   and count from the origin that the open found.
7. `cold` is an IDR, CRA or BLA picture, an H.264 recovery point with no pictures
   to wait for, or an intra picture of MPEG-2 with its sequence header. H.264 and
   HEVC need no parameter sets in it: the decoder has those that the open found,
   and a stream that was copied out of an MP4 has them at IDR pictures only.
   `keyFrame` is that or the random_access_indicator of its PES.
8. Units with holes are given as they are, and the decoder judges them, but for
   two kinds of picture. One that nothing refers to is left out if packets were
   lost in it or right behind it, and so is one without a time if they were lost
   since the last one that was given. If H.264's frame_num then says that a picture is missing that others may
   need, the next one says `referenceMissing`; without a loss its numbers are not
   looked at, since some encoders write them wrongly.
9. The bytes are valid until the next call for the same lane.

Not covered: the two field pictures of an H.264 frame are two units here. In one
PES the second has no time, and with one PES each every field would be shown as
a picture. No release gets that far: VideoToolbox has no hardware decoder for
H.264 that may contain fields, so mpv plays it from the start. A build with the
FFmpeg stage does (its plan goes on to VideoToolbox's software decoder). Before
that ships, such streams have to be refused or their fields paired.
`field_pictures.py` writes both kinds.

## Seeks
10. A seek starts at a cold unit that is not after the target while the next
    cold one is, or at the first cold one if all are after it. To a key frame: at
    the next one if that is nearer. If the clock steps back where recordings were
    joined, every unit with that property will do.
11. Video starts exactly at that unit, wherever in the file its packet lies.
    Sound starts with the first PES at or after the PES that the unit begins in.

## Failure
12. A call that failed or was cancelled can be made again and goes on as if
    nothing had been. No read starts after cancellation was raised.
13. A recording that is still being written plays up to where it ended at the
    open. A file that got shorter, or was written to without getting longer,
    fails with FileChanged, at the latest at the next unit. No unit is given that
    was read after the change.
14. Limits: 8 MiB a unit, of 65,536 PES packets at most. Memory of a lane: its window and
    its largest unit. Nothing is allocated for a unit that is no larger than one
    before it.

## Budgets
Per second of film, kernel included, against `floor` in `bench.cpp`:
instructions at most twice, bytes read at most twice (each lane has to look at
every packet). A seek in a film of two hours: at most 20 reads besides those of
the part from the key frame to the target.

## Inputs
2 to 80 Mbit/s, H.264, HEVC and MPEG-2, 188/192/204, one and three programs,
sound that starts late, PES packets that end anywhere, and `damage.hpp`: lost,
marked, repeated and wrong packets, missing and extra bytes, a hole of zeros,
new counters, clocks that jump, a start and an end anywhere. A read that fails
once, and a caller that stops, at every read there is.
