// Replays a corpus through every registered harness without the fuzzer
// runtime. Usage: wam_fuzz_replay <corpus-root> [target...]
// Each target reads <corpus-root>/<target>/*; a missing directory fails, so a
// harness cannot silently lose its corpus.
#include "fuzz_support.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

int main(int argc, char** argv) {
  if (argc < 2) {
    std::cerr << "usage: wam_fuzz_replay <corpus-root> [target...]\n";
    return 2;
  }
  const std::filesystem::path root = argv[1];
  auto targets = wam::fuzz::registry();
  std::sort(targets.begin(), targets.end(),
            [](const auto& a, const auto& b) { return std::string(a.name) < b.name; });
  int failures = 0;
  for (const auto& target : targets) {
    if (argc > 2 && std::find_if(argv + 2, argv + argc, [&](const char* n) {
                      return std::string(n) == target.name;
                    }) == argv + argc) {
      continue;
    }
    const auto directory = root / target.name;
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error)) {
      std::cerr << target.name << ": no corpus at " << directory << '\n';
      ++failures;
      continue;
    }
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
      if (entry.is_regular_file()) files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    for (const auto& file : files) {
      std::ifstream in(file, std::ios::binary);
      const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                            std::istreambuf_iterator<char>());
      target.entry(bytes.data(), bytes.size());
    }
    std::cout << target.name << ": " << files.size() << " inputs\n";
    if (files.empty()) ++failures;
  }
  return failures == 0 ? 0 : 1;
}
