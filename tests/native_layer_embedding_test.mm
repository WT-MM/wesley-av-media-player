#include "platform/macos/native_layer_host_view.hpp"
#include "platform/macos/native_video_color.hpp"
#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#include <array>
#include <cmath>
#import <AVFoundation/AVFoundation.h>
#include "support/expect.hpp"

// Exercise the filter that the host actually installs, including its color
// space, even when the window server cannot capture an onscreen sample.
static void checkEditorGrade(wam::macos::NativeLayerHostView& host, CALayer* display) {
  std::array<float, 24> cube{};
  for (int i = 0; i < 8; ++i)
    for (int channel = 0; channel < 3; ++channel)
      cube[3 * i + channel] = (i & (1 << channel)) ? .75f : .25f;
  REQUIRE(host.setColorCube(cube.data(), 2));
  CIFilter* filter = display.filters.lastObject;
  REQUIRE(filter != nil);
  const uint8_t src[] = {128, 96, 64, 255};
  NSData* data = [NSData dataWithBytes:src length:sizeof(src)];
  // CoreMedia constructs the source profile from the surface attachments.
  CGColorSpaceRef space = wam::macos::createVideo709ColorSpace();
  CIImage* pixel = [CIImage imageWithBitmapData:data bytesPerRow:4 size:CGSizeMake(1, 1)
                                         format:kCIFormatRGBA8 colorSpace:space];
  [filter setValue:pixel forKey:kCIInputImageKey];
  uint8_t result[4] = {};
  CIContext* context = [CIContext contextWithOptions:nil];
  [context render:filter.outputImage toBitmap:result rowBytes:4 bounds:pixel.extent
           format:kCIFormatRGBA8 colorSpace:space];
  CGColorSpaceRelease(space);
  for (int channel = 0; channel < 3; ++channel)
    EXPECT(std::abs(result[channel] - (src[channel] * .5 + 63.75)) <= 2);
}

int main() {
  @autoreleasepool {
    std::string error;
    auto binding = wam::macos::NativeLayerHostView::createDetached(480, 270, &error);
    require(bool(binding) && error.empty(), "a host view can be created without a Qt window");
    NSView* view = (__bridge NSView*)binding->view();
    expect(view && !view.window && !view.superview, "standalone view does not install itself");
    AVSampleBufferDisplayLayer* display = (__bridge AVSampleBufferDisplayLayer*)binding->displayLayer();
    expect(display.superlayer == view.layer && display != view.layer,
        "rotation container owns the existing display route");
    checkEditorGrade(*binding, display);
    expect(binding->setOpacity(0.5) && view.layer.opacity == 0.5f && display.opacity == 1.0f,
        "a translucent clip fades its picture and black backing together over the lower track");
    expect(binding->setOpacity(1.0) && view.layer.opacity == 1.0f,
        "the same host returns to full opacity when it becomes the base clip");
    // The editor can attach its effects before the decoder supplies the
    // source aspect. A 4:3 picture in this 480x270 host starts at x=60.
    const double identity[] = {1, 0, 0, 1, 0, 0};
    const double crop[] = {132, 0, 288, 270};  // discard the left 20% of 360
    expect(binding->setContentTransform(identity, crop), "install the crop before the source is ready");
    expect(wam::macos::setNativeLayerPresentationDisplaySize(binding->displayLayer(), {{4, 1}, {3, 1}}),
        "provide the source aspect after installing the crop");
    CAShapeLayer* mask = (CAShapeLayer*)display.mask;
    expect(mask && CGRectEqualToRect(CGPathGetBoundingBox(mask.path), CGRectMake(72, 0, 288, 270)),
        "the crop follows the fitted picture when its geometry arrives");
    NSView* first = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 480, 270)];
    NSView* second = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 960, 540)];
    [first addSubview:view];
    [view setFrameSize:NSMakeSize(640, 360)];
    expect(wam::macos::setNativeLayerPresentationRotation(binding->displayLayer(), 90),
        "embedding uses the existing rotation capability");
    [second addSubview:view];
    expect(view.superview == second && first.subviews.count == 0,
        "host may reparent the view without replacing its binding");
    expect(wam::macos::nativeLayerPresentationRotation(binding->displayLayer()) == 90,
        "reparenting preserves presentation orientation");
    // Native opens on the two preview players may complete in either order.
    [NSApplication sharedApplication];
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 320, 180)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    void* qt = (__bridge void*)window.contentView;
    auto upper = wam::macos::NativeLayerHostView::create(qt, &error);
    require(upper && upper->setOnTop(true), "attach the upper clip first");
    auto base = wam::macos::NativeLayerHostView::create(qt, &error);
    require(bool(base), "the lower clip opens later");
    NSArray* views = window.contentView.superview.subviews;
    expect([views indexOfObject:(__bridge NSView*)base->view()] < [views indexOfObject:(__bridge NSView*)upper->view()],
        "a late base cannot cover the editor's upper track");
    upper.reset();
    base.reset();
    [window close];
    binding.reset();
    expect(!view.superview, "binding destruction detaches its view");
  }
  return failures == 0 ? 0 : 1;
}
