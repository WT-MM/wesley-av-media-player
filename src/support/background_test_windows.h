// Process-local AppKit parking for tests. Install before creating a window.
#pragma once
#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <stdio.h>

static inline NSPoint WAMBackgroundWindowCorner(NSScreen *screen) {
  // WAM_TEST_GEOMETRY uses Qt desktop points measured from the top left.
  // Keep part of the window on the primary screen, with at most 32 points
  // exposed on each axis. Retain the sizes required by individual tests.
  NSRect area = screen.visibleFrame;
  int w, h, x, y;
  NSPoint corner = NSMakePoint(NSMaxX(area) - 16, NSMinY(area) + 16);
  NSString *geometry = NSProcessInfo.processInfo.environment[@"WAM_TEST_GEOMETRY"];
  if (geometry && sscanf(geometry.UTF8String, "%dx%d+%d+%d", &w, &h, &x, &y) == 4) {
    corner.x = MAX(NSMaxX(area) - 32, MIN(x, NSMaxX(area) - 8));
    corner.y = MIN(NSMinY(area) + 32, MAX(NSMaxY(screen.frame) - y, NSMinY(area) + 8));
  }
  return corner;
}

static inline void WAMInstallBackgroundWindowParking(void) {
  NSDictionary *env = NSProcessInfo.processInfo.environment;
  if (![env[@"WAM_TEST_BACKGROUND"] boolValue] || ![env[@"WAM_TEST_ALL_WINDOW_GEOMETRY"] boolValue]) return;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyProhibited];
    NSScreen *screen = NSScreen.screens.firstObject;
    if (!screen) return;
    const NSPoint corner = WAMBackgroundWindowCorner(screen);

    // Qt creates the player, dialogs and popup windows through different
    // paths. Apply the rule at AppKit's ordering and frame boundaries so a
    // newly realized or subsequently resized window never crosses the desktop.
    // AppKit also constrains titled windows internally while ordering them.
    // Preserve the requested size and parked corner through that final pass.
    Method constrain = class_getInstanceMethod(NSWindow.class, @selector(constrainFrameRect:toScreen:));
    method_setImplementation(constrain, imp_implementationWithBlock(^(NSWindow *, NSRect frame, NSScreen *) {
      frame.origin = NSMakePoint(corner.x, corner.y - NSHeight(frame));
      return frame;
    }));

    SEL frameSel = @selector(setFrame:display:);
    Method frameMethod = class_getInstanceMethod(NSWindow.class, frameSel);
    typedef void (*SetFrame)(NSWindow *, SEL, NSRect, BOOL);
    SetFrame setFrame = (SetFrame)method_getImplementation(frameMethod);
    method_setImplementation(frameMethod, imp_implementationWithBlock(^(NSWindow *win, NSRect frame, BOOL display) {
      frame.origin = NSMakePoint(corner.x, corner.y - NSHeight(frame));
      setFrame(win, frameSel, frame, display);
    }));

    SEL orderSel = @selector(orderWindow:relativeTo:);
    Method orderMethod = class_getInstanceMethod(NSWindow.class, orderSel);
    typedef void (*Order)(NSWindow *, SEL, NSWindowOrderingMode, NSInteger);
    Order order = (Order)method_getImplementation(orderMethod);
    method_setImplementation(orderMethod, imp_implementationWithBlock(^(NSWindow *win, NSWindowOrderingMode mode, NSInteger other) {
      if (mode == NSWindowOut) {
        order(win, orderSel, mode, other);
        return;
      }
      win.ignoresMouseEvents = YES;
      win.level = NSNormalWindowLevel - 1;
      [win setFrameTopLeftPoint:corner];
      order(win, orderSel, NSWindowBelow, 0);
    }));
  });
}
