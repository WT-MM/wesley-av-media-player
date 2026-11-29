# Accessibility

What WAM exposes to VoiceOver and other assistive clients, how it behaves
with the keyboard alone and under the system accessibility settings, how each
of those was checked, and what is still missing.

## Why the controls used to be invisible

An earlier UI-automation pass saw WAM's menu bar through System Events but
none of the in-window controls. The QML already carried `Accessible.*` names
on most buttons, and Qt's accessibility does activate on a client's first
query, so neither of the usual suspects was the cause. Measured with a
read-only `AXUIElementCreateApplication(pid)` walk of a renamed test copy of
`main` (`e1fa428`), parked and backgrounded through the test seams:

| state of the chrome | AX elements in the app | transport controls |
|---|---|---|
| faded (idle 3 s, or window not key -- i.e. *any* time an external tool looks) | 8 | 0 |
| held up (`controls:0:1` seam) | 21 | 10 |

The cause is the auto-hiding chrome. `FloatingControls` sets
`visible: opacity > 0` and fades to opacity 0 whenever the pointer is not
moving over a key window. Qt's `QAccessibleQuickItem::state()` reports an item
that is not visible *or whose own opacity is zero* as `invisible`, and the
Cocoa bridge (`qcocoaaccessibility.mm`, `shouldBeIgnored`) drops an invisible
interface together with its whole subtree. A tool that has to run while
another app is frontmost therefore always found the window empty, and a
VoiceOver user lost every control three seconds after the pointer stopped.

Three smaller causes sat behind it:

* The video item had `Accessible.name` but no role; `NoRole` maps to
  `NSAccessibilityUnknownRole`, which the bridge ignores.
* At compact widths the only volume slider lives in a hover flyout, so it was
  never in the tree at all.
* Toggle buttons and preset chips reported no on/off value: AppKit publishes a
  value only for a *checkable* element, and `AbstractButton` overwrites the
  accessible `checkable`/`checked` with its own (false) properties whenever
  accessibility activates, so QML bindings on `Accessible.checked` lose.

Ruled out, with the same tool: the native video layer (it is a *sibling
below* Qt's `QNSView`, not a cover over it), the custom window chrome (the
traffic lights and Show in Finder were reachable throughout), and
`QT_ACCESSIBILITY` / activation (the AX API answered and `QAccessible` was
active).

## What is exposed now

`WindowManager.accessibilityActive` follows `QAccessible::isActive()`. While
an assistive client is reading, the faded transport stays in the tree at an
opacity of 0.001 (no visible ink; `0` would be pruned), and a press guard
over the faded bar makes sure nothing unseen can be clicked. Keyboard or
VoiceOver focus on a transport control holds the chrome up like a hovering
pointer; mouse-reason focus (after a scrub) does not. Faded, the scrubber
follows whole seconds only, so the cost is one value update per second, and
only while a client is active.

Same window, same geometry (900x506), real AX walk:

| | main | this branch |
|---|---|---|
| chrome faded | 8 elements, 0 transport controls | 23 elements, all 12 transport controls |
| Quick Edit open | 37 | 40, with radio values |

The window's reachable tree (in-process dump, `accessibility_tree`):

* **Playback controls** (group): Playback position (slider, value spoken as
  "0:11 of 0:30"), Mute (checkbox), Volume (slider, "100%", or "100%, muted"),
  Skip Back / Play-Pause / Skip Forward, Playback speed (button carrying the
  current rate), Show/Hide captions, Quick Edit, Vivid Boost and Theater Dim
  (checkboxes), Enter/Exit Full Screen.
* **Video** (image): description is the title and state ("fixture.mp4,
  playing").
* **Show in Finder** (titlebar), the subtitle line (static text, the cue
  itself), the speed panel (dialog "Playback speed": Speed slider with "1.5×"
  as its value, six radio presets), the **Quick Edit** group (every button,
  the export speed slider, radio groups for speed, format, crop aspect and
  appearance, the pitch switch, and a named scroll bar), the **Crop
  rectangle**, and the Preferences window (radio presets, spin box,
  checkboxes).

Names come from the command registry (`qml/PlayerActions.qml`) wherever a
control runs a command, so a button and its menu item cannot drift apart
("Skip Back 5 Seconds", "Vivid Boost", "Exit Full Screen").
`accessibility_tree` asserts every visible registry command is reachable as a
window control or a menu item; Volume Up and Volume Down were in neither, so
they are now in the Playback menu.

Values: Qt answers `AXValue` with the raw number and has no
`AXValueDescription`, so VoiceOver would read the scrubber as "10.07" and the
speed slider as "0.5". `macos_window_chrome::installAccessibleValueDescriptions()`
attaches `-accessibilityValueDescription` to Qt's `QMacAccessibilityElement`,
returning a control's `accessibleValueText` property. It reads the element's
`axid` ivar; both names are Qt internals, so the hook checks the class, the
ivar and its type encoding, and stands down (numbers only) if a future Qt
renames them.

Actions: the scrubber's Increase/Decrease seek by the seek step; the volume
sliders' run the window's own Volume Up/Down commands (Slider's built-in
`increase()` would have moved the handle without changing the level); the
speed sliders' step a quarter octave. Press on every button runs the same
command as a click.

Announcements: a notice toast and the frame-step position readout
(`.` / `,`) are sent through `Accessible.announce`, which the bridge posts as
`NSAccessibilityAnnouncementRequestedNotification`. The volume OSD is not
announced: the slider already carries the value.

## Keyboard

With System Settings > Keyboard > Keyboard navigation on (Full Keyboard
Access), Tab from the picture reveals the chrome and walks it in visual
order -- position, Mute, Volume, Skip Back, Play, Skip Forward, speed,
captions, Quick Edit, Vivid, Theater, Full Screen -- then wraps; Shift-Tab
goes back. With it off, Tab reaches text fields only, which is the macOS
convention Qt follows and native players share; every command still has a
key and a menu item.

* The focused button owns Space and Return (it used to lose Space to the
  window's Play/Pause shortcut); a focused slider owns the arrows.
* Escape in the transport hands focus back to the picture; Escape in Quick
  Edit closes it and returns focus to whatever opened it; Escape in the speed
  panel closes it and returns focus to the speed button; Escape in
  Preferences closes the window.
* Quick Edit scrolls the focused control into view; Adjust Crop gives the
  rectangle the keyboard: arrows move it by 1%, Shift-arrows resize it,
  Option for 10%, Escape finishes.
* Focus rings are drawn in the control's own glyph or label colour, so a ring
  has exactly the glyph's contrast against its own background (the old fixed
  grey ring was 1.9:1 on the light Play button and on the light Quick Edit
  sheet). Sliders, which had no ring at all, now have one.

## System settings

Read live from `NSWorkspace` (`accessibilityDisplayShould…`, re-read on
`NSWorkspaceAccessibilityDisplayOptionsDidChangeNotification`) and exposed on
`appHost`:

* **Reduce Motion**: the Quick Edit sheet dissolves instead of sliding; press
  and scrub scale effects are off; the window zoom (Fit to Screen, Actual
  Size, Fill Screen) lands in one step. Opacity fades stay: a dissolve is
  what Apple's guidance substitutes for motion.
* **Reduce Transparency**: the transport, volume flyout, speed panel,
  titlebar band, toast and dark Quick Edit sheet become opaque.
* **Increase Contrast**: secondary text and tracks go to full white, glass
  panels get a hairline edge, focus rings thicken to 3 px, the bare OSD text
  gets a solid outline.
* **Differentiate Without Colour**: a selected chip whose fill is only a
  faint tint also gets a hairline (toggles were already a luminance
  inversion, not a hue).
* **Text size**: macOS offers third-party apps no system text-size setting;
  subtitle size follows the caption style below.

### Contrast, measured

`accessibility_contrast` grabs the window's own QML scene (with the video a
transparent hole on the layer route) and composites it over a pure white and
a pure black picture, the two extremes any video can put behind the glass.
For every button, checkbox and radio in the tree, and for the time labels and
title, it takes the region's dominant colour as background and the fifth
most distant pixel as ink, and requires 4.5:1 for text and 3:1 for glyphs.
Lowest results (light and dark appearance give the same transport values;
the transport is always dark glass):

| arm | lowest | where |
|---|---|---|
| default | 5.95:1 | Show in Finder chevron over white |
| default | 6.93:1 | elapsed/duration labels over white |
| dark Quick Edit | 8.89:1 | selected export chips over white |
| Increase Contrast | 5.95:1 | chevron over white |
| Reduce Transparency | 8.24:1 | chevron (independent of the picture) |

The earlier report of a low-contrast "Off" in a closed ComboBox in dark mode
has no source on this branch: WAM has no ComboBox. The only "Off" is the
native Subtitles > Off menu item, which AppKit draws.

## Captions

Text subtitles follow System Settings > Accessibility > Captions through
`MediaAccessibility` (`MACaptionAppearance…`, re-read on
`kMACaptionAppearanceSettingsChangedNotification`): text colour and opacity,
background (behind the characters), window (the box around the caption),
relative size, edge style and font. Each attribute is applied only when the
style's "Allow video to override" is off for it
(`kMACaptionAppearanceBehaviorUseValue`): WAM's own white-with-outline look is
the "video's" styling, so a user on the default style sees no change.
`accessibility_captions` forces a style through the seam and checks the
rendered cue's colour, box and size.

Not covered: bitmap subtitles (PGS, VobSub) are pictures and keep their own
look; the caption *display type* ("always show captions") does not turn
captions on.

## How this was checked

* `ctest -R accessibility_` (label `gui`), all three through
  `WAM_TEST_WINDOW_SCRIPT` with no Accessibility or Screen Recording grant:
  * `accessibility_tree`: the reachable tree, pruned and flattened by the
    bridge's own rules (`axtree`), faded vs held; role + name on every
    interactive item; names unique per container; slider values, value text
    and Increase/Decrease; checkable toggles and radios with the right state;
    actions run through `QAccessibleActionInterface` (`axaction`) and their
    effect on the player; registry coverage; announcements (`axon` traces
    them before handing them to the platform); Tab order, wrap, Shift-Tab and
    every Escape focus return (`press`, `focusreport`); crop by keyboard.
    Keyboard navigation is switched on for that process only
    (`WAM_TEST_FULL_KEYBOARD_ACCESS`, `QStyleHints::setTabFocusBehavior`).
  * `accessibility_contrast`: above, default / dark / Increase Contrast /
    Reduce Transparency, the last two forced through
    `WAM_TEST_ACCESSIBILITY_DISPLAY` -- the machine's System Settings are
    never written.
  * `accessibility_captions`: above.
* By hand, a read-only `AXUIElementCopyAttributeValue` walk of a renamed,
  ad-hoc-signed copy (`WAMAx`, `com.wesleymaa.wam.axtest`), launched
  backgrounded and parked off screen: the before/after counts above,
  `AXValueDescription`, and `AXValue` on toggles and radios.

## Known gaps

* **Nobody has listened to it with VoiceOver.** Everything above was checked
  through the AX API and Qt's accessibility interfaces, not by ear; speech
  order, verbosity and the announcements' timing are unverified.
* The window zoom honours Reduce Motion straight from `NSWorkspace`, so the
  seam cannot force it and no test covers it.
* Show in Finder lives in the titlebar band, outside the Tab chain: reachable
  by VoiceOver and the AX API, not by Tab, and it has no menu item.
* Width-gated controls: below 480 pt the speed button and Theater Dim leave
  the bar (below 420 pt, Vivid Boost too). Vivid and Theater stay in the View
  menu; playback speed then has no keyboard or VoiceOver route at all.
* In a short window the lower Quick Edit sections are beyond the window's
  edge, where AppKit's tree leaves them out; a VoiceOver user scrolls them in
  with the sheet's named scroll bar (Tab scrolls by itself).
* The `AXValueDescription` hook depends on Qt internals (guarded; it degrades
  to numbers, not to a crash).
* Subtitle cues are exposed as static text but not announced as they change.
* The QML error dialog and the native open/save panels were not inspected.
