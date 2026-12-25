#pragma once

#include "media/native_display_geometry.hpp"

#include <QObject>
#include <QRectF>
#include <QSizeF>
#include <QUrl>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <variant>

class QTimer;
class QWindow;

namespace wam::macos_window_chrome {

// Test-only window capture (the WAM_TEST_WINDOW_SCRIPT `videograb` verb).
//
// Writes a PNG of `window` AS COMPOSITED, which is the only way to see the
// video on the layer-presentation route: the picture is an
// AVSampleBufferDisplayLayer that WindowServer composites below Qt's view, so
// QQuickWindow::grabWindow() -- the existing `grab` verb -- returns the QML
// scene with a hole where the video is. This reads the window back from the
// window server instead, so what is proved is what a person would see.
//
// Scoped to this one window by window number, not to the screen, so anything
// the machine's live user has in front of WAM cannot land in the frame and a
// capture cannot leak the rest of their desktop. Requires the Screen Recording
// permission; without it macOS returns a windowless image and this returns
// false rather than saving a misleading blank.
//
// Main/GUI thread only. Returns false if the window is not realized, the
// capture came back empty, or the file could not be written.
[[nodiscard]] bool captureWindowToFile(QWindow *window, const QString &path);

// Test-only background launch (the WAM_TEST_BACKGROUND launch seam).
//
// Drops this process to NSApplicationActivationPolicyAccessory, which is the
// one AppKit state that means "I own real, composited, on-screen windows but I
// am not a foreground application": the app leaves the Dock and the menu bar,
// stops being a candidate for activation, and -- if the launch already made it
// active -- resigns activation back to whoever held it. Its windows keep being
// ordered onto the screen and composited by WindowServer exactly as before,
// which is the property the whole measurement methodology depends on; an
// off-screen or occluded window would counterfeit starvation.
//
// Call once, immediately after QGuiApplication exists (NSApp must be there) and
// before any window is shown, so nothing ever gets the chance to activate.
// Pair it with QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM, which is what
// suppresses the Qt cocoa plugin's own launch-time
// -[NSApplication activateIgnoringOtherApps:] -- see test_seams.cpp.
void adoptBackgroundLaunchPolicy();

// Test-only, and the other half of WAM_TEST_BACKGROUND: makes `window` visible
// and unoccluded WITHOUT activating this process.
//
// The accessory policy alone is not enough. A
// non-active app's -[NSWindow makeKeyAndOrderFront:] orders the window to the
// front of ITS OWN app's windows, not to the front of the screen, so the window
// lands wherever the active app's windows leave it, possibly fully covered. A
// fully covered window is exactly the
// occlusion counterfeit the benchmark discipline forbids: WindowServer stops
// updating a covered window's backing store, so every drawn-frame fact taken
// through one is unfalsifiable.
//
// Two AppKit facilities fix it and neither one activates:
//   * -orderFrontRegardless puts the window in front of every other
//     application's windows without making this app active or the window key.
//   * NSFloatingWindowLevel parks it in the band above normal windows, so a
//     later activation of some other app cannot bury it again mid-measurement.
// Call once per show. A null or not-yet-native window is a no-op.
void orderFrontWithoutActivating(QWindow *window);

// True while the quit being handled comes from macOS ending the session (log
// out, restart, shut down), which must not wait for an answer.
[[nodiscard]] bool quitEndsSession();
// Test-only: the quit Apple event macOS sends at logout, to this process.
void sendSessionEndQuitForTest();

// Hides the whole application, the way Cmd-H does: every window goes away at
// once and comes back exactly as it was when the app is unhidden. WAM pairs
// this with pausing every window (the "h" macro and the View menu's Hide and
// Pause All) so a hidden player is a silent player.
void hideApplication();

// Calls `handler` when macOS asks the application to "reopen" -- a Dock icon
// click, or opening the app while it is already running -- and reports that no
// windows are visible.
//
// WAM is a document-window app that deliberately stays alive with zero windows
// (see QGuiApplication::setQuitOnLastWindowClosed(false) in main.cpp), so
// AppKit's applicationShouldHandleReopen: contract is what turns a Dock click
// on a window-less WAM back into a usable player instead of a no-op. Qt
// installs its own NSApplicationDelegate and exposes no hook for this, so the
// selector is attached to that delegate's class at runtime; if the delegate
// already implements it, the original implementation is still called after the
// handler. Installs once; later calls only replace the handler.
void installApplicationReopenHandler(std::function<void()> handler);

// Calls `handler` whenever macOS hides the application for ANY reason -- WAM's
// own hideApplication(), Cmd-H, Hide Others, or the Dock menu -- so the
// pause-everything half of the Hide and Pause All gesture is identical no
// matter which of them the user reached for. Installs once; later calls only
// replace the handler.
void installApplicationHideObserver(std::function<void()> handler);

// System Settings > Accessibility > Display, as AppKit reports it right now.
// Qt 6 surfaces only the contrast preference (QAccessibilityHints), so the
// rest is read from NSWorkspace directly.
struct AccessibilityDisplayOptions {
  bool reduceMotion = false;
  bool reduceTransparency = false;
  bool increaseContrast = false;
  bool differentiateWithoutColor = false;
};
[[nodiscard]] AccessibilityDisplayOptions accessibilityDisplayOptions();

// How long the animated window zooms (Fit to Screen, Actual Size, Fill
// Screen) take: 0 under Reduce Motion, which lands the frame in one step.
[[nodiscard]] double zoomAnimationSeconds();

// Lets a QML control give VoiceOver words for its value: an
// `accessibleValueText` property on the control becomes its
// AXValueDescription ("0:10 of 0:30" rather than "10.07"). Call once, after
// QGuiApplication exists; a Qt whose bridge does not match is left alone.
void installAccessibleValueDescriptions();

// The system caption style (System Settings > Accessibility > Captions),
// reduced to what WAM's text subtitle renderer can draw: keys `color`,
// `background`, `window` (QColor, opacity folded in), `scale` (relative
// character size), `edge` ("none", "raised", "depressed", "uniform",
// "shadow") and `font` (family). A key is present only when the user's style
// says to use its value rather than "allow video to override" -- WAM's own
// look is the video's styling, so a user on the default style sees no change.
// `alwaysOn` is present (true) when the user prefers closed captions and SDH.
[[nodiscard]] QVariantMap captionAppearance();

// Calls `handler` whenever any of those options (or the caption style)
// changes. Installs once; later
// calls only replace the handler.
void installAccessibilityDisplayObserver(std::function<void()> handler);

// Configures `window`'s NSWindow for QuickTime-Player-style chrome: a
// full-size content view with a transparent titlebar and permanently hidden
// title text, so QML content (the video) paints all the way to the top of
// the window instead of stopping below a solid titlebar strip. Call once,
// after the window's native handle exists. Safe to call more than once; a
// null or not-yet-native window is a no-op.
void installFullSizeContentView(QWindow *window);

// The height, in logical points, of `window`'s real AppKit titlebar band --
// the strip the traffic lights sit in. Read from the NSWindow itself (32pt
// on macOS 26, 28pt on earlier releases) rather than assumed, so the QML
// band in qml/Main.qml lines up with the native buttons on any macOS.
// Returns 0 for a null or not-yet-native window.
[[nodiscard]] qreal titlebarHeight(QWindow *window);

// True while the mouse pointer is inside `window`'s titlebar band. QML
// cannot answer this on its own: the traffic lights are AppKit views stacked
// above the QML scene, so Qt sees a hover *exit* the moment the pointer
// crosses onto one -- precisely when the chrome must stay up. This reads
// NSEvent.mouseLocation against the window's own frame, so it stays true
// across that boundary. False in fullscreen (where the band is inert) and
// for hidden or miniaturized windows.
[[nodiscard]] bool pointerInTitlebarBand(QWindow *window);

// True when `source` names a local file that still exists on disk -- i.e.
// when revealInFinder below would actually have something to show. Two
// conditions, and the QML caret deliberately gates on only the first of them
// (a `file:` scheme, see qml/Main.qml): the on-disk existence check is a
// filesystem hit, which is fine once per click but wrong to re-run on every
// binding evaluation, and nothing would notify a binding if the file were
// deleted mid-playback anyway. So the affordance shows for any local source
// and the reveal itself declines the vanished ones.
[[nodiscard]] bool canRevealInFinder(const QUrl &source);

// Opens a Finder window on `source`'s parent folder with `source` itself
// selected AND scrolled into view, the way "Show in Finder" does everywhere
// else on macOS. Activates Finder -- that is inherent to the gesture, not
// incidental. Returns false, having done nothing at all, for anything
// canRevealInFinder rejects.
//
// Asynchronous in its tail: the call returns as soon as the reveal has been
// handed to Finder, but a second, guarded pass runs ~250ms later on the main
// queue. That pass is not belt-and-braces, it is the fix for a real defect --
// see the comment on the implementation.
bool revealInFinder(const QUrl &source);

// Fades the three traffic-light window buttons in (revealed) or out, mirror-
// ing FloatingControls' own opacity fade (qml/FloatingControls.qml) so the
// titlebar reads as part of the same motion as the floating transport.
// `animated` false mirrors FloatingControls' `instantHide`: jump straight to
// the target alpha with no animation.
void setTitlebarControlsRevealed(QWindow *window, bool revealed,
                                 bool animated);

// The alpha the three traffic-light buttons are currently drawn at, or -1 for
// a null / not-yet-native window. This MEASURES the fullscreen hazard: the
// chrome fade writes alphaValue onto the same
// NSButton instances AppKit reparents into the fullscreen titlebar accessory,
// and a fullscreen window whose buttons read 0 here is a fullscreen window
// nobody can click their way out of. Reported by the WAM_TEST_WINDOW_SCRIPT
// `report` verb.
[[nodiscard]] qreal titlebarControlsAlpha(QWindow *window);

// Whether AppKit itself considers `window` to be in native fullscreen
// (NSWindowStyleMaskFullScreen), which is a different fact from Qt's
// QWindow::visibility() -- Qt's is set the instant something asks for the
// change, AppKit's flips when the transition actually completes. Reported
// next to Qt's answer so a verification round can tell "asked" from "is".
// False for a null or not-yet-native window.
[[nodiscard]] bool nativeFullScreen(QWindow *window);

// Locks interactive (mouse-drag) window resizing to `width`:`height`, and
// *only* interactive resizing. NSWindow.contentAspectRatio is not the
// user-drag-only constraint it is often assumed to be: an accessibility
// resize (AppleScript's `set size of window 1`, which the benchmark harness
// depends on landing exactly) goes through the same constrained path and
// comes back snapped to the ratio -- asking for 1000x500 on a 16:9 video
// yields 889x500. So the ratio is held here and applied to the NSWindow only
// between a mouse-down on the window and the matching mouse-up, which is the
// entire lifetime of a drag-resize and never overlaps a programmatic one.
// A non-positive dimension clears the lock so the window resizes freely.
//
// `exact`, when non-empty, is the backend's rational display size and
// replaces the width/height arguments in this and the sizing calls below.
void setContentAspectRatio(QWindow *window, const media::MediaDisplaySize &exact,
                           qreal width, qreal height);

// True for the exact span setContentAspectRatio's interactive-only lock is
// armed on `window` -- from a border mouse-down that starts a drag-resize
// until the matching mouse-up. QML's continuous aspect-hugging re-snap
// (window_hugs_video) reads this so it never fights a live drag, which is
// already aspect-locked on its own for that entire span.
[[nodiscard]] bool interactiveResizeActive(QWindow *window);

// The EDR headroom of `window`'s screen right now: how far above SDR white the
// display can currently go, as a multiple (1.0 means no headroom at all, i.e.
// an SDR display or one already driven to its limit). Read from NSScreen's
// maximumExtendedDynamicRangeColorComponentValue.
//
// This MOVES: the headroom follows SDR brightness and ambient light (one
// built-in XDR display, with nothing reconfigured, read both 16.0 and 6.04
// minutes apart). So it is read at every apply and re-read on a
// slow timer while the Vivid boost is on, never cached at startup.
[[nodiscard]] qreal screenEdrHeadroom(QWindow *window);

// Applies the Vivid EDR luminance boost to `window`'s video, as a multiple of
// SDR white; 1.0 (or less) turns it off. Returns the boost ACTUALLY applied,
// which is `boost` clamped to the screen's live headroom -- asking for more
// than the display can show would not be brighter, it would only crush the
// highlights above the ceiling into a flat white.
//
// A no-op with no video layer installed (the libmpv fallback route, or a window
// with nothing open); the value is still remembered, so it takes effect when
// one appears. See src/platform/macos/native_layer_host_view.hpp for the
// mechanism and what it costs.
qreal setVividBoost(QWindow *window, qreal boost);

// The boost currently applied to `window`, or 1.0.
[[nodiscard]] qreal vividBoost(QWindow *window);

// Verification seams, reported by the WAM_TEST_WINDOW_SCRIPT `report` verb.
//
// Both read the real AppKit/CoreAnimation state rather than whatever QML
// believes, which is the whole reason they exist: a scripted round has to be
// able to state that the compositor was handed a boosted layer and that an
// overlay window is genuinely on screen, not that a property was set.
//
// appliedVividBoost recovers the boost from the display layer's own attached
// filter; 0 means there is no display layer (the libmpv fallback route, or
// nothing open). theaterDimOverlayCount counts the overlay windows this
// process currently has on screen, across every player window.
[[nodiscard]] qreal appliedVividBoost(QWindow *window);
[[nodiscard]] int theaterDimOverlayCount();
// The native display layer's total clockwise turn (+1000 when mirrored), or
// -1 with no display layer (the compatibility route). For the seam.
[[nodiscard]] int appliedVideoTurn(QWindow *window);
// The NSWindow level AppKit holds for `window` (0 normal, 3 floating), or -1
// for a null or not-yet-native window. For the window report's Float on Top.
[[nodiscard]] int windowLevel(QWindow *window);
// Adds a local file to macOS's own recent documents (Dock menu, Finder).
void noteRecentDocument(const QString &path);
bool hasRecentDocuments();
void clearRecentDocuments();

} // namespace wam::macos_window_chrome

namespace wam::qt {

// Thin QML-invokable adapter over the free functions above. WindowManager
// sets one instance as each window's `windowChrome` property once the root
// QML window exists; qml/Main.qml drives it from the same signals that
// already show/hide FloatingControls.
class MacWindowChrome final : public QObject {
  Q_OBJECT

  // True when the test seams are admitted (testSeams(), test_seams.hpp). The
  // harness positions the window itself and its validity checks reject any
  // bounds change it did not make, so QML suppresses the QuickTime aspect
  // snap for these runs.
  Q_PROPERTY(bool benchmarkMode READ benchmarkMode CONSTANT)
  // "Fill Screen (Padded)" is on: the window sits on its screen's visible
  // frame and remembers the frame to go back to.
  Q_PROPERTY(bool fillScreenPadded READ fillScreenPadded NOTIFY fillScreenPaddedChanged)

public:
  explicit MacWindowChrome(QWindow *window, QObject *parent = nullptr);
  ~MacWindowChrome() override;

  [[nodiscard]] bool benchmarkMode() const { return benchmarkMode_; }
  [[nodiscard]] bool fillScreenPadded() const {
    return std::holds_alternative<FramePaddedFill>(frameMode_);
  }

  Q_INVOKABLE void setTitlebarRevealed(bool revealed, bool animated = true);
  // Hides the cursor until the next physical mouse move. Exists because on
  // the layer route nothing repaints while the chrome is hidden, so a QML
  // cursorShape binding flip is never delivered until the pointer moves --
  // and moving is exactly what reveals the chrome and un-blanks it again.
  // NSCursor's own until-mouse-moves latch keeps cursor and chrome in sync
  // by construction: the movement that brings one back brings both.
  Q_INVOKABLE void hideCursorUntilMouseMoves();
  // PlayerController::exactVideoDisplaySize, kept current by WindowManager.
  void setExactVideoDisplaySize(media::MediaDisplaySize size);
  Q_INVOKABLE void setContentAspectRatio(qreal width, qreal height);
  Q_INVOKABLE bool interactiveResizeActive() const;
  // Resizes the window so a `videoPixelWidth` x `videoPixelHeight` video
  // renders at 1:1 native pixels (dividing by the screen's backing scale
  // factor), centered on that screen and clamped to its visible frame.
  Q_INVOKABLE void resizeToActualSize(qreal videoPixelWidth,
                                      qreal videoPixelHeight);
  // QuickTime's green-button zoom, as a double-click on the video: grows the
  // window to the largest `videoWidth`:`videoHeight` rectangle that fits the
  // screen's visible frame (so the menu bar and Dock stay clear) and centers
  // it there. A non-positive video size fills the visible frame outright,
  // which is what an audio-only source wants. Calling it again while the
  // window still sits at that fitted frame restores the frame it had before
  // the fit, mirroring AppKit's zoom toggle.
  Q_INVOKABLE void resizeToFitScreen(qreal videoWidth, qreal videoHeight);
  // "Fill Screen (Padded)": with `filled` true, grows the window to its
  // screen's entire visible frame and remembers the exact frame it had
  // first; with `filled` false, puts it back on that frame to the point. The
  // video letterboxes/pillarboxes itself inside the oversized window -- the
  // layer route's videoGravity is already AVLayerVideoGravityResizeAspect
  // over a black layer background, and the non-layer route paints the same
  // black backdrop -- so the bars cost nothing. Returns whether the frame
  // change was issued: false in fullscreen (which owns its frame outright),
  // for an un-fill while not filled, and while another frame change of this
  // window is in flight -- in which case the mode is unchanged.
  Q_INVOKABLE bool setFillScreenPadded(bool filled);
  // Snaps the window to a `videoWidth`:`videoHeight` aspect ratio so freshly
  // opened media fills it edge to edge, the way QuickTime Player resizes
  // itself when a new video loads. Keeps the current width where possible
  // (falling back to fitting within the screen's visible frame, aspect
  // preserved) and the current on-screen center. A one-time instant
  // -setFrame:, not a persistent constraint like setContentAspectRatio. A
  // non-positive dimension is a no-op.
  Q_INVOKABLE void snapToVideoAspectRatio(qreal videoWidth, qreal videoHeight);
  Q_INVOKABLE qreal titlebarHeight() const;
  Q_INVOKABLE bool pointerInTitlebarBand() const;

  // --- Vivid boost ------------------------------------------------------
  // Asks for `boost` and returns what was actually applied after the
  // headroom clamp, so QML reports the real number rather than the request.
  // Passing 1.0 turns the mode off and stops the headroom watch.
  Q_INVOKABLE qreal setVividBoost(qreal boost);

  // --- Rotate / flip ----------------------------------------------------
  // The viewer's turn (0/90/180/270 clockwise) and mirrors for the native
  // display layer, on top of the track's own rotation. The compatibility
  // route takes the same values through mpv (PlayerController).
  Q_INVOKABLE void setVideoTransform(int degrees, bool flipHorizontal, bool flipVertical);

  // --- Theater dim ------------------------------------------------------
  // Shows or hides this window's theater overlay: a borderless, click-through
  // black window on every screen, ordered directly beneath this player window
  // and above everything else. `opacity` is 0..1 black coverage.
  Q_INVOKABLE void setTheaterDim(bool enabled, qreal opacity);
  // View > Float on Top: this window in the floating band above ordinary
  // windows (NSFloatingWindowLevel), or back at the normal level. QML keeps
  // it normal while in full screen.
  Q_INVOKABLE void setFloatOnTop(bool floating);
  // Drives the title band's reveal caret (qml/Main.qml). Returns whether a
  // Finder window was actually asked for, so the caller -- and the log line
  // this leaves behind -- can tell a declined reveal from a completed one.
  Q_INVOKABLE bool revealInFinder(const QUrl &source) const;

signals:
  // A real mouse double-click landed in the titlebar band (outside the
  // traffic lights). QML cannot observe this itself: AppKit's titlebar
  // drag region consumes the click before the QML scene sees it, so a
  // local event monitor detects it natively and swallows AppKit's own
  // titlebar double-click zoom in the same breath.
  void titlebarDoubleClicked();
  void fillScreenPaddedChanged();

private:
  // What the window's frame remembers. Fitted and PaddedFill each hold the
  // frame their toggle puts back; any other deliberate geometry command
  // (Actual Size, a fit replacing a fill, an aspect snap of a fitted window)
  // makes that frame stale and returns to Free. A mode changes only after
  // the frame change it describes was accepted.
  struct FrameFree {};
  struct FrameFitted { QRectF restore; QRectF fitted; };
  struct FramePaddedFill { QRectF restore; };
  using FrameMode = std::variant<FrameFree, FrameFitted, FramePaddedFill>;
  void setFrameMode(FrameMode mode);
  FrameMode frameMode_;
  // True while a frame change of this window is being applied (for the
  // animated zoom paths, until the animation's last frame commits); further
  // frame changes of this window are refused meanwhile. Shared with the
  // animation's completion block, which can outlive this object.
  std::shared_ptr<bool> frameChangeInFlight_ = std::make_shared<bool>(false);

  media::MediaDisplaySize exactDisplaySize_;
  // Re-clamps the applied boost against the screen's current headroom. Called
  // from the watch timer while the mode is on.
  void reclampVividBoost();

  QWindow *window_;
  bool benchmarkMode_{false};
  // Retained NSEvent local monitor (id, stored bridge-retained); removed and
  // released in the destructor.
  void *titlebarClickMonitor_{nullptr};
  // Retained WAMTheaterDimController (id, stored bridge-retained), created on
  // the first setTheaterDim(true) and invalidated in the destructor so a
  // closing window can never leave an overlay behind.
  void *theaterDim_{nullptr};
  // What QML asked for, before the headroom clamp. Kept so a headroom change
  // can restore the full request when the ceiling rises again.
  qreal requestedVividBoost_{1.0};
  // Nulled when the boost is off; only runs while the mode is active.
  QTimer *headroomWatch_{nullptr};
};

} // namespace wam::qt
