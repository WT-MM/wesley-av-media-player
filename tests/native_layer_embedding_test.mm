#include "platform/macos/native_layer_host_view.hpp"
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
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceITUR_709);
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
    const double identity[] = {1, 0, 0, 1, 0, 0};
    const double mask[] = {120, 0, 240, 270};
    REQUIRE(binding->setContentTransform(identity, mask));
    REQUIRE(wam::macos::setNativeLayerPresentationDisplaySize(binding->displayLayer(), {{4, 1}, {3, 1}}));
    const CGRect crop = [display convertRect:display.mask.frame toLayer:display.superlayer];
    EXPECT(std::abs(CGRectGetMinX(crop) - 120) <= 1 && std::abs(CGRectGetWidth(crop) - 240) <= 1);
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
    binding.reset();
    expect(!view.superview, "binding destruction detaches its view");
  }
  return failures == 0 ? 0 : 1;
}
