// libwam-translation against the real system: argv[1] is the library. Asks
// only what never downloads. With a language pack on this Mac it also
// translates; before macOS 26 it checks that nothing is offered.
#include "support/expect.hpp"
#include "translation/apple_translator.hpp"

#include <chrono>
#include <iostream>
#include <string>
#include <tuple>

int main(int argc, char **argv) {
  using Readiness = wam::Translator::Readiness;
  if (argc != 2)
    return 2;
  expect(!wam::appleTranslationExists("/nowhere/libwam-translation.dylib"), "a build without the library offers nothing");
  expect(wam::appleTranslationProblem("/nowhere/libwam-translation.dylib") == "libwam-translation.dylib is missing" &&
             wam::appleTranslationProblem(argv[1]).empty(), "and a runtime check finds that: " + wam::appleTranslationProblem(argv[1]));
  if (wam::systemHasAppleTranslation())
    expect(wam::appleTranslationProblem(argv[0]).find("could not be opened") != std::string::npos, "or that it is something else");
  const auto translator = wam::appleTranslator(argv[1]);
  const wam::detail::CancellationFlag running;
  if (!wam::appleTranslationExists(argv[1])) {
    expect(translator->readiness("es", "en", running) == Readiness::Unsupported, "an older system has no languages");
    std::cout << "apple translation: this system has none\n";
    return failures == 0 ? 0 : 1;
  }
  expect(translator->readiness("es", "en", running) != Readiness::Unsupported && translator->readiness("zh", "de", running) != Readiness::Unsupported,
         "the languages WAM lists are Apple's");
  expect(translator->readiness("sw", "en", running) == Readiness::Unsupported && translator->readiness("en", "en-GB", running) == Readiness::Unsupported,
         "and the others are not");
  expect(translator->identify("¿Dónde está la estación de tren? No la encuentro.") == "es" &&
             translator->identify("火車站在哪裡？我找不到它。") == "zh-TW" && translator->identify("火车站在哪里？我找不到它。") == "zh" &&
             translator->identify("♪♪").empty(), "the language of a text is recognised");
  for (const auto &[from, to, text] : {std::tuple{"es", "en", "¿Dónde está la estación de tren?"},
                                       std::tuple{"de", "en", "Wo ist der Bahnhof?"}, std::tuple{"en", "ru", "Where is the station?"}}) {
    const bool ready = translator->readiness(from, to, running) == Readiness::Ready;
    const auto result = translator->translate({text, text}, from, to, running);
    if (ready)
      expect(result.error.empty() && result.texts.size() == 2 && !result.texts[0].empty() && result.texts[0] != text, result.error);
    else
      expect(!result.error.empty(), "without the languages it fails, and asks nobody");
    std::cout << from << ">" << to << (ready ? ": " + result.texts[0] : ": not on this Mac (" + result.error + ")") << "\n";
  }
  wam::detail::CancellationFlag stopped;
  stopped.request();
  const auto asked = std::chrono::steady_clock::now();
  static_cast<void>(translator->translate({"Hola."}, "es", "en", stopped));
  expect(translator->readiness("es", "en", stopped) == Readiness::NoAnswer, "nor is a cancelled question asked");
  expect(std::chrono::steady_clock::now() - asked < std::chrono::seconds(1), "a cancel does not wait for the system");
  return failures == 0 ? 0 : 1;
}
