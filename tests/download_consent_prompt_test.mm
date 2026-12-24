// The download consent sheet always answers exactly once, also when the window
// hosting it closes. YouTubeTools::ensure queues every later open behind that
// answer, so a missing one blocks YouTube links until relaunch.
#include "qt/caption_download_prompt.hpp"

#import <AppKit/AppKit.h>

#include "support/expect.hpp"

static NSWindow *host;

// The sheet attaches to the key window; a test process never has one.
@interface PromptTestApplication : NSApplication
@end
@implementation PromptTestApplication
- (NSWindow *)keyWindow { return host; }
@end

static void spin(NSTimeInterval seconds, bool (^done)()) {
  NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
  while (!done() && until.timeIntervalSinceNow > 0) {
    NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                        untilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]
                                           inMode:NSDefaultRunLoopMode dequeue:YES];
    if (event) [NSApp sendEvent:event];
  }
}

int main() {
  @autoreleasepool {
    [PromptTestApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    for (const NSInteger button : {0, 1, 2}) {  // close the window, accept, decline
      // Parked almost off the bottom-right corner, behind everything.
      const NSRect screen = NSScreen.mainScreen.frame;
      host = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMaxX(screen) - 20, 0, 480, 270)
                                         styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                           backing:NSBackingStoreBuffered defer:NO];
      host.releasedWhenClosed = NO;
      [host orderBack:nil];
      static int answers, accepted;
      answers = accepted = 0;
      wam::showDownloadConsentPrompt("Test", "Test", "Yes", "No", [](bool yes) { ++answers; accepted += yes; });
      spin(3, ^bool { return host.attachedSheet != nil; });
      expect(host.attachedSheet != nil && answers == 0, "the sheet is up and unanswered");
      if (button == 0) [host close];
      else [host endSheet:host.attachedSheet
               returnCode:button == 1 ? NSAlertFirstButtonReturn : NSAlertSecondButtonReturn];
      spin(3, ^bool { return answers > 0; });
      spin(0.3, ^bool { return false; });
      expect(answers == 1, button == 0 ? "closing the window answers once" : "a button answers once");
      expect(accepted == (button == 1), "only the accept button accepts");
      [host close];
      spin(0.3, ^bool { return false; });
      expect(answers == 1, "closing the window later does not answer again");
      host = nil;
    }
  }
  return failures == 0 ? 0 : 1;
}
