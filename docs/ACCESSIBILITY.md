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
pointer; focus a mouse press left there (after a scrub) does not, also once
Qt or a closing panel has handed it back (`qml_floating_controls`). Faded, the scrubber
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
  current rate), Quick Edit, Subtitles, Vivid Boost and Theater Dim
  (checkboxes), Enter/Exit Full Screen.
* **Video** (image): description is the title and state ("fixture.mp4,
  playing").
* **Show in Finder** (titlebar), the subtitle line (static text, the cue
  itself), the speed panel (dialog "Playback speed": Speed slider with "1.5×"
  as its value, six radio presets), the **Quick Edit** group (every button,
  the export speed slider, radio groups for speed, format and crop
  aspect, the pitch switch, and a named scroll bar), the **Crop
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
announced: the slider already carries the value. The error dialog's message
is announced assertively (playback did not continue).

### Audio, queue and playback commands

Use Control-F2 (Fn-Control-F2 on keyboards that use F2 for brightness) to
focus the macOS menu bar. Arrow keys navigate menus and Return chooses the
focused item. AppKit supplies the menu item roles, keyboard highlight and
system contrast. Each checkmark follows the state of the active player or
the selected output device.

| Control | Keyboard and VoiceOver |
|---|---|
| Audio tracks and delay | Audio lists tracks by name with a checkmark on the active track. A cycles tracks. J and K adjust delay where supported. The on-screen track or delay readout is also announced. |
| Output device | Audio > Output Device names the system default and available devices. The selected route is checked. A disconnected selection is listed with its connection status. |
| Queue | Q or View > Queue opens a named group and focuses the list. Each entry has its title, position in the queue, playing and selection state, and a Press action to play it. Up/Down selects, Return plays, Delete removes, and Option-Up/Down reorders. Assistive clients can reach Remove on unhovered rows. Add, Shuffle, Clear and Close have named buttons. |
| Chapters | Playback > Chapters checks the current chapter. Command-Shift-Left/Right moves between chapters and announces the destination. The position slider describes the chapter under the playhead. |
| Go to Time | Command-J focuses the selected current time in a named text field. Tab moves between the field, Cancel and Go. Return submits. Invalid input keeps focus in the field and announces the accepted formats. |
| Media Info | Command-I opens the report with reading focus on Media details, a selectable, read-only text field. Its text includes section names, labels and values. Tab reaches Copy and Close. |
| Loops | Playback > Loop has every loop command, and L (set start, set end, clear) shows beside the one it does next. Each result is announced, including refusal of a short loop and a remembered loop coming back. The position slider retains the active endpoints in its description after the readout fades. While a loop is set its ends are two more sliders after the position, Loop start and Loop end, with their times as values: Left/Right or Increase/Decrease moves one by a tenth of a second, Shift-Left/Right by a second. The timeline's right-click menu (Loop From Here, Loop To Here) does the same as the menu bar's Set Loop Start and Set Loop End at another time. |
| When a video ends | Preferences, second section: three radio buttons named in full ("Stop on the last frame"). Playback > Loop > Loop This Video and Playback > Repeat All carry a checkmark for the active window. |
| Screenshots | File offers Save Screenshot (Command-Option-S) and Copy Screenshot (Command-Option-C). The notice reports the result. Unavailable commands carry their reason in the menu. |
| Rotate and flip | View offers Rotate Left/Right (Command-L/R) and Flip Horizontal/Vertical (Command-Shift-H/V). Flip items report their checkmarks. Commands announce the resulting orientation, also available in the Video description, which says so as well when a remembered turn comes back. |

A notice that offers something to do ("Resumed at 18:42", Start Over) is
announced with its action, which is the first Tab stop from the picture. The
notice stays while the action has focus; Escape dismisses it.

Escape closes Go to Time, Media Info or Queue and restores focus to the
control that opened it when that control is available. Queue rows, the time
field and the report have visible focus outlines. Increase Contrast strengthens
these outlines and panel edges and raises secondary text to the foreground
colour. Buttons honour Reduce Motion and dark panel backgrounds honour Reduce
Transparency. System caption scaling multiplies the Subtitles menu's size setting.

### Narrow windows

Below 480 pt the bar drops the speed button and Theater Dim (below 420 pt,
Vivid Boost too), and Subtitles moves too, so the narrow bar keeps
the button count it always had. A **More** button takes their place: its
menu carries Speed (six presets, the current one checked), Subtitles, Vivid
Boost and Theater Dim,
from the same registry commands, and is reachable by pointer, Tab and
VoiceOver alike. Escape closes it and returns focus to More.

### Panels taller than the window

Qt marks an item outside the window `offscreen` and the Cocoa bridge drops
it, so the lower half of Quick Edit in a short window (and of Preferences on
a short screen) did not exist for VoiceOver -- and VoiceOver can only scroll
to what it can see. A container that declares `accessibleKeepsChildren:
true` now keeps every descendant in the tree: `window_manager.cpp` installs
an accessible factory that builds a `QAccessibleQuickItem` reporting itself
on-screen for such items (Qt's own `QAccessibleQuickItem`, private header,
`Qt6::QuickPrivate`). Two Qt behaviours had to be met: Qt consults the most
recently installed factory first and Qt Quick re-installs its own with every
window, so ours is re-installed after each window WAM creates; and items
built while accessibility is already active get their interface during
construction, before their parent chain exists, so the container calls
`appHost.keepInAccessibilityTree(self)` once built and those interfaces are
rebuilt. VoiceOver's cursor moves keyboard focus, and the panel scrolls the
focused control into view itself.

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
* Show in Finder (the titlebar chevron) is in the Tab chain and holds the
  chrome up while focused; it is also File > Show in Finder.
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
* **Increase Contrast**: secondary text goes to full white, glass panels get
  a hairline edge, focus rings thicken to 3 px, the bare OSD text gets a
  solid outline. The slider tracks stay as they are: a whiter track hides
  how much of it is filled.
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
The played part of the timeline must stand out from the rest by 3:1 over
black (3.64:1, or 3.54:1 under Reduce Transparency), and so must the signs
on the Preferences steppers from their buttons.
Lowest results (light and dark appearance give the same transport values;
the transport is always dark glass):

| arm | lowest | where |
|---|---|---|
| default | 5.95:1 | Show in Finder chevron over white |
| default | 6.93:1 | elapsed/duration labels over white |
| dark Quick Edit | 8.89:1 | selected export chips over white |
| Increase Contrast | 5.95:1 | chevron over white |
| Reduce Transparency | 8.24:1 | chevron (independent of the picture) |

Quick Edit's two language choices (`LanguagePicker.qml`) are the only
ComboBoxes: named by their label, with the choice as their value. Space or
Return opens the list, and the closed box takes Up and Down. The open list has
every key but Tab: a letter goes to the next name that starts with it and never
reaches the window's commands. Closed, letters are commands as everywhere. A
ring in the text's colour marks the row the keys are on.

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

Bitmap subtitles (PGS, VobSub) take the two attributes that mean anything
for a picture: relative size (scaled about the cue's bottom centre) and text
opacity. Colour, edge and font are baked into the pixels and cannot be
changed.

**Prefer closed captions and SDH** (`MACaptionAppearanceGetDisplayType` ==
AlwaysOn): when a file asserts no default subtitle track, the open turns on
the one in the first of the system's preferred languages that has any, taking
a track labelled SDH / CC / for the hard of hearing before a plain one. Two-
and three-letter codes both match (`es`, `spa`). An SDH track that does not
state its language is the last resort; a foreign or forced one is never
picked (`SubtitleSources::accessiblePreferredId`, `sidecar_subtitles`).
Without a matching track nothing changes. This lives in the controller's default-track
policy (`PlayerController::applySubtitleDefaultPolicy`), which also no longer
leaves `captionsVisible` true with no track selected.

**Speaking subtitles.** While an assistive client is active and Preferences >
Accessibility > "Speak subtitles with VoiceOver" is on (the default; it does
nothing without a client), each new line is a polite announcement. A seek or
scrub lands on lines nobody watched arrive: the first line after any jump
(media time more than a second away from wall time at the current rate) and
every line passed over in a scrub are skipped, and nothing is spoken while
paused.

## How this was checked

* `ctest -R accessibility_` (label `gui`), all through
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
  * `accessibility_captions`: above, plus the SDH preference on an
    SDH-labelled Matroska track, on and off.
  * `accessibility_windows`: the generic rules over every window in the
    test's `WINDOWS` table (player, Preferences), each window's Tab walk and
    Escape; Preferences' named groups and headings.
  * `accessibility_panels` checks the queue, time field and media report through
    the Qt accessibility tree, keyboard focus on dismissal, chapter and loop
    feedback, screenshot results, audio track selection, device and flip
    checkmarks, and orientation. It forces Reduce Motion and Increase Contrast.
  * `accessibility_narrow`: the More menu at 460 pt.
  * `accessibility_error`: the error dialog (message present and announced,
    focus on OK, Escape dismisses).
  * `accessibility_speech`: lines spoken while playing, the line a seek lands
    on skipped, nothing spoken with the preference turned off -- through the
    Preferences checkbox's own accessibility action.
  * `accessibility_transcript`: a screen-reader walk. The main window's tree
    in reading order, one line per element as "name, value, role, state",
    in three states (idle and paused, playing with captions, Quick Edit
    open), diffed against `tests/accessibility/main_window.transcript`. A
    label change shows up as a diff; positions are masked. Rewrite it with
    `tests/accessibility_test.py --case transcript --update` when the change
    is intended.
* By hand, a read-only `AXUIElementCopyAttributeValue` walk of a renamed,
  ad-hoc-signed copy (`WAMAx`, `com.wesleymaa.wam.axtest`), launched
  backgrounded and parked off screen: the before/after counts above,
  `AXValueDescription`, and `AXValue` on toggles and radios.

## Known gaps

* **Nobody has listened to it with VoiceOver.** Everything above was checked
  through the AX API and Qt's accessibility interfaces, not by ear; speech
  order, verbosity and the announcements' timing are unverified.
* The window zoom reads Reduce Motion through the same seam as everything
  else (`zoomAnimationSeconds()`, asserted by `accessibility_contrast`), but
  `ui_fill` exercises the animated resize and restore with the test window
  parked. Its real on-screen placement is unverified.
* Bitmap subtitle scale and opacity follow the caption style, which no test
  checks: `ui_bitmaptransform` and `ui_trackmatrix` draw a PGS cue in the
  default style only, and nothing draws a VobSub one.
* The kept-in-tree factory and the `AXValueDescription` hook both depend on
  Qt internals (private header; Cocoa bridge class and ivar names). The hook
  checks and stands down; the factory is compiled against the Qt it ships
  with.
* Kept-in-tree items scrolled out of view report their real (off-panel)
  frame, so VoiceOver's highlight can sit outside the panel until focus
  scrolls it in; static text there is read but not scrolled to.
* The native open/save panels are AppKit's and carry no accessory views.
  The one context menu, the timeline's, opens by pointer only; every item in it
  is also in Playback > Loop.

## Checking a new window

Two other branches introduce windows: `feat/timeline-editor` (the Editor window,
a light-theme NLE with its own `Accessible.*` usage and `EditorActions`
registry) and `feat/pip-youtube-v2` (the PiP control strip, the Open URL
sheet and the YouTube section of Preferences). For a new window, add a row to `WINDOWS` in `tests/accessibility_test.py` -- the
window's title fragment (the `ax*`, `press`, `focusreport` and `grab` verbs
accept a player index or any part of a visible window's title, e.g.
`WAM Editor`) and the script steps that open it -- and, for a player-window
state such as PiP, a state in the transcript. What each must satisfy:

* **Every control** (tests/support/wam_accessibility.py `window_problems`):
  a role and a non-empty name; names unique within their group; buttons
  offer Press; checkboxes and radio buttons are checkable (bind
  `AbstractButton.checkable`/`checked`, put the binding back in `onToggled`
  -- `Accessible.checked` alone is overwritten by Qt); a slider has a value,
  an `accessibleValueText` in words, and Increase/Decrease wired to the same
  command its keys run. Qt Quick Controls' CheckBox/Switch ignore AppKit's
  AXPress: add `Accessible.onPressAction: toggle()` and write settings from
  `onCheckedChanged`, not `onToggled`.
* **Names from the registry**: a control that runs a command (`PlayerActions`
  or `EditorActions`) takes the command's `text`, and every command with a
  label is reachable as a window control or a menu item.
* **Keyboard**: with keyboard navigation on, Tab reaches every interactive
  element and wraps; Escape closes a sheet or popup and returns focus to the
  control that opened it; a focused button owns Space and Return
  (`Keys.onShortcutOverride`) and a focused slider owns the arrows, so a
  window shortcut cannot steal them. Focus rings use the control's own
  glyph/label colour.
* **Presence**: nothing the user can operate is pruned. An item at opacity 0
  is invisible to Qt's bridge; auto-hiding chrome (the PiP strip) must stay
  in the tree while `appHost.accessibilityActive`, the way the transport does
  (`fadedOpacity`). A scrolling panel sets `accessibleKeepsChildren: true`,
  calls `appHost.keepInAccessibilityTree()` once built, scrolls the focused
  control into view, and a new window type calls
  `installKeptInTreeFactory(window)` after creating its window.
* **Popups and dialogs**: `Popup`, `Menu` and `Dialog` take no `Accessible`
  attached properties (Qt warns and ignores them); name their content item,
  or use `Menu.title` / `Dialog.title`. The Open URL sheet's text field needs
  its name and Return/Escape; a dialog's message is announced if it reports a
  failure.
* **Settings**: colours from `appHost.reduceTransparency` /
  `increaseContrast` / `differentiateWithoutColor`, motion from
  `appHost.reduceMotion`; the Editor's light theme must pass
  `accessibility_contrast`'s 4.5:1 text / 3:1 glyph floors (add its window
  to the contrast arms the same way).
* **Transcript**: add the window's states to `transcript_case` and check in
  the regenerated transcript, so a later label change is a reviewed diff.
