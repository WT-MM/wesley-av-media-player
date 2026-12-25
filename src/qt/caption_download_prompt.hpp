#pragma once
#include <cstdint>
#include <functional>
#include <string>
namespace wam {
// Called on the UI thread. Completion runs on that same thread: asynchronously
// from the sheet, or synchronously with false when there is no window to host it.
// `view` is the QWindow::winId() of the window that is captioning.
void showCaptionDownloadPrompt(std::uintptr_t view, const std::string& locale,
                               std::function<void(bool)> completion);
}
