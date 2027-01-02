# Product design

This document is the version-controlled source of truth for WAM's interface.
It records the product intent and the design constraints that should govern new
surfaces, controls, and interaction changes.

## Product purpose

WAM opens, plays, transforms, captions, and exports audiovisual media in one
exceptionally fast cross-platform desktop application.

## Primary user

A media-heavy power user on macOS, Windows, or Linux who frequently watches and
lightly edits varied formats and expects immediate keyboard-driven control.

## Principles

These principles are listed in conflict-resolution order: when two principles
compete, the earlier one wins.

1. **The media is the interface.** Playback content dominates; chrome stays
   compact, translucent, and temporary.
2. **Responsiveness is visible quality.** Controls react immediately, animation
   stays brief, and decorative work never competes with playback performance.
3. **Complexity appears on demand.** Editing and advanced tools are easy to
   summon, easy to dismiss, and never permanently shrink the viewing surface.
4. **Native does not mean old-fashioned.** Keep platform conventions that aid
   familiarity while removing boxed toolbars, heavy borders, and ornamental
   UI.

## Success criterion

From the empty player, a user can open or drop media in one action. During
playback, the content becomes visually primary again after three seconds without
pointer movement, or immediately when the pointer leaves the player window.

## Explicit exclusions

- Do not place persistent onboarding copy over the empty player.
- Do not keep editing panels open when they are not needed.
- Do not use decorative accent color to create hierarchy.
- Do not imitate legacy desktop toolbars or bordered control strips.

## Learned constraints

- **2026-08-10 — Default to a considered light appearance, with dark mode
  available as an explicit option.** A dark-first player feels unnecessarily
  heavy outside the media itself.
- **2026-08-10 — Playback controls must be slim, translucent, borderless, and
  quick to fade when attention returns to the media.** Large or persistent
  chrome makes the viewing surface feel smaller.
- **2026-08-10 — Avoid blue as WAM's default accent and keep neutral surfaces
  dominant.** Blue felt generic and visually disconnected from the restrained
  player.
- **2026-08-10 — The empty player uses one faint icon without instructional
  text, and that icon must not be a play triangle.** The state is waiting for
  media input, not offering playback; an audiovisual or import mark communicates
  the correct action.
- **2026-08-11 — Playback chrome disappears immediately when the pointer leaves
  the window and after three seconds without pointer movement even while the
  pointer remains inside.** Pointer location alone is not attention, so idle
  chrome must never keep covering the media.
- **2026-08-11 — The floating playback palette can be dragged out of the way,
  and the timeline supports direct click-and-drag scrubbing.** This preserves
  the QuickTime-style ability to protect important parts of the frame while
  retaining precise seeking.
- **2026-12-24 — One line of hint text may appear under the empty player's
  icon while the pointer is over the window or the open action has keyboard
  focus.** At rest
  the empty player is still the icon alone. Chosen over a permanent button.
- **2026-12-24 — Volume, track and other on-video readouts are white text with
  a strong dark outline, and no card.** A hairline outline vanished over white
  shots; a card covered the picture.
- **2027-01-01 — What the end of a video does is one three-way choice near the
  top of Preferences: Stop, Play next, Loop. Stop is the default.** The owner
  expected the last frame to stay, and did not find the old checkbox near the
  bottom. The full sentences ("Stop on the last frame") are the buttons'
  spoken names; the short words keep the row in the style of Appearance.
- **2027-01-01 — "Loop This Video" is the only name for repeating one file, and
  there is no "Repeat Off".** The menu shows a mark when this window repeats
  and none when it does not, so it cannot contradict Preferences: it starts
  from that choice, may differ for one window, and follows the next choice
  made there. A queue built by hand plays through whatever Preferences says.
- **2027-01-01 — A loop is edited where it is drawn: its ends are grips on the
  timeline, and a right-click sets either end.** No button was added to the
  transport. The grips lie outside the loop, so a press inside the band, or a
  little way off it, still scrubs, and the ends of a very short loop stay
  apart. A click on a grip seeks there; only a drag moves the end. The time shows while an end is dragged, pointed at or focused.
- **2027-01-01 — A loop is kept with its file, and the picture says so when it
  comes back.** A loop nobody remembers setting would otherwise look like a
  fault. It holds only what plays into it: a file opened past its end plays on.
- **2027-01-01 — A file opens upright, every time. Remembering how it was
  turned is an option beside volume and speed, off by default.** The owner:
  "rotation let's start fresh but have the option in our settings to persist
  rotation". A turn is a way of looking at something once; a file that opens on
  its side for a forgotten reason looks broken. Opening the same file again in
  the same window counts as opening it; what WAM reopens by itself does not.

## Playback palette verification

The scrubber's frame-pacing and exact-release contract has deterministic Qt
Quick Test coverage in `tests/tst_scrubber.qml` (ctest `qml_scrubber`). The project does not yet have
a full playback-palette Qt Quick Test target, so palette integration changes
must also include these deterministic manual checks:

1. Move the pointer over the player, leave it still over the video and then over
   the palette, and confirm the palette begins hiding at three seconds in both
   cases while playing and paused.
2. Move the pointer out of the player and confirm the palette reaches zero
   opacity immediately; move it back and confirm the palette reappears.
3. Hold and drag the timeline for longer than three seconds. Confirm the palette
   stays visible, its time label and handle track the pointer continuously, and
   native preview follows rapidly at frame cadence without duplicate stationary
   requests, then playback lands at the exact release position. Repeat by
   clicking three distant points on the track and with Left/Right, Home/End, and
   Page Up/Page Down while the timeline has keyboard focus.
4. Drag from empty palette chrome and confirm the complete palette follows the
   pointer. Start the same gesture on the timeline, volume slider, and every
   button and confirm the palette itself does not move.
5. Drag the palette against every window edge, then shrink and expand the
   window. Confirm all of the palette stays inside the safe viewing area.
6. Open Quick Edit and leave the pointer still inside the window for three
   seconds. Confirm the playback palette still hides while the editor remains
   open, then move the pointer and confirm the palette reappears without moving
   or closing the editor.
7. Set a loop (L twice), then drag each end of its band, also past the other
   end and off the track. Confirm the time follows, the other end stays, and a
   press between the ends still scrubs.
