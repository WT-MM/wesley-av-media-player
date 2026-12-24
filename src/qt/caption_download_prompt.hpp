#pragma once
#include <functional>
#include <string>
namespace wam {
// Called on the UI thread. Completion runs on that same thread: asynchronously
// from the sheet (false when its window closes first), or synchronously with
// false when there is no window to host it.
void showCaptionDownloadPrompt(const std::string& locale, std::function<void(bool)> completion);
// The same consent sheet for any one-time download: `accept` is the default
// button and answers true; `decline` answers false. Same threading contract.
void showDownloadConsentPrompt(const std::string& title, const std::string& text,
                               const std::string& accept, const std::string& decline,
                               std::function<void(bool)> completion);
}
