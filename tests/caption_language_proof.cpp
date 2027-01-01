// Opt-in, driven by caption_language_proof.py: one real run of CaptionService
// with the real engines. It never agrees to a download.
//   INPUT OUTPUT.srt LANGUAGE|auto TRANSLATE_TO|- BETTER_MODEL|- TRANSLATION_LIBRARY|-
#include "caption_service.hpp"
#include "translation/apple_translator.hpp"

#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>

int main(int argc, char **argv) {
  if (argc != 7)
    return 64;
  const auto given = [&](int index) { return std::string(argv[index]) == "-" ? std::string() : argv[index]; };
  wam::CaptionRequest request;
  request.input = argv[1];
  request.output_srt = argv[2];
  request.tools = wam::findCaptionTools(nullptr);
  request.tools.better_model = given(5);
  request.options.language = argv[3];
  request.translate_to = given(4);
  if (wam::appleTranslationExists(given(6)))
    request.translator = wam::appleTranslator(given(6));
  // The captions as they were saved; enough of SubRip for WAM's own files.
  request.committed = [](const std::filesystem::path &path, const std::string &) {
    std::ifstream input(path, std::ios::binary);
    return wam::media::subtitles::parseSubRip(std::string{std::istreambuf_iterator<char>(input), {}}).cues;
  };
  wam::CaptionService service;
  const auto started = std::chrono::steady_clock::now();
  if (!service.start(std::move(request)))
    return 1;
  while (!service.finished()) {
    const auto status = service.status();
    if (status.needsDownloadConsent() || status.needsLanguagePack())
      service.respondToDownload(false);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  service.wait();
  const auto status = service.status();
  std::cout << "engine=" << (status.engine == wam::CaptionEngine::Apple ? "apple" : "whisper")
            << "\tlanguage=" << status.language << "\tdetected=" << status.language_detected << "\tseconds="
            << std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
            << "\twarning=" << status.warning << "\terror=" << status.error << std::endl;
  return status.succeeded() ? 0 : 1;
}
