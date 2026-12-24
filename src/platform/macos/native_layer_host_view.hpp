#pragma once

#include "media/native_display_geometry.hpp"

#include <memory>
#include <string>

namespace wam::macos {

media::MediaDisplayProjection nativeLayerDisplayGeometry(void* nsWindow) noexcept;


bool setNativeLayerPresentationDisplaySize(void* layer, media::MediaDisplaySize size) noexcept;
media::MediaDisplaySize nativeLayerPresentationDisplaySize(void* layer) noexcept;

// All members require AppKit main. Retire the presenter before releasing its host.
class NativeLayerHostView final {
 public:
  // qtViewHandle is the NSView* behind QWindow::winId() for the Qt window that
  // should host the video, bridged to void*. Returns null with error set when
  // the handle is not a view, has no window, or the layer cannot be created.
  static std::shared_ptr<NativeLayerHostView> create(void* qtViewHandle,
                                                     std::string* error);

  // Creates an unattached view; the caller owns window placement and geometry.
  static std::shared_ptr<NativeLayerHostView> createDetached(
      double width, double height, std::string* error = nullptr);
  [[nodiscard]] void* view() const noexcept;

  NativeLayerHostView(const NativeLayerHostView&) = delete;
  NativeLayerHostView& operator=(const NativeLayerHostView&) = delete;
  ~NativeLayerHostView();

  // The AVSampleBufferDisplayLayer, bridged to void* at +0. Hand this to
  // NativeLayerVideoOutput::createTracked.
  [[nodiscard]] void* displayLayer() const noexcept;

  // Removes the host view from the window. Idempotent; called from the
  // destructor.
  void detach() noexcept;

  // Confines an attached host view to a rectangle of the Qt view it was
  // created for, in that view's top-left-origin points, instead of covering
  // it. From the first call on the view no longer autoresizes with the
  // window; whoever confines it keeps it current. A view that is never
  // confined behaves exactly as before. False (nothing changed) off the main
  // thread, for a detached view, or for a non-finite rectangle.
  bool setFrameInQtView(double x, double y, double width, double height) noexcept;

  // The picture's opacity, 0..1, applied to the whole host without an
  // implicit animation; Core Animation blends it with whatever lies beneath
  // (another host, or the window) in WindowServer's compositing pass. A host
  // that is never given one stays at 1, exactly as before. False (nothing
  // changed) off the main thread or for a non-finite value.
  bool setOpacity(double opacity) noexcept;

  // Keep a composite's upper host directly beneath Qt, including when the
  // base host opens later. Clearing the request releases that ordering.
  bool setOnTop(bool onTop) noexcept;

  // A colour grade for the picture: a 3D lookup table of `dimension` cubed
  // RGB float triples (red varying fastest, values 0..1, video RGB),
  // applied by CoreImage's colour cube on the video layer (composed with any
  // Vivid filter) in WindowServer's compositing pass. Mask the layer to the
  // picture (setContentTransform) to keep the letterbox ungraded.
  // Null or dimension 0 removes it. A host never given one is unchanged.
  // False (nothing changed) off the main thread or for a bad dimension.
  bool setColorCube(const float* rgb, int dimension) noexcept;

  // A 2D transform of the picture within the host's rectangle: the affine
  // x' = m[0]x + m[2]y + m[4], y' = m[1]x + m[3]y + m[5] in the host's
  // top-left-origin points (applied about nothing -- the caller's matrix is
  // absolute), after the picture is clipped to `mask` (x, y, w, h, in the
  // same untransformed coordinates). Null `m` removes both. A host never
  // given one is unchanged. False off the main thread.
  bool setContentTransform(const double* m, const double* mask) noexcept;

 private:
  struct Impl;
  explicit NativeLayerHostView(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Vivid boost: SDR video presented into the display's extended dynamic range.
//
// A CoreImage exposure filter is attached to the display layer and the layer's
// EDR opt-in is turned on. That combination -- and NOT a retag of the surface,
// which was measured to do nothing at all -- is what makes the picture render
// above SDR white while the desktop around it stays where it was.
//
// The filter is why this costs no per-frame work in this process. CoreAnimation
// applies it during the compositing pass WindowServer was already running for
// this window, so the layer route's defining property -- WAM issues zero render
// passes for video -- survives the mode being on. The presentation path is
// otherwise untouched: no second surface, no extra IOSurface against
// NativeSurfaceBudget, no change to the decode or lease accounting.
//
// Correctness comes from CoreImage rather than from arithmetic here: it decodes
// the surface through its own tagged transfer function into linear light,
// multiplies there, and re-encodes into the extended-range compositing space.
// Measured against a ScreenCaptureKit half-float extended-linear readback, a
// boost of 1.0 is bit-identical to no filter at all and every boost above it is
// a uniform luminance scale with no hue or gamma shift.
//
// The boost is a MULTIPLE of SDR white: 1.0 (or anything below it) means off.
// The caller is responsible for clamping to the screen's live EDR headroom and
// for keeping HDR sources out -- boosting content that already occupies the
// extended range only clips its highlights.
//
// Main/GUI thread only.

// Sets the boost for every display layer this process has installed in
// `nsWindow` (an NSWindow*, bridged to void*), and remembers it ON that window
// so a layer created later -- opening a second file rebuilds the layer from
// scratch -- comes up already boosted. A null window, or a window with no
// display layer yet, records the value and does nothing else.
void setNativeLayerVividBoost(void* nsWindow, double boost) noexcept;

// The boost recorded for `nsWindow`, or 1.0 (off) if none is.
[[nodiscard]] double nativeLayerVividBoost(void* nsWindow) noexcept;

// The viewer's rotation (clockwise quarter turns, on top of the track's own)
// and mirrors for `nsWindow`'s video, remembered on the window like the
// boost so a rebuilt layer keeps them. One CoreAnimation transform; no
// per-frame work. Main thread only.
void setNativeLayerUserTransform(void* nsWindow, int degrees, bool flipHorizontal,
                                 bool flipVertical) noexcept;
// What the display layer actually carries: its total clockwise turn
// (track + user), plus 1000 when mirrored; -1 with no display layer.
[[nodiscard]] int nativeLayerAppliedUserRotation(void* nsWindow) noexcept;

// The boost the display layer is ACTUALLY carrying, recovered from the layer's
// own attached filter and its EDR opt-in rather than from the recorded
// request -- so a verification round can state what the compositor was handed,
// not what somebody asked for. Returns 0.0 when the window has no display layer
// at all (the libmpv fallback route, or nothing open yet), and 1.0 for a layer
// with no boost on it.
[[nodiscard]] double nativeLayerAppliedVividBoost(void* nsWindow) noexcept;

// ---------------------------------------------------------------------------
// Presentation rotation.
//
// `displayLayer` is the AVSampleBufferDisplayLayer bridged to void* -- the
// same pointer NativeLayerHostView::displayLayer() returns and the same one
// NativeLayerVideoOutput already holds, which is why this is addressed by
// layer rather than by window: the output that needs to ask has the layer and
// nothing else.
//
// `degrees` is clockwise as a viewer sees it and must be 0, 90, 180 or 270 --
// the media source refuses every other transform long before a frame exists.
// Returns whether the rotation was applied; false only for a null or
// non-layer pointer or an unsupported angle.
//
// Applying it costs one CoreAnimation transform on a layer WindowServer is
// already compositing. There is no per-frame work, no second surface and no
// render pass in this process -- the route's defining property survives a
// rotated file, which is the whole reason rotation is done here rather than by
// turning pixels somewhere upstream.
//
// Callable from ANY thread, unlike the vivid-boost calls above: the consumer
// settles rotation on the session worker while configuring a generation. The
// value is recorded on the layer synchronously and the CoreAnimation update
// hops to the main queue when it has to.
[[nodiscard]] bool setNativeLayerPresentationRotation(void* displayLayer,
                                                      int degrees) noexcept;

// The rotation the layer is actually carrying, for verification. Returns 0 for
// an unrotated layer and for anything that is not a display layer.
[[nodiscard]] int nativeLayerPresentationRotation(void* displayLayer) noexcept;

}  // namespace wam::macos
