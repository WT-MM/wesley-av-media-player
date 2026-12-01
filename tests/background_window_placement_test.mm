#import <AppKit/AppKit.h>
#include "../src/support/background_test_windows.h"
#include "support/expect.hpp"

int main() {
  @autoreleasepool {
    WAMInstallBackgroundWindowParking();
    require(NSApp.activationPolicy == NSApplicationActivationPolicyProhibited, "background applications cannot activate");
    const NSRect area = NSScreen.screens.firstObject.visibleFrame;
    for (NSWindow *window in @[[[NSWindow alloc] initWithContentRect:NSZeroRect styleMask:NSWindowStyleMaskTitled
                                                            backing:NSBackingStoreBuffered defer:NO],
                                [[NSPanel alloc] initWithContentRect:NSZeroRect styleMask:NSWindowStyleMaskBorderless
                                                            backing:NSBackingStoreBuffered defer:NO]]) {
      const auto checkFrame = [&] {
        const NSRect frame = window.frame;
        require(NSMinX(frame) >= NSMaxX(area) - 32 && NSMaxY(frame) <= NSMinY(area) + 32,
                "only a bottom-right strip of a background window is visible");
      };
      [window setFrame:NSMakeRect(NSMidX(area), NSMidY(area), 480, 270) display:NO];
      checkFrame();  // Check the hidden window before asking AppKit to order it.
      [window orderBack:nil];
      checkFrame();
      expect(window.level < NSNormalWindowLevel && !NSApp.isActive, "panels and windows stay behind other applications");
      [window setFrame:NSMakeRect(0, 0, 640, 400) display:NO];
      checkFrame();
      expect(NSEqualSizes(window.frame.size, NSMakeSize(640, 400)), "a test can still exercise real resizes");
      [window orderOut:nil];
    }
  }
  return failures ? 1 : 0;
}
