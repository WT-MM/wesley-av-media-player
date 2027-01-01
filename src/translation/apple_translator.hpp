#pragma once

#include "translation/translator.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace wam {

// Whether this system can have Apple's on-device Translation: macOS 26.
[[nodiscard]] bool systemHasAppleTranslation();

// Whether it can and this copy of WAM has the library for it. Opens nothing.
[[nodiscard]] bool appleTranslationExists(const std::filesystem::path &library);

// For --verify-runtime: what is wrong with the library; empty when nothing is.
// It is opened only where the app would open it.
[[nodiscard]] std::string appleTranslationProblem(const std::filesystem::path &library);

// Apple Translation through libwam-translation, which is opened when the
// translator is first asked something and then stays. Every language reads as
// Unsupported where that fails.
[[nodiscard]] std::shared_ptr<Translator>
appleTranslator(const std::filesystem::path &library);

// Shows Apple's own question about downloading `from` and `to` on the window of
// `view` (a QWindow::winId()). UI thread; `done` is called there once it has
// been answered and any download it began has ended.
void showTranslationDownload(const std::filesystem::path &library, std::uintptr_t view,
                             const std::string &from, const std::string &to,
                             std::function<void()> done);

} // namespace wam
