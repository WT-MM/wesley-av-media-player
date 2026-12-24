#include "caption_download_prompt.hpp"
#import <AppKit/AppKit.h>
namespace wam {
namespace {
NSString *ns(const std::string& text) { return [NSString stringWithUTF8String:text.c_str()]; }
}
void showDownloadConsentPrompt(const std::string& title, const std::string& text,
                               const std::string& accept, const std::string& decline,
                               std::function<void(bool)> completion) {
  NSAlert *alert = [[NSAlert alloc] init];
  alert.messageText = ns(title);
  alert.informativeText = ns(text);
  [alert addButtonWithTitle:ns(accept)];
  [alert addButtonWithTitle:ns(decline)];
  NSWindow *window = NSApp.keyWindow ?: NSApp.mainWindow;
  if (!window) { completion(false); return; }
  // AppKit drops the sheet of a window that closes without calling back, so
  // the closing ends the sheet. On a later turn: the window's owner may be in
  // the middle of its own teardown.
  NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
  const id closing = [center addObserverForName:NSWindowWillCloseNotification object:window queue:nil
                                     usingBlock:^(NSNotification *) {
    dispatch_async(dispatch_get_main_queue(), ^{ [window endSheet:alert.window]; });
  }];
  [alert beginSheetModalForWindow:window completionHandler:^(NSModalResponse response) {
    [center removeObserver:closing];
    completion(response == NSAlertFirstButtonReturn);
  }];
}
void showCaptionDownloadPrompt(const std::string& locale, std::function<void(bool)> completion) {
  NSString *identifier = [NSString stringWithUTF8String:locale.c_str()];
  NSString *language = [[NSLocale currentLocale] localizedStringForLocaleIdentifier:identifier] ?: identifier;
  NSString *text = [NSString stringWithFormat:@"Apple Speech needs a one-time on-device download for %@. Apple manages the download; its size is unknown. You can cancel while it downloads. Choose Use Whisper to caption with the bundled engine now.", language];
  showDownloadConsentPrompt("Download a language for on-device captions?", text.UTF8String,
                            "Download language", "Use Whisper", std::move(completion));
}
}
