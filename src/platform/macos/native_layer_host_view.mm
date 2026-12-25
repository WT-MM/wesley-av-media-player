#include "native_late_display_trace.hpp"
#include "platform/macos/native_primitives.hpp"
#include "native_layer_host_view.hpp"
#include "native_video_color.hpp"
#include "video_quarter_turn.hpp"

#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cmath>
#include <dlfcn.h>
#include <utility>

// Keep the requested crop in host points until the decoder's fitted bounds
// are known, and convert it again whenever the video layer is laid out.
@interface WAMVideoCropMask : CAShapeLayer
@property(nonatomic) CGRect cropInContainer;
@end
@implementation WAMVideoCropMask
@end

// The host repositions the video layer on resize and remembers its stacking
// request while the other program-monitor session opens.
//
// Declared here rather than with its implementation because an Objective-C
// class cannot be defined inside a C++ namespace; the implementation is at the
// foot of this file, where the layout helper it calls is already in scope.
@interface WAMNativeVideoHostView : NSView
@property(nonatomic, weak) NSView* pinnedBelow;
@end

namespace wam::macos {
namespace {

// ------------------------------------------------------------- vivid boost

// Below this the boost is off outright rather than a filter with a near-zero
// exposure: an identity filter still forces the layer down the filtered
// compositing path, which is exactly the cost the mode is supposed to give
// back when it is switched off.
constexpr double kVividBoostOffThreshold = 1.001;

// CALayer.preferredDynamicRange and the CADynamicRange* constants are macOS 26
// SDK declarations; the release builders compile against an older SDK, so both
// are reached dynamically -- dlsym for the exported NSString constants, key-value
// coding for the property -- and simply resolve to nil below macOS 26.
NSString* dynamicRangeConstant(const char* name) noexcept {
  void* symbol = dlsym(RTLD_DEFAULT, name);
  if (symbol == nullptr) {
    return nil;
  }
  return (__bridge NSString*)*static_cast<void**>(symbol);
}

void setLayerPreferredDynamicRange(CALayer* layer,
                                   const char* constantName) noexcept {
  NSString* value = dynamicRangeConstant(constantName);
  if (layer == nil || value == nil ||
      ![layer respondsToSelector:NSSelectorFromString(
                                     @"setPreferredDynamicRange:")]) {
    return;
  }
  [layer setValue:value forKey:@"preferredDynamicRange"];
}

NSString* layerPreferredDynamicRange(CALayer* layer) noexcept {
  if (layer == nil ||
      ![layer
          respondsToSelector:NSSelectorFromString(@"preferredDynamicRange")]) {
    return nil;
  }
  id value = [layer valueForKey:@"preferredDynamicRange"];
  return [value isKindOfClass:[NSString class]] ? (NSString*)value : nil;
}

// Where the per-window desired boost lives. An associated object on the
// NSWindow rather than a table keyed by it: the boost belongs to the window,
// has to outlive any number of display layers built and torn down inside it as
// files are opened, and has to disappear with the window without anyone
// remembering to clear a row.
const void* vividBoostAssociationKey() {
  static const char key = 0;
  return &key;
}

double vividBoostForWindow(NSWindow* window) noexcept {
  if (window == nil) {
    return 1.0;
  }
  id value = objc_getAssociatedObject(window, vividBoostAssociationKey());
  if (![value isKindOfClass:[NSNumber class]]) {
    return 1.0;
  }
  const double boost = [(NSNumber*)value doubleValue];
  return std::isfinite(boost) && boost > 1.0 ? boost : 1.0;
}

// The editor's colour cube on a display layer (NativeLayerHostView::
// setColorCube), kept as an association so the Vivid filter and it compose
// instead of replacing one another.
const void* colorCubeAssociationKey() {
  static const char key = 0;
  return &key;
}

NSArray* withColorCube(CALayer* layer, NSArray* filters) {
  id cube = objc_getAssociatedObject(layer, colorCubeAssociationKey());
  if (cube == nil) return filters;
  return filters == nil ? @[ cube ] : [filters arrayByAddingObject:cube];
}

void applyVividBoostToLayer(CALayer* layer, double boost) noexcept {
  if (layer == nil) {
    return;
  }
  // Deterministic rather than animated. CoreAnimation would otherwise pick an
  // implicit action for the filter change, and the host view's own `actions`
  // dictionary only silences bounds/position/contents/sublayers.
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (!(std::isfinite(boost)) || boost < kVividBoostOffThreshold) {
    layer.filters = withColorCube(layer, nil);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (@available(macOS 14.0, *)) {
      layer.wantsExtendedDynamicRangeContent = YES;
    }
#pragma clang diagnostic pop
    setLayerPreferredDynamicRange(layer, "CADynamicRangeAutomatic");
    [CATransaction commit];
    return;
  }
  CIFilter* exposure = [CIFilter filterWithName:@"CIExposureAdjust"];
  if (exposure != nil) {
    // CIExposureAdjust is a multiply in LINEAR light -- inputEV is a power of
    // two of the luminance -- which is why this is a transfer-function-correct
    // brightness change and not a gamma shift.
    [exposure setValue:@(std::log2(boost)) forKey:@"inputEV"];
    layer.filters = withColorCube(layer, @[ exposure ]);
  }
  // Both opt-ins, each behind its own availability check. The macOS 14 one is
  // deprecated as of macOS 26 and the macOS 26 one does not exist below it;
  // measured on macOS 26.3, either alone produces identical output, so setting
  // both is redundancy rather than a dependency on the deprecated property.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  if (@available(macOS 14.0, *)) {
    layer.wantsExtendedDynamicRangeContent = YES;
  }
#pragma clang diagnostic pop
  setLayerPreferredDynamicRange(layer, "CADynamicRangeHigh");
  [CATransaction commit];
}

// A layer's presentation geometry, by the same reasoning as the vivid boost
// above: it belongs to the video layer, is set when a track is configured, and
// has to be readable again on every resize without the resize path knowing who
// set it.
struct VideoLayerGeometry {
  media::MediaDisplaySize displaySize{};
  int rotation{0};
  // The viewer's own turn and mirrors (View > Rotate/Flip), on top of the
  // track's rotation; copied from the window when the layer is built.
  int userRotation{0};
  bool flipHorizontal{false};
  bool flipVertical{false};
};

// The user transform belongs to the window, like the Vivid boost: a new file
// rebuilds the layer and must come up with the window's current transform.
struct UserVideoTransform {
  int rotation{0};
  bool flipHorizontal{false};
  bool flipVertical{false};
};

const void* userTransformAssociationKey() {
  static const char key = 0;
  return &key;
}

UserVideoTransform userTransformForWindow(NSWindow* window) noexcept {
  UserVideoTransform transform;
  id value = window != nil ? objc_getAssociatedObject(window, userTransformAssociationKey()) : nil;
  if ([value isKindOfClass:[NSValue class]]) {
    [value getValue:&transform size:sizeof(transform)];
  }
  return transform;
}

const void* videoGeometryAssociationKey() {
  static const char key = 0;
  return &key;
}

VideoLayerGeometry videoGeometryForLayer(CALayer* layer) noexcept {
  VideoLayerGeometry geometry;
  if (layer == nil) {
    return geometry;
  }
  id value = objc_getAssociatedObject(layer, videoGeometryAssociationKey());
  if ([value isKindOfClass:[NSValue class]]) {
    [value getValue:&geometry size:sizeof(geometry)];
  }
  return geometry;
}

void layoutVideoLayer(CALayer* videoLayer) noexcept;

// Called from the SESSION WORKER thread -- the consumer settles geometry while
// configuring a generation -- so the CoreAnimation half hops to main rather
// than refusing: the consumer treats "no" as "this route cannot present this
// track", and the capability answer must not depend on which thread asks. The
// association is the source of truth and is set first, so a resize racing the
// hop reads the new geometry either way. Atomic association getters
// retain/autorelease under the association lock, keeping the value alive until
// the main-thread reader takes ownership.
template <typename Change>
void updateVideoGeometry(CALayer* layer, Change change) noexcept {
  @autoreleasepool {
    VideoLayerGeometry geometry = videoGeometryForLayer(layer);
    change(geometry);
    objc_setAssociatedObject(
        layer, videoGeometryAssociationKey(),
        [NSValue valueWithBytes:&geometry objCType:@encode(VideoLayerGeometry)],
        OBJC_ASSOCIATION_RETAIN);
    if ([NSThread isMainThread]) {
      layoutVideoLayer(layer);
    } else {
      dispatch_async(dispatch_get_main_queue(), ^{
        layoutVideoLayer(layer);
      });
    }
  }
}

// Called within a transaction with implicit animations disabled. The mask
// clips the untransformed picture, before the editor's crop/flip/rotation.
void layoutVideoCrop(CALayer* video) {
  if (![video.mask isKindOfClass:[WAMVideoCropMask class]]) return;
  WAMVideoCropMask* mask = (WAMVideoCropMask*)video.mask;
  CALayer* container = video.superlayer;
  const CATransform3D transform = container.sublayerTransform;
  container.sublayerTransform = CATransform3DIdentity;
  mask.frame = video.bounds;
  CGPathRef path = CGPathCreateWithRect([container convertRect:mask.cropInContainer toLayer:video], nullptr);
  mask.path = path;
  CGPathRelease(path);
  container.sublayerTransform = transform;
}

// Place the video layer inside its container for the current rotation.
//
// The rotated case is why the display layer is a SUBLAYER rather than the host
// view's own hosted layer: AppKit drives a hosted layer's frame from the
// view's bounds on every resize, and setting a frame on a transformed layer
// makes CoreAnimation solve for bounds instead -- the transform and the
// autoresize fight, and the picture creeps. With a container in between,
// AppKit manages only the container and this function owns the video layer's
// geometry outright.
//
// For a quarter turn the layer's BOUNDS are transposed and then the whole
// layer is turned about its centre. That order matters: videoGravity does its
// letterboxing inside the bounds, so the bounds must be the rectangle the
// video is being fitted into *in the video's own orientation*. Transposing
// them means a portrait window presents a portrait-shaped fitting rectangle to
// a landscape-coded frame, which is exactly right once the turn is applied.
// Rotating a layer whose bounds were left landscape would letterbox first and
// rotate the letterbox, which is the classic sideways-with-bars result.
void layoutVideoLayer(CALayer* videoLayer) noexcept {
  if (videoLayer == nil) {
    return;
  }
  CALayer* container = videoLayer.superlayer;
  if (container == nil) {
    return;
  }
  const CGRect bounds = container.bounds;
  if (!std::isfinite(bounds.size.width) ||
      !std::isfinite(bounds.size.height)) {
    return;
  }
  CGSize fitted = bounds.size;
  CGPoint position = CGPointMake(CGRectGetMidX(bounds), CGRectGetMidY(bounds));
  const VideoLayerGeometry geometry = videoGeometryForLayer(videoLayer);
  // A user quarter turn shows the track's display rectangle on its side.
  const bool userQuarterTurn = geometry.userRotation == 90 || geometry.userRotation == 270;
  auto exact = nativeLayerPresentationDisplaySize((__bridge void*)videoLayer);
  if (userQuarterTurn) std::swap(exact.width, exact.height);
  if (!exact.empty()) {
    const double scale = container.contentsScale > 0 ? container.contentsScale : 1;
    const auto fit = media::displayFit(exact,
        static_cast<std::uint32_t>(std::llround(bounds.size.width * scale)),
        static_cast<std::uint32_t>(std::llround(bounds.size.height * scale)));
    if (!fit.empty()) {
      const auto width = media::displayPhysicalPixels(fit.width);
      const auto height = media::displayPhysicalPixels(fit.height);
      fitted = CGSizeMake(width / scale, height / scale);
      // Center on physical pixel edges, including odd letterbox remainders.
      position = CGPointMake(bounds.origin.x + (std::floor((bounds.size.width * scale - width) / 2) + width / 2.0) / scale,
                             bounds.origin.y + (std::floor((bounds.size.height * scale - height) / 2) + height / 2.0) / scale);
    }
  }
  const int rotation = (geometry.rotation + geometry.userRotation) % 360;
  const bool quarterTurn = rotation == 90 || rotation == 270;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  videoLayer.contentsScale = container.contentsScale;
  videoLayer.bounds =
      quarterTurn
          ? CGRectMake(0.0, 0.0, fitted.height, fitted.width)
          : CGRectMake(0.0, 0.0, fitted.width, fitted.height);
  videoLayer.position = position;
  if (!exact.empty() && [videoLayer isKindOfClass:[AVSampleBufferDisplayLayer class]]) {
    // The exact fit above already accounts for SAR. A second automatic aspect
    // fit would reintroduce fractional pixel edges after final quantization.
    ((AVSampleBufferDisplayLayer*)videoLayer).videoGravity = AVLayerVideoGravityResize;
  }
  // CoreAnimation's rotation is counterclockwise in the layer's y-up geometry;
  // rotationDegrees is clockwise as a viewer sees it, which is the same
  // convention mediaVideoDisplaySize uses when it transposes the rectangle.
  // Hence the negation -- and 0 is written as the exact identity rather than a
  // rotation by zero, so an unrotated layer carries no transform at all.
  // The user's mirrors apply AFTER the turn, in the container's (screen)
  // axes: Flip Horizontal is always left-right as the viewer sees it.
  CGAffineTransform transform =
      rotation == 0 ? CGAffineTransformIdentity
                    : CGAffineTransformMakeRotation(
                          -static_cast<CGFloat>(rotation) * M_PI / 180.0);
  if (geometry.flipHorizontal || geometry.flipVertical)
    transform = CGAffineTransformConcat(
        transform, CGAffineTransformMakeScale(geometry.flipHorizontal ? -1 : 1,
                                              geometry.flipVertical ? -1 : 1));
  videoLayer.affineTransform = transform;
  layoutVideoCrop(videoLayer);
  [CATransaction commit];
}

// The display layer installed in this window, wherever it landed. Searched for
// rather than handed over, so this stays independent of who owns the
// NativeLayerHostView and works the same whether the layer was installed
// before or after the boost was asked for.
//
// It searches SUBLAYERS as well as each view's own layer: the display layer is
// a sublayer of a plain container, so stopping at view.layer would not find
// it -- and the only symptom would be Vivid boost silently doing nothing.
AVSampleBufferDisplayLayer* findDisplayLayerInTree(CALayer* layer) {
  if (layer == nil) {
    return nil;
  }
  if ([layer isKindOfClass:[AVSampleBufferDisplayLayer class]]) {
    return static_cast<AVSampleBufferDisplayLayer*>(layer);
  }
  for (CALayer* child in layer.sublayers) {
    if (AVSampleBufferDisplayLayer* found = findDisplayLayerInTree(child)) {
      return found;
    }
  }
  return nil;
}

AVSampleBufferDisplayLayer* findDisplayLayer(NSView* view) {
  if (view == nil) {
    return nil;
  }
  if (AVSampleBufferDisplayLayer* found = findDisplayLayerInTree(view.layer)) {
    return found;
  }
  for (NSView* child in view.subviews) {
    if (AVSampleBufferDisplayLayer* found = findDisplayLayer(child)) {
      return found;
    }
  }
  return nil;
}

}  // namespace

void setNativeLayerVividBoost(void* nsWindow, double boost) noexcept {
  if (nsWindow == nullptr || ![NSThread isMainThread]) {
    return;
  }
  @autoreleasepool {
    id candidate = (__bridge id)nsWindow;
    if (![candidate isKindOfClass:[NSWindow class]]) {
      return;
    }
    NSWindow* window = static_cast<NSWindow*>(candidate);
    const double clean =
        (std::isfinite(boost) && boost > 1.0) ? boost : 1.0;
    objc_setAssociatedObject(window, vividBoostAssociationKey(), @(clean),
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    // The host view is Qt's SIBLING under the frame view, so the search starts
    // one level above the content view where it can see both.
    NSView* contentView = window.contentView;
    NSView* root = contentView.superview != nil ? contentView.superview
                                                : contentView;
    applyVividBoostToLayer(findDisplayLayer(root), clean);
  }
}

void setNativeLayerUserTransform(void* nsWindow, int degrees, bool flipHorizontal,
                                 bool flipVertical) noexcept {
  const std::optional<int> normalized = normalizedQuarterTurn(degrees);
  if (nsWindow == nullptr || !normalized || ![NSThread isMainThread]) {
    return;
  }
  @autoreleasepool {
    id candidate = (__bridge id)nsWindow;
    if (![candidate isKindOfClass:[NSWindow class]]) {
      return;
    }
    NSWindow* window = static_cast<NSWindow*>(candidate);
    const UserVideoTransform user{*normalized, flipHorizontal, flipVertical};
    objc_setAssociatedObject(window, userTransformAssociationKey(),
                             [NSValue valueWithBytes:&user objCType:@encode(UserVideoTransform)],
                             OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    NSView* contentView = window.contentView;
    NSView* root = contentView.superview != nil ? contentView.superview : contentView;
    if (AVSampleBufferDisplayLayer* layer = findDisplayLayer(root)) {
      updateVideoGeometry(layer, [user](VideoLayerGeometry& geometry) {
        geometry.userRotation = user.rotation;
        geometry.flipHorizontal = user.flipHorizontal;
        geometry.flipVertical = user.flipVertical;
      });
    }
  }
}

int nativeLayerAppliedUserRotation(void* nsWindow) noexcept {
  if (nsWindow == nullptr || ![NSThread isMainThread]) {
    return -1;
  }
  @autoreleasepool {
    id candidate = (__bridge id)nsWindow;
    if (![candidate isKindOfClass:[NSWindow class]]) {
      return -1;
    }
    NSWindow* window = static_cast<NSWindow*>(candidate);
    NSView* contentView = window.contentView;
    NSView* root = contentView.superview != nil ? contentView.superview : contentView;
    AVSampleBufferDisplayLayer* layer = findDisplayLayer(root);
    if (layer == nil) {
      return -1;
    }
    // Recovered from the layer's own transform and bounds, not the request:
    // the turn the compositor was handed (0/90/180/270; +1000 mirrored).
    const CGAffineTransform t = layer.affineTransform;
    const double determinant = t.a * t.d - t.b * t.c;
    int degrees = static_cast<int>(std::lround(-std::atan2(t.b, t.a) * 180.0 / M_PI));
    degrees = ((degrees % 360) + 360) % 360;
    return degrees + (determinant < 0 ? 1000 : 0);
  }
}

media::MediaDisplayProjection nativeLayerDisplayGeometry(void* nsWindow) noexcept {
  if (!nsWindow || ![NSThread isMainThread]) return {};
  NSWindow* window = (__bridge NSWindow*)nsWindow;
  NSView* root = window.contentView.superview ?: window.contentView;
  CALayer* layer = findDisplayLayer(root);
  if (!layer) return {};
  return {nativeLayerPresentationDisplaySize((__bridge void*)layer),
          layer.bounds.size.width, layer.bounds.size.height,
          layer.position.x, layer.position.y, layer.superlayer.contentsScale};
}

double nativeLayerAppliedVividBoost(void* nsWindow) noexcept {
  if (nsWindow == nullptr || ![NSThread isMainThread]) {
    return 0.0;
  }
  @autoreleasepool {
    id candidate = (__bridge id)nsWindow;
    if (![candidate isKindOfClass:[NSWindow class]]) {
      return 0.0;
    }
    NSWindow* window = static_cast<NSWindow*>(candidate);
    NSView* contentView = window.contentView;
    NSView* root =
        contentView.superview != nil ? contentView.superview : contentView;
    CALayer* layer = findDisplayLayer(root);
    if (layer == nil) {
      return 0.0;
    }
    // Both halves have to be true for the mechanism to be engaged: the filter
    // supplies the above-white values and the opt-in is what stops the
    // compositor clamping them back to SDR white. Measured -- with the opt-in
    // off, an extended-range surface reads back clamped at exactly 1.000.
    bool edrRequested = false;
    NSString* preferredRange = layerPreferredDynamicRange(layer);
    NSString* standardRange = dynamicRangeConstant("CADynamicRangeStandard");
    if (preferredRange != nil && standardRange != nil) {
      edrRequested = ![preferredRange isEqualToString:standardRange];
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (!edrRequested) {
      if (@available(macOS 14.0, *)) {
        edrRequested = layer.wantsExtendedDynamicRangeContent == YES;
      }
    }
#pragma clang diagnostic pop
    if (!edrRequested) {
      return 1.0;
    }
    for (id filter in layer.filters) {
      if (![filter isKindOfClass:[CIFilter class]]) {
        continue;
      }
      id ev = [(CIFilter*)filter valueForKey:@"inputEV"];
      if (![ev isKindOfClass:[NSNumber class]]) {
        continue;
      }
      const double boost = std::pow(2.0, [(NSNumber*)ev doubleValue]);
      return std::isfinite(boost) && boost > 0.0 ? boost : 1.0;
    }
    return 1.0;
  }
}

media::MediaDisplaySize nativeLayerPresentationDisplaySize(void* displayLayer) noexcept {
  if (!displayLayer) return {};
  return videoGeometryForLayer((__bridge CALayer*)displayLayer).displaySize;
}

bool setNativeLayerPresentationDisplaySize(void* displayLayer, media::MediaDisplaySize size) noexcept {
  if (!displayLayer || size.empty()) return false;
  CALayer* layer = (__bridge CALayer*)displayLayer;
  if (![layer isKindOfClass:[CALayer class]]) return false;
  updateVideoGeometry(layer, [size](VideoLayerGeometry& geometry) {
    geometry.displaySize = size;
  });
  return true;
}

bool setNativeLayerPresentationRotation(void* displayLayer,
                                        int degrees) noexcept {
  if (displayLayer == nullptr) {
    return false;
  }
  const std::optional<int> normalized = normalizedQuarterTurn(degrees);
  if (!normalized) {
    return false;
  }
  CALayer* layer = (__bridge CALayer*)displayLayer;
  if (![layer isKindOfClass:[CALayer class]]) {
    return false;
  }
  updateVideoGeometry(layer, [rotation = *normalized](
                                 VideoLayerGeometry& geometry) {
    geometry.rotation = rotation;
  });
  return true;
}

int nativeLayerPresentationRotation(void* displayLayer) noexcept {
  if (displayLayer == nullptr) {
    return 0;
  }
  @autoreleasepool {
    id candidate = (__bridge id)displayLayer;
    if (![candidate isKindOfClass:[CALayer class]]) {
      return 0;
    }
    return videoGeometryForLayer(static_cast<CALayer*>(candidate)).rotation;
  }
}

double nativeLayerVividBoost(void* nsWindow) noexcept {
  if (nsWindow == nullptr) {
    return 1.0;
  }
  @autoreleasepool {
    id candidate = (__bridge id)nsWindow;
    if (![candidate isKindOfClass:[NSWindow class]]) {
      return 1.0;
    }
    return vividBoostForWindow(static_cast<NSWindow*>(candidate));
  }
}

struct NativeLayerHostView::Impl {
  WAMNativeVideoHostView* hostView{nil};
  AVSampleBufferDisplayLayer* layer{nil};
  // The Qt view create() was given, for setFrameInQtView's conversion.
  __weak NSView* qtView{nil};
  // The view the host was installed beneath (Qt's view or its ancestor that
  // shares the host's parent), for setOnTop.
  __weak NSView* sibling{nil};
};

NativeLayerHostView::NativeLayerHostView(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

NativeLayerHostView::~NativeLayerHostView() { detach(); }

std::shared_ptr<NativeLayerHostView> NativeLayerHostView::create(
    void* qtViewHandle, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (qtViewHandle == nullptr) {
    assignError(error, "layer host view requires a Qt view handle");
    return {};
  }
  if (![NSThread isMainThread]) {
    assignError(error, "layer host view must be installed on the main thread");
    return {};
  }
  @autoreleasepool {
    id candidate = (__bridge id)qtViewHandle;
    if (![candidate isKindOfClass:[NSView class]]) {
      assignError(error, "layer host view handle is not an NSView");
      return {};
    }
    NSView* qtView = static_cast<NSView*>(candidate);
    NSWindow* window = qtView.window;
    if (window == nil) {
      assignError(error, "layer host view requires a realized NSWindow");
      return {};
    }
    NSView* contentView = window.contentView;
    if (contentView == nil) {
      assignError(error, "layer host view requires a content view");
      return {};
    }
    // The host view must become Qt's SIBLING, never its child: a subview always
    // composites above its superview's own content, so parenting the display
    // layer under Qt's view puts the video over every pixel Qt draws -- the
    // chrome disappears while the AppKit traffic lights, which live outside the
    // content view entirely, survive.
    //
    // On Qt 6 the QNSView *is* the window's content view (verified at runtime:
    // the handle behind QWindow::winId() compares equal to window.contentView),
    // so the common parent is the window's frame view and the DESIGN.md S1
    // sandwich is:
    //
    //   frameView
    //   |__ hostView                (AVSampleBufferDisplayLayer)      BELOW
    //   |__ QNSView == contentView  (Qt Quick, transparent)           ABOVE
    //   |__ NSTitlebarContainerView (traffic lights)                  ABOVE
    //
    // Walking up from Qt's view to whichever ancestor is a direct child of the
    // content view also handles Qt hosted inside the content view; the loop
    // simply stops one level higher when Qt owns the content view itself.
    NSView* sibling = qtView;
    while (sibling != contentView && sibling.superview != nil &&
           sibling.superview != contentView) {
      sibling = sibling.superview;
    }
    NSView* siblingParent = sibling.superview;
    if (siblingParent == nil) {
      assignError(error,
                  "layer host view found no view to install the layer beneath");
      return {};
    }

    auto result = createDetached(sibling.frame.size.width, sibling.frame.size.height, error);
    if (!result) return {};
    NSView* hostView = result->impl_->hostView;
    AVSampleBufferDisplayLayer* layer = result->impl_->layer;
    result->impl_->qtView = qtView;
    result->impl_->sibling = sibling;
    // sibling.frame is already in siblingParent's coordinates, so this covers
    // exactly the area Qt covers whichever level the insertion landed on.
    hostView.frame = sibling.frame;
    NSView* above = sibling;
    for (NSView* child in siblingParent.subviews) {
      if ([child isKindOfClass:[WAMNativeVideoHostView class]] && ((WAMNativeVideoHostView*)child).pinnedBelow == sibling) {
        above = child;
        break;
      }
    }
    [siblingParent addSubview:hostView positioned:NSWindowBelow relativeTo:above];

    // The whole route depends on this one ordering fact, and AppKit is free to
    // decline a requested position (NSThemeFrame manages its own children), so
    // it is asserted rather than assumed. Failing here falls back to the GL
    // route, which is correct-but-slower -- strictly better than shipping a
    // window whose chrome is invisible.
    const NSUInteger hostIndex = [siblingParent.subviews indexOfObject:hostView];
    const NSUInteger qtIndex = [siblingParent.subviews indexOfObject:sibling];
    if (hostIndex == NSNotFound || qtIndex == NSNotFound ||
        hostIndex >= qtIndex) {
      [hostView removeFromSuperview];
      assignError(error,
                  "layer host view could not be ordered beneath Qt's view");
      return {};
    }

    // A new file rebuilds this layer from scratch, so the window's Vivid boost
    // has to be re-applied here or the mode would silently switch itself off
    // on every open while its toggle still read as on.
    applyVividBoostToLayer(layer, vividBoostForWindow(window));
    {
      const UserVideoTransform user = userTransformForWindow(window);
      VideoLayerGeometry geometry = videoGeometryForLayer(layer);
      geometry.userRotation = user.rotation;
      geometry.flipHorizontal = user.flipHorizontal;
      geometry.flipVertical = user.flipVertical;
      objc_setAssociatedObject(
          layer, videoGeometryAssociationKey(),
          [NSValue valueWithBytes:&geometry objCType:@encode(VideoLayerGeometry)],
          OBJC_ASSOCIATION_RETAIN);
    }

    // Unrotated until a track says otherwise, but placed now: the container
    // has just been sized and the video layer is still at its default zero
    // bounds, so without this first call nothing would be drawn until the
    // first resize.
    layoutVideoLayer(layer);
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
    if (media::late_trace::enabled)
      late_display_trace::bind((__bridge void*)layer,
          [window.screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue]);
#endif

    return result;
  }
}

std::shared_ptr<NativeLayerHostView> NativeLayerHostView::createDetached(
    double width, double height, std::string* error) {
  if (error) error->clear();
  if (![NSThread isMainThread] || !std::isfinite(width) || !std::isfinite(height) ||
      width < 0 || height < 0) {
    assignError(error, "PresentationUnavailable");
    return {};
  }
  @autoreleasepool {
    AVSampleBufferDisplayLayer* layer =
        [[AVSampleBufferDisplayLayer alloc] init];
    if (layer == nil) {
      assignError(error, "layer host view could not create a display layer");
      return {};
    }
    // resizeAspect letterboxes inside the layer, which is what keeps the
    // existing window-geometry code (snapToVideoAspectRatio, resizeToActualSize,
    // resizeToFitScreen) correct without any of it knowing the layer exists.
    layer.videoGravity = AVLayerVideoGravityResizeAspect;
    layer.backgroundColor = NSColor.blackColor.CGColor;
    // The video layer is placed by layoutVideoLayer, never by autoresizing,
    // so it must not also try to follow its container on its own.
    layer.anchorPoint = CGPointMake(0.5, 0.5);
    layer.autoresizingMask = kCALayerNotSizable;
    // Geometry must follow a live drag-resize exactly, with no implicit
    // animation lagging the window edge.
    layer.actions = @{
      @"bounds" : [NSNull null],
      @"position" : [NSNull null],
      @"contents" : [NSNull null],
      @"sublayers" : [NSNull null],
    };

    // A plain container between the view and the video, so that a quarter turn
    // has somewhere to live. AppKit resizes the container (it is the view's
    // hosted layer); layoutVideoLayer places the video inside it. Without the
    // container there is no way to both autoresize with the window and carry a
    // rotation transform -- see layoutVideoLayer.
    CALayer* container = [CALayer layer];
    // The container is what shows through wherever the rotated video does not
    // reach, so it owns the letterbox colour.
    container.backgroundColor = NSColor.blackColor.CGColor;
    container.actions = @{
      @"bounds" : [NSNull null],
      @"position" : [NSNull null],
      @"contents" : [NSNull null],
      @"sublayers" : [NSNull null],
    };
    [container addSublayer:layer];

    WAMNativeVideoHostView* hostView =
        [[WAMNativeVideoHostView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    // Layer-HOSTED, not layer-backed: the layer must be assigned before
    // wantsLayer, or AppKit creates its own backing layer and ignores this one.
    hostView.layer = container;
    hostView.wantsLayer = YES;
    hostView.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    hostView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    layoutVideoLayer(layer);
    auto impl = std::make_unique<Impl>();
    impl->hostView = hostView;
    impl->layer = layer;
    return std::shared_ptr<NativeLayerHostView>(
        new NativeLayerHostView(std::move(impl)));
  }
}

void* NativeLayerHostView::view() const noexcept {
  return impl_ ? (__bridge void*)impl_->hostView : nullptr;
}

void* NativeLayerHostView::displayLayer() const noexcept {
  if (impl_ == nullptr) {
    return nullptr;
  }
  return (__bridge void*)impl_->layer;
}

bool NativeLayerHostView::setOpacity(double opacity) noexcept {
  if (impl_ == nullptr || ![NSThread isMainThread] || !std::isfinite(opacity)) {
    return false;
  }
  @autoreleasepool {
    // Fade the whole host. Fading only the video blends it with its own
    // opaque letterbox container and hides the track underneath.
    CALayer* layer = impl_->hostView.layer;
    if (layer == nil) return false;
    const float value = static_cast<float>(std::clamp(opacity, 0.0, 1.0));
    if (layer.opacity != value) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      layer.opacity = value;
      [CATransaction commit];
    }
    return true;
  }
}

bool NativeLayerHostView::setColorCube(const float* rgb, int dimension) noexcept {
  if (impl_ == nullptr || ![NSThread isMainThread] || dimension < 0 || dimension > 64 ||
      (dimension > 0 && rgb == nullptr)) {
    return false;
  }
  @autoreleasepool {
    CALayer* video = impl_->layer;
    if (video == nil) return false;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    // The cube goes on the video layer, beside any Vivid exposure, so it
    // grades the picture only; the caller masks that layer to the picture's
    // rectangle (setContentTransform), so the letterbox -- the container's
    // own black -- is never graded.
    id previous = objc_getAssociatedObject(video, colorCubeAssociationKey());
    NSMutableArray* kept = [NSMutableArray array];
    for (id filter in video.filters)
      if (filter != previous) [kept addObject:filter];
    if (dimension < 2) {
      objc_setAssociatedObject(video, colorCubeAssociationKey(), nil, OBJC_ASSOCIATION_RETAIN);
      video.filters = kept.count > 0 ? kept : nil;
    } else {
      // CoreImage wants RGBA floats; alpha passes through as 1.
      const std::size_t count = std::size_t(dimension) * dimension * dimension;
      NSMutableData* data = [NSMutableData dataWithLength:count * 4 * sizeof(float)];
      float* out = static_cast<float*>(data.mutableBytes);
      for (std::size_t i = 0; i < count; ++i) {
        out[i * 4 + 0] = rgb[i * 3 + 0];
        out[i * 4 + 1] = rgb[i * 3 + 1];
        out[i * 4 + 2] = rgb[i * 3 + 2];
        out[i * 4 + 3] = 1.0f;
      }
      CIFilter* cube = [CIFilter filterWithName:@"CIColorCubeWithColorSpace"];
      if (cube != nil) {
        [cube setValue:@(dimension) forKey:@"inputCubeDimension"];
        [cube setValue:data forKey:@"inputCubeData"];
        CGColorSpaceRef space = createVideo709ColorSpace();
        [cube setValue:(__bridge id)space forKey:@"inputColorSpace"];
        CGColorSpaceRelease(space);
        objc_setAssociatedObject(video, colorCubeAssociationKey(), cube, OBJC_ASSOCIATION_RETAIN);
        [kept addObject:cube];
        video.filters = kept;
      }
    }
    [CATransaction commit];
    return true;
  }
}

bool NativeLayerHostView::setContentTransform(const double* m, const double* mask) noexcept {
  if (impl_ == nullptr || ![NSThread isMainThread]) {
    return false;
  }
  @autoreleasepool {
    CALayer* container = impl_->hostView.layer;
    CALayer* video = impl_->layer;
    if (container == nil || video == nil) return false;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    container.sublayerTransform = CATransform3DIdentity;
    if (m == nullptr) {
      video.mask = nil;
      [CATransaction commit];
      return true;
    }
    for (int i = 0; i < 6; ++i)
      if (!std::isfinite(m[i])) {
        [CATransaction commit];
        return false;
      }
    const CGRect bounds = container.bounds;
    const bool flipped = container.geometryFlipped || impl_->hostView.isFlipped;
    // Top-left in, the container's own (bottom-left unless flipped) out.
    const auto toLayer = [&](CGRect r) {
      return flipped ? r : CGRectMake(r.origin.x, bounds.size.height - r.origin.y - r.size.height, r.size.width,
                                      r.size.height);
    };
    if (mask != nullptr) {
      WAMVideoCropMask* shape = [WAMVideoCropMask layer];
      shape.cropInContainer = toLayer(CGRectMake(mask[0], mask[1], mask[2], mask[3]));
      shape.fillColor = NSColor.blackColor.CGColor;
      video.mask = shape;
      layoutVideoCrop(video);
    } else {
      video.mask = nil;
    }
    // The matrix in container coordinates: conjugate by the y flip when the
    // container is not flipped, then express it about the container's anchor,
    // which is what sublayerTransform is applied around.
    CGAffineTransform a = CGAffineTransformMake(m[0], m[1], m[2], m[3], m[4], m[5]);
    if (!flipped) {
      const CGAffineTransform flip = CGAffineTransformMake(1, 0, 0, -1, 0, bounds.size.height);
      a = CGAffineTransformConcat(CGAffineTransformConcat(flip, a), flip);
    }
    const CGPoint anchor = CGPointMake(bounds.origin.x + container.anchorPoint.x * bounds.size.width,
                                       bounds.origin.y + container.anchorPoint.y * bounds.size.height);
    a = CGAffineTransformConcat(CGAffineTransformConcat(CGAffineTransformMakeTranslation(anchor.x, anchor.y), a),
                                CGAffineTransformMakeTranslation(-anchor.x, -anchor.y));
    container.sublayerTransform = CATransform3DMakeAffineTransform(a);
    [CATransaction commit];
    return true;
  }
}

bool NativeLayerHostView::setOnTop(bool onTop) noexcept {
  if (impl_ == nullptr || ![NSThread isMainThread]) {
    return false;
  }
  @autoreleasepool {
    WAMNativeVideoHostView* hostView = impl_->hostView;
    NSView* sibling = impl_->sibling;
    NSView* parent = hostView.superview;
    if (hostView == nil || sibling == nil || parent == nil || sibling.superview != parent) {
      return false;
    }
    hostView.pinnedBelow = onTop ? sibling : nil;
    if (!onTop) return true;
    NSArray<NSView*>* views = parent.subviews;
    const NSUInteger hostIndex = [views indexOfObject:hostView];
    const NSUInteger qtIndex = [views indexOfObject:sibling];
    if (hostIndex != NSNotFound && qtIndex != NSNotFound && hostIndex + 1 == qtIndex) {
      return true;  // already directly beneath Qt
    }
    // Moving a view within its superview keeps its layer tree and contents.
    [parent addSubview:hostView positioned:NSWindowBelow relativeTo:sibling];
    return true;
  }
}

bool NativeLayerHostView::setFrameInQtView(double x, double y, double width,
                                           double height) noexcept {
  if (impl_ == nullptr || ![NSThread isMainThread] || !std::isfinite(x) ||
      !std::isfinite(y) || !std::isfinite(width) || !std::isfinite(height) ||
      width < 0 || height < 0) {
    return false;
  }
  @autoreleasepool {
    NSView* hostView = impl_->hostView;
    NSView* qtView = impl_->qtView;
    if (hostView == nil || qtView == nil || hostView.superview == nil) {
      return false;
    }
    // Qt's rectangle is top-left-origin; AppKit converts through each view's
    // own flippedness from there.
    const NSRect inQt = qtView.isFlipped
        ? NSMakeRect(x, y, width, height)
        : NSMakeRect(x, qtView.bounds.size.height - y - height, width, height);
    const NSRect frame = [qtView convertRect:inQt toView:hostView.superview];
    hostView.autoresizingMask = NSViewNotSizable;
    if (!NSEqualRects(hostView.frame, frame)) {
      // A size change lands in setFrameSize:, which re-lays the video out.
      hostView.frame = frame;
    }
    return true;
  }
}

void NativeLayerHostView::detach() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  @autoreleasepool {
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
    if (media::late_trace::enabled) late_display_trace::unbind((__bridge void*)impl_->layer);
#endif
    NSView* hostView = impl_->hostView;
    if (hostView != nil) {
      if ([NSThread isMainThread]) {
        [hostView removeFromSuperview];
      } else {
        dispatch_async(dispatch_get_main_queue(), ^{
          [hostView removeFromSuperview];
        });
      }
    }
    impl_->hostView = nil;
    impl_->layer = nil;
  }
}

}  // namespace wam::macos

@implementation WAMNativeVideoHostView

- (void)viewDidMoveToWindow {
  [super viewDidMoveToWindow];
  self.layer.contentsScale = self.window.backingScaleFactor > 0 ? self.window.backingScaleFactor : 1;
  wam::macos::layoutVideoLayer(self.layer.sublayers.firstObject);
}

- (void)setFrameSize:(NSSize)newSize {
  [super setFrameSize:newSize];
  self.layer.contentsScale = self.window.backingScaleFactor > 0 ? self.window.backingScaleFactor : 1;
  wam::macos::layoutVideoLayer(self.layer.sublayers.firstObject);
}

// A live drag-resize and a display/backing-scale change both land here, and a
// window moved between a Retina and a non-Retina display changes the layer's
// backing store without changing the view's frame.
- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  self.layer.contentsScale = self.window.backingScaleFactor > 0 ? self.window.backingScaleFactor : 1;
#if defined(WAM_NATIVE_BENCHMARK_TELEMETRY) && WAM_NATIVE_BENCHMARK_TELEMETRY
  if (wam::media::late_trace::enabled)
    wam::macos::late_display_trace::bind((__bridge void*)self.layer.sublayers.firstObject,
        [self.window.screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue], false);
#endif
  wam::macos::layoutVideoLayer(self.layer.sublayers.firstObject);
}

@end
