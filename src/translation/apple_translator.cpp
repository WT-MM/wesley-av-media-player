#include "translation/apple_translator.hpp"

#ifdef __APPLE__
#include "translation/wam_translation.h"

#include <dlfcn.h>

#include <limits>
#include <utility>
#endif

namespace wam {

#ifdef __APPLE__
namespace {

struct Library {
  decltype(&wam_translation_readiness_v1) readiness = nullptr;
  decltype(&wam_translation_identify_v1) identify = nullptr;
  decltype(&wam_translation_translate_v1) translate = nullptr;
  decltype(&wam_translation_prepare_v1) prepare = nullptr;

  explicit operator bool() const { return readiness && identify && translate && prepare; }
};

// Never closed: Swift code cannot be unloaded.
Library load(const std::filesystem::path &path) {
  Library library;
  void *const handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle)
    return library;
  const auto bind = [&](auto &function, const char *name) {
    function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(dlsym(handle, name));
  };
  bind(library.readiness, "wam_translation_readiness_v1");
  bind(library.identify, "wam_translation_identify_v1");
  bind(library.translate, "wam_translation_translate_v1");
  bind(library.prepare, "wam_translation_prepare_v1");
  return library;
}

// Opened once for the process.
const Library *openLibrary(const std::filesystem::path &path) {
  static const Library opened = load(path);
  return opened ? &opened : nullptr;
}

class AppleTranslator final : public Translator {
public:
  explicit AppleTranslator(std::filesystem::path path) : path_(std::move(path)) {}

  Readiness readiness(const std::string &from, const std::string &to,
                      const detail::CancellationFlag &cancellation) override {
    const auto *library = openLibrary(path_);
    const auto cancelled = [](void *context) -> std::int32_t {
      return static_cast<const detail::CancellationFlag *>(context)->requested();
    };
    switch (library ? library->readiness(from.c_str(), to.c_str(),
                                         const_cast<detail::CancellationFlag *>(&cancellation), cancelled)
                    : WAM_TRANSLATION_UNSUPPORTED) {
    case WAM_TRANSLATION_READY: return Readiness::Ready;
    case WAM_TRANSLATION_NEEDS_DOWNLOAD: return Readiness::NeedsDownload;
    case WAM_TRANSLATION_NO_ANSWER: return Readiness::NoAnswer;
    default: return Readiness::Unsupported;
    }
  }

  std::string identify(const std::string &text) override {
    std::string language;
    if (const auto *library = openLibrary(path_))
      library->identify(text.c_str(), &language, [](void *context, std::int32_t, const char *code) {
        *static_cast<std::string *>(context) = code;
      });
    // "zh-Hans" is the list's "zh"; "zh-Hant" its "zh-TW".
    return language == "zh-Hant" ? "zh-TW" : language == "nb" ? "no" : language.substr(0, language.find('-'));
  }

  Result translate(const std::vector<std::string> &texts, const std::string &from,
                   const std::string &to, const detail::CancellationFlag &cancellation) override {
    const auto *library = openLibrary(path_);
    if (!library || texts.size() > std::numeric_limits<std::int32_t>::max())
      return {{}, "Apple Translation could not be opened."};
    struct Call {
      Result result;
      const detail::CancellationFlag &cancellation;
    } call{{std::vector<std::string>(texts.size()), {}}, cancellation};
    std::vector<const char *> pointers;
    for (const auto &text : texts)
      pointers.push_back(text.c_str());
    library->translate(
        from.c_str(), to.c_str(), pointers.data(), static_cast<std::int32_t>(pointers.size()), &call,
        [](void *context) -> std::int32_t { return static_cast<Call *>(context)->cancellation.requested(); },
        [](void *context, std::int32_t index, const char *text) {
          auto &result = static_cast<Call *>(context)->result;
          if (index < 0)
            result.error = text;
          else if (static_cast<std::size_t>(index) < result.texts.size())
            result.texts[static_cast<std::size_t>(index)] = text;
        });
    return std::move(call.result);
  }

private:
  const std::filesystem::path path_;
};

} // namespace

bool systemHasAppleTranslation() {
  if (__builtin_available(macOS 26, *))
    return true;
  return false;
}

bool appleTranslationExists(const std::filesystem::path &library) {
  std::error_code error;
  return systemHasAppleTranslation() && std::filesystem::is_regular_file(library, error);
}

std::string appleTranslationProblem(const std::filesystem::path &library) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(library, error))
    return library.filename().string() + " is missing";
  if (!systemHasAppleTranslation() || load(library))
    return {};
  const char *const reason = dlerror();
  return library.filename().string() + " could not be opened: " + (reason ? reason : "it lacks a function");
}

std::shared_ptr<Translator> appleTranslator(const std::filesystem::path &library) {
  return std::make_shared<AppleTranslator>(library);
}

void showTranslationDownload(const std::filesystem::path &path, std::uintptr_t view, const std::string &from,
                             const std::string &to, std::function<void()> done) {
  const auto *library = openLibrary(path);
  if (!library || !view)
    return done();
  library->prepare(reinterpret_cast<void *>(view), from.c_str(), to.c_str(),
                   new std::function<void()>(std::move(done)), [](void *context) {
                     const std::unique_ptr<std::function<void()>> answered(static_cast<std::function<void()> *>(context));
                     (*answered)();
                   });
}
#else
bool systemHasAppleTranslation() { return false; }
bool appleTranslationExists(const std::filesystem::path &) { return false; }
std::string appleTranslationProblem(const std::filesystem::path &) { return {}; }
std::shared_ptr<Translator> appleTranslator(const std::filesystem::path &) { return nullptr; }
void showTranslationDownload(const std::filesystem::path &, std::uintptr_t, const std::string &,
                             const std::string &, std::function<void()> done) { done(); }
#endif

} // namespace wam
